idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    REQUIRES micro-flac esp_timer
)

# The 24-bit clip is opt-in (idf.py -DBENCHMARK_INCLUDE_24BIT=ON): it needs the 16 MB partition table
if(BENCHMARK_INCLUDE_24BIT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BENCHMARK_INCLUDE_24BIT)
endif()
