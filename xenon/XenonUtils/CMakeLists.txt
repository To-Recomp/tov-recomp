project("XenonUtils")

add_library(XenonUtils
    "disasm.cpp"
    "image.cpp"
    "pe_image.cpp"
    "memory_mapped_file.cpp"
)

target_compile_definitions(XenonUtils
    PRIVATE
        NOMINMAX
)

target_include_directories(XenonUtils
    PUBLIC
        .
)

target_link_libraries(XenonUtils
    PUBLIC
        disasm
        simde
)
