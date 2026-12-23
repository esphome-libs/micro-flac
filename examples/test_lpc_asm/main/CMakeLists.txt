# The host test of the windowed Rice loop, which runs its Xtensa instructions only here
set(RICE_WINDOW_TEST "${CMAKE_CURRENT_LIST_DIR}/../../../tests/regression/test_rice_window.cpp")

idf_component_register(
    SRCS "main.cpp" "${RICE_WINDOW_TEST}"
    INCLUDE_DIRS "."
    REQUIRES micro-flac
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../src"
)

set_source_files_properties("${RICE_WINDOW_TEST}" PROPERTIES
    COMPILE_DEFINITIONS "main=test_rice_window"
)
