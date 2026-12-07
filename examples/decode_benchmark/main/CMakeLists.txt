# EMBED_FILES links each clip into flash as _binary_<name>_flac_start/_end.
# The 24-bit clip is opt-in (idf.py -DBENCHMARK_INCLUDE_24BIT=ON): it needs the 16 MB partition table
set(clips "clip_16bit.flac")
if(BENCHMARK_INCLUDE_24BIT)
    list(APPEND clips "clip_24bit.flac")
endif()

idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    REQUIRES micro-flac esp_timer
    EMBED_FILES ${clips}
)

if(BENCHMARK_INCLUDE_24BIT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BENCHMARK_INCLUDE_24BIT)
endif()
