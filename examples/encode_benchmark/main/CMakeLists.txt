# The 16-bit clip is decode_benchmark's (test_audio_flac.h declares it, test_audio_flac.cpp holds it)
idf_component_register(
    SRCS "main.cpp" "../../decode_benchmark/main/test_audio_flac.cpp"
    INCLUDE_DIRS "." "../../decode_benchmark/main"
    REQUIRES micro-flac esp_timer
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../src"
)
