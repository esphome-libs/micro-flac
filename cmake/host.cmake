# cmake/host.cmake
# Host platform build configuration for microFLAC

if(__flac_host_defined)
    return()
endif()
set(__flac_host_defined TRUE)

function(flac_configure_host TARGET SOURCE_DIR)
    target_include_directories(${TARGET} PUBLIC
        ${SOURCE_DIR}/include
    )

    target_include_directories(${TARGET} PRIVATE
        ${SOURCE_DIR}/src
    )

    target_compile_options(${TARGET} PRIVATE
        -O2
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wconversion
        -Wsign-conversion
        -Wdouble-promotion
        -Wformat=2
        -Wimplicit-fallthrough
        # Any function not declared in a header must be static; keeps
        # -Wunused-function able to see dead internal functions. Clang and GCC
        # spell the C++ variant of this check differently.
        $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wmissing-prototypes>
        $<$<CXX_COMPILER_ID:GNU>:-Wmissing-declarations>
        # C++-only (guards against ever mixing in a C source): require
        # static_cast/reinterpret_cast over C-style casts
        $<$<COMPILE_LANGUAGE:CXX>:-Wold-style-cast>
        $<$<BOOL:${ENABLE_WERROR}>:-Werror>
    )

    # Raise the inlining threshold so that performance-critical bit-reading
    # functions are inlined into their hot loops.  The default threshold in
    # Clang is too conservative and leaves them as calls, which hurts
    # decode performance.  The specific value is not tuned; it just needs
    # to be large enough to force inlining of those functions.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${TARGET} PRIVATE
            "SHELL:-Xclang -mllvm" "SHELL:-Xclang -inline-threshold=10000"
        )
    endif()

    # GCC vectorizes little at -O2. Only the encoder's own files ask for more:
    # its analysis loops gain from it, while vectorizing pcm_packing.cpp made
    # 16-bit decoding 2% slower on x86-64.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        set_source_files_properties(
            ${SOURCE_DIR}/src/flac_encoder.cpp
            ${SOURCE_DIR}/src/lpc_analysis.cpp
            ${SOURCE_DIR}/src/rice_partitions.cpp
            ${SOURCE_DIR}/src/subframe_coding.cpp
            PROPERTIES COMPILE_OPTIONS "-ftree-vectorize;-fvect-cost-model=dynamic"
        )
    endif()

    # C++ standard
    target_compile_features(${TARGET} PUBLIC cxx_std_14)

    message(STATUS "microFLAC: Building for host platform")
endfunction()
