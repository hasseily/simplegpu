cmake_minimum_required(VERSION 3.24)
project(simplegpu VERSION 0.1.1 LANGUAGES CXX)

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

# Link the C++ runtime statically so the exe needs no redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# One shader source, two entry points. Each is compiled to SPIR-V and then
# turned into a C array that main.cpp includes, so the exe is self-contained.
function(compile_shader entry stage name)
    set(spv ${CMAKE_CURRENT_BINARY_DIR}/shaders/${name}.spv)
    add_custom_command(
        OUTPUT ${spv}.h
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/shaders
        COMMAND ${SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/src/scene.slang
                -target spirv -profile spirv_1_5 -entry ${entry} -stage ${stage}
                -matrix-layout-row-major -fvk-use-c-layout
                -o ${spv}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${spv} -DOUTPUT=${spv}.h -DNAME=${name}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS src/scene.slang src/scene.h cmake/embed.cmake
        VERBATIM
        COMMENT "Compiling ${entry} to ${name}.spv.h")
endfunction()
compile_shader(vertexMain vertex scene_vertex)
compile_shader(pixelMain fragment scene_pixel)

add_executable(simplegpu WIN32
    src/main.cpp
    src/simplegpu_vulkan.cpp
    src/simplegpu.h
    src/scene.h
    src/scene.slang
    ${CMAKE_CURRENT_BINARY_DIR}/shaders/scene_vertex.spv.h
    ${CMAKE_CURRENT_BINARY_DIR}/shaders/scene_pixel.spv.h)
set_source_files_properties(src/scene.slang PROPERTIES HEADER_FILE_ONLY TRUE)
target_include_directories(simplegpu PRIVATE
    ${vulkan_headers_SOURCE_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}/shaders)
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT simplegpu)
