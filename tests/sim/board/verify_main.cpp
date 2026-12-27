// Decodes the clips of clips_verify over and over while cache lines are evicted from under the
// decoder, and checks every frame against the reference decoder's output (use_verify.py). An ESP32
// before revision 3.0 can lose a store to PSRAM when an interrupt evicts its cache line, more so
// with the other core busy there.
#include "driver/gptimer.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "expected.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lpc.h"
#include "sdkconfig.h"
#include "soc/soc.h"
#if CONFIG_IDF_TARGET_ESP32
#include "xtensa_context.h"
#endif
#include "micro_flac/flac_decoder.h"

#ifndef OLD_LPC
#include "decorrelation.h"
#include "flac_format.h"
#include "pcm_packing.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace micro_flac;

namespace {
constexpr size_t WORDS = 128 * 1024 / 4;
constexpr size_t LINE_WORDS = 8;
constexpr uint32_t CACHE_WAY = 16 * 1024;
// Well above the time that the evictions take, or nothing else would run
constexpr uint32_t PERIOD_US = 700;
constexpr uint32_t TICKS_PER_US = 10;
constexpr uint32_t PAIR_TICKS = 100;
uint32_t* evictor;          // Read by the timer interrupt
volatile uint32_t* hammer;  // Written and checked by the other core
volatile uint32_t interrupts, evictions, hammer_rounds, hammer_errors, sink;
volatile bool stress;

#if CONFIG_IDF_TARGET_ESP32
// Evicts the PSRAM lines that the interrupted code's registers point to or just past: the ones it
// is storing to. The interrupt entry left the registers where the task's control block points.
uint32_t IRAM_ATTR evict() {
    const XtExcFrame* frame = *reinterpret_cast<XtExcFrame* const*>(xTaskGetCurrentTaskHandle());
    const long* registers = &frame->a2;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 14; i++) {
        const uint32_t address = static_cast<uint32_t>(registers[i]);
        if (address < SOC_EXTRAM_DATA_LOW + 32 || address >= SOC_EXTRAM_DATA_HIGH) {
            continue;
        }
        for (const uint32_t target : {address, address - 16}) {
            const uint32_t set = target % CACHE_WAY / 32 * 32;
            for (uint32_t way = 0; way < 3; way++) {
                sum += evictor[(((interrupts + way) % 6) * CACHE_WAY + set) / 4];
            }
            evictions = evictions + 1;
        }
    }
    return sum;
}
#else
// Evicts a run of cache lines, another one each time, by reading more ways than the cache has
uint32_t IRAM_ATTR evict() {
    uint32_t sum = 0;
    for (uint32_t line = 0; line < 16; line++) {
        const uint32_t word = ((interrupts * 16 + line) * LINE_WORDS) % (WORDS / 10);
        for (uint32_t way = 0; way < 10; way++) {
            sum += evictor[word + way * (WORDS / 10)];
        }
    }
    return sum;
}
#endif

// Interrupts come in pairs, the second one 0 to 10 us after the first is done: a loop that loads an
// address before it stores there is caught only by one interrupt that evicts the line in between,
// and another right after the store
bool IRAM_ATTR on_timer(gptimer_handle_t timer, const gptimer_alarm_event_data_t*, void*) {
    static uint32_t state = 1;
    static bool second;
    state = state * 1664525 + 1013904223;
    if (stress) {
        sink = evict();
        interrupts = interrupts + 1;
    }
    second = !second && stress;
    uint64_t now = 0;
    gptimer_get_raw_count(timer, &now);
    gptimer_alarm_config_t alarm = {};
    alarm.alarm_count = now + (second ? (state >> 16) % PAIR_TICKS : PERIOD_US * TICKS_PER_US);
    gptimer_set_alarm_action(timer, &alarm);
    return false;
}

// Whether the stress does lose stores on this chip: words that a plain loop stores and loads back
// at once
__attribute__((noinline)) uint32_t lost_stores(uint32_t* words, uint32_t count, uint32_t value) {
    uint32_t lost = 0;
    for (uint32_t i = 0; i < count; i++) {
        words[i] = value + i;
        __asm__ volatile("" : : : "memory");
        lost += words[i] != value + i;
    }
    return lost;
}

