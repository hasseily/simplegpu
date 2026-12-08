cmake_minimum_required(VERSION 3.24)
project(simplegpu LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# Vulkan headers only (type and constant declarations for talking to the
# driver). No SDK and no import library: vulkan-1.dll is loaded at run time.
FetchContent_Declare(vulkan_headers
    URL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-1.4.341.0.zip
    SOURCE_SUBDIR _headers_only)
FetchContent_MakeAvailable(vulkan_headers)

# Slang shader compiler: C-style shaders with real pointers, compiled to SPIR-V.
# Uses slangc from PATH if there is one, otherwise downloads a release build.
find_program(SLANGC slangc)
if(NOT SLANGC)
    FetchContent_Declare(slang
        URL https://github.com/shader-slang/slang/releases/download/v2026.23.1/slang-2026.23.1-windows-x86_64.zip
        SOURCE_SUBDIR _binaries_only)
    FetchContent_MakeAvailable(slang)
    set(SLANGC ${slang_SOURCE_DIR}/bin/slangc.exe)
endif()

add_executable(simplegpu WIN32
    src/main.cpp
    src/simplegpu_vulkan.cpp
    src/simplegpu.h
    src/scene.h
    src/scene.slang)
set_source_files_properties(src/scene.slang PROPERTIES HEADER_FILE_ONLY TRUE)
target_include_directories(simplegpu PRIVATE ${vulkan_headers_SOURCE_DIR}/include)
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT simplegpu)

# One shader source, two entry points, two SPIR-V files next to the executable.
function(compile_shader entry stage output)
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${output}
        COMMAND ${SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/src/scene.slang
                -target spirv -profile spirv_1_5 -entry ${entry} -stage ${stage}
                -matrix-layout-row-major -fvk-use-c-layout
                -o ${CMAKE_CURRENT_BINARY_DIR}/${output}
        DEPENDS src/scene.slang src/scene.h
        VERBATIM
        COMMENT "Compiling ${entry} to ${output}")
endfunction()
compile_shader(vertexMain vertex scene.vertex.spv)
compile_shader(pixelMain fragment scene.pixel.spv)
add_custom_target(shaders DEPENDS
    ${CMAKE_CURRENT_BINARY_DIR}/scene.vertex.spv
    ${CMAKE_CURRENT_BINARY_DIR}/scene.pixel.spv)
add_dependencies(simplegpu shaders)
add_custom_command(TARGET simplegpu POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_CURRENT_BINARY_DIR}/scene.vertex.spv
            ${CMAKE_CURRENT_BINARY_DIR}/scene.pixel.spv
            $<TARGET_FILE_DIR:simplegpu>)
