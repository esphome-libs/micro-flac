// Runs a program built for the ESP32-S3 or ESP32 and counts the cycles the chip
// would take, including cache misses to PSRAM and flash. From micro-alac's
// tests/compare/sim_s3, with the MAC16 instructions, separate flash and PSRAM
// costs and the ESP32's memory map added.
//
//   xtensa_sim PROGRAM.elf PROGRAM.dis ROM.elf ROM.dis CLIP [options]
//
// *.dis are `objdump -d` listings. It executes the instructions GCC and our
// assembly use, bit for bit (the output hashes match a board's), and stops at
// any other. run_sim.py prepares the inputs; README.md has the model, its
// calibration and its limits.
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

[[noreturn]] void fail(const std::string& why) {
    fprintf(stderr, "xtensa_sim: %s\n", why.c_str());
    exit(2);
}

// Cycle model. README.md says where each value comes from.
struct Model {
    uint32_t load_latency = 2;    // l32i, lsi: cycles until the result can be used
    uint32_t mul_latency = 2;     // mull, mulsh, ...
    uint32_t fp_latency = 4;      // add.s, mul.s, madd.s, float.s, round.s, ...
    uint32_t fp_acc_early = 2;    // madd.s reads its accumulator this many cycles later
    uint32_t fp_store_early = 1;  // ssi reads its data this many cycles later
    uint32_t rfr_latency = 3;     // rfr, wfr
    uint32_t cmp_latency = 2;     // oeq.s, ... to bt/bf/movt.s
    uint32_t taken = 2;           // extra cycles for a taken branch, call, return
    uint32_t div_cycles = 2;      // quou, quos, remu, rems
    uint32_t divsf_cycles = 40;   // __divsf3 (div0.s sequence)
    uint32_t sqrt_cycles = 70;    // __ieee754_sqrtf (sqrt0.s sequence)
    uint32_t window_cycles = 48;  // one window overflow or underflow of 8 registers
    uint32_t dmiss = 147;         // data cache line fill from PSRAM
    uint32_t dmiss_flash = 150;   // data cache line fill from flash
    uint32_t writeback = 135;     // writing back the dirty line it evicts, in the background
    uint32_t imiss = 120;         // instruction cache line fill, 32 bytes
    uint32_t dcache_kb = 64, dcache_ways = 8, dcache_line_bits = 6;
    uint32_t shared_cache = 0;     // 1: code and data share the data cache (ESP32)
    uint32_t memw_cycles = 1;      // memw, which waits for the stores before it
    uint32_t acc_latency = 1;      // a MAC's result to rsr.acclo/acchi
    uint32_t replacement = 1;      // data cache: 0 least recently used, 1 random, 2 oldest
    uint32_t writeback_async = 1;  // 1: a write-back only delays the next miss
};

enum class Op : uint8_t {
    UNKNOWN,
    ADD,
    ADDI,
    ADDX2,
    ADDX4,
    ADDX8,
    SUB,
    SUBX2,
    SUBX4,
    SUBX8,
    AND,
    OR,
    XOR,
    NEG,
    ABS,
    MOV,
    MOVI,
    SLL,
    SRL,
    SRA,
    SRC,
    SLLI,
    SRLI,
    SRAI,
    SSL,
    SSR,
    SSAI,
    SSA8L,
    SSA8B,
    EXTUI,
    SEXT,
    CLAMPS,
    NSAU,
    NSA,
    MIN,
    MAX,
    MINU,
    MAXU,
    SALT,
    SALTU,
    MOVEQZ,
    MOVNEZ,
    MOVLTZ,
    MOVGEZ,
    MOVF,
    MOVT,
    MULL,
    MULUH,
    MULSH,
    MUL16S,
    MUL16U,
    QUOU,
    QUOS,
    REMU,
    REMS,
    L32I,
    L32R,
    L16SI,
    L16UI,
    L8UI,
    S32I,
    S16I,
    S8I,
    BEQ,
    BNE,
    BLT,
    BGE,
    BLTU,
    BGEU,
    BBC,
    BBS,
    BANY,
    BNONE,
    BALL,
    BNALL,
    BEQZ,
    BNEZ,
    BLTZ,
    BGEZ,
    BEQI,
    BNEI,
    BLTI,
    BGEI,
    BLTUI,
    BGEUI,
    BBCI,
    BBSI,
    BT,
    BF,
    J,
    JX,
    CALL8,
    CALLX8,
    ENTRY,
    RETW,
    NOP,
    LOOP,
    LOOPGTZ,
    LOOPNEZ,
    SIMCALL,
    RSR_CCOUNT,
    RSR_LEND,
    RSR_LBEG,
    RSR_LCOUNT,
    WSR_LEND,
    WSR_LBEG,
    WSR_LCOUNT,
    RSR_SAR,
    WSR_SAR,
    LSI,
    SSI,
    LSX,
    SSX,
    LSIP,
    SSIP,
    LSXP,
    SSXP,
    LDF64IP,
    STF64IP,
    ADDS,
    SUBS,
    MULS,
    MADDS,
    MSUBS,
    NEGS,
    ABSS,
    MOVS,
    FLOATS,
    UFLOATS,
    TRUNCS,
    UTRUNCS,
    ROUNDS,
    FLOORS,
    CEILS,
    OEQ,
    OLT,
    OLE,
    UEQ,
    ULT,
    ULE,
    UN,
    MOVEQZS,
    MOVNEZS,
    MOVLTZS,
    MOVGEZS,
    MOVFS,
    MOVTS,
    WFR,
    RFR,
    CONSTS,
    NATIVE_DIV,
    NATIVE_SQRT,
    MEMW,
    MULAA,
    LDMR,
    MACLD,
    RSR_ACCLO,
    RSR_ACCHI
};

struct Form {
    Op op;
    const char* operands;  // d, a, b: integer registers; D, A, B, C: float registers;
                           // z: boolean register; i, I: immediates; t: target; -: ignored
                           // MAC16: m, n, o: MR register as d, b, c
    int32_t imm = 0, imm2 = 0;
};

