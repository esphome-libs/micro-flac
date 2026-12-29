// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Regression tests for allocations that fail while decoding. Checks:
//
//   1. A frame whose sample buffers can't be allocated returns MEMORY_ALLOCATION. The next
//      frame decodes once there is memory again.
//   2. A metadata block to store that can't be allocated is a fatal MEMORY_ALLOCATION. After
//      reset() the stream decodes.
//   3. In a stream with no STREAMINFO, a candidate first frame that can't be allocated is
//      skipped. If the search then fails, it returns MEMORY_ALLOCATION in place of
//      INPUT_INVALID, since that candidate may have been the first frame. reset() forgets it.
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "synthetic_stream.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

int synthetic::g_failures = 0;

namespace {
int g_allocations_before_failure = -1;  // The one after these fails; none does if negative
}

void* synthetic::failing_malloc(size_t size) {
    if (g_allocations_before_failure >= 0 && g_allocations_before_failure-- == 0) {
        return nullptr;
    }
    return std::malloc(size);
}

namespace {

using namespace synthetic;  // NOLINT(google-build-using-namespace)

constexpr FLACDecoderResult NO_MEMORY = micro_flac::FLAC_DECODER_ERROR_MEMORY_ALLOCATION;
constexpr RunConfig CFG{SIZE_MAX, 0, false};

void test_frame_buffers() {
    const SyntheticStream stream = build_stream(MONO_16_44K, {MONO_16_44K, MONO_16_44K});
    for (int buffer : {0, 1}) {  // The frame buffer, the working slice
        g_allocations_before_failure = buffer;
        // Its frame error ends at the header, so the resync steps through the rest of the frame
        const DecodeRun run = run_decoder(stream, CFG);
        EXPECT(g_allocations_before_failure < 0, "allocation %d never happened", buffer);
        EXPECT(!run.errors.empty() && run.errors[0] == NO_MEMORY, "buffer %d: %zu errors, first %d",
               buffer, run.errors.size(), run.errors.empty() ? 0 : static_cast<int>(run.errors[0]));
        expect_frames(run, stream, {1}, CFG);
    }
}

void test_metadata_block() {
    SyntheticStream stream = build_stream(MONO_16_44K, {MONO_16_44K});
    const std::vector<uint8_t> block = {0x81, 0x00, 0x00, 0x02, 0x00, 0x00};  // Padding, the last
    stream.bytes[4] = 0x00;  // STREAMINFO is not the last block
    stream.bytes.insert(stream.bytes.begin() + STREAMINFO_END, block.begin(), block.end());
    stream.frame_ends[0] += block.size();

    FLACDecoder decoder;
    decoder.set_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_PADDING, 2);
    g_allocations_before_failure = 0;
    const DecodeRun failed = run_decoder(decoder, stream, CFG);
    EXPECT(failed.header_ready_positions.empty() && failed.errors.size() >= 2 &&
               std::all_of(failed.errors.begin(), failed.errors.end(),
                           [](FLACDecoderResult result) { return result == NO_MEMORY; }),
           "expected MEMORY_ALLOCATION, latched");

    decoder.reset();
    const DecodeRun run = run_decoder(decoder, stream, CFG);
    EXPECT(run.errors.empty() && decoder.get_metadata_blocks().size() == 1,
           "the stream must decode after reset()");
    expect_frames(run, stream, {0}, CFG);
}

void test_first_frame_search() {
    const std::vector<uint8_t> candidate = make_frame(0, MONO_16_44K, 0, BLOCK_SIZE);
    const SyntheticStream stream = build_headerless({STEREO_16_44K, STEREO_16_44K}, candidate);
    FLACDecoder decoder;
    decoder.set_sync_search_limit(candidate.size());
    g_allocations_before_failure = 0;
    const DecodeRun skipped = run_decoder(decoder, stream, CFG);
    EXPECT(skipped.errors.empty(), "the frame after the candidate must decode");
    expect_frames(skipped, stream, {0, 1}, CFG);

    // Nothing else in the stream, then a stream with no candidate at all
    SyntheticStream junk;
    junk.bytes = candidate;
    junk.bytes.resize(candidate.size() + 100, 0x00);
    decoder.reset();
    decoder.subframes_.free_buffers();
    g_allocations_before_failure = 0;
    const DecodeRun failed = run_decoder(decoder, junk, CFG);
    EXPECT(!failed.errors.empty() && failed.errors[0] == NO_MEMORY,
           "a search that lost a candidate must return MEMORY_ALLOCATION");

    decoder.reset();
    junk.bytes.assign(candidate.size() + 100, 0x00);
    const DecodeRun invalid = run_decoder(decoder, junk, CFG);
    EXPECT(!invalid.errors.empty() &&
               invalid.errors[0] == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
           "reset() must forget the lost candidate");
}

}  // namespace

int main() {
    test_frame_buffers();
    test_metadata_block();
    test_first_frame_search();
    if (synthetic::g_failures == 0) {
        std::printf("All allocation-failure regression tests passed\n");
        return 0;
    }
    std::printf("%d failure(s)\n", synthetic::g_failures);
    return 1;
}
