idf_component_register(
    SRCS "main.cpp" "pie_clobber.S"
    INCLUDE_DIRS "."
    REQUIRES micro-flac esp_hw_support
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../src"
)
