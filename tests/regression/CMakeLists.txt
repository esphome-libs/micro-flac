cmake_minimum_required(VERSION 3.16)
project(micro_flac_regression CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Sanitizers on by default: these tests exist to catch streaming state-machine
# regressions, and ASan/UBSan turn subtle bookkeeping mistakes into hard failures.
option(ENABLE_SANITIZERS "Build with AddressSanitizer and UBSan" ON)
if(ENABLE_SANITIZERS)
    add_compile_options(-g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../.. micro-flac-build)

add_executable(test_error_recovery test_error_recovery.cpp)
target_link_libraries(test_error_recovery PRIVATE micro_flac)
# The test builds synthetic FLAC frames, so it needs the internal CRC helpers.
target_include_directories(test_error_recovery PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)

enable_testing()
add_test(NAME error_recovery COMMAND test_error_recovery)

add_executable(test_format_change test_format_change.cpp)
target_link_libraries(test_format_change PRIVATE micro_flac)
target_include_directories(test_format_change PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
# Reads the decoder's sample buffer capacity to pin that a rejected change allocates nothing
target_compile_options(test_format_change PRIVATE -fno-access-control)
add_test(NAME format_change COMMAND test_format_change)

add_executable(test_lpc_overflow test_lpc_overflow.cpp)
target_link_libraries(test_lpc_overflow PRIVATE micro_flac)
target_include_directories(test_lpc_overflow PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
add_test(NAME lpc_overflow COMMAND test_lpc_overflow)

add_executable(test_headerless test_headerless.cpp)
target_link_libraries(test_headerless PRIVATE micro_flac)
target_include_directories(test_headerless PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
# Reads the decoder's sample buffer capacity to pin that a false frame's buffer is freed
target_compile_options(test_headerless PRIVATE -fno-access-control)
add_test(NAME headerless COMMAND test_headerless)

# Compiles the sources that allocate with failing_malloc.h's macros; the library has the rest
add_executable(test_allocation_failure test_allocation_failure.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/metadata.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/subframe_decoder.cpp)
target_link_libraries(test_allocation_failure PRIVATE micro_flac)
target_include_directories(test_allocation_failure PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_options(test_allocation_failure PRIVATE -fno-access-control
    -include ${CMAKE_CURRENT_SOURCE_DIR}/failing_malloc.h)
add_test(NAME allocation_failure COMMAND test_allocation_failure)

add_executable(test_metadata test_metadata.cpp)
target_link_libraries(test_metadata PRIVATE micro_flac)
add_test(NAME metadata COMMAND test_metadata)

add_executable(test_ogg_packets test_ogg_packets.cpp)
target_link_libraries(test_ogg_packets PRIVATE micro_flac)
target_include_directories(test_ogg_packets PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
add_test(NAME ogg_packets COMMAND test_ogg_packets)

add_executable(test_pcm_packing test_pcm_packing.cpp)
target_link_libraries(test_pcm_packing PRIVATE micro_flac)
target_include_directories(test_pcm_packing PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
add_test(NAME pcm_packing COMMAND test_pcm_packing)

add_executable(test_position test_position.cpp)
target_link_libraries(test_position PRIVATE micro_flac)
target_include_directories(test_position PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
add_test(NAME position COMMAND test_position)

add_executable(test_rice_window test_rice_window.cpp)
target_link_libraries(test_rice_window PRIVATE micro_flac)
target_include_directories(test_rice_window PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
add_test(NAME rice_window COMMAND test_rice_window)

add_executable(test_random_streams test_random_streams.cpp)
target_link_libraries(test_random_streams PRIVATE micro_flac)
target_include_directories(test_random_streams PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
add_test(NAME random_streams COMMAND test_random_streams)
