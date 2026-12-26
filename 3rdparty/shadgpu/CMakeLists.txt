# SPDX-License-Identifier: GPL-2.0-or-later
#
# shadGPU: shadPS4's video core (Liverpool command processor, Vulkan renderer, texture and buffer
# caches), GnmDriver and VideoOut, adapted to the PS4Recomp runtime (see docs/shadgpu-port.md).
# It uses 3rdparty/gcn-recompiler's shader recompiler and is linked next to it.
#
# SHADGPU_DEPS_DIR names a directory with the third-party sources it builds against:
#   ext-boost, VulkanMemoryAllocator, Vulkan-Headers, robin-map, magic_enum, xxHash, miniz, abseil-cpp, half, stb
# (scripts/fetch-shadgpu-deps.sh creates it).
cmake_minimum_required(VERSION 3.24)
project(shadgpu LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(SHADGPU_DEPS_DIR "" CACHE PATH "Third-party sources (see above)")
set(GCN_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../gcn-recompiler)
set(D ${SHADGPU_DEPS_DIR})

find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

# Host shaders -> headers, as upstream's video_core/host_shaders/CMakeLists.txt does.
set(SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/video_core/host_shaders)
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/video_core/host_shaders)
set(SHADER_HEADERS "")
function(add_host_shader FILENAME SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -o ${OUT} --vn ${SYMBOL} ${DEFINES} ${SHADER_SRC}/${FILENAME}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${SHADER_SRC}/${FILENAME} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()
add_host_shader(color_to_ms_depth.frag color_to_ms_depth_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_msaa_frag SRC_MSAA=1)
add_host_shader(fault_buffer_process.comp fault_buffer_process_comp)
add_host_shader(fs_tri.vert fs_tri_vert)
add_host_shader(fsr.comp fsr_easu_comp SAMPLE_EASU=1)
add_host_shader(fsr.comp fsr_rcas_comp SAMPLE_RCAS=1)
add_host_shader(post_process.frag post_process_frag)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
add_custom_target(shadgpu_host_shaders DEPENDS ${SHADER_HEADERS})

file(GLOB_RECURSE VIDEO_CORE CONFIGURE_DEPENDS src/video_core/*.cpp)
list(FILTER VIDEO_CORE EXCLUDE REGEX "renderdoc\\.cpp$")
file(GLOB COMMON CONFIGURE_DEPENDS src/common/*.cpp)
list(FILTER COMMON EXCLUDE REGEX "(assert|decoder|path_util|thread|discord_rpc_handler|key_manager|memory_patcher|ntapi|stb)\\.cpp$")
file(GLOB SHIM CONFIGURE_DEPENDS shim/*.cpp shim/*/*.cpp shim/*/*/*.cpp)
add_library(shadgpu STATIC ${VIDEO_CORE} ${COMMON} ${SHIM}
    src/common/logging/classes.cpp
    src/core/libraries/gnmdriver/gnmdriver.cpp
    src/core/libraries/videoout/driver.cpp src/core/libraries/videoout/video_out.cpp)
add_dependencies(shadgpu shadgpu_host_shaders)

# Third-party code built into the library: abseil's hash containers, miniz (pipeline cache zip),
# xxHash. fmt, sirit and the shader recompiler come from the gcn-recompiler archive.
set(ABSL_PROPAGATE_CXX_STD ON)
set(ABSL_BUILD_TESTING OFF)
add_subdirectory(${D}/abseil-cpp ${CMAKE_CURRENT_BINARY_DIR}/abseil EXCLUDE_FROM_ALL)
target_link_libraries(shadgpu PUBLIC absl::flat_hash_map absl::flat_hash_set absl::btree)
target_sources(shadgpu PRIVATE ${D}/miniz/miniz.c ${D}/miniz/miniz_zip.c ${D}/miniz/miniz_tdef.c
    ${D}/miniz/miniz_tinfl.c ${D}/xxHash/xxhash.c)
target_include_directories(shadgpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../../pkg/runtime/modules/libSceGnmDriver shim src ${SHADER_INCLUDE}
    ${GCN_DIR}/src ${GCN_DIR}/include ${GCN_DIR}/externals/sirit/include
    ${GCN_DIR}/externals/sirit/externals/SPIRV-Headers/include
    ${D}/ext-boost ${GCN_DIR}/externals/magic_enum/include
    ${GCN_DIR}/externals/fmt/include ${D}/VulkanMemoryAllocator/include ${D}/Vulkan-Headers/include
    ${D}/robin-map/include ${D}/magic_enum/include ${D}/xxHash ${D}/miniz ${D}/abseil-cpp ${D}/stb ${D}/half/include)
target_compile_definitions(shadgpu PUBLIC BOOST_ASIO_STANDALONE)
# The translator's compat shim defines Common::FS::GetUserPath with a different return type; the
# library's own is renamed so the two do not collide at link time.
target_compile_definitions(shadgpu PRIVATE GetUserPath=ShadgpuGetUserPath)
# std::jthread and std::stop_token are experimental in the NDK's libc++.
target_compile_options(shadgpu PRIVATE -fexperimental-library -Wno-deprecated-declarations -Wno-missing-field-initializers)