const std::map<std::string, Form> FORMS = {
    {"add", {Op::ADD, "dab"}},
    {"addi", {Op::ADDI, "dai"}},
    {"addmi", {Op::ADDI, "dai"}},
    {"addx2", {Op::ADDX2, "dab"}},
    {"addx4", {Op::ADDX4, "dab"}},
    {"addx8", {Op::ADDX8, "dab"}},
    {"sub", {Op::SUB, "dab"}},
    {"subx2", {Op::SUBX2, "dab"}},
    {"subx4", {Op::SUBX4, "dab"}},
    {"subx8", {Op::SUBX8, "dab"}},
    {"and", {Op::AND, "dab"}},
    {"or", {Op::OR, "dab"}},
    {"xor", {Op::XOR, "dab"}},
    {"neg", {Op::NEG, "da"}},
    {"abs", {Op::ABS, "da"}},
    {"mov", {Op::MOV, "da"}},
    {"movsp", {Op::MOV, "da"}},
    {"movi", {Op::MOVI, "di"}},
    {"sll", {Op::SLL, "da"}},
    {"srl", {Op::SRL, "da"}},
    {"sra", {Op::SRA, "da"}},
    {"src", {Op::SRC, "dab"}},
    {"slli", {Op::SLLI, "dai"}},
    {"srli", {Op::SRLI, "dai"}},
    {"srai", {Op::SRAI, "dai"}},
    {"ssl", {Op::SSL, "a"}},
    {"ssr", {Op::SSR, "a"}},
    {"ssai", {Op::SSAI, "i"}},
    {"ssa8l", {Op::SSA8L, "a"}},
    {"ssa8b", {Op::SSA8B, "a"}},
    {"extui", {Op::EXTUI, "daiI"}},
    {"sext", {Op::SEXT, "dai"}},
    {"clamps", {Op::CLAMPS, "dai"}},
    {"nsau", {Op::NSAU, "da"}},
    {"nsa", {Op::NSA, "da"}},
    {"min", {Op::MIN, "dab"}},
    {"max", {Op::MAX, "dab"}},
    {"minu", {Op::MINU, "dab"}},
    {"maxu", {Op::MAXU, "dab"}},
    {"salt", {Op::SALT, "dab"}},
    {"saltu", {Op::SALTU, "dab"}},
    {"moveqz", {Op::MOVEQZ, "dab"}},
    {"movnez", {Op::MOVNEZ, "dab"}},
    {"movltz", {Op::MOVLTZ, "dab"}},
    {"movgez", {Op::MOVGEZ, "dab"}},
    {"movf", {Op::MOVF, "daz"}},
    {"movt", {Op::MOVT, "daz"}},
    {"mull", {Op::MULL, "dab"}},
    {"muluh", {Op::MULUH, "dab"}},
    {"mulsh", {Op::MULSH, "dab"}},
    {"mul16s", {Op::MUL16S, "dab"}},
    {"mul16u", {Op::MUL16U, "dab"}},
    {"quou", {Op::QUOU, "dab"}},
    {"quos", {Op::QUOS, "dab"}},
    {"remu", {Op::REMU, "dab"}},
    {"rems", {Op::REMS, "dab"}},
    {"l32i", {Op::L32I, "dai"}},
    {"l32r", {Op::L32R, "dt"}},
    {"l16si", {Op::L16SI, "dai"}},
    {"l16ui", {Op::L16UI, "dai"}},
    {"l8ui", {Op::L8UI, "dai"}},
    {"s32i", {Op::S32I, "bai"}},
    {"s16i", {Op::S16I, "bai"}},
    {"s8i", {Op::S8I, "bai"}},
    {"beq", {Op::BEQ, "abt"}},
    {"bne", {Op::BNE, "abt"}},
    {"blt", {Op::BLT, "abt"}},
    {"bge", {Op::BGE, "abt"}},
    {"bltu", {Op::BLTU, "abt"}},
    {"bgeu", {Op::BGEU, "abt"}},
    {"bbc", {Op::BBC, "abt"}},
    {"bbs", {Op::BBS, "abt"}},
    {"bany", {Op::BANY, "abt"}},
    {"bnone", {Op::BNONE, "abt"}},
    {"ball", {Op::BALL, "abt"}},
    {"bnall", {Op::BNALL, "abt"}},
    {"beqz", {Op::BEQZ, "at"}},
    {"bnez", {Op::BNEZ, "at"}},
    {"bltz", {Op::BLTZ, "at"}},
    {"bgez", {Op::BGEZ, "at"}},
    {"beqi", {Op::BEQI, "ait"}},
    {"bnei", {Op::BNEI, "ait"}},
    {"blti", {Op::BLTI, "ait"}},
    {"bgei", {Op::BGEI, "ait"}},
    {"bltui", {Op::BLTUI, "ait"}},
    {"bgeui", {Op::BGEUI, "ait"}},
    {"bbci", {Op::BBCI, "ait"}},
    {"bbsi", {Op::BBSI, "ait"}},
    {"bt", {Op::BT, "zt"}},
    {"bf", {Op::BF, "zt"}},
    {"j", {Op::J, "t"}},
    {"jx", {Op::JX, "a"}},
    {"call8", {Op::CALL8, "t"}},
    {"callx8", {Op::CALLX8, "a"}},
    {"entry", {Op::ENTRY, "ai"}},
    {"retw", {Op::RETW, ""}},
    {"nop", {Op::NOP, ""}},
    {"memw", {Op::MEMW, ""}},
    {"extw", {Op::NOP, ""}},
    {"isync", {Op::NOP, ""}},
    {"rsync", {Op::NOP, ""}},
    {"esync", {Op::NOP, ""}},
    {"dsync", {Op::NOP, ""}},
    {"loop", {Op::LOOP, "at"}},
    {"loopgtz", {Op::LOOPGTZ, "at"}},
    {"loopnez", {Op::LOOPNEZ, "at"}},
    {"simcall", {Op::SIMCALL, ""}},
    {"rsr.ccount", {Op::RSR_CCOUNT, "d"}},
    {"rsr.lend", {Op::RSR_LEND, "d"}},
    {"rsr.lbeg", {Op::RSR_LBEG, "d"}},
    {"rsr.lcount", {Op::RSR_LCOUNT, "d"}},
    {"wsr.lend", {Op::WSR_LEND, "a"}},
    {"wsr.lbeg", {Op::WSR_LBEG, "a"}},
    {"wsr.lcount", {Op::WSR_LCOUNT, "a"}},
    {"rsr.sar", {Op::RSR_SAR, "d"}},
    {"wsr.sar", {Op::WSR_SAR, "a"}},
    {"lsi", {Op::LSI, "Dai"}},
    {"ssi", {Op::SSI, "Bai"}},
    {"lsx", {Op::LSX, "Dab"}},
    {"ssx", {Op::SSX, "Cab"}},
    {"lsip", {Op::LSIP, "Dai"}},
    {"ssip", {Op::SSIP, "Bai"}},
    {"lsxp", {Op::LSXP, "Dab"}},
    {"ssxp", {Op::SSXP, "Cab"}},
    {"ee.ldf.64.ip", {Op::LDF64IP, "CDai"}},
    {"ee.stf.64.ip", {Op::STF64IP, "CBai"}},
    {"add.s", {Op::ADDS, "DAB"}},
    {"sub.s", {Op::SUBS, "DAB"}},
    {"mul.s", {Op::MULS, "DAB"}},
    {"madd.s", {Op::MADDS, "DAB"}},
    {"msub.s", {Op::MSUBS, "DAB"}},
    {"neg.s", {Op::NEGS, "DA"}},
    {"abs.s", {Op::ABSS, "DA"}},
    {"mov.s", {Op::MOVS, "DA"}},
    {"float.s", {Op::FLOATS, "Dai"}},
    {"ufloat.s", {Op::UFLOATS, "Dai"}},
    {"trunc.s", {Op::TRUNCS, "dAi"}},
    {"utrunc.s", {Op::UTRUNCS, "dAi"}},
    {"round.s", {Op::ROUNDS, "dAi"}},
    {"floor.s", {Op::FLOORS, "dAi"}},
    {"ceil.s", {Op::CEILS, "dAi"}},
    {"oeq.s", {Op::OEQ, "zAB"}},
    {"olt.s", {Op::OLT, "zAB"}},
    {"ole.s", {Op::OLE, "zAB"}},
    {"ueq.s", {Op::UEQ, "zAB"}},
    {"ult.s", {Op::ULT, "zAB"}},
    {"ule.s", {Op::ULE, "zAB"}},
    {"un.s", {Op::UN, "zAB"}},
    {"moveqz.s", {Op::MOVEQZS, "DAb"}},
    {"movnez.s", {Op::MOVNEZS, "DAb"}},
    {"movltz.s", {Op::MOVLTZS, "DAb"}},
    {"movgez.s", {Op::MOVGEZS, "DAb"}},
    {"movf.s", {Op::MOVFS, "DAz"}},
    {"movt.s", {Op::MOVTS, "DAz"}},
    {"wfr", {Op::WFR, "Da"}},
    {"rfr", {Op::RFR, "dA"}},
    {"const.s", {Op::CONSTS, "Di"}},
    // MAC16. imm: bit 0, the first operand's high half; bit 1, the second's; bit 2, accumulate
    // (else start a new sum); imm2: what the pointer steps by, for those that load
    {"mul.ad.ll", {Op::MULAA, "an", 0}},
    {"mul.ad.hl", {Op::MULAA, "an", 1}},
    {"mul.ad.lh", {Op::MULAA, "an", 2}},
    {"mul.ad.hh", {Op::MULAA, "an", 3}},
    {"mula.ad.ll", {Op::MULAA, "an", 4}},
    {"mula.ad.hl", {Op::MULAA, "an", 5}},
    {"mula.ad.lh", {Op::MULAA, "an", 6}},
    {"mula.ad.hh", {Op::MULAA, "an", 7}},
    {"ldinc", {Op::LDMR, "ma", 0, 4}},
    {"lddec", {Op::LDMR, "ma", 0, -4}},
    {"mula.da.ll.ldinc", {Op::MACLD, "maob", 4, 4}},
    {"mula.da.hl.ldinc", {Op::MACLD, "maob", 5, 4}},
    {"mula.da.lh.ldinc", {Op::MACLD, "maob", 6, 4}},
    {"mula.da.hh.ldinc", {Op::MACLD, "maob", 7, 4}},
    {"mula.da.ll.lddec", {Op::MACLD, "maob", 4, -4}},
    {"mula.da.hl.lddec", {Op::MACLD, "maob", 5, -4}},
    {"mula.da.lh.lddec", {Op::MACLD, "maob", 6, -4}},
    {"mula.da.hh.lddec", {Op::MACLD, "maob", 7, -4}},
    {"rsr.acclo", {Op::RSR_ACCLO, "d"}},
    {"rsr.acchi", {Op::RSR_ACCHI, "d"}},
};

