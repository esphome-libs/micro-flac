// Runs a program built for a RISC-V ESP32 (P4, C3, C5, C6) and counts
// instructions, by function. From micro-alac's tests/compare/sim_s3. There is no board data to fit
// a cycle model to, so the cycles are a rough guide only: one per instruction, one more when the
// next instruction uses a load or multiply result, two more for a taken branch,
// jump or return. Caches are not modelled.
//
//   riscv_sim PROGRAM.elf CLIP [--arg0 N] [--arg3 N]... [--profile FILE]
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

std::vector<uint8_t*> g_pages(4096);
std::map<uint32_t, std::string> g_symbols;

[[noreturn]] void fail(const std::string& why) {
    fprintf(stderr, "riscv_sim: %s\n", why.c_str());
    exit(2);
}
void map_memory(uint32_t address, uint32_t megabytes) {
    auto* block = static_cast<uint8_t*>(calloc(megabytes, 1U << 20));
    for (uint32_t i = 0; i < megabytes; i++) {
        g_pages[(address >> 20) + i] = block + (static_cast<size_t>(i) << 20);
    }
}
uint8_t* at(uint32_t address, uint32_t size) {
    uint8_t* p = g_pages[address >> 20];
    if (p == nullptr || (address & (size - 1)) != 0) {
        char s[64];
        snprintf(s, sizeof(s), "bad address %08x", address);
        fail(s);
    }
    return p + (address & 0xFFFFF);
}
template <typename T>
T get(uint32_t address) {
    T v;
    memcpy(&v, at(address, sizeof(T)), sizeof(T));
    return v;
}
template <typename T>
void put(uint32_t address, uint32_t value) {
    const T v = static_cast<T>(value);
    memcpy(at(address, sizeof(T)), &v, sizeof(T));
}
std::vector<uint8_t> read_file(const char* path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> e((std::istreambuf_iterator<char>(f)), {});
    if (e.empty()) {
        fail(std::string("cannot read ") + path);
    }
    return e;
}
uint32_t word(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

uint32_t bits(uint32_t v, int high, int low) {
    return (v >> low) & ((2U << (high - low)) - 1);
}
int32_t sign(uint32_t v, int width) {
    return static_cast<int32_t>(v << (32 - width)) >> (32 - width);
}

// Fields of a 32-bit instruction, decoded once per address
struct Instr {
    uint8_t op = 0, rd = 0, rs1 = 0, rs2 = 0, f3 = 0, f7 = 0, length = 4;
    int32_t imm = 0;
};
enum : uint8_t {
    LUI = 0x37,
    AUIPC = 0x17,
    JAL = 0x6F,
    JALR = 0x67,
    BRANCH = 0x63,
    LOAD = 0x03,
    STORE = 0x23,
    OPIMM = 0x13,
    OP = 0x33,
    FENCE = 0x0F,
    SYSTEM = 0x73
};

Instr decode32(uint32_t w) {
    Instr i;
    i.op = w & 0x7F;
    i.rd = bits(w, 11, 7);
    i.f3 = bits(w, 14, 12);
    i.rs1 = bits(w, 19, 15);
    i.rs2 = bits(w, 24, 20);
    i.f7 = bits(w, 31, 25);
    switch (i.op) {
        case LUI:
        case AUIPC:
            i.imm = static_cast<int32_t>(w & 0xFFFFF000);
            i.rs1 = i.rs2 = 0;
            break;
        case JAL:
            i.imm = sign((bits(w, 31, 31) << 20) | (bits(w, 19, 12) << 12) |
                             (bits(w, 20, 20) << 11) | (bits(w, 30, 21) << 1),
                         21);
            i.rs1 = i.rs2 = 0;
            break;
        case BRANCH:
            i.imm = sign((bits(w, 31, 31) << 12) | (bits(w, 7, 7) << 11) | (bits(w, 30, 25) << 5) |
                             (bits(w, 11, 8) << 1),
                         13);
            i.rd = 0;
            break;
        case STORE:
            i.imm = sign((bits(w, 31, 25) << 5) | bits(w, 11, 7), 12);
            i.rd = 0;
            break;
        case OP:
            break;
        default:
            i.imm = sign(bits(w, 31, 20), 12);
            i.rs2 = 0;
    }
    return i;
}
Instr make(uint8_t op, uint32_t rd, uint32_t f3, uint32_t rs1, uint32_t rs2, int32_t imm,
           uint8_t f7 = 0) {
    Instr i;
    i.op = op;
    i.rd = rd;
    i.f3 = f3;
    i.rs1 = rs1;
    i.rs2 = rs2;
    i.imm = imm;
    i.f7 = f7;
    i.length = 2;
    return i;
}
Instr decode16(uint32_t w) {
    const uint32_t f3 = bits(w, 15, 13), rd = bits(w, 11, 7), rs2 = bits(w, 6, 2),
                   a = 8 + bits(w, 9, 7), b = 8 + bits(w, 4, 2);
    const int32_t imm6 = sign((bits(w, 12, 12) << 5) | bits(w, 6, 2), 6);
    const int32_t lw =
        static_cast<int32_t>((bits(w, 5, 5) << 6) | (bits(w, 12, 10) << 3) | (bits(w, 6, 6) << 2));
    const int32_t j = sign((bits(w, 12, 12) << 11) | (bits(w, 8, 8) << 10) | (bits(w, 10, 9) << 8) |
                               (bits(w, 6, 6) << 7) | (bits(w, 7, 7) << 6) | (bits(w, 2, 2) << 5) |
                               (bits(w, 11, 11) << 4) | (bits(w, 5, 3) << 1),
                           12);
    const int32_t br = sign((bits(w, 12, 12) << 8) | (bits(w, 6, 5) << 6) | (bits(w, 2, 2) << 5) |
                                (bits(w, 11, 10) << 3) | (bits(w, 4, 3) << 1),
                            9);
    switch (((w & 3) << 3) | f3) {
        case 0:
            return make(OPIMM, b, 0, 2, 0,
                        static_cast<int32_t>((bits(w, 10, 7) << 6) | (bits(w, 12, 11) << 4) |
                                             (bits(w, 5, 5) << 3) | (bits(w, 6, 6) << 2)));
        case 2:
            return make(LOAD, b, 2, a, 0, lw);
        case 6:
            return make(STORE, 0, 2, a, b, lw);
        case 8:
            return make(OPIMM, rd, 0, rd, 0, imm6);
        case 9:
            return make(JAL, 1, 0, 0, 0, j);
        case 10:
            return make(OPIMM, rd, 0, 0, 0, imm6);
        case 11:
            if (rd == 2) {
                return make(
                    OPIMM, 2, 0, 2, 0,
                    sign((bits(w, 12, 12) << 9) | (bits(w, 4, 3) << 7) | (bits(w, 5, 5) << 6) |
                             (bits(w, 2, 2) << 5) | (bits(w, 6, 6) << 4),
                         10));
            }
            return make(LUI, rd, 0, 0, 0, static_cast<int32_t>(static_cast<uint32_t>(imm6) << 12));
        case 12: {
            const uint32_t kind = bits(w, 11, 10), shamt = (bits(w, 12, 12) << 5) | rs2;
            if (kind == 0)
                return make(OPIMM, a, 5, a, 0, static_cast<int32_t>(shamt));
            if (kind == 1)
                return make(OPIMM, a, 5, a, 0, static_cast<int32_t>(shamt | 0x400));
            if (kind == 2)
                return make(OPIMM, a, 7, a, 0, imm6);
            static const uint8_t F3[] = {0, 4, 6, 7};
            if (bits(w, 12, 12))
                break;
            return make(OP, a, F3[bits(w, 6, 5)], a, b, 0, bits(w, 6, 5) == 0 ? 0x20 : 0);
        }
        case 13:
            return make(JAL, 0, 0, 0, 0, j);
        case 14:
            return make(BRANCH, 0, 0, a, 0, br);
        case 15:
            return make(BRANCH, 0, 1, a, 0, br);
        case 16:
            return make(OPIMM, rd, 1, rd, 0, static_cast<int32_t>(rs2));
        case 18:
            return make(LOAD, rd, 2, 2, 0,
                        static_cast<int32_t>((bits(w, 3, 2) << 6) | (bits(w, 12, 12) << 5) |
                                             (bits(w, 6, 4) << 2)));
        case 20:
            if (bits(w, 12, 12) == 0)
                return rs2 == 0 ? make(JALR, 0, 0, rd, 0, 0) : make(OP, rd, 0, 0, rs2, 0);
            if (rs2 == 0 && rd != 0)
                return make(JALR, 1, 0, rd, 0, 0);
            return make(OP, rd, 0, rd, rs2, 0);
        case 22:
            return make(STORE, 0, 2, 2, rs2,
                        static_cast<int32_t>((bits(w, 8, 7) << 6) | (bits(w, 12, 9) << 2)));
        default:
            break;
    }
    fail("unknown compressed instruction");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fail("usage: riscv_sim PROGRAM.elf CLIP [--arg0 N] [--arg3 N]... [--profile FILE]");
    }
    constexpr uint32_t CLIP = 0x3C400000;
    uint32_t args[8] = {};
    const char* profile_path = nullptr;
    for (int k = 3; k + 1 < argc; k += 2) {
        const std::string option = argv[k];
        if (option == "--profile") {
            profile_path = argv[k + 1];
        } else if (option.size() == 6 && option.compare(0, 5, "--arg") == 0 && option[5] < '8') {
            args[option[5] - '0'] = static_cast<uint32_t>(strtoul(argv[k + 1], nullptr, 0));
        } else {
            fail("unknown option " + option);
        }
    }
    map_memory(0x3C000000, 32);
    map_memory(0x3FC00000, 1);
    map_memory(0x42000000, 8);
    const auto elf = read_file(argv[1]), clip = read_file(argv[2]);
    const uint32_t shoff = word(&elf[32]);
    const uint32_t shsize = elf[46] | (elf[47] << 8), shnum = elf[48] | (elf[49] << 8);
    for (uint32_t k = 0; k < shnum; k++) {
        const uint8_t* s = &elf[shoff + k * shsize];
        const uint32_t type = word(s + 4), flags = word(s + 8), address = word(s + 12),
                       offset = word(s + 16), size = word(s + 20);
        if (type == 1 && (flags & 2) && size) {
            memcpy(at(address, 1), &elf[offset], size);
        }
        if (type == 2) {
            const auto* names =
                reinterpret_cast<const char*>(&elf[word(&elf[shoff + word(s + 24) * shsize] + 16)]);
            for (uint32_t e = 0; e < size; e += 16) {
                const uint8_t* y = &elf[offset + e];
                if ((y[12] & 15) == 2) {
                    g_symbols[word(y + 4)] = names + word(y);
                }
            }
        }
    }
    memcpy(at(CLIP, 1), clip.data(), clip.size());
    args[1] = CLIP;
    args[2] = static_cast<uint32_t>(clip.size());

    std::vector<Instr> decoded(4U << 20);
    std::vector<uint64_t> hits(4U << 20), spent(4U << 20);
    uint32_t r[32] = {}, pc = word(&elf[24]);
    r[2] = 0x3FCED000;
    uint64_t now = 0;
    uint32_t slow = 0;  // register whose load or multiply result is one cycle away
    bool profile = false;
    uint64_t instructions = 0;
    while (true) {
        const uint32_t slot = (pc - 0x42000000) >> 1;
        Instr& d = decoded[slot];
        if (d.op == 0) {
            const uint32_t low = get<uint16_t>(pc);
            d = (low & 3) == 3
                    ? decode32(low | (static_cast<uint32_t>(get<uint16_t>(pc + 2)) << 16))
                    : decode16(low);
        }
        const uint32_t a = r[d.rs1], b = r[d.rs2], imm = static_cast<uint32_t>(d.imm);
        const auto sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
        uint32_t next = pc + d.length, v = 0,
                 cost = 1 + (slow != 0 && (slow == d.rs1 || slow == d.rs2));
        slow = 0;
        switch (d.op) {
            case LUI:
                v = imm;
                break;
            case AUIPC:
                v = pc + imm;
                break;
            case JAL:
                v = next;
                next = pc + imm;
                cost += 2;
                break;
            case JALR:
                v = next;
                next = (a + imm) & ~1U;
                cost += 2;
                break;
            case BRANCH: {
                const bool t = d.f3 == 0   ? a == b
                               : d.f3 == 1 ? a != b
                               : d.f3 == 4 ? sa < sb
                               : d.f3 == 5 ? sa >= sb
                               : d.f3 == 6 ? a < b
                                           : a >= b;
                if (t) {
                    next = pc + imm;
                    cost += 2;
                }
                break;
            }
            case LOAD:
                slow = d.rd;
                switch (d.f3) {
                    case 0:
                        v = static_cast<uint32_t>(get<int8_t>(a + imm));
                        break;
                    case 1:
                        v = static_cast<uint32_t>(get<int16_t>(a + imm));
                        break;
                    case 2:
                        v = get<uint32_t>(a + imm);
                        break;
                    case 4:
                        v = get<uint8_t>(a + imm);
                        break;
                    case 5:
                        v = get<uint16_t>(a + imm);
                        break;
                    default:
                        fail("load");
                }
                break;
            case STORE:
                if (d.f3 == 0)
                    put<uint8_t>(a + imm, b);
                else if (d.f3 == 1)
                    put<uint16_t>(a + imm, b);
                else
                    put<uint32_t>(a + imm, b);
                break;
            case OPIMM:
            case OP: {
                const uint32_t y = d.op == OP ? b : imm;
                const auto sy = static_cast<int32_t>(y);
                if (d.op == OP && d.f7 == 1) {
                    slow = d.rd;
                    switch (d.f3) {
                        case 0:
                            v = a * b;
                            break;
                        case 1:
                            v = static_cast<uint32_t>((int64_t{sa} * sb) >> 32);
                            break;
                        case 2:
                            v = static_cast<uint32_t>(
                                (int64_t{sa} * static_cast<int64_t>(uint64_t{b})) >> 32);
                            break;
                        case 3:
                            v = static_cast<uint32_t>((uint64_t{a} * b) >> 32);
                            break;
                        case 4:
                            v = b == 0 ? 0xFFFFFFFF : static_cast<uint32_t>(int64_t{sa} / sb);
                            cost += 16;
                            break;
                        case 5:
                            v = b == 0 ? 0xFFFFFFFF : a / b;
                            cost += 16;
                            break;
                        case 6:
                            v = b == 0 ? a : static_cast<uint32_t>(int64_t{sa} % sb);
                            cost += 16;
                            break;
                        default:
                            v = b == 0 ? a : a % b;
                            cost += 16;
                    }
                    break;
                }
                switch (d.f3) {
                    case 0:
                        v = d.op == OP && d.f7 == 0x20 ? a - b : a + y;
                        break;
                    case 1:
                        v = a << (y & 31);
                        break;
                    case 2:
                        v = sa < sy;
                        break;
                    case 3:
                        v = a < y;
                        break;
                    case 4:
                        v = a ^ y;
                        break;
                    case 5:
                        v = (d.op == OP ? d.f7 == 0x20 : (imm & 0x400) != 0)
                                ? static_cast<uint32_t>(sa >> (y & 31))
                                : a >> (y & 31);
                        break;
                    case 6:
                        v = a | y;
                        break;
                    default:
                        v = a & y;
                }
                break;
            }
            case FENCE:
                break;
            case SYSTEM:
                if (d.f3 == 2) {
                    v = static_cast<uint32_t>(now);
                    break;
                }  // rdcycle
                switch (r[10]) {  // ecall: target_main.cpp's services
                    case 0:
                        if (profile_path != nullptr) {
                            // xtensa_sim's columns, those it does not have being 0
                            FILE* f = fopen(profile_path, "w");
                            if (f == nullptr) {
                                fail("cannot write the profile");
                            }
                            for (uint32_t k = 0; k < hits.size(); k++) {
                                if (hits[k]) {
                                    auto it = g_symbols.upper_bound(0x42000000 + 2 * k);
                                    fprintf(f, "%08x %llu %llu 0 0 0 0 0 %s\n", 0x42000000 + 2 * k,
                                            static_cast<unsigned long long>(hits[k]),
                                            static_cast<unsigned long long>(spent[k]),
                                            std::prev(it)->second.c_str());
                                }
                            }
                            fclose(f);
                        }
                        printf("instructions %llu\n",
                               static_cast<unsigned long long>(instructions));
                        return 0;
                    case 1:
                        v = args[r[11] & 7];
                        r[10] = v;
                        break;
                    case 2:
                        profile = r[11] != 0;
                        break;
                    case 3:
                        printf("%s %llu\n", reinterpret_cast<char*>(at(r[11], 1)),
                               (static_cast<unsigned long long>(r[13]) << 32) | r[12]);
                        break;
                    default:
                        fail(reinterpret_cast<char*>(at(r[11], 1)));
                }
                d.rd = 0;
                break;
            default:
                fail("unknown instruction");
        }
        if (d.rd) {
            r[d.rd] = v;
        }
        now += cost;
        if (profile) {
            instructions++;
            hits[slot]++;
            spent[slot] += cost;
        }
        pc = next;
    }
}
