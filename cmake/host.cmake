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
        -O3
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

        # Clang's SLP vectorizer makes the per-order LPC restoration loops up
        # to 3.6x slower: each prediction then loads whole vectors of samples
        # that were just stored one at a time. The flag must follow -O3, which
        # turns the vectorizer back on; source options come last, while
        # CMAKE_CXX_FLAGS come first.
        set_property(SOURCE ${SOURCE_DIR}/src/lpc.cpp
            APPEND PROPERTY COMPILE_OPTIONS -fno-slp-vectorize)
    endif()

    # C++ standard
    target_compile_features(${TARGET} PUBLIC cxx_std_14)

    message(STATUS "microFLAC: Building for host platform")
endfunction()