// Register numbers in one table for the scoreboard: 0-15 integer, 16-31
// float, 32-47 boolean, 48 a sink nobody waits for, 49-52 MAC16's m0-m3, 53 its accumulator
constexpr uint8_t FLOAT = 16, BOOL = 32, NONE = 48, MR = 49, ACC = 53;

struct Instr {
    Op op = Op::UNKNOWN;
    uint8_t length = 3, d = NONE, a = NONE, b = NONE, c = NONE;
    bool straddles = false;
    int32_t imm = 0, imm2 = 0;
    uint32_t pc = 0, target = 0, target_index = 0;
};

struct Counts {
    uint64_t hits = 0, cycles = 0, waits = 0, dmiss = 0, writebacks = 0, imiss = 0;
    uint64_t callee_cycles = 0;  // of a call instruction: time until it returned
};

struct Cache {
    uint32_t line_bits, sets, ways;
    std::vector<uint32_t> tag;  // line number + 1; most recently used first
    std::vector<uint8_t> dirty;
    Cache(uint32_t bytes, uint32_t line_bits_, uint32_t ways_)
        : line_bits(line_bits_),
          sets((bytes >> line_bits_) / ways_),
          ways(ways_),
          tag(static_cast<size_t>(sets) * ways_),
          dirty(tag.size()) {}
    uint32_t replacement = 0, seed = 1;
    // 0 hit, 1 miss, 3 miss that evicts a dirty line
    int access(uint32_t address, bool write) {
        const uint32_t line = address >> line_bits;
        uint32_t* t = &tag[static_cast<size_t>(line & (sets - 1)) * ways];
        if (t[0] == line + 1) {
            if (write) {
                dirty[static_cast<size_t>(t - tag.data())] = 1;
            }
            return 0;
        }
        uint8_t* e = &dirty[static_cast<size_t>(t - tag.data())];
        uint32_t w = 1;
        while (w < ways && t[w] != line + 1) {
            w++;
        }
        const bool hit = w < ways;
        if (hit && replacement != 0) {  // the order says when a line came in, not its last use
            if (write) {
                e[w] = 1;
            }
            return 0;
        }
        w = hit ? w : ways - 1;
        if (!hit && replacement == 1 && t[w] != 0) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            w = seed % ways;
        }
        const uint8_t was = e[w];
        const bool evicts_dirty = !hit && was != 0 && t[w] != 0;
        for (; w > 0; w--) {
            t[w] = t[w - 1];
            e[w] = e[w - 1];
        }
        t[0] = line + 1;
        e[0] = static_cast<uint8_t>((hit ? was : 0) | (write ? 1 : 0));
        return hit ? 0 : (evicts_dirty ? 3 : 1);
    }
};

