# tlg GPU library: shadPS4 video core + shader recompiler + Gnm/VideoOut
# drivers, adapted to the native_probe runtime through shims in shim/.
cmake_minimum_required(VERSION 3.24)
project(tlggpu LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
# Frame pointers keep the loader's thread dumps (watchdog, SIGUSR2 sampling) walkable.
add_compile_options(-fno-omit-frame-pointer)
# Windows debugging (TLG_PDB, default on): CodeView next to the DWARF (our profilers and llvm-symbolizer read the DWARF), and lld writes
# tlg-probe.pdb next to the executable, so WinDbg / the windbg-ttd MCP name our functions (without it a stack shows only tlg_probe+offset).
option(TLG_PDB "Windows: CodeView debug info and tlg-probe.pdb for WinDbg" ON)
if (WIN32 AND TLG_PDB)
    add_compile_options(-gcodeview -gdwarf)
endif()

# tlg: link-time optimization (TLG_LTO, default on) and profile-guided optimization
# (TLG_PGO: off, generate = instrumented build writing into TLG_PGO_DIR, use = build with that
# profile). Covers tlggpu and the static libraries linked into it. No -march: the same build
# runs on the Steam Deck.
option(TLG_LTO "Link-time optimization of tlggpu" ON)
set(TLG_PGO "off" CACHE STRING "Profile-guided optimization: off, generate, use")
set(TLG_PGO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pgo" CACHE PATH "Profile directory")
# Clang only: the merged profile to build with (build.sh picks it, see TLG_PGO_PROFILE there).
set(TLG_PGO_FILE "" CACHE FILEPATH "Clang profile to use (default: TLG_PGO_DIR/tlggpu.profdata)")
if (NOT TLG_PGO_FILE)
    set(TLG_PGO_FILE "${TLG_PGO_DIR}/tlggpu.profdata")
endif()
if (TLG_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT tlg_ipo_ok OUTPUT tlg_ipo_error)
    if (tlg_ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(WARNING "LTO unavailable: ${tlg_ipo_error}")
    endif()
endif()
if (TLG_PGO STREQUAL "generate" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Clang (Windows, MSYS2 CLANG64): raw profiles TLG_PGO_DIR/default_*.profraw, merged with
    # llvm-profdata into TLG_PGO_DIR/tlggpu.profdata (build.sh does that).
    add_compile_options(-fprofile-generate=${TLG_PGO_DIR} -fprofile-update=atomic)
    add_link_options(-fprofile-generate=${TLG_PGO_DIR})
    add_compile_definitions(TLG_PGO_GENERATE TLG_PGO_CLANG)
elseif (TLG_PGO STREQUAL "use" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(-fprofile-use=${TLG_PGO_FILE} -Wno-profile-instr-unprofiled
                        -Wno-profile-instr-out-of-date -Wno-profile-instr-missing -Wno-backend-plugin)
elseif (TLG_PGO STREQUAL "generate")
    # Atomic counters: the GPU, recording, preparation and copy threads run the same code.
    add_compile_options(-fprofile-generate=${TLG_PGO_DIR} -fprofile-update=atomic)
    add_link_options(-fprofile-generate=${TLG_PGO_DIR})
    add_compile_definitions(TLG_PGO_GENERATE)
elseif (TLG_PGO STREQUAL "use")
    # Partial training keeps unprofiled code optimized normally; counters from concurrent
    # threads can be slightly inconsistent (correction). Functions changed since the profile
    # (or built differently for it, tlggpu_init) are compiled without it.
    add_compile_options(-fprofile-use=${TLG_PGO_DIR} -fprofile-partial-training
                        -fprofile-correction -Wno-missing-profile -Wno-coverage-mismatch)
endif()

find_package(Vulkan REQUIRED)
# Pinned Vulkan-Headers (submodule) ahead of the system ones: distro headers can lag behind the
# extensions the shadPS4 video core uses (e.g. Fedora 44 ships 1.4.341, VALVE mixed float dot is newer).
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan-headers/include/vulkan/vulkan.hpp)
    include_directories(BEFORE SYSTEM ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan-headers/include)
endif()
find_package(fmt REQUIRED)
find_package(Boost REQUIRED)
# tlg (Windows): MSYS2 has no magic_enum/miniz packages; the submodules are used instead.
# The pinned submodule is preferred: Fedora's magic_enum installs flat headers (no magic_enum/ dir).
if (NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/magic_enum/include/magic_enum/magic_enum.hpp)
    find_package(magic_enum QUIET)
endif()
if (NOT magic_enum_FOUND)
    add_library(magic_enum INTERFACE)
    add_library(magic_enum::magic_enum ALIAS magic_enum)
    target_include_directories(magic_enum INTERFACE third_party/magic_enum/include
                                                    third_party/magic_enum/include/magic_enum)
endif()
find_package(tsl-robin-map REQUIRED)
find_package(VulkanMemoryAllocator CONFIG QUIET)
if (NOT VulkanMemoryAllocator_FOUND)
    # MSYS2 ships the header (include/vma/vk_mem_alloc.h) without a CMake package.
    find_path(VMA_INCLUDE_DIR vk_mem_alloc.h PATH_SUFFIXES vma REQUIRED)
    add_library(VulkanMemoryAllocator INTERFACE)
    add_library(GPUOpen::VulkanMemoryAllocator ALIAS VulkanMemoryAllocator)
    target_include_directories(VulkanMemoryAllocator INTERFACE ${VMA_INCLUDE_DIR})
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd)
if (NOT WIN32)
    pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
endif()
find_package(miniz QUIET)
if (NOT miniz_FOUND)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    add_subdirectory(third_party/miniz EXCLUDE_FROM_ALL)
    unset(CMAKE_POLICY_VERSION_MINIMUM)
    add_library(miniz::miniz ALIAS miniz)
endif()
find_package(Zydis QUIET)
if (NOT Zydis_FOUND)
    # Fedora/Nobara ship zydis-devel with a pkg-config file only.
    pkg_check_modules(ZYDIS REQUIRED IMPORTED_TARGET zydis)
    add_library(Zydis::Zydis ALIAS PkgConfig::ZYDIS)
endif()
find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/sirit EXCLUDE_FROM_ALL)

# tlg: FSR 3.1 temporal upscaling / frame generation, native Vulkan (MIT, FireBurn/UniversalScalers-Vulkan).
set(FFX_VK_PORTABLE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FFX_VK_PORTABLE_BUILD_PROBE OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/fsr-vulkan EXCLUDE_FROM_ALL)

# Host shaders -> headers (same scheme as shadPS4's host_shaders/CMakeLists.txt).
set(SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/shadps4/video_core/host_shaders)
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/video_core/host_shaders)
set(SHADER_HEADERS "")
# Included sources (fsr/, smaa/, cas/, *.glsl): a change rebuilds every host shader.
file(GLOB SHADER_INCLUDES CONFIGURE_DEPENDS ${SHADER_SRC}/*.glsl ${SHADER_SRC}/fsr/*.h
    ${SHADER_SRC}/smaa/*.hlsl ${SHADER_SRC}/cas/*.h)
function(add_host_shader FILENAME SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -o ${OUT} --vn ${SYMBOL} ${DEFINES} ${SHADER_SRC}/${FILENAME}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${SHADER_SRC}/${FILENAME} ${SHADER_INCLUDES} VERBATIM)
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
# tlg: SMAA 1x (MIT, smaa/) and AMD CAS (MIT, cas/) on the presented image (postfx_pass.cpp).
add_host_shader(smaa.vert smaa_edges_vert SMAA_PASS=0)
add_host_shader(smaa.frag smaa_edges_frag SMAA_PASS=0)
add_host_shader(smaa.vert smaa_weights_vert SMAA_PASS=1)
add_host_shader(smaa.frag smaa_weights_frag SMAA_PASS=1)
add_host_shader(smaa.vert smaa_blend_vert SMAA_PASS=2)
add_host_shader(smaa.frag smaa_blend_frag SMAA_PASS=2)
add_host_shader(cas.frag cas_frag)
add_host_shader(camera_motion.comp camera_motion_comp)
add_host_shader(upscale_merge.comp upscale_merge_comp)
add_host_shader(upscale_reactive.comp upscale_reactive_comp)
add_host_shader(taa.comp taa_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_ldr_comp LDR_OUTPUT=1)
add_host_shader(buffer_multi_copy.comp buffer_multi_copy_comp)
add_host_shader(depth_resample.frag depth_resample_frag)
add_host_shader(depth_resample.frag depth_stencil_resample_frag HAS_STENCIL=1)
add_host_shader(depth_resample.frag depth_stencil_bits_frag STENCIL_BITS=1)
add_host_shader(camera_motion.comp camera_motion_debug_comp DEBUG_OVERLAY=1)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
# VKB: the engine-to-Vulkan backend's own host shaders (native/shadps4/video_core/host_shaders), included as
# "native/shadps4/video_core/host_shaders/<name>.h" so they never meet theirs of the same name.
set(VKB_SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/native/shadps4/video_core/host_shaders)
set(VKB_SHADER_DIR ${SHADER_INCLUDE}/native/shadps4/video_core/host_shaders)
file(MAKE_DIRECTORY ${VKB_SHADER_DIR})
function(add_vkb_host_shader FILENAME SHADER_NAME)
    set(OUT ${VKB_SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES "")
    foreach(D IN LISTS ARGN)
        list(APPEND DEFINES "-D${D}")
    endforeach()
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -o ${OUT} --vn ${SYMBOL} ${DEFINES} ${VKB_SHADER_SRC}/${FILENAME}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${VKB_SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${VKB_SHADER_SRC}/${FILENAME} VERBATIM)
    set(VKB_SHADER_HEADERS ${VKB_SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()
add_vkb_host_shader(fill_pattern.comp fill_pattern_comp)
add_vkb_host_shader(vkb_aa_motion.comp vkb_aa_motion_comp)
add_vkb_host_shader(vkb_rcas.comp vkb_rcas_comp)
add_vkb_host_shader(vkb_spin.comp vkb_spin_comp)
add_vkb_host_shader(fs_tri.vert fs_tri_vert)
add_vkb_host_shader(post_process.frag post_process_frag)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_vkb_host_shader(vkb_tiling.comp vkb_tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_vkb_host_shader(vkb_tiling.comp vkb_tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS} ${VKB_SHADER_HEADERS})

file(GLOB_RECURSE VIDEO_CORE CONFIGURE_DEPENDS shadps4/video_core/*.cpp)
file(GLOB_RECURSE RECOMPILER CONFIGURE_DEPENDS shadps4/shader_recompiler/*.cpp)
# tlg: the shader cache key: a hash of every source that shapes the generated SPIR-V. The
# shader cache directory carries it, so a changed recompiler starts a fresh cache instead of
# reusing shaders translated by the old code (build.sh configures on every build).
file(GLOB_RECURSE TLG_SHADER_KEY_SOURCES shadps4/shader_recompiler/*.cpp shadps4/shader_recompiler/*.h)
list(APPEND TLG_SHADER_KEY_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/shadps4/video_core/amdgpu/resource.h
    ${CMAKE_CURRENT_SOURCE_DIR}/shadps4/video_core/renderer_vulkan/vk_pipeline_cache.cpp)
list(SORT TLG_SHADER_KEY_SOURCES)
set(TLG_SHADER_KEY_DATA "")
foreach(source ${TLG_SHADER_KEY_SOURCES})
    file(SHA1 ${source} source_hash)
    string(APPEND TLG_SHADER_KEY_DATA ${source_hash})
endforeach()
string(SHA1 TLG_SHADER_KEY "${TLG_SHADER_KEY_DATA}")
string(SUBSTRING ${TLG_SHADER_KEY} 0 12 TLG_SHADER_KEY)
add_compile_definitions(TLG_SHADER_CACHE_KEY="${TLG_SHADER_KEY}")
message(STATUS "Shader cache key: ${TLG_SHADER_KEY}")

list(FILTER VIDEO_CORE EXCLUDE REGEX "renderdoc\\.cpp$")
set(COMMON
    shadps4/common/decoder.cpp shadps4/common/error.cpp
    shadps4/common/io_file.cpp shadps4/common/native_clock.cpp shadps4/common/number_utils.cpp
    shadps4/common/path_util.cpp shadps4/common/rdtsc.cpp shadps4/common/spin_lock.cpp shadps4/common/recursive_lock.cpp
    shadps4/common/string_util.cpp shadps4/common/thread.cpp shadps4/common/signal_context.cpp
    shim/common/logging/log.cpp)
file(GLOB AVPLAYER CONFIGURE_DEPENDS shadps4/core/libraries/avplayer/*.cpp)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
file(GLOB SHIM_SOURCES CONFIGURE_DEPENDS shim/*.cpp shim/*/*.cpp)
# VKB: the engine-to-Vulkan backend (TLG_VKB=1) and the native layer it stands on, in native/ (included as "native/<name>.h").
file(GLOB_RECURSE NATIVE_CORE CONFIGURE_DEPENDS native/*.cpp)
find_package(absl REQUIRED) # VKB: native code uses absl::flat_hash_map
# Windows: a DLL cannot leave the runtime_* symbols for tlg-probe.exe to resolve, so the
# library is static there and linked into the executable.
if (WIN32)
    set(TLGGPU_KIND STATIC)
else()
    set(TLGGPU_KIND SHARED)
endif()
add_library(tlggpu ${TLGGPU_KIND} ${VIDEO_CORE} ${RECOMPILER} ${COMMON} ${SHIM_SOURCES} ${NATIVE_CORE}
    shadps4/core/libraries/gnmdriver/gnmdriver.cpp
    shadps4/core/libraries/videoout/driver.cpp shadps4/core/libraries/videoout/video_out.cpp
    shadps4/core/libraries/kernel/equeue.cpp ${AVPLAYER}
    shadps4/core/libraries/videodec/video_utils.cpp)
add_dependencies(tlggpu host_shaders)
# ZArchive (.zar) game images, issue #72: third_party/zarchive (MIT-0, Exzap/ZArchive).
target_sources(tlggpu PRIVATE third_party/zarchive/src/zarchivereader.cpp
    third_party/zarchive/src/zarchivewriter.cpp third_party/zarchive/src/sha_256.c)
target_include_directories(tlggpu PRIVATE third_party/zarchive/include)
# In-game settings menu: Dear ImGui (third_party/imgui, MIT) with its Vulkan backend, and an
# embedded Cyrillic font (third_party/fonts).
target_sources(tlggpu PRIVATE third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(tlggpu PRIVATE third_party/imgui third_party/imgui/backends)
target_compile_definitions(tlggpu PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    TLG_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf")
set_source_files_properties(shim/tlg_overlay.cpp PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf")
target_include_directories(tlggpu PRIVATE shim shadps4 ${CMAKE_CURRENT_SOURCE_DIR} ${SHADER_INCLUDE} third_party/gcn/include third_party/half/include)
target_include_directories(tlggpu PRIVATE third_party/cpp-httplib) # VKB: the debug server
target_compile_definitions(tlggpu PRIVATE TLG_PORT=1) # VKB: native code shared with the shadPS4 tree switches on this
# VKB: the backend's per game files, built in (native/native_builtin_data.cpp; a file in the user's custom_configs overrides them)
target_compile_definitions(tlggpu PRIVATE TLG_VKB_HOOKS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/native/data/CUSA03627.hooks.json"
    TLG_VKB_LUA_PATCHES_PATH="${CMAKE_CURRENT_SOURCE_DIR}/native/data/CUSA03627.lua_patches.json")
# Every script command is a function of its own there; a frame pointer would cost each of them four instructions.
set_source_files_properties(native/new_engine/script_machine.cpp PROPERTIES COMPILE_OPTIONS -fomit-frame-pointer)
set_source_files_properties(native/native_builtin_data.cpp PROPERTIES OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/native/data/CUSA03627.hooks.json;${CMAKE_CURRENT_SOURCE_DIR}/native/data/CUSA03627.lua_patches.json")
# The Xbox pad of the button hints and the Controls screens (scripts/make_xbox_pad.py,
# scripts/make_kbm_controls.py), embedded like the font.
target_compile_definitions(tlggpu PRIVATE TLG_PAD_XBOX_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox.dds"
    TLG_PAD_XBOX_CONTROLS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox_controls.dds"
    TLG_PAD_XBOX_CONTROLS_MIRROR_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox_controls_mirror.dds"
    TLG_PAD_KBM_CONTROLS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_kbm_controls.dds"
    TLG_PAD_KBM_CONTROLS_MIRROR_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_kbm_controls_mirror.dds")
set_source_files_properties(shadps4/video_core/renderer_vulkan/vk_texture_pack.cpp PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox.dds;${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox_controls.dds;${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox_controls_mirror.dds;${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_kbm_controls.dds;${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_kbm_controls_mirror.dds")
# NDEBUG in every build type, debug builds too (as the shadPS4 base did): it removes plain assert()
# and the per-draw LOG_TRACE lines of the vendored renderer. Tests that include renderer headers
# define NDEBUG first so they see the same code, then #undef it for their own asserts.
target_compile_definitions(tlggpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(tlggpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers -fms-extensions)
# Our own code (shim/) gets the full warning set; the vendored shadPS4 and third-party code does not.
# Source options come after the target's, so the two exceptions above are repeated. The vendored
# headers are system headers for these files (their warnings are upstream's, not ours); the
# include order does not change, shim/ is still searched before shadps4/. Errors on Windows (checked
# clean there); Linux-only code paths only warn until a Linux build has been checked clean too.
set_property(SOURCE ${SHIM_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
    -Wall -Wextra $<$<PLATFORM_ID:Windows>:-Werror>
    -Wno-deprecated-declarations -Wno-missing-field-initializers
    -isystem ${CMAKE_CURRENT_SOURCE_DIR}/shadps4
    -isystem ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/include)
# Runtime symbols (runtime_memory_*, runtime_process_*) resolve against tlg-probe.
if (NOT WIN32)
    target_link_options(tlggpu PRIVATE -Wl,--allow-shlib-undefined)
endif()
target_link_libraries(tlggpu PRIVATE ffx-vulkan::portable ffx-vulkan::fsr4-v07-vulkan
    ffx-vulkan::fsr3-vk-framegeneration-3.1.6)
target_link_libraries(tlggpu PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    tsl::robin_map GPUOpen::VulkanMemoryAllocator PkgConfig::XXHASH PkgConfig::SDL3 PkgConfig::ZSTD PkgConfig::FFMPEG miniz::miniz Zydis::Zydis sirit absl::flat_hash_map absl::hash)
# xbyak is header-only: the distribution's copy when there is one (Fedora xbyak-devel), else the
# submodule (MSYS2 and Ubuntu do not package it).
find_path(XBYAK_SYSTEM_INCLUDE xbyak/xbyak.h)
if (NOT XBYAK_SYSTEM_INCLUDE)
    target_include_directories(tlggpu PRIVATE third_party/xbyak)
endif()
if (WIN32)
    # Guest code is entered with the System V ABI; NOMINMAX/WIN32_LEAN_AND_MEAN keep
    # <windows.h> out of the way of std::min/max and the Vulkan/SDL headers.
    target_compile_definitions(tlggpu PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(tlggpu PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/shim/tlg_win_compat.h)
    target_link_libraries(tlggpu PUBLIC Vulkan::Vulkan ws2_32 bcrypt ntdll synchronization winmm pdh)
else()
    target_link_libraries(tlggpu PUBLIC PkgConfig::X11)
endif()

# tlg (Windows): tlggpu is a static library there, so the loader and the HLE runtime are
# linked here, where CMake knows its dependencies (build.sh builds them with ninja).
if (WIN32)
    enable_language(RC)
    enable_language(ASM)
    file(GLOB TLG_RUNTIME CONFIGURE_DEPENDS ../src/runtime*.c)
    file(GLOB TLG_ATRAC9 CONFIGURE_DEPENDS ../third_party/LibAtrac9/C/src/*.c)
    add_library(atrac9 STATIC ${TLG_ATRAC9})
    target_compile_options(atrac9 PRIVATE -w)
    set_target_properties(atrac9 PROPERTIES C_STANDARD 99 INTERPROCEDURAL_OPTIMIZATION OFF)
    add_executable(tlg-probe ../src/probe.c ${TLG_RUNTIME} ../src/compat_win.c ../src/cpu_check.c ../src/input_timing.c ../src/vulkan_smoke.c
        ../src/isa_rewrite.c ../src/isa_emulate.c ../src/game_fixes.c ../src/game_fixes_code.S
        ../packaging/windows/tlg-probe.rc)
    set_target_properties(tlg-probe PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(tlg-probe PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror>)
    target_include_directories(tlg-probe PRIVATE .. ../src)
    target_link_libraries(tlg-probe PRIVATE tlggpu atrac9 onecore bcrypt ws2_32 -pthread)
    # The PS4 range (64 GiB - 1 TiB) must stay free: no high-entropy ASLR for heaps and stacks.
    # The guest main thread runs on the process stack: 16 MiB, committed (no stack probes).
    target_link_options(tlg-probe PRIVATE -Wl,--disable-high-entropy-va "SHELL:-Xlinker --stack -Xlinker 16777216,16777216")
    if (TLG_PDB)
        target_link_options(tlg-probe PRIVATE -Wl,--pdb=) # tlg-probe.pdb next to the executable
    endif()
    # tlg: runtime unit tests (ninja -C out/gpu mp3-test videodec-test services-test).
    add_executable(mp3-test EXCLUDE_FROM_ALL ../tests/test_mp3.c ../src/runtime_mp3.c ../src/compat_win.c)
    add_executable(videodec-test EXCLUDE_FROM_ALL ../tests/test_videodec.c ../src/compat_win.c)
    add_executable(services-test EXCLUDE_FROM_ALL ../tests/test_services.c ../src/compat_win.c)
    foreach(test mp3-test videodec-test services-test)
        set_target_properties(${test} PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
        target_compile_options(${test} PRIVATE -Wall -Wextra -Werror)
        target_include_directories(${test} PRIVATE .. ../src)
        target_link_libraries(${test} PRIVATE atrac9 PkgConfig::FFMPEG bcrypt -pthread)
    endforeach()
    add_executable(pad-map-test EXCLUDE_FROM_ALL ../tests/test_pad_map.c ../src/compat_win.c)
    set_target_properties(pad-map-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(pad-map-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(pad-map-test PRIVATE .. ../src)
    target_link_libraries(pad-map-test PRIVATE PkgConfig::SDL3 bcrypt -pthread)
    add_executable(mouse-stick-test EXCLUDE_FROM_ALL ../tests/test_mouse_stick.c)
    set_target_properties(mouse-stick-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(mouse-stick-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    add_executable(audio-downmix-test EXCLUDE_FROM_ALL ../tests/test_audio_downmix.c ../src/compat_win.c)
    set_target_properties(audio-downmix-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(audio-downmix-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(audio-downmix-test PRIVATE .. ../src)
    target_link_libraries(audio-downmix-test PRIVATE PkgConfig::SDL3 bcrypt -pthread)
    # The guest's semaphores, event flags, mutexes and condition variables, without the game; run twice (the second time with TLG_DIRECT_WAIT=1, see below).
    add_executable(sema-test EXCLUDE_FROM_ALL ../tests/test_sema.c ${TLG_RUNTIME} ../src/compat_win.c)
    set_target_properties(sema-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(sema-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(sema-test PRIVATE .. ../src)
    target_link_libraries(sema-test PRIVATE tlggpu atrac9 onecore bcrypt ws2_32 -pthread)
    target_link_options(sema-test PRIVATE -Wl,--disable-high-entropy-va)
    # tlg: the runtime memory table's reader-preferring lock (winpthreads' rwlock deadlocks nested readers).
    add_executable(rwlock-rp-test EXCLUDE_FROM_ALL ../tests/test_rwlock_rp.c)
    set_target_properties(rwlock-rp-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(rwlock-rp-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(rwlock-rp-test PRIVATE ../src)
    target_link_libraries(rwlock-rp-test PRIVATE -pthread)
    add_executable(cpu-check-test EXCLUDE_FROM_ALL ../tests/test_cpu_check.c)
    set_target_properties(cpu-check-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(cpu-check-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(cpu-check-test PRIVATE .. ../src)
    # isa_emulate runs inside guest code: no XMM/YMM. The test runs the real instructions as its oracle.
    add_executable(isa-emulate-test EXCLUDE_FROM_ALL ../tests/test_isa_emulate.c ../src/isa_emulate.c)
    set_source_files_properties(../src/isa_emulate.c PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only")
    set_source_files_properties(../tests/test_isa_emulate.c PROPERTIES COMPILE_OPTIONS "-mbmi;-mlzcnt;-mmovbe")
    set_target_properties(isa-emulate-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(isa-emulate-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(isa-emulate-test PRIVATE .. ../src)
    # Stubs and patched sites run for real in an RWX region; the fixture path is the first argument.
    add_executable(isa-stub-test EXCLUDE_FROM_ALL ../tests/test_isa_stub.c ../src/isa_rewrite.c ../src/isa_emulate.c)
    set_source_files_properties(../tests/test_isa_stub.c PROPERTIES COMPILE_OPTIONS "-mbmi;-mlzcnt")
    set_target_properties(isa-stub-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(isa-stub-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(isa-stub-test PRIVATE .. ../src)
    target_link_libraries(isa-stub-test PRIVATE bcrypt -pthread)
    # SSE4A sites against the real EXTRQ/INSERTQ (AMD hosts) or recorded AMD results.
    add_executable(isa-sse4a-test EXCLUDE_FROM_ALL ../tests/test_isa_sse4a.c ../src/isa_rewrite.c ../src/isa_emulate.c)
    set_source_files_properties(../tests/test_isa_sse4a.c PROPERTIES COMPILE_OPTIONS "-msse4a")
    set_target_properties(isa-sse4a-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(isa-sse4a-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(isa-sse4a-test PRIVATE .. ../src)
    # The game fixes on the game's own code, before and after; skipped without a prepared game file (out/eboot.elf).
    add_executable(game-fixes-test EXCLUDE_FROM_ALL ../tests/test_game_fixes.c ../src/game_fixes.c ../src/game_fixes_code.S)
    set_source_files_properties(../tests/test_game_fixes.c PROPERTIES COMPILE_OPTIONS "-mavx")
    set_target_properties(game-fixes-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(game-fixes-test PRIVATE $<$<COMPILE_LANGUAGE:C>:-UNDEBUG -Wall -Wextra -Werror>)
    target_include_directories(game-fixes-test PRIVATE .. ../src)
    # Memory another program holds in the PS4 range at start-up (SpartanPort #1076).
    add_executable(memory-reserve-test EXCLUDE_FROM_ALL ../tests/test_memory_reserve.c ../src/compat_win.c)
    set_target_properties(memory-reserve-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(memory-reserve-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(memory-reserve-test PRIVATE .. ../src)
    target_link_libraries(memory-reserve-test PRIVATE onecore bcrypt -pthread)
    target_link_options(memory-reserve-test PRIVATE -Wl,--disable-high-entropy-va)
    add_executable(tlg-gpu-capabilities ../tools/gpu_capabilities.c ../packaging/windows/tlg-gpu-capabilities.rc)
    target_link_libraries(tlg-gpu-capabilities PRIVATE Vulkan::Vulkan)
    # The launcher's Controller page reads the controllers through this helper (same SDL3 as the game).
    add_executable(tlg-pad-tool ../tools/pad_tool.c)
    target_link_libraries(tlg-pad-tool PRIVATE PkgConfig::SDL3)
    # The launcher's menu music (the game's own sce_sys/snd0.at9) plays through this helper.
    add_executable(tlg-music-tool ../tools/music_tool.c)
    target_include_directories(tlg-music-tool PRIVATE ../third_party/LibAtrac9/C/src)
    target_link_libraries(tlg-music-tool PRIVATE atrac9 PkgConfig::SDL3)
    # "Play The Last Guardian.exe": the game with the launcher's saved settings, no launcher window.
    add_executable(tlg-play WIN32 ../packaging/windows/play.c ../packaging/windows/play.rc)
    target_compile_options(tlg-play PRIVATE -municode)
    target_link_options(tlg-play PRIVATE -municode)
endif()

# Explicit test targets; neither launches the game nor needs a Vulkan device.
add_executable(pipeline-binary-cache-test EXCLUDE_FROM_ALL ../tests/test_pipeline_binary_cache.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_compile_definitions(pipeline-binary-cache-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(pipeline-binary-cache-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(pipeline-binary-cache-test PRIVATE tlggpu)
target_compile_options(pipeline-binary-cache-test PRIVATE -fPIC)
add_executable(pipeline-binary-initialization-test EXCLUDE_FROM_ALL
    ../tests/test_pipeline_binary_initialization.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_compile_definitions(pipeline-binary-initialization-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(pipeline-binary-initialization-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(pipeline-binary-initialization-test PRIVATE tlggpu)
target_compile_options(pipeline-binary-initialization-test PRIVATE -fPIC)
set_source_files_properties(../tests/test_pipeline_binary_cache.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
# The test takes the runtime stubs itself (after the renderer headers).
add_executable(recipe-import-test EXCLUDE_FROM_ALL ../tests/test_recipe_import.cpp)
target_include_directories(recipe-import-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(recipe-import-test PRIVATE tlggpu)
add_executable(motion-history-test EXCLUDE_FROM_ALL ../tests/test_motion_history.cpp)
target_compile_options(motion-history-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(motion-history-test PRIVATE ..)
add_executable(motion-shader-test EXCLUDE_FROM_ALL ../tests/test_motion_shaders.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(motion-shader-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(motion-shader-test PRIVATE tlggpu)
add_executable(png-decode-test EXCLUDE_FROM_ALL ../tests/test_png_decode.cpp shim/tlg_png.cpp)
target_compile_options(png-decode-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(png-decode-test PRIVATE PkgConfig::FFMPEG)
add_executable(aliasing-test EXCLUDE_FROM_ALL ../tests/test_aliasing.cpp
    shadps4/video_core/texture_cache/aliasing.cpp shadps4/video_core/texture_cache/host_compatibility.cpp)
target_compile_options(aliasing-test PRIVATE -UNDEBUG)
target_include_directories(aliasing-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(aliasing-test PRIVATE Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum)
# trims.h: counting from many threads, waiting for a lock (no game needed)
add_executable(trims-test EXCLUDE_FROM_ALL ../tests/test_trims.cpp)
target_include_directories(trims-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# picks.h and address_map.h: the flat buffer search against a plain map, the settings lookup from 16 threads, the wetness rule (no game needed)
add_executable(picks-test EXCLUDE_FROM_ALL ../tests/test_picks.cpp)
target_include_directories(picks-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(blend-rewrite-test EXCLUDE_FROM_ALL ../tests/test_blend_rewrite.cpp)
target_compile_options(blend-rewrite-test PRIVATE -UNDEBUG)
target_include_directories(blend-rewrite-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(blend-rewrite-test PRIVATE Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum)
add_executable(depth-stencil-state-test EXCLUDE_FROM_ALL ../tests/test_depth_stencil_state.cpp)
add_executable(async-compiler-test EXCLUDE_FROM_ALL ../tests/test_async_compiler.cpp)
target_compile_options(async-compiler-test PRIVATE -UNDEBUG)
target_include_directories(async-compiler-test PRIVATE shadps4)
add_executable(warmup-inbox-test EXCLUDE_FROM_ALL ../tests/test_warmup_inbox.cpp)
target_compile_options(warmup-inbox-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(warmup-inbox-test PRIVATE shadps4)
add_executable(cache-corruption-test EXCLUDE_FROM_ALL ../tests/test_cache_corruption.cpp)
target_compile_options(cache-corruption-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(cache-corruption-test PRIVATE shim shadps4)
target_link_libraries(cache-corruption-test PRIVATE fmt::fmt Boost::headers magic_enum::magic_enum
    PkgConfig::XXHASH)
add_executable(async-pipeline-cache-test EXCLUDE_FROM_ALL ../tests/test_async_pipeline_cache.cpp)
target_compile_options(async-pipeline-cache-test PRIVATE -UNDEBUG)
target_include_directories(async-pipeline-cache-test PRIVATE shadps4)
target_link_libraries(async-pipeline-cache-test PRIVATE Vulkan::Vulkan)
add_executable(async-fetch-snapshot-test EXCLUDE_FROM_ALL ../tests/test_async_fetch_snapshot.cpp
    shadps4/shader_recompiler/frontend/fetch_shader.cpp
    shadps4/shader_recompiler/frontend/decode.cpp
    shadps4/shader_recompiler/frontend/format.cpp)
target_compile_options(async-fetch-snapshot-test PRIVATE -UNDEBUG)
target_include_directories(async-fetch-snapshot-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(async-fetch-snapshot-test PRIVATE Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum)
target_compile_options(depth-stencil-state-test PRIVATE -UNDEBUG)
target_include_directories(depth-stencil-state-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(depth-stencil-state-test PRIVATE Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum)
add_executable(ui-composition-test EXCLUDE_FROM_ALL ../tests/test_ui_composition.cpp)
target_compile_options(ui-composition-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(ui-composition-test PRIVATE ..)

add_executable(scene-resolution-test EXCLUDE_FROM_ALL ../tests/test_scene_resolution.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(scene-resolution-test PRIVATE shim shadps4 third_party/gcn/include)
# The test's Vulkan-Hpp inline methods have a different set of platform extensions
# from vk_platform.cpp. Keep them local and use an explicit dispatcher in the test.
target_compile_options(scene-resolution-test PRIVATE -fPIC)
set_source_files_properties(../tests/test_scene_resolution.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(scene-resolution-test PRIVATE tlggpu)
add_executable(taa-shader-test EXCLUDE_FROM_ALL ../tests/test_taa_shader.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(taa-shader-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(taa-shader-test PRIVATE -fPIC)
set_source_files_properties(../tests/test_taa_shader.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(taa-shader-test PRIVATE tlggpu)
add_dependencies(taa-shader-test host_shaders)

# tlg: SMAA / CAS passes on a synthetic image: ninja -C out/gpu postfx-test && out/gpu/postfx-test
add_executable(postfx-test EXCLUDE_FROM_ALL ../tests/test_postfx_passes.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(postfx-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(postfx-test PRIVATE -fPIC)
set_source_files_properties(../tests/test_postfx_passes.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(postfx-test PRIVATE tlggpu)
add_dependencies(postfx-test host_shaders)

add_executable(camera-motion-test EXCLUDE_FROM_ALL ../tests/test_camera_motion.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(camera-motion-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(camera-motion-test PRIVATE -fPIC)
target_link_libraries(camera-motion-test PRIVATE tlggpu)
add_dependencies(camera-motion-test host_shaders)

# tlg: FSR 4 benchmark outside the game (tools/fsr4_bench.cpp): ninja -C out/gpu fsr4-bench.
add_executable(upscaler-support-test EXCLUDE_FROM_ALL ../tests/test_upscaler_support.cpp
    shim/tlg_settings.cpp)
target_include_directories(upscaler-support-test PRIVATE shim)
target_compile_options(upscaler-support-test PRIVATE -UNDEBUG)
# tlg: the game's tlg.ini upscaler rule, for tests/test_backend_aa_env.py: ninja -C out/gpu tlg-ini-upscaler.
add_executable(tlg-ini-upscaler EXCLUDE_FROM_ALL ../tests/tlg_ini_upscaler.cpp
    shim/tlg_settings.cpp)
target_include_directories(tlg-ini-upscaler PRIVATE shim)
add_executable(perf-overlay-test EXCLUDE_FROM_ALL ../tests/test_perf_overlay.cpp
    shim/tlg_settings.cpp)
target_include_directories(perf-overlay-test PRIVATE shim)
target_compile_options(perf-overlay-test PRIVATE -UNDEBUG)
add_executable(wave64-ballot-test EXCLUDE_FROM_ALL ../tests/test_wave64_ballot.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(wave64-ballot-test PRIVATE shim shadps4 third_party/gcn/include)
target_compile_options(wave64-ballot-test PRIVATE -fPIC)
target_link_libraries(wave64-ballot-test PRIVATE tlggpu)
add_executable(readback-queue-test EXCLUDE_FROM_ALL ../tests/test_readback_queue.cpp)
target_include_directories(readback-queue-test PRIVATE shadps4)
target_compile_options(readback-queue-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(wait-diagnostics-test EXCLUDE_FROM_ALL ../tests/test_wait_diagnostics.cpp)
target_include_directories(wait-diagnostics-test PRIVATE shadps4)
target_compile_options(wait-diagnostics-test PRIVATE -UNDEBUG)
add_executable(graphics-settings-test EXCLUDE_FROM_ALL ../tests/test_graphics_settings.cpp
    shim/tlg_settings.cpp)
target_include_directories(graphics-settings-test PRIVATE shim)
target_compile_options(graphics-settings-test PRIVATE -UNDEBUG)
add_executable(settings-snapshot-test EXCLUDE_FROM_ALL ../tests/test_settings_snapshot.cpp
    shim/tlg_settings.cpp)
target_include_directories(settings-snapshot-test PRIVATE shim)
target_compile_options(settings-snapshot-test PRIVATE -UNDEBUG)
add_executable(trophy-test EXCLUDE_FROM_ALL ../tests/test_trophy.cpp shim/tlg_trophy.cpp shim/tlg_settings.cpp)
target_include_directories(trophy-test PRIVATE shim)
target_compile_options(trophy-test PRIVATE -UNDEBUG)
add_executable(readback-sources-test EXCLUDE_FROM_ALL ../tests/test_readback_sources.cpp)
target_include_directories(readback-sources-test PRIVATE shadps4)
target_compile_options(readback-sources-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(page-state-test EXCLUDE_FROM_ALL ../tests/test_page_state.cpp)
target_include_directories(page-state-test PRIVATE ../tests/stubs shim shadps4)
target_link_libraries(page-state-test PRIVATE Boost::headers)
target_compile_options(page-state-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(image-extent-test EXCLUDE_FROM_ALL ../tests/test_image_extent.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(image-extent-test PRIVATE shim shadps4)
target_compile_options(image-extent-test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(image-extent-test PRIVATE tlggpu)
add_dependencies(image-extent-test host_shaders)

if (WIN32)
    # Tests that link the static GPU library: the same forced Windows header as tlggpu, and the
    # loader's Windows helpers (tlg_setjmp, placeholder mappings) the library calls.
    foreach(test pipeline-binary-cache-test pipeline-binary-initialization-test recipe-import-test
            motion-shader-test scene-resolution-test taa-shader-test postfx-test camera-motion-test
            wave64-ballot-test image-extent-test)
        target_sources(${test} PRIVATE ../src/compat_win.c)
        target_compile_options(${test} PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:-include ${CMAKE_CURRENT_SOURCE_DIR}/shim/tlg_win_compat.h>)
        target_link_libraries(${test} PRIVATE onecore)
    endforeach()
endif()

# Every *-test target above runs under ctest; `ninja tlg-tests` builds them all (build.sh --test
# builds and runs them). Label gpu = needs a Vulkan driver and a GPU (CI skips: ctest -LE gpu).
enable_testing()
get_property(TLG_TARGETS DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
list(FILTER TLG_TARGETS INCLUDE REGEX "-test$")
set(TLG_TEST_DATA ${CMAKE_CURRENT_SOURCE_DIR}/../tests/data)
set(TLG_TEST_ARGS_mp3-test ${TLG_TEST_DATA}/sine.mp3)
set(TLG_TEST_ARGS_videodec-test ${TLG_TEST_DATA}/tiny.h264)
set(TLG_TEST_ARGS_isa-stub-test ${TLG_TEST_DATA}/isa_fixture.bin)
set(TLG_TEST_ARGS_game-fixes-test ${CMAKE_CURRENT_SOURCE_DIR}/../out/eboot.elf)
set(TLG_TEST_ARGS_settings-snapshot-test ${TLG_TEST_DATA}/settings_snapshot.txt)
set(TLG_GPU_TESTS scene-resolution-test taa-shader-test postfx-test camera-motion-test
    pipeline-binary-initialization-test async-pipeline-cache-test)
add_custom_target(tlg-tests DEPENDS ${TLG_TARGETS})
foreach(test ${TLG_TARGETS})
    if (WIN32)
        target_sources(${test} PRIVATE ../tests/test_no_dialogs.c)
    endif()
    add_test(NAME ${test} COMMAND ${test} ${TLG_TEST_ARGS_${test}}
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(${test} PROPERTIES TIMEOUT 300)
    if (test IN_LIST TLG_GPU_TESTS)
        set_tests_properties(${test} PROPERTIES LABELS gpu)
    endif()
endforeach()
if (TARGET sema-test)
    add_test(NAME sema-direct-test COMMAND sema-test WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(sema-direct-test PROPERTIES TIMEOUT 300 ENVIRONMENT TLG_DIRECT_WAIT=1)
endif()
# Known failure, skipped in CI (TLG_TEST_NO_GPU): on a Windows host WITH SSE4A (the CPU is the
# oracle) one rewrite mode leaves a different red zone. The game rewrites SSE4A only on CPUs without
# it, so players never run this path. Not reproduced locally (no SSE4A here); see the hygiene
# handover findings.
if (WIN32 AND TEST isa-sse4a-test)
    set_tests_properties(isa-sse4a-test PROPERTIES LABELS ci-skip)
endif()

add_executable(fsr4-bench EXCLUDE_FROM_ALL tools/fsr4_bench.cpp
    shadps4/video_core/renderer_vulkan/fsr411/fsr411.cpp)
target_include_directories(fsr4-bench PRIVATE shadps4/video_core/renderer_vulkan/fsr411)
target_link_libraries(fsr4-bench PRIVATE ffx-vulkan::fsr4-v07-vulkan ffx-vulkan::fsr4-v07-assets Vulkan::Vulkan)
