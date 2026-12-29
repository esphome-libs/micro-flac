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

// Checks that version.h follows the project version, which the release workflow rewrites
// separately, and that its macros work at compile time.

// assert() is the whole test, so it must survive a Release build
#undef NDEBUG

#include "micro_flac/version.h"

#include <cassert>
#include <cstdio>
#include <cstring>

#if MICRO_FLAC_VERSION_NUM < MICRO_FLAC_VERSION_VAL(0, 6, 0)
#error "MICRO_FLAC_VERSION_NUM does not compare in #if"
#endif

static_assert(MICRO_FLAC_VERSION_VAL(0, 6, 1) > MICRO_FLAC_VERSION_VAL(0, 6, 0), "patch");
static_assert(MICRO_FLAC_VERSION_VAL(0, 10, 0) > MICRO_FLAC_VERSION_VAL(0, 9, 9), "minor");
static_assert(MICRO_FLAC_VERSION_VAL(1, 0, 0) > MICRO_FLAC_VERSION_VAL(0, 255, 255), "major");

int main() {
    std::printf("version.h %s, project %s\n", MICRO_FLAC_VERSION, MICRO_FLAC_PROJECT_VERSION);
    assert(std::strcmp(MICRO_FLAC_VERSION, MICRO_FLAC_PROJECT_VERSION) == 0);
    return 0;
}
