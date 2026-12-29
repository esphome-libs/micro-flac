# cmake/sources.cmake
# Source file definitions for microFLAC

if(__flac_sources_defined)
    return()
endif()
set(__flac_sources_defined TRUE)

function(flac_get_sources SOURCE_DIR)
    set(FLAC_SOURCES
        # Shared by the decoder and encoder
        ${SOURCE_DIR}/src/crc.cpp
        ${SOURCE_DIR}/src/frame_header.cpp
        ${SOURCE_DIR}/src/pcm_packing.cpp
        # Decoder
        ${SOURCE_DIR}/src/flac_decoder.cpp
        ${SOURCE_DIR}/src/decorrelation.cpp
        ${SOURCE_DIR}/src/first_frame_search.cpp
        ${SOURCE_DIR}/src/lpc.cpp
        ${SOURCE_DIR}/src/metadata.cpp
        ${SOURCE_DIR}/src/ogg_reader.cpp
        ${SOURCE_DIR}/src/subframe_decoder.cpp
        # Encoder
        ${SOURCE_DIR}/src/flac_encoder.cpp
        ${SOURCE_DIR}/src/lpc_analysis.cpp
        ${SOURCE_DIR}/src/rice_partitions.cpp
        ${SOURCE_DIR}/src/subframe_coding.cpp
        # The encoder's x86-64 AVX2 kernels, empty on other processors
        ${SOURCE_DIR}/src/x86/fixed_predictor_avx2.cpp
        ${SOURCE_DIR}/src/x86/lpc_analysis_avx2.cpp
        ${SOURCE_DIR}/src/x86/pcm_packing_avx2.cpp
        PARENT_SCOPE
    )

    # Ogg demuxer sources (built directly for ESP-IDF)
    set(FLAC_OGG_SOURCES
        ${SOURCE_DIR}/lib/micro-ogg-demuxer/src/ogg_demuxer.cpp
        PARENT_SCOPE
    )

    # Xtensa assembly sources (ESP-IDF only)
    set(FLAC_XTENSA_SOURCES
        ${SOURCE_DIR}/src/xtensa/lpc_mac16_xtensa.S
        PARENT_SCOPE
    )

    # Xtensa PIE assembly sources (ESP-IDF only: ESP32-S3)
    set(FLAC_XTENSA_PIE_SOURCES
        ${SOURCE_DIR}/src/xtensa/fixed_predictor_pie_xtensa.S
        ${SOURCE_DIR}/src/xtensa/lpc_analysis_pie_xtensa.S
        ${SOURCE_DIR}/src/xtensa/rice_coding_pie_xtensa.S
        PARENT_SCOPE
    )

    # RISC-V PIE (Xespv) assembly sources (ESP-IDF only: ESP32-P4)
    set(FLAC_RISCV_PIE_SOURCES
        ${SOURCE_DIR}/src/riscv/fixed_predictor_pie.S
        ${SOURCE_DIR}/src/riscv/lpc_analysis_pie.S
        ${SOURCE_DIR}/src/riscv/pcm_unpacking_pie.S
        ${SOURCE_DIR}/src/riscv/rice_coding_pie.S
        PARENT_SCOPE
    )
endfunction()
