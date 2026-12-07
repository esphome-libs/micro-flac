# The 16-bit clip is decode_benchmark's, linked into flash as _binary_clip_16bit_flac_start/_end
idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    REQUIRES micro-flac esp_timer
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../src"
    EMBED_FILES "../../decode_benchmark/main/clip_16bit.flac"
)