void hammer_task(void*) {
    for (uint32_t round = 0;; round++) {
        while (!stress) {
            vTaskDelay(1);
        }
        for (size_t i = 0; i < WORDS; i += LINE_WORDS) {
            hammer[i] = i ^ round;
        }
        for (size_t i = 0; i < WORDS; i += LINE_WORDS) {
            hammer_errors = hammer_errors + (hammer[i] != (i ^ round));
        }
        hammer_rounds = hammer_rounds + 1;
    }
}

// Runs one of the library's loops over a buffer in PSRAM without a break, under stress, and on a
// copy in internal RAM, and compares. Whole streams put few interrupts between a store and the load
// that needs it; this puts them all into one loop.
constexpr uint32_t LOOP_SAMPLES = 4096;
constexpr size_t LOOP_BYTES = LOOP_SAMPLES * 8;
uint32_t random_word() {
    static uint32_t state = 1;
    state = state * 1664525 + 1013904223;
    return state ^ (state >> 15);
}

#ifdef OLD_LPC
constexpr int64_t LOOP_US = 60000000;
#else
constexpr int64_t LOOP_US = 4000000;
#endif

template <typename Body>
bool run_loop(const char* name, uint32_t* internal, uint32_t* external, uint32_t mask, Body body) {
    uint32_t runs = 0, bad = 0;
    const uint32_t before = interrupts;
    for (const int64_t end = esp_timer_get_time() + LOOP_US; esp_timer_get_time() < end; runs++) {
        for (size_t i = 0; i < LOOP_BYTES / 4; i++) {
            const uint32_t word = random_word();
            internal[i] = mask == 0 ? word : (word & mask) - mask / 2;
        }
        do {
            memcpy(external, internal, LOOP_BYTES);
        } while (memcmp(external, internal, LOOP_BYTES) != 0);
        stress = true;
        body(external);
        stress = false;
        body(internal);
        bad += memcmp(external, internal, LOOP_BYTES) != 0;
    }
    printf("%s %-28s %5lu runs, %6lu interrupts in it, %lu runs with lost stores\n",
           bad ? "FAIL" : "PASS", name, static_cast<unsigned long>(runs),
           static_cast<unsigned long>(interrupts - before), static_cast<unsigned long>(bad));
    return bad == 0;
}