uint32_t get32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
uint16_t get16(const uint8_t* p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

class Simulator {
public:
    Model model;
    std::array<uint32_t, 8> args{};
    std::string profile_path;
    std::string missmap_path;
    FILE* output = nullptr;

    Simulator() : pages_(4096) {}

    bool esp32 = false;

    void prepare() {
        dcache_ = Cache(model.dcache_kb << 10, model.dcache_line_bits, model.dcache_ways);
        dcache_.replacement = model.replacement;
        if (esp32) {
            map(0x3F400000, 8U << 20);  // flash data, then PSRAM
            map(0x3FF00000, 1U << 20);  // ROM data and DRAM
            map(0x40000000, 4U << 20);  // ROM, IRAM and flash code
            flash_data_ = 0x3F400000;
            psram_ = 0x3F800000;
            cached_end_ = 0x3FC00000;
            flash_code_ = 0x400D0000;
            flash_code_end_ = 0x40400000;
        } else {
            map(0x3C000000, 32U << 20);
            map(0x3FC00000, 1U << 20);
            map(0x40000000, 1U << 20);
            map(0x42000000, 8U << 20);
            map(0x3FF00000, 1U << 20);
        }
    }

    void load_elf(const std::string& path, bool rom) {
        std::ifstream f(path, std::ios::binary);
        const std::vector<uint8_t> e((std::istreambuf_iterator<char>(f)), {});
        if (e.size() < 52 || memcmp(e.data(), "\177ELF", 4) != 0) {
            fail("cannot read " + path);
        }
        if (!rom) {
            entry_ = get32(&e[24]);
        }
        const uint32_t shoff = get32(&e[32]);
        const uint16_t shsize = get16(&e[46]), shnum = get16(&e[48]);
        for (uint32_t i = 0; i < shnum; i++) {
            const uint8_t* s = &e[shoff + i * shsize];
            const uint32_t type = get32(s + 4), flags = get32(s + 8), address = get32(s + 12),
                           offset = get32(s + 16), size = get32(s + 20);
            if (type == 1 && address >= flash_data_ && (rom || (flags & 2)) && size != 0 &&
                host(address) != nullptr) {
                memcpy(host(address), &e[offset], size);
            }
            if (type == 2 && !rom) {
                const uint8_t* strings = &e[get32(&e[shoff + get32(s + 24) * shsize] + 16)];
                for (uint32_t k = 0; k < size; k += 16) {
                    const uint8_t* y = &e[offset + k];
                    if ((y[12] & 15) == 2) {
                        symbols_[get32(y + 4)] = reinterpret_cast<const char*>(strings) + get32(y);
                    }
                }
            }
            if (type == 2 && rom) {
                const uint8_t* strings = &e[get32(&e[shoff + get32(s + 24) * shsize] + 16)];
                for (uint32_t k = 0; k < size; k += 16) {
                    const uint8_t* y = &e[offset + k];
                    if ((y[12] & 15) == 2) {
                        symbols_[get32(y + 4)] =
                            std::string("rom:") +
                            (reinterpret_cast<const char*>(strings) + get32(y));
                    }
                }
            }
        }
    }

    void load_listing(const std::string& path) {
        std::ifstream f(path);
        std::string line;
        while (std::getline(f, line)) {
            parse(line);
        }
    }

    void load_clip(const std::string& path, uint32_t address) {
        std::ifstream f(path, std::ios::binary);
        const std::vector<uint8_t> e((std::istreambuf_iterator<char>(f)), {});
        if (e.empty()) {
            fail("cannot read " + path);
        }
        memcpy(host(address), e.data(), e.size());
        args[1] = address;
        args[2] = static_cast<uint32_t>(e.size());
    }

    void link();
    void run();
    // "address misses" per 64-byte line of external memory
    void write_missmap() {
        if (missmap_path.empty()) {
            return;
        }
        FILE* f = fopen(missmap_path.c_str(), "w");
        if (f == nullptr) {
            fail("cannot write " + missmap_path);
        }
        for (const auto& line : misses_by_line_) {
            fprintf(f, "%08x %u\n", line.first << 6, line.second);
        }
        fclose(f);
    }

    void write_profile() const;

private:
    void map(uint32_t address, uint32_t size) {
        memory_.emplace_back(size);
        for (uint32_t i = 0; i < size >> 20; i++) {
            pages_[(address >> 20) + i] = memory_.back().data() + (static_cast<size_t>(i) << 20);
        }
    }
    uint8_t* host(uint32_t address) const {
        uint8_t* p = pages_[address >> 20];
        return p != nullptr ? p + (address & 0xFFFFF) : nullptr;
    }
    void parse(const std::string& line);
    void service();
    uint32_t index_of(uint32_t pc) const {
        const auto it = index_.find(pc);
        return it == index_.end() ? 0 : it->second;
    }
    std::string where(uint32_t pc) const {
        char s[80];
        auto it = symbols_.upper_bound(pc);
        snprintf(s, sizeof(s), " at %08x", pc);
        return s + (it == symbols_.begin() ? std::string() : " in " + std::prev(it)->second);
    }

    std::vector<uint8_t*> pages_;
    std::vector<std::vector<uint8_t>> memory_;
    std::map<uint32_t, std::string> symbols_;
    std::vector<Instr> code_{Instr{}};  // [0]: an address without code
    std::vector<uint32_t> fast_index_;  // code_ index by (pc - flash_code_)
    std::map<uint32_t, uint32_t> index_;
    std::vector<Counts> counts_;
    Cache dcache_{65536, 6, 8}, icache_{32768, 5, 8};
    std::map<uint32_t, uint32_t> misses_by_line_;
    std::vector<uint32_t> registers_ = std::vector<uint32_t>(8 * 4096);
    uint32_t* r_ = nullptr;
    std::array<float, 16> f_{};
    uint64_t cycle_ = 0;
    // Cached address ranges: flash data up to psram_, PSRAM up to cached_end_, and flash code
    uint32_t flash_data_ = 0x3C000000, psram_ = 0x3CA00000, cached_end_ = 0x3E000000;
    uint32_t flash_code_ = 0x42000000, flash_code_end_ = 0x42800000;
    uint32_t entry_ = 0;
    bool profile_ = false, done_ = false;
};

void Simulator::parse(const std::string& line) {
    const size_t colon = line.find(':');
    if (colon == std::string::npos || colon != 8) {
        return;
    }
    const auto address = static_cast<uint32_t>(strtoul(line.c_str(), nullptr, 16));
    size_t tab = line.find('\t');
    const size_t tab2 = line.find('\t', tab + 1);
    if (tab == std::string::npos || tab2 == std::string::npos) {
        return;
    }
    const size_t tab3 = line.find('\t', tab2 + 1);
    std::string name = line.substr(tab2 + 1, tab3 == std::string::npos ? tab3 : tab3 - tab2 - 1);
    std::string tail = tab3 == std::string::npos ? "" : line.substr(tab3 + 1);
    uint32_t digits = 0;
    for (size_t i = tab + 1; i < tab2; i++) {
        digits += isxdigit(static_cast<unsigned char>(line[i])) != 0;
    }
    while (!name.empty() && isspace(static_cast<unsigned char>(name.back()))) {
        name.pop_back();
    }
    if (name.size() > 2 && name.compare(name.size() - 2, 2, ".n") == 0) {
        name.resize(name.size() - 2);
    }
    Instr in;
    in.pc = address;
    in.length = static_cast<uint8_t>(digits / 2);
    in.straddles = (address & 3) + in.length > 4;
    const auto f = FORMS.find(name);
    if (f != FORMS.end()) {
        in.op = f->second.op;
        in.imm = f->second.imm;
        in.imm2 = f->second.imm2;
        if (in.op == Op::RSR_ACCLO || in.op == Op::RSR_ACCHI) {
            in.a = ACC;
        }
        std::vector<std::string> fields(1);
        for (char ch : tail) {
            if (ch == '<' || ch == '(') {
                break;
            }
            if (ch == ',') {
                fields.emplace_back();
            } else if (ch != ' ' && ch != '\t') {
                fields.back() += ch;
            }
        }
        const char* o = f->second.operands;
        for (size_t k = 0; o[k]; k++) {
            const std::string text = k < fields.size() ? fields[k] : "";
            const auto reg = static_cast<uint8_t>(text.size() > 1 ? atoi(text.c_str() + 1) : 0);
            const auto number = static_cast<int32_t>(strtol(text.c_str(), nullptr, 0));
            switch (o[k]) {
                case 'd':
                    in.d = reg;
                    break;
                case 'a':
                    in.a = reg;
                    break;
                case 'b':
                    in.b = reg;
                    break;
                case 'm':
                    in.d = static_cast<uint8_t>(MR + reg);
                    break;
                case 'n':
                    in.b = static_cast<uint8_t>(MR + reg);
                    break;
                case 'o':
                    in.c = static_cast<uint8_t>(MR + reg);
                    break;
                case 'D':
                    in.d = static_cast<uint8_t>(FLOAT + reg);
                    break;
                case 'A':
                    in.a = static_cast<uint8_t>(FLOAT + reg);
                    break;
                case 'B':
                    in.b = static_cast<uint8_t>(FLOAT + reg);
                    break;
                case 'C':
                    in.c = static_cast<uint8_t>(FLOAT + reg);
                    break;
                case 'z':
                    in.c = static_cast<uint8_t>(BOOL + reg);
                    break;
                case 'i':
                    in.imm = number;
                    break;
                case 'I':
                    in.imm2 = number;
                    break;
                default:
                    in.target = static_cast<uint32_t>(strtoul(text.c_str(), nullptr, 16));
            }
        }
    }
    index_[address] = static_cast<uint32_t>(code_.size());
    code_.push_back(in);
}

void Simulator::link() {
    code_.emplace_back();  // runs off the end stop here
    fast_index_.assign(8U << 20, 0);
    for (const auto& [pc, i] : index_) {
        if (pc >= flash_code_ && pc < flash_code_end_) {
            fast_index_[pc - flash_code_] = i;
        }
    }
    for (Instr& in : code_) {
        in.target_index = in.target ? index_of(in.target) : 0;
    }
    // Divide and square root use the FPU's approximation instructions. The
    // sequences round correctly, so compute the result here and charge their
    // time instead of modelling a dozen seed instructions.
    for (const auto& [pc, name] : symbols_) {
        const std::string n = name.compare(0, 4, "rom:") == 0 ? name.substr(4) : name;
        if (n == "__divsf3" || n == "__ieee754_sqrtf") {
            const uint32_t i = index_of(pc);
            if (i) {
                code_[i].op = n == "__divsf3" ? Op::NATIVE_DIV : Op::NATIVE_SQRT;
            }
        }
    }
    counts_.assign(code_.size(), {});
}

void Simulator::service() {
    const uint32_t op = r_[2], a = r_[3];
    switch (op) {
        case 0:
            done_ = true;
            break;
        case 1:
            r_[2] = a < args.size() ? args[a] : 0;
            break;
        case 2:
            profile_ = a != 0;
            break;
        case 3:
            printf("%s %llu\n", reinterpret_cast<const char*>(host(a)),
                   (static_cast<unsigned long long>(r_[5]) << 32) | r_[4]);
            break;
        case 5:
            if (output != nullptr) {
                fwrite(host(a), 1, r_[4], output);
            }
            break;
        case 4:
            fail(std::string("program: ") + reinterpret_cast<const char*>(host(a)));
        default:
            fail("unknown service");
    }
}

float scaled(double v, int shift) {
    return static_cast<float>(std::ldexp(v, -shift));
}

uint32_t to_int(double v) {
    return static_cast<uint32_t>(v >= 2147483647.0    ? 2147483647
                                 : v <= -2147483648.0 ? INT32_MIN
                                 : std::isnan(v)      ? 2147483647
                                                      : static_cast<int32_t>(v));
}

void Simulator::run() {
    r_ = registers_.data();
    r_[1] = esp32 ? 0x3FFFF000 : 0x3FCED000;  // internal RAM, as the main task's stack
    r_ += 0;
    std::array<uint64_t, 54> ready{};
    std::array<uint32_t, 4> mr{};
    int64_t acc = 0;  // 40 bits, sign-extended
    uint32_t sar = 0, lbeg = 0, lbeg_index = 0, lend = 0, lcount = 0, fetch_line = 0;
    std::array<bool, 16> bools{};
    // Frames live in one long register stack; `spilled` is how many registers
    // at its bottom the 64-entry physical file has written to memory.
    uint32_t base = 0, spilled = 0;
    std::vector<uint32_t> returns;
    std::vector<uint64_t> call_start;
    std::array<uint8_t*, 4096> page{};
    std::copy(pages_.begin(), pages_.end(), page.begin());
    const auto at = [&](uint32_t address, uint32_t size) -> uint8_t* {
        uint8_t* p = page[address >> 20];
        if (p == nullptr || (address & (size - 1))) {
            return nullptr;
        }
        return p + (address & 0xFFFFF);
    };
    uint32_t i = index_of(entry_);
    uint64_t now = 0, bus_free = 0;
    const Model m = model;
#define R(x) r_[x]
#define F(x) f_[(x) - FLOAT]
#define S(x) static_cast<int32_t>(x)
#define U(x) static_cast<uint32_t>(x)
    const uint32_t code_size = flash_code_end_ - flash_code_;
    const uint32_t cached_size = cached_end_ - flash_data_;
    // One bus: a miss waits for the write-back a former one left running
    const auto fill = [&](int miss, uint32_t cost) {
        if (m.writeback_async) {
            now = (now > bus_free ? now : bus_free) + cost;
            bus_free = now + (miss == 3 ? m.writeback : 0);
        } else {
            now += cost + (miss == 3 ? m.writeback : 0);
        }
    };
    const auto fetch = [&](uint32_t address) {
        const int miss =
            m.shared_cache ? dcache_.access(address, false) : icache_.access(address, false);
        if (miss && m.shared_cache) {
            fill(miss, m.imiss);
        } else if (miss) {
            now += m.imiss;
        }
        return miss != 0;
    };
    uint32_t previous = 0;
    while (!done_) {
        const Instr& in = code_[i];
        const uint64_t before = now;
        Counts& n = counts_[i];
        // Fetch
        if ((in.pc >> 5) != fetch_line) {
            fetch_line = in.pc >> 5;
            if (in.pc - flash_code_ < code_size && fetch(in.pc)) {
                n.imiss += profile_;
            }
        }
        // Wait for operands
        uint64_t start = now;
        const uint64_t ra = ready[in.a], rb = ready[in.b], rc = ready[in.c];
        start = ra > start ? ra : start;
        if (in.op == Op::SSI || in.op == Op::SSIP) {
            start = rb > start + m.fp_store_early ? rb - m.fp_store_early : start;
        } else {
            start = rb > start ? rb : start;
        }
        if (in.op == Op::STF64IP) {
            start = rc > start + m.fp_store_early ? rc - m.fp_store_early : start;
        } else if (in.op != Op::LDF64IP) {
            start = rc > start ? rc : start;
        }
        if (in.op == Op::MADDS || in.op == Op::MSUBS) {
            const uint64_t rd = ready[in.d];
            start = rd > start + m.fp_acc_early ? rd - m.fp_acc_early : start;
        }
        if (profile_) {
            n.waits += start - now;
        }
        now = start + 1;
        uint32_t next = i + 1;
        bool jump = false;
        uint32_t latency = 1;

        const auto memory = [&](uint32_t address, uint32_t size, bool write) {
            uint8_t* p = at(address, size);
            if (p == nullptr) {
                char s[64];
                snprintf(s, sizeof(s), "bad address %08x", address);
                fail(s + where(in.pc));
            }
            if (address - flash_data_ < cached_size) {
                const int miss = dcache_.access(address, write);
                if (miss) {
                    fill(miss, address >= psram_ ? m.dmiss : m.dmiss_flash);
                    n.dmiss += profile_;
                    n.writebacks += profile_ && miss == 3;
                    if (profile_) {
                        ++misses_by_line_[address >> 6];
                    }
                }
            }
            return p;
        };
        const auto load32 = [&](uint32_t address) { return get32(memory(address, 4, false)); };
        const auto store32 = [&](uint32_t address, uint32_t v) {
            memcpy(memory(address, 4, true), &v, 4);
        };
        const auto loadf = [&](uint32_t address) {
            float v;
            memcpy(&v, memory(address, 4, false), 4);
            return v;
        };
        const auto storef = [&](uint32_t address, float v) {
            memcpy(memory(address, 4, true), &v, 4);
        };
        // The hardware drops the low three address bits without a word, which
        // on a device shows up as a corrupted neighbour much later
        const auto pair_address = [&](uint32_t address) {
            if ((address & 7) != 0) {
                fail("misaligned 64-bit access" + where(in.pc));
            }
            return address;
        };
        const auto branch = [&](bool taken) {
            if (taken) {
                jump = true;
                next = in.target_index;
            }
        };
        switch (in.op) {
            case Op::ADD:
                R(in.d) = R(in.a) + R(in.b);
                break;
            case Op::ADDI:
                R(in.d) = R(in.a) + U(in.imm);
                break;
            case Op::ADDX2:
                R(in.d) = R(in.a) * 2 + R(in.b);
                break;
            case Op::ADDX4:
                R(in.d) = R(in.a) * 4 + R(in.b);
                break;
            case Op::ADDX8:
                R(in.d) = R(in.a) * 8 + R(in.b);
                break;
            case Op::SUB:
                R(in.d) = R(in.a) - R(in.b);
                break;
            case Op::SUBX2:
                R(in.d) = R(in.a) * 2 - R(in.b);
                break;
            case Op::SUBX4:
                R(in.d) = R(in.a) * 4 - R(in.b);
                break;
            case Op::SUBX8:
                R(in.d) = R(in.a) * 8 - R(in.b);
                break;
            case Op::AND:
                R(in.d) = R(in.a) & R(in.b);
                break;
            case Op::OR:
                R(in.d) = R(in.a) | R(in.b);
                break;
            case Op::XOR:
                R(in.d) = R(in.a) ^ R(in.b);
                break;
            case Op::NEG:
                R(in.d) = 0 - R(in.a);
                break;
            case Op::ABS:
                R(in.d) = S(R(in.a)) < 0 ? 0 - R(in.a) : R(in.a);
                break;
            case Op::MOV:
                R(in.d) = R(in.a);
                break;
            case Op::MOVI:
                R(in.d) = U(in.imm);
                break;
            case Op::SLL:
                R(in.d) = U((uint64_t{R(in.a)} << 32) >> sar);
                break;
            case Op::SRL:
                R(in.d) = U(uint64_t{R(in.a)} >> sar);
                break;
            case Op::SRA:
                R(in.d) = U(int64_t{S(R(in.a))} >> sar);
                break;
            case Op::SRC:
                R(in.d) = U(((uint64_t{R(in.a)} << 32) | R(in.b)) >> sar);
                break;
            case Op::SLLI:
                R(in.d) = R(in.a) << in.imm;
                break;
            case Op::SRLI:
                R(in.d) = R(in.a) >> in.imm;
                break;
            case Op::SRAI:
                R(in.d) = U(S(R(in.a)) >> in.imm);
                break;
            case Op::SSL:
                sar = 32 - (R(in.a) & 31);
                break;
            case Op::SSR:
                sar = R(in.a) & 31;
                break;
            case Op::SSAI:
                sar = U(in.imm);
                break;
            case Op::SSA8L:
                sar = (R(in.a) & 3) * 8;
                break;
            case Op::SSA8B:
                sar = 32 - (R(in.a) & 3) * 8;
                break;
            case Op::EXTUI:
                R(in.d) = (R(in.a) >> in.imm) & ((1U << in.imm2) - 1);
                break;
            case Op::SEXT:
                R(in.d) = U(S(R(in.a) << (31 - in.imm)) >> (31 - in.imm));
                break;
            case Op::CLAMPS: {
                const int32_t top = (1 << in.imm) - 1, v = S(R(in.a));
                R(in.d) = U(v > top ? top : v < -top - 1 ? -top - 1 : v);
                break;
            }
            case Op::NSAU:
                R(in.d) = R(in.a) ? U(__builtin_clz(R(in.a))) : 32;
                break;
            case Op::NSA: {
                const uint32_t v = S(R(in.a)) < 0 ? ~R(in.a) : R(in.a);
                R(in.d) = v ? U(__builtin_clz(v)) - 1 : 31;
                break;
            }
            case Op::MIN:
                R(in.d) = S(R(in.a)) < S(R(in.b)) ? R(in.a) : R(in.b);
                break;
            case Op::MAX:
                R(in.d) = S(R(in.a)) > S(R(in.b)) ? R(in.a) : R(in.b);
                break;
            case Op::MINU:
                R(in.d) = R(in.a) < R(in.b) ? R(in.a) : R(in.b);
                break;
            case Op::MAXU:
                R(in.d) = R(in.a) > R(in.b) ? R(in.a) : R(in.b);
                break;
            case Op::SALT:
                R(in.d) = S(R(in.a)) < S(R(in.b));
                break;
            case Op::SALTU:
                R(in.d) = R(in.a) < R(in.b);
                break;
            case Op::MOVEQZ:
                if (R(in.b) == 0)
                    R(in.d) = R(in.a);
                break;
            case Op::MOVNEZ:
                if (R(in.b) != 0)
                    R(in.d) = R(in.a);
                break;
            case Op::MOVLTZ:
                if (S(R(in.b)) < 0)
                    R(in.d) = R(in.a);
                break;
            case Op::MOVGEZ:
                if (S(R(in.b)) >= 0)
                    R(in.d) = R(in.a);
                break;
            case Op::MOVF:
                if (!bools[in.c - BOOL])
                    R(in.d) = R(in.a);
                break;
            case Op::MOVT:
                if (bools[in.c - BOOL])
                    R(in.d) = R(in.a);
                break;
            case Op::MULL:
                R(in.d) = R(in.a) * R(in.b);
                latency = m.mul_latency;
                break;
            case Op::MULUH:
                R(in.d) = U((uint64_t{R(in.a)} * R(in.b)) >> 32);
                latency = m.mul_latency;
                break;
            case Op::MULSH:
                R(in.d) = U((int64_t{S(R(in.a))} * S(R(in.b))) >> 32);
                latency = m.mul_latency;
                break;
            case Op::MUL16S:
                R(in.d) = U(static_cast<int16_t>(R(in.a)) * static_cast<int16_t>(R(in.b)));
                latency = m.mul_latency;
                break;
            case Op::MUL16U:
                R(in.d) = (R(in.a) & 0xFFFF) * (R(in.b) & 0xFFFF);
                latency = m.mul_latency;
                break;
            case Op::QUOU:
                R(in.d) = R(in.a) / R(in.b);
                now += m.div_cycles;
                break;
            case Op::QUOS:
                R(in.d) = U(S(R(in.a)) / S(R(in.b)));
                now += m.div_cycles;
                break;
            case Op::REMU:
                R(in.d) = R(in.a) % R(in.b);
                now += m.div_cycles;
                break;
            case Op::REMS:
                R(in.d) = U(S(R(in.a)) % S(R(in.b)));
                now += m.div_cycles;
                break;
            case Op::L32I:
                R(in.d) = load32(R(in.a) + U(in.imm));
                latency = m.load_latency;
                break;
            case Op::L32R: {
                // Literals sit in the instruction bus address range
                R(in.d) = get32(at(in.target, 4));
                if (in.target - flash_code_ < code_size && fetch(in.target)) {
                    n.imiss += profile_;
                }
                latency = m.load_latency;
                break;
            }
            case Op::L16SI:
                R(in.d) = U(static_cast<int16_t>(get16(memory(R(in.a) + U(in.imm), 2, false))));
                latency = m.load_latency;
                break;
            case Op::L16UI:
                R(in.d) = get16(memory(R(in.a) + U(in.imm), 2, false));
                latency = m.load_latency;
                break;
            case Op::L8UI:
                R(in.d) = *memory(R(in.a) + U(in.imm), 1, false);
                latency = m.load_latency;
                break;
            case Op::S32I:
                store32(R(in.a) + U(in.imm), R(in.b));
                break;
            case Op::S16I: {
                const auto v = static_cast<uint16_t>(R(in.b));
                memcpy(memory(R(in.a) + U(in.imm), 2, true), &v, 2);
                break;
            }
            case Op::S8I:
                *memory(R(in.a) + U(in.imm), 1, true) = static_cast<uint8_t>(R(in.b));
                break;
            case Op::BEQ:
                branch(R(in.a) == R(in.b));
                break;
            case Op::BNE:
                branch(R(in.a) != R(in.b));
                break;
            case Op::BLT:
                branch(S(R(in.a)) < S(R(in.b)));
                break;
            case Op::BGE:
                branch(S(R(in.a)) >= S(R(in.b)));
                break;
            case Op::BLTU:
                branch(R(in.a) < R(in.b));
                break;
            case Op::BGEU:
                branch(R(in.a) >= R(in.b));
                break;
            case Op::BBC:
                branch(!((R(in.a) >> (R(in.b) & 31)) & 1));
                break;
            case Op::BBS:
                branch((R(in.a) >> (R(in.b) & 31)) & 1);
                break;
            case Op::BANY:
                branch((R(in.a) & R(in.b)) != 0);
                break;
            case Op::BNONE:
                branch((R(in.a) & R(in.b)) == 0);
                break;
            case Op::BALL:
                branch((~R(in.a) & R(in.b)) == 0);
                break;
            case Op::BNALL:
                branch((~R(in.a) & R(in.b)) != 0);
                break;
            case Op::BEQZ:
                branch(R(in.a) == 0);
                break;
            case Op::BNEZ:
                branch(R(in.a) != 0);
                break;
            case Op::BLTZ:
                branch(S(R(in.a)) < 0);
                break;
            case Op::BGEZ:
                branch(S(R(in.a)) >= 0);
                break;
            case Op::BEQI:
                branch(S(R(in.a)) == in.imm);
                break;
            case Op::BNEI:
                branch(S(R(in.a)) != in.imm);
                break;
            case Op::BLTI:
                branch(S(R(in.a)) < in.imm);
                break;
            case Op::BGEI:
                branch(S(R(in.a)) >= in.imm);
                break;
            case Op::BLTUI:
                branch(R(in.a) < U(in.imm));
                break;
            case Op::BGEUI:
                branch(R(in.a) >= U(in.imm));
                break;
            case Op::BBCI:
                branch(!((R(in.a) >> in.imm) & 1));
                break;
            case Op::BBSI:
                branch((R(in.a) >> in.imm) & 1);
                break;
            case Op::BT:
                branch(bools[in.c - BOOL]);
                break;
            case Op::BF:
                branch(!bools[in.c - BOOL]);
                break;
            case Op::J:
                branch(true);
                break;
            case Op::JX:
                jump = true;
                next = index_of(R(in.a));
                break;
            case Op::CALL8:
            case Op::CALLX8: {
                const uint32_t to = R(in.a & 15);
                returns.push_back(i + 1);
                call_start.push_back(now);
                r_[8] = 0x80000000U | (in.pc + in.length);
                jump = true;
                if (in.op == Op::CALL8) {
                    next = in.target_index;
                } else {
                    next = to >= flash_code_ && to < flash_code_end_ ? fast_index_[to - flash_code_]
                                                                     : index_of(to);
                }
                if (next == 0) {
                    char s[40];
                    snprintf(s, sizeof(s), "call to %08x", in.op == Op::CALL8 ? in.target : to);
                    fail(s + where(in.pc));
                }
                break;
            }
            case Op::ENTRY: {
                const uint32_t sp = r_[1];
                r_ += 8;
                base += 8;
                r_[1] = sp - U(in.imm);
                if (base + 16 > registers_.size()) {
                    fail("register stack overflow");
                }
                while (base + 16 - spilled > 64) {
                    now += m.window_cycles;
                    spilled += 8;
                }
                for (uint32_t k = 0; k < 16; k++) {
                    ready[k] = 0;
                }
                break;
            }
            case Op::NATIVE_DIV:
            case Op::NATIVE_SQRT: {
                // At the callee's entry; the arguments are in the caller's a10, a11
                float x, y, q;
                memcpy(&x, &r_[10], 4);
                memcpy(&y, &r_[11], 4);
                q = in.op == Op::NATIVE_DIV ? x / y : std::sqrt(x);
                memcpy(&r_[10], &q, 4);
                now += in.op == Op::NATIVE_DIV ? m.divsf_cycles : m.sqrt_cycles;
                jump = true;
                next = returns.back();
                returns.pop_back();
                counts_[next - 1].callee_cycles += profile_ ? now - call_start.back() : 0;
                call_start.pop_back();
                break;
            }
            case Op::RETW:
                if (returns.empty()) {
                    fail("return from the entry point");
                }
                r_ -= 8;
                base -= 8;
                if (base < spilled) {
                    now += m.window_cycles;
                    spilled = base;
                }
                for (uint32_t k = 0; k < 16; k++) {
                    ready[k] = 0;
                }
                next = returns.back();
                returns.pop_back();
                counts_[next - 1].callee_cycles += profile_ ? now - call_start.back() : 0;
                call_start.pop_back();
                jump = true;
                break;
            case Op::NOP:
                break;
            case Op::LOOP:
            case Op::LOOPGTZ:
            case Op::LOOPNEZ:
                lbeg = in.pc + in.length;
                lbeg_index = i + 1;
                lend = in.target;
                lcount = R(in.a) - 1;
                if ((in.op == Op::LOOPGTZ && S(R(in.a)) <= 0) ||
                    (in.op == Op::LOOPNEZ && R(in.a) == 0)) {
                    lcount = 0;
                    branch(true);
                }
                break;
            case Op::SIMCALL:
                service();
                break;
            case Op::RSR_CCOUNT:
                R(in.d) = U(now);
                break;
            case Op::RSR_LEND:
                R(in.d) = lend;
                break;
            case Op::RSR_LBEG:
                R(in.d) = lbeg;
                break;
            case Op::RSR_LCOUNT:
                R(in.d) = lcount;
                break;
            case Op::WSR_LEND:
                lend = R(in.a);
                break;
            case Op::WSR_LBEG:
                lbeg = R(in.a);
                lbeg_index = index_of(lbeg);
                break;
            case Op::WSR_LCOUNT:
                lcount = R(in.a);
                break;
            case Op::RSR_SAR:
                R(in.d) = sar;
                break;
            case Op::WSR_SAR:
                sar = R(in.a) & 63;
                break;
            case Op::LSI:
                F(in.d) = loadf(R(in.a) + U(in.imm));
                latency = m.load_latency;
                break;
            case Op::SSI:
                storef(R(in.a) + U(in.imm), F(in.b));
                break;
            case Op::LSX:
                F(in.d) = loadf(R(in.a) + R(in.b));
                latency = m.load_latency;
                break;
            case Op::SSX:
                storef(R(in.a) + R(in.b), F(in.c));
                break;
            case Op::LSIP:
                F(in.d) = loadf(R(in.a));
                R(in.a) += U(in.imm);
                latency = m.load_latency;
                break;
            case Op::SSIP:
                storef(R(in.a), F(in.b));
                R(in.a) += U(in.imm);
                break;
            case Op::LSXP:
                F(in.d) = loadf(R(in.a));
                R(in.a) += R(in.b);
                latency = m.load_latency;
                break;
            case Op::SSXP:
                storef(R(in.a), F(in.c));
                R(in.a) += R(in.b);
                break;
            case Op::LDF64IP:
                F(in.d) = loadf(pair_address(R(in.a)));
                F(in.c) = loadf(R(in.a) + 4);
                R(in.a) += U(in.imm);
                ready[in.c] = now + m.load_latency - 1;
                latency = m.load_latency;
                break;
            case Op::STF64IP:
                storef(pair_address(R(in.a)), F(in.b));
                storef(R(in.a) + 4, F(in.c));
                R(in.a) += U(in.imm);
                break;
            case Op::ADDS:
                F(in.d) = F(in.a) + F(in.b);
                latency = m.fp_latency;
                break;
            case Op::SUBS:
                F(in.d) = F(in.a) - F(in.b);
                latency = m.fp_latency;
                break;
            case Op::MULS:
                F(in.d) = F(in.a) * F(in.b);
                latency = m.fp_latency;
                break;
            case Op::MADDS:
                F(in.d) = std::fmaf(F(in.a), F(in.b), F(in.d));
                latency = m.fp_latency;
                break;
            case Op::MSUBS:
                F(in.d) = std::fmaf(-F(in.a), F(in.b), F(in.d));
                latency = m.fp_latency;
                break;
            case Op::NEGS:
                F(in.d) = -F(in.a);
                break;
            case Op::ABSS:
                F(in.d) = std::fabs(F(in.a));
                break;
            case Op::MOVS:
                F(in.d) = F(in.a);
                break;
            case Op::FLOATS:
                F(in.d) = scaled(S(R(in.a)), in.imm);
                latency = m.fp_latency;
                break;
            case Op::UFLOATS:
                F(in.d) = scaled(R(in.a), in.imm);
                latency = m.fp_latency;
                break;
            case Op::TRUNCS:
                R(in.d) = to_int(std::trunc(std::ldexp(double{F(in.a)}, in.imm)));
                latency = m.fp_latency;
                break;
            case Op::UTRUNCS: {
                const double v = std::trunc(std::ldexp(double{F(in.a)}, in.imm));
                R(in.d) = v >= 4294967295.0 ? 0xFFFFFFFFU
                          : v < 0           ? 0x80000000U
                                            : static_cast<uint32_t>(v);
                latency = m.fp_latency;
                break;
            }
            case Op::ROUNDS:
                R(in.d) = to_int(std::nearbyint(std::ldexp(double{F(in.a)}, in.imm)));
                latency = m.fp_latency;
                break;
            case Op::FLOORS:
                R(in.d) = to_int(std::floor(std::ldexp(double{F(in.a)}, in.imm)));
                latency = m.fp_latency;
                break;
            case Op::CEILS:
                R(in.d) = to_int(std::ceil(std::ldexp(double{F(in.a)}, in.imm)));
                latency = m.fp_latency;
                break;
#define COMPARE(expression)                    \
    {                                          \
        const float x = F(in.a), y = F(in.b);  \
        bools[in.c - BOOL] = (expression);     \
        ready[in.c] = now + m.cmp_latency - 1; \
        break;                                 \
    }
            case Op::OEQ:
                COMPARE(x == y)
            case Op::OLT:
                COMPARE(x < y)
            case Op::OLE:
                COMPARE(x <= y)
            case Op::UEQ:
                COMPARE(!(x < y) && !(x > y))
            case Op::ULT:
                COMPARE(!(x >= y))
            case Op::ULE:
                COMPARE(!(x > y))
            case Op::UN:
                COMPARE(std::isnan(x) || std::isnan(y))
            case Op::MOVEQZS:
                if (R(in.b) == 0)
                    F(in.d) = F(in.a);
                break;
            case Op::MOVNEZS:
                if (R(in.b) != 0)
                    F(in.d) = F(in.a);
                break;
            case Op::MOVLTZS:
                if (S(R(in.b)) < 0)
                    F(in.d) = F(in.a);
                break;
            case Op::MOVGEZS:
                if (S(R(in.b)) >= 0)
                    F(in.d) = F(in.a);
                break;
            case Op::MOVFS:
                if (!bools[in.c - BOOL])
                    F(in.d) = F(in.a);
                break;
            case Op::MOVTS:
                if (bools[in.c - BOOL])
                    F(in.d) = F(in.a);
                break;
            case Op::WFR:
                memcpy(&F(in.d), &R(in.a), 4);
                latency = m.rfr_latency;
                break;
            case Op::RFR:
                memcpy(&R(in.d), &F(in.a), 4);
                latency = m.rfr_latency;
                break;
            case Op::CONSTS: {
                static const float VALUES[] = {0.0F, 1.0F, 2.0F, 0.5F};
                F(in.d) = VALUES[in.imm & 3];
                break;
            }
            case Op::MEMW:
                now += m.memw_cycles - 1;
                break;
            case Op::MULAA: {
                const auto x = static_cast<int16_t>((in.imm & 1) ? R(in.a) >> 16 : R(in.a));
                const uint32_t w = mr[in.b - MR];
                const auto y = static_cast<int16_t>((in.imm & 2) ? w >> 16 : w);
                acc = ((in.imm & 4) ? acc : 0) + int64_t{x} * y;
                acc = static_cast<int64_t>(static_cast<uint64_t>(acc) << 24) >> 24;
                ready[ACC] = now + m.acc_latency - 1;
                break;
            }
            case Op::LDMR:
                R(in.a) += U(in.imm2);
                mr[in.d - MR] = load32(R(in.a));
                latency = m.load_latency;
                break;
            case Op::MACLD: {
                const uint32_t w = mr[in.c - MR];
                const auto x = static_cast<int16_t>((in.imm & 1) ? w >> 16 : w);
                const auto y = static_cast<int16_t>((in.imm & 2) ? R(in.b) >> 16 : R(in.b));
                acc += int64_t{x} * y;
                acc = static_cast<int64_t>(static_cast<uint64_t>(acc) << 24) >> 24;
                R(in.a) += U(in.imm2);
                mr[in.d - MR] = load32(R(in.a));
                latency = m.load_latency;
                ready[ACC] = now + m.acc_latency - 1;
                break;
            }
            case Op::RSR_ACCLO:
                R(in.d) = U(acc);
                break;
            case Op::RSR_ACCHI:
                R(in.d) = U(acc >> 32);
                break;
            case Op::UNKNOWN:
                fail("cannot execute the instruction" + where(in.pc) + ", reached from" +
                     where(code_[previous].pc));
        }
        if (in.d != NONE) {
            ready[in.d] = now + latency - 1;
        }
        if (jump) {
            now += m.taken + code_[next].straddles;
        } else if (lcount && code_[next].pc == lend) {
            lcount--;
            next = lbeg_index;
        }
        if (profile_) {
            n.hits++;
            n.cycles += now - before;
        }
        previous = i;
        i = next;
    }
    cycle_ = now;
}

void Simulator::write_profile() const {
    if (profile_path.empty()) {
        return;
    }
    FILE* f = fopen(profile_path.c_str(), "w");
    if (!f) {
        fail("cannot write " + profile_path);
    }
    // pc hits cycles waits dmiss writebacks imiss callee_cycles function
    for (const auto& [pc, i] : index_) {
        const Counts& c = counts_[i];
        if (c.hits) {
            auto it = symbols_.upper_bound(pc);
            fprintf(
                f, "%08x %llu %llu %llu %llu %llu %llu %llu %s\n", pc,
                static_cast<unsigned long long>(c.hits), static_cast<unsigned long long>(c.cycles),
                static_cast<unsigned long long>(c.waits), static_cast<unsigned long long>(c.dmiss),
                static_cast<unsigned long long>(c.writebacks),
                static_cast<unsigned long long>(c.imiss),
                static_cast<unsigned long long>(c.callee_cycles),
                it == symbols_.begin() ? "?" : std::prev(it)->second.c_str());
        }
    }
    fclose(f);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        fail("usage: xtensa_sim PROGRAM.elf PROGRAM.dis ROM.elf ROM.dis CLIP [--chip esp32|s3] "
             "[--arg3 N] [--arg4 N]... [--profile FILE] [--MODEL_VALUE N]...");
    }
    Simulator sim;
    const std::map<std::string, uint32_t*> options = {
        {"--arg0", &sim.args[0]},
        {"--arg3", &sim.args[3]},
        {"--arg4", &sim.args[4]},
        {"--arg5", &sim.args[5]},
        {"--arg6", &sim.args[6]},
        {"--arg7", &sim.args[7]},
        {"--dmiss_flash", &sim.model.dmiss_flash},
        {"--dcache_line_bits", &sim.model.dcache_line_bits},
        {"--shared_cache", &sim.model.shared_cache},
        {"--memw_cycles", &sim.model.memw_cycles},
        {"--acc_latency", &sim.model.acc_latency},
        {"--load_latency", &sim.model.load_latency},
        {"--mul_latency", &sim.model.mul_latency},
        {"--fp_latency", &sim.model.fp_latency},
        {"--fp_acc_early", &sim.model.fp_acc_early},
        {"--fp_store_early", &sim.model.fp_store_early},
        {"--rfr_latency", &sim.model.rfr_latency},
        {"--cmp_latency", &sim.model.cmp_latency},
        {"--taken", &sim.model.taken},
        {"--div_cycles", &sim.model.div_cycles},
        {"--divsf_cycles", &sim.model.divsf_cycles},
        {"--sqrt_cycles", &sim.model.sqrt_cycles},
        {"--window_cycles", &sim.model.window_cycles},
        {"--dmiss", &sim.model.dmiss},
        {"--writeback", &sim.model.writeback},
        {"--imiss", &sim.model.imiss},
        {"--dcache_kb", &sim.model.dcache_kb},
        {"--dcache_ways", &sim.model.dcache_ways},
        {"--replacement", &sim.model.replacement},
        {"--writeback_async", &sim.model.writeback_async},
    };
    for (int k = 6; k + 1 < argc; k += 2) {
        if (std::string(argv[k]) == "--profile") {
            sim.profile_path = argv[k + 1];
            continue;
        }
        if (std::string(argv[k]) == "--chip") {
            sim.esp32 = std::string(argv[k + 1]) == "esp32";
            if (sim.esp32) {  // README.md says where these come from; later options override them
                sim.model.load_latency = 3;
                sim.model.acc_latency = 2;
                sim.model.taken = 3;
                sim.model.memw_cycles = 5;
                sim.model.dcache_kb = 32;
                sim.model.dcache_ways = 2;
                sim.model.dcache_line_bits = 5;
                sim.model.shared_cache = 1;
                sim.model.dmiss_flash = 517;
                sim.model.imiss = 517;
                sim.model.dmiss = 430;
                sim.model.writeback = 230;
            }
            continue;
        }
        if (std::string(argv[k]) == "--missmap") {
            sim.missmap_path = argv[k + 1];
            continue;
        }
        if (std::string(argv[k]) == "--output") {
            sim.output = fopen(argv[k + 1], "wb");
            if (sim.output == nullptr) {
                fail(std::string("cannot write ") + argv[k + 1]);
            }
            continue;
        }
        const auto o = options.find(argv[k]);
        if (o == options.end()) {
            fail(std::string("unknown option ") + argv[k]);
        }
        *o->second = static_cast<uint32_t>(strtoul(argv[k + 1], nullptr, 0));
    }
    sim.prepare();
    sim.load_elf(argv[3], true);
    sim.load_elf(argv[1], false);
    sim.load_listing(argv[4]);
    sim.load_listing(argv[2]);
    sim.load_clip(argv[5], sim.esp32 ? 0x3F440000 : 0x3C400000);
    sim.link();
    sim.run();
    sim.write_profile();
    sim.write_missmap();
    if (sim.output != nullptr) {
        fclose(sim.output);
    }
    return 0;
}
