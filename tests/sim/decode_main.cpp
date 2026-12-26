// The program run_sim.py runs: examples/decode_benchmark's run_decode_pass(), timing the same
// region with the same buffers in the same memories.
#include "micro_flac/flac_decoder.h"
#include "runtime.h"

using namespace micro_flac;

extern "C" void sim_main() {
    const auto* input = reinterpret_cast<const uint8_t*>(arg(1));
    size_t left = arg(2);
    const size_t chunk_size = arg(0);  // 0: all of the input
    const bool crc = arg(3) & 1, output_32bit = arg(3) & 2;
    const uint32_t max_frames = arg(4) ? arg(4) : UINT32_MAX;

    set_heap_offset(arg(5));

    uint64_t total = 0, samples_total = 0;
    uint32_t hash = 0, frames = 0, worst = 0, start = 0;
    uint8_t* output = nullptr;
    size_t output_size = 0;
    size_t dram_output = 0;
    {
        FLACDecoder decoder;
        decoder.set_crc_check_enabled(crc);
        while (left > 0 && frames < max_frames) {
            size_t consumed = 0, samples = 0;
            const size_t pass = (chunk_size != 0 && chunk_size < left) ? chunk_size : left;
            const FLACDecoderResult r =
                output_32bit ? decoder.decode(input, pass, reinterpret_cast<int32_t*>(output),
                                              output_size / 4, consumed, samples)
                             : decoder.decode(input, pass, output, output_size, consumed, samples);
            input += consumed;
            left -= consumed;
            if (r == FLAC_DECODER_SUCCESS) {
                const uint32_t time = cycles() - start;
                sim_service(SERVICE_PROFILE, 0, 0, 0);
                total += time;
                worst = time > worst ? time : worst;
                frames++;
                samples_total += samples;
                const uint32_t bytes =
                    output_32bit ? 4 : decoder.get_stream_info().bytes_per_sample();
                hash = crc32_le(hash, output, samples * bytes);
                sim_service(SERVICE_PROFILE, 1, 0, 0);
                start = cycles();
            } else if (r == FLAC_DECODER_HEADER_READY) {
                const FLACStreamInfo& info = decoder.get_stream_info();
                output_size = decoder.get_output_buffer_size_samples() *
                              (output_32bit ? 4 : info.bytes_per_sample());
                output = static_cast<uint8_t*>(malloc(output_size));
                if (output == nullptr) {
                    fatal("no memory for the output");
                }
                dram_output = output_size;
                sim_service(SERVICE_PROFILE, 1, 0, 0);
                start = cycles();
            } else if (r == FLAC_DECODER_END_OF_STREAM) {
                break;
            } else if (r != FLAC_DECODER_NEED_MORE_DATA) {
                fatal("decode() failed");
            }
        }
        sim_service(SERVICE_PROFILE, 0, 0, 0);
    }
    result("cycles", total);
    result("samples", samples_total);
    result("frames", frames);
    result("worst", worst);
    result("crc", hash);
    result("dram_peak", g_dram.peak - dram_output);
    result("psram_peak", g_psram.peak);
    result("object", sizeof(FLACDecoder));
    result("leak", g_dram.used - dram_output + g_psram.used);
    sim_service(SERVICE_EXIT, 0, 0, 0);
}