uint32_t test_loops() {
    uint32_t* const internal =
        static_cast<uint32_t*>(heap_caps_malloc(LOOP_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    uint32_t* const external =
        static_cast<uint32_t*>(heap_caps_malloc(LOOP_BYTES, MALLOC_CAP_SPIRAM));
    uint32_t failed = 0;
    const auto run = [&](const char* name, uint32_t mask, auto body) {
        failed += !run_loop(name, internal, external, mask, body);
    };
#ifdef OLD_LPC
    static const int16_t coefs[8] = {12000, -5000, 300, -200, 100, -50, 20, -10};
    run("old restore_lpc order 2", 127, [](uint32_t* buffer) {
        restore_lpc(reinterpret_cast<int32_t*>(buffer), LOOP_SAMPLES, 16, coefs, 2, 13);
    });
    run("old restore_lpc order 8", 127, [](uint32_t* buffer) {
        restore_lpc(reinterpret_cast<int32_t*>(buffer), LOOP_SAMPLES, 16, coefs, 8, 13);
    });
#else
    int32_t* const samples =
        static_cast<int32_t*>(heap_caps_malloc(LOOP_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (samples == nullptr) {
        printf("FAIL: no memory for the loops\n");
        return 1;
    }
    for (size_t i = 0; i < LOOP_BYTES / 4; i++) {
        samples[i] = static_cast<int32_t>(random_word());
    }
    char name[40];
    for (const uint32_t bits : {16, 24, 32, 12, 20}) {
        const uint32_t bytes = (bits + 7) / 8, shift = bytes * 8 - bits;
        for (const uint32_t stride : {1, 2}) {
            snprintf(name, sizeof(name), "pack %lu-bit stride %lu",
                     static_cast<unsigned long>(bits), static_cast<unsigned long>(stride));
            run(name, 0, [=](uint32_t* buffer) {
                uint8_t* const out = reinterpret_cast<uint8_t*>(buffer);
                for (uint32_t i = 0; i < LOOP_SAMPLES; i += 512) {
                    pack_samples(out + i * bytes * stride, samples + i, 512, stride, bytes, shift);
                }
            });
        }
        snprintf(name, sizeof(name), "pack %lu-bit second", static_cast<unsigned long>(bits));
        run(name, 0, [=](uint32_t* buffer) {
            pack_samples(reinterpret_cast<uint8_t*>(buffer) + bytes, samples, LOOP_SAMPLES - 1, 2,
                         bytes, shift);
        });
        for (const uint32_t assignment :
             {CHANNEL_LEFT_SIDE, CHANNEL_RIGHT_SIDE, CHANNEL_MID_SIDE}) {
            snprintf(name, sizeof(name), "decorrelate %lu-bit mode %lu",
                     static_cast<unsigned long>(bits), static_cast<unsigned long>(assignment));
            run(name, 0, [=](uint32_t* buffer) {
                decorrelate_packed(reinterpret_cast<uint8_t*>(buffer), samples, LOOP_SAMPLES,
                                   assignment, bytes, shift);
            });
        }
    }
    run("decorrelate 33-bit side", 0, [=](uint32_t* buffer) {
        decorrelate_packed(reinterpret_cast<uint8_t*>(buffer),
                           reinterpret_cast<const int64_t*>(samples), LOOP_SAMPLES,
                           CHANNEL_MID_SIDE, 4, 0);
    });
    // The working slice is in PSRAM only when nothing else may be used, or internal RAM is full
    for (const uint32_t order : {1, 2, 3, 4}) {
        snprintf(name, sizeof(name), "restore_fixed order %lu", static_cast<unsigned long>(order));
        run(name, 127, [=](uint32_t* buffer) {
            restore_fixed(reinterpret_cast<int32_t*>(buffer) + order, LOOP_SAMPLES - order, order);
        });
    }
    for (const uint32_t bits : {16, 24}) {
        for (const uint32_t order : {2, 8}) {
            alignas(4) int16_t coefs[32] = {};
            const uint32_t history = lpc_history(order);
            coefs[history - 1] = 12000;
            coefs[history - 2] = -5000;
            snprintf(name, sizeof(name), "restore_lpc %lu-bit order %lu",
                     static_cast<unsigned long>(bits), static_cast<unsigned long>(order));
            run(name, bits == 16 ? 127 : 0xFFFFF, [&](uint32_t* buffer) {
                const LpcFilter filter{
                    coefs, order, 13,
                    7000,  bits,  lpc_has_small_sums<int32_t>(coefs, history, 13, bits)};
                restore_lpc(reinterpret_cast<int32_t*>(buffer) + history, LOOP_SAMPLES - history,
                            history, filter);
            });
        }
    }
    heap_caps_free(samples);
#endif
    heap_caps_free(internal);
    heap_caps_free(external);
    return failed;
}

struct Result {
    uint32_t frames, bad;
};

Result decode(const Clip& clip, size_t chunk, size_t output_frames, uint32_t output_caps) {
    Result result{0, 0};
    FLACDecoder decoder;
    uint8_t* output = nullptr;
    size_t output_bytes = 0, frame_bytes = 0;
    size_t left = clip.end - clip.start;
    const uint8_t* input = clip.start;
    uint32_t crc = 0;
    while (true) {
        size_t used = 0, samples = 0;
        const size_t pass = (chunk == 0 || chunk > left) ? left : chunk;
        const FLACDecoderResult r =
            decoder.decode(input, pass, output, output_bytes, used, samples);
        input += used;
        left -= used;
        if (samples != 0) {
            crc = esp_rom_crc32_le(crc, output,
                                   samples * decoder.get_stream_info().bytes_per_sample());
        }
        if (r == FLAC_DECODER_HEADER_READY) {
            const FLACStreamInfo& info = decoder.get_stream_info();
            frame_bytes = info.num_channels() * info.bytes_per_sample();
            output_bytes =
                (output_frames != 0 ? output_frames : info.max_block_size()) * frame_bytes;
            output = static_cast<uint8_t*>(heap_caps_malloc(output_bytes, output_caps));
            if (output == nullptr) {
                printf("FAIL: no memory for the output\n");
                break;
            }
        } else if (r == FLAC_DECODER_SUCCESS) {
            if (samples != 0 && decoder.get_pending_samples() == 0) {
                if (result.frames >= clip.frames || crc != clip.crcs[result.frames]) {
                    result.bad++;
                }
                result.frames++;
                crc = 0;
            }
        } else if (r == FLAC_DECODER_END_OF_STREAM) {
            break;
        } else if (r != FLAC_DECODER_NEED_MORE_DATA) {
            printf("FAIL: %s returned %d after frame %lu\n", clip.name, static_cast<int>(r),
                   static_cast<unsigned long>(result.frames));
            result.bad++;
            break;
        } else if (left == 0) {
            break;
        }
    }
    heap_caps_free(output);
    result.bad += clip.frames - (result.frames < clip.frames ? result.frames : clip.frames);
    return result;
}
}  // namespace

extern "C" void app_main() {
    evictor =
        static_cast<uint32_t*>(heap_caps_aligned_calloc(CACHE_WAY, WORDS, 4, MALLOC_CAP_SPIRAM));
    hammer = static_cast<uint32_t*>(heap_caps_calloc(WORDS, 4, MALLOC_CAP_SPIRAM));
    if (evictor == nullptr || hammer == nullptr) {
        printf("no PSRAM\nSOME TESTS FAILED\n");
        return;
    }
    xTaskCreatePinnedToCore(hammer_task, "hammer", 3072, nullptr, 5, nullptr, 1);
    gptimer_handle_t timer = nullptr;
    gptimer_config_t config = {};
    config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
    config.direction = GPTIMER_COUNT_UP;
    config.resolution_hz = TICKS_PER_US * 1000000;
    ESP_ERROR_CHECK(gptimer_new_timer(&config, &timer));
    gptimer_event_callbacks_t callbacks = {};
    callbacks.on_alarm = on_timer;
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(timer, &callbacks, nullptr));
    gptimer_alarm_config_t alarm = {};
    alarm.alarm_count = PERIOD_US * TICKS_PER_US;
    ESP_ERROR_CHECK(gptimer_set_alarm_action(timer, &alarm));
    ESP_ERROR_CHECK(gptimer_enable(timer));
    ESP_ERROR_CHECK(gptimer_start(timer));

    // The control: on an ESP32 before revision 3.0 it must lose some, or the rest proves nothing
    uint32_t* const words = static_cast<uint32_t*>(heap_caps_malloc(32 * 1024, MALLOC_CAP_SPIRAM));
    for (const bool with_stress : {false, true}) {
        stress = with_stress;
        const uint32_t before = interrupts;
        uint32_t lost = 0;
        uint64_t stored = 0;
        for (const int64_t end = esp_timer_get_time() + 10000000; esp_timer_get_time() < end;
             stored += 8 * 1024) {
            lost += lost_stores(words, 8 * 1024, static_cast<uint32_t>(stored) * 7);
        }
        stress = false;
        printf("control, %s: %lu of %llu stores lost, %lu interrupts\n",
               with_stress ? "stress" : "quiet", static_cast<unsigned long>(lost),
               static_cast<unsigned long long>(stored),
               static_cast<unsigned long>(interrupts - before));
        vTaskDelay(1);
    }
    heap_caps_free(words);

    struct Mode {
        const char* name;
        bool stress;
        size_t chunk, output_frames;
        uint32_t caps;
    };
    const Mode modes[] = {
        {"quiet, whole frames", false, 0, 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT},
        {"stress, whole frames", true, 0, 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT},
        {"stress, 501-byte input, 100-frame output", true, 501, 100,
         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT},
        {"stress, output in PSRAM", true, 0, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT},
    };
    printf("== loops\n");
    uint32_t total_bad = test_loops();
    for (const Mode& mode : modes) {
        printf("== %s\n", mode.name);
        stress = mode.stress;
        for (const Clip& clip : CLIPS) {
            Result sum{0, 0};
            const int64_t end = esp_timer_get_time() + (mode.stress ? 1500000 : 1);
            uint32_t passes = 0;
            do {
                const Result r = decode(clip, mode.chunk, mode.output_frames, mode.caps);
                sum.frames += r.frames;
                sum.bad += r.bad;
                passes++;
                vTaskDelay(1);
            } while (esp_timer_get_time() < end);
            printf("%s %-14s %6lu frames in %4lu passes, %lu bad\n", sum.bad ? "FAIL" : "PASS",
                   clip.name, static_cast<unsigned long>(sum.frames),
                   static_cast<unsigned long>(passes), static_cast<unsigned long>(sum.bad));
            total_bad += sum.bad;
        }
        stress = false;
    }
    printf("interrupts %lu, evictions %lu, other core: %lu rounds, %lu of its own words lost\n",
           static_cast<unsigned long>(interrupts), static_cast<unsigned long>(evictions),
           static_cast<unsigned long>(hammer_rounds), static_cast<unsigned long>(hammer_errors));
    printf(total_bad == 0 ? "ALL TESTS PASSED\n" : "SOME TESTS FAILED\n");
}
