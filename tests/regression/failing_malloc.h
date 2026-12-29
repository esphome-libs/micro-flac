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
// Overrides alloc.h's macros with an allocator that fails when a test asks it to. The build of
// test_allocation_failure includes it before everything else.

#pragma once

#include <cstddef>
#include <cstdlib>

namespace synthetic {
void* failing_malloc(size_t size);
}

#define FLAC_MALLOC(size) synthetic::failing_malloc(size)
#define FLAC_FREE(ptr) std::free(ptr)
