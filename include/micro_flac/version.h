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

/// @file version.h
/// @brief Version of the library, for checks at compile time
///
/// The release workflow rewrites the three numbers
/// (.github/workflows/release-drafter.yml); everything else follows from them.
/// Releases before 0.6.0 do not define any of this.

#pragma once

#define MICRO_FLAC_VERSION_MAJOR 0
#define MICRO_FLAC_VERSION_MINOR 6
#define MICRO_FLAC_VERSION_PATCH 0

/// A version as one number that compares in order, also in #if. Each part must be below 256.
#define MICRO_FLAC_VERSION_VAL(major, minor, patch) (((major) << 16) | ((minor) << 8) | (patch))

/// This version as one number
#define MICRO_FLAC_VERSION_NUM                                                 \
    MICRO_FLAC_VERSION_VAL(MICRO_FLAC_VERSION_MAJOR, MICRO_FLAC_VERSION_MINOR, \
                           MICRO_FLAC_VERSION_PATCH)

// Two steps, so that the arguments are expanded before they become text
#define MICRO_FLAC_VERSION_JOIN(major, minor, patch) #major "." #minor "." #patch
#define MICRO_FLAC_VERSION_TEXT(major, minor, patch) MICRO_FLAC_VERSION_JOIN(major, minor, patch)

/// This version as a string literal, such as "1.2.3"
#define MICRO_FLAC_VERSION                                                      \
    MICRO_FLAC_VERSION_TEXT(MICRO_FLAC_VERSION_MAJOR, MICRO_FLAC_VERSION_MINOR, \
                            MICRO_FLAC_VERSION_PATCH)
