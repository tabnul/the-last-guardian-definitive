# The renderer (../arico), the shader tool with its translator (../tools/shader-build), and the library the game links
# (with them: ../platform, ../ui, ../app).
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
# Clang only: the merged profile to build with.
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
if (NOT TLG_PGO STREQUAL "off" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Clang names file-local functions in the profile after the source file, with its full path. Keep only
    # the file name, or a build in any other folder (CI, another checkout) finds no profile for them.
    add_compile_options("SHELL:-mllvm -static-func-strip-dirname-prefix=99")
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

# Files of the renderer are included with their folder under port/: "arico/<folder>/<name>.h", "platform/<name>.h".
get_filename_component(PORT_DIR .. ABSOLUTE)

# The renderer's own shaders, each a header with the folder of its source in front: "arico/output/shaders/taa_comp.h".
include(cmake/arico_shaders.cmake)
set(SHADER_HEADERS "")
# The picture's way to the screen; SMAA 1x (MIT, smaa/) and AMD CAS (MIT, cas/) are for vkb_postfx.cpp.
set(OUTPUT_SHADERS arico/output/shaders)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} fs_tri.vert fs_tri_vert)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} smaa.vert smaa_edges_vert SMAA_PASS=0)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} smaa.frag smaa_edges_frag SMAA_PASS=0)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} smaa.vert smaa_weights_vert SMAA_PASS=1)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} smaa.frag smaa_weights_frag SMAA_PASS=1)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} smaa.vert smaa_blend_vert SMAA_PASS=2)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} smaa.frag smaa_blend_frag SMAA_PASS=2)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} cas.frag cas_frag)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} taa.comp taa_comp)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} post_process.frag post_process_frag)
add_arico_shader(SHADER_HEADERS ${OUTPUT_SHADERS} vkb_rcas.comp vkb_rcas_comp)
# Untiling and fills, the motion picture for frame generation, and the test delay
set(VK_SHADERS arico/vk/shaders)
add_arico_shader(SHADER_HEADERS ${VK_SHADERS} fill_pattern.comp fill_pattern_comp)
add_arico_shader(SHADER_HEADERS ${VK_SHADERS} vkb_aa_motion.comp vkb_aa_motion_comp)
add_arico_shader(SHADER_HEADERS ${VK_SHADERS} vkb_spin.comp vkb_spin_comp)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_arico_shader(SHADER_HEADERS ${VK_SHADERS} vkb_tiling.comp vkb_tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_arico_shader(SHADER_HEADERS ${VK_SHADERS} vkb_tiling.comp vkb_tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS})

# ../platform: what the renderer and the runtime share ("base/...": number types, log, checks, folders, threads; the event queue).
file(GLOB COMMON CONFIGURE_DEPENDS ../platform/base/*.cpp)
list(APPEND COMMON ../platform/native_content.cpp ../platform/vkb_precise_wait.cpp)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale)
# The window and the settings, the in-game menu, and what ties everything to the loader (../src).
file(GLOB OWN_SOURCES CONFIGURE_DEPENDS ../platform/window/*.cpp ../platform/settings/*.cpp ../ui/*.cpp ../app/*.cpp)
# The Arico Engine, in ../arico (included as "arico/<folder>/<name>.h"; docs/agents/architecture.md says what each folder is for).
# arico/output/ holds the picture's way to the screen: the VMA implementation (the Vulkan-Hpp and VMA settings are arico/vk/vk_common.h), the DLSS and XeSS bridges
# (these with their old inner path, "video_core/renderer_vulkan/..."), and the SMAA/CAS/TAA/FSR 1 shaders (arico/output/shaders).
file(GLOB_RECURSE NATIVE_CORE CONFIGURE_DEPENDS ../arico/*.cpp)
# The shader translator, only in tools/shader-build: its folder, the write-window analysis of a translated program and the build side of the
# store. The game has none of these files.
file(GLOB_RECURSE TRANSLATOR_SOURCES CONFIGURE_DEPENDS ../tools/shader-build/shader_recompiler/*.cpp)
list(APPEND TRANSLATOR_SOURCES ${PORT_DIR}/tools/shader-build/native_vkb_write_window.cpp
    ${PORT_DIR}/tools/shader-build/native_vkb_shader_build.cpp ${PORT_DIR}/tools/shader-build/common/error.cpp
    ${PORT_DIR}/tools/shader-build/common/io_file.cpp ${PORT_DIR}/tools/shader-build/common/decoder.cpp)
# The game and tools/shader-build each hold this key of the translator's sources; the tool refuses a game with another one (a tool left
# from an older build would fill the store with stages of an older translator).
file(GLOB_RECURSE TRANSLATOR_KEY_FILES CONFIGURE_DEPENDS ../tools/shader-build/shader_recompiler/* ../tools/shader-build/common/* ../arico/formats/* ../tools/shader-build/native_vkb_shader_*
    ../arico/vk/native_vkb_shader_* ../arico/device/stage_* ../arico/device/program_options.h ../arico/device/write_window.h
    ../arico/device/vertex_layout.* ../arico/device/table_walk.*
    ../arico/diag/native_vkb_shader_dump.*
    ../tools/shader-build/native_vkb_write_window.*)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TRANSLATOR_KEY_FILES})
set(TRANSLATOR_KEY "")
foreach(file IN LISTS TRANSLATOR_KEY_FILES)
    file(SHA1 ${file} file_key)
    string(APPEND TRANSLATOR_KEY ${file_key})
endforeach()
string(SHA1 TRANSLATOR_KEY "${TRANSLATOR_KEY}")
string(SUBSTRING ${TRANSLATOR_KEY} 0 16 TRANSLATOR_KEY)
set_source_files_properties(../arico/vk/native_vkb_shader_tool.cpp ../tools/shader-build/native_vkb_shader_build.cpp PROPERTIES
    COMPILE_DEFINITIONS "TLG_TRANSLATOR_KEY=\"${TRANSLATOR_KEY}\"")
find_package(absl REQUIRED) # VKB: native code uses absl::flat_hash_map
# Windows: a DLL cannot leave the runtime_* symbols for tlg-probe.exe to resolve, so the
# library is static there and linked into the executable.
if (WIN32)
    set(TLGGPU_KIND STATIC)
else()
    set(TLGGPU_KIND SHARED)
endif()
add_library(tlggpu ${TLGGPU_KIND} ${COMMON} ${OWN_SOURCES} ${NATIVE_CORE}
    ../platform/core/libraries/kernel/equeue.cpp)
add_dependencies(tlggpu host_shaders)
# ZArchive (.zar) game images, issue #72: third_party/zarchive (MIT-0, Exzap/ZArchive).
target_sources(tlggpu PRIVATE third_party/zarchive/src/zarchivereader.cpp
    third_party/zarchive/src/zarchivewriter.cpp third_party/zarchive/src/sha_256.c)
target_include_directories(tlggpu PRIVATE third_party/zarchive/include)
# In-game settings menu: Dear ImGui (third_party/imgui, MIT) with its Vulkan backend, and the
# embedded fonts (third_party/fonts): Liberation Sans (OFL 1.1) for the letters, DejaVu Sans for the signs it lacks.
target_sources(tlggpu PRIVATE third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(tlggpu PRIVATE third_party/imgui third_party/imgui/backends)
target_compile_definitions(tlggpu PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    TLG_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf"
    TLG_MENU_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/LiberationSans-Regular.ttf")
set_source_files_properties(../ui/tlg_overlay.cpp PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf;${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/LiberationSans-Regular.ttf")
target_include_directories(tlggpu PRIVATE ../platform ../tools/shader-build ../arico/output ${CMAKE_CURRENT_SOURCE_DIR} ${PORT_DIR} ${SHADER_INCLUDE})
target_include_directories(tlggpu PRIVATE third_party/cpp-httplib) # VKB: the debug server
target_compile_definitions(tlggpu PRIVATE TLG_PORT=1) # VKB: native code shared with the shadPS4 tree switches on this
# VKB: the backend's data files, built in (arico/binding/native_builtin_data.cpp; a file in the user's custom_configs overrides them)
target_compile_definitions(tlggpu PRIVATE TLG_VKB_HOOKS_PATH="${PORT_DIR}/arico/binding/data/CUSA03627.hooks.json"
    TLG_VKB_LUA_PATCHES_PATH="${PORT_DIR}/arico/binding/data/CUSA03627.lua_patches.json")
# Every script command is a function of its own there; a frame pointer would cost each of them four instructions.
set_source_files_properties(../arico/systems/new_engine/script_machine.cpp PROPERTIES COMPILE_OPTIONS -fomit-frame-pointer)
set_source_files_properties(../arico/binding/native_builtin_data.cpp PROPERTIES OBJECT_DEPENDS
    "${PORT_DIR}/arico/binding/data/CUSA03627.hooks.json;${PORT_DIR}/arico/binding/data/CUSA03627.lua_patches.json")
# The Xbox pad of the button hints and the Controls screens (scripts/make_xbox_pad.py,
# scripts/make_kbm_controls.py), embedded like the font.
target_compile_definitions(tlggpu PRIVATE TLG_PAD_XBOX_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox.dds"
    TLG_PAD_XBOX_CONTROLS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox_controls.dds"
    TLG_PAD_XBOX_CONTROLS_MIRROR_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox_controls_mirror.dds"
    TLG_PAD_KBM_CONTROLS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_kbm_controls.dds"
    TLG_PAD_KBM_CONTROLS_MIRROR_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_kbm_controls_mirror.dds")
set_source_files_properties(../arico/assets/button_pictures.cpp PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox.dds;${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox_controls.dds;${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_xbox_controls_mirror.dds;${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_kbm_controls.dds;${CMAKE_CURRENT_SOURCE_DIR}/assets/pad_kbm_controls_mirror.dds")
# NDEBUG in every build type, debug builds too (as the shadPS4 base did): it removes plain assert()
# and the per-draw LOG_TRACE lines of the vendored renderer. Tests that include renderer headers
# define NDEBUG first so they see the same code, then #undef it for their own asserts.
target_compile_definitions(tlggpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(tlggpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers -fms-extensions)
# These folders of our own code get the full warning set; the vendored third-party code does not.
# Source options come after the target's, so the two exceptions above are repeated. The vendored
# headers are system headers for these files (their warnings are upstream's, not ours); the
# include order does not change. Errors on Windows (checked clean there); Linux-only code paths only warn until a Linux build has been checked clean too.
set_property(SOURCE ${OWN_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
    -Wall -Wextra $<$<PLATFORM_ID:Windows>:-Werror>
    -Wno-deprecated-declarations -Wno-missing-field-initializers
    -isystem ${CMAKE_CURRENT_SOURCE_DIR}/../platform
    -isystem ${PORT_DIR}/arico/output
    -isystem ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/include)
# Runtime symbols (runtime_memory_*, runtime_process_*) resolve against tlg-probe.
if (NOT WIN32)
    target_link_options(tlggpu PRIVATE -Wl,--allow-shlib-undefined)
endif()
target_link_libraries(tlggpu PRIVATE ffx-vulkan::portable ffx-vulkan::fsr4-v07-vulkan)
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
    target_compile_options(tlggpu PRIVATE -include ${PORT_DIR}/platform/window/tlg_win_compat.h)
    target_link_libraries(tlggpu PUBLIC Vulkan::Vulkan ws2_32 bcrypt ntdll synchronization winmm pdh)
else()
    target_link_libraries(tlggpu PUBLIC PkgConfig::X11)
endif()

# tools/shader-build: the shader translator as a program of its own, which fills the shader store from recipes, a shader list or one
# recipe. It stands on tlggpu for everything that is not the translator (the store, the readers, the settings), so what it writes is what
# the game reads; the runtime of the game it does not have is the tests' stand-in.
add_library(tlg-translator OBJECT ${TRANSLATOR_SOURCES})
add_dependencies(tlg-translator host_shaders)
target_include_directories(tlg-translator PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_compile_definitions(tlg-translator PRIVATE $<TARGET_PROPERTY:tlggpu,COMPILE_DEFINITIONS>)
target_compile_options(tlg-translator PRIVATE $<TARGET_PROPERTY:tlggpu,COMPILE_OPTIONS>)
target_link_libraries(tlg-translator PRIVATE tlggpu)
set(TRANSLATOR_OBJECTS $<TARGET_OBJECTS:tlg-translator>)
add_executable(tlg-shader-build ../tools/shader-build/main.cpp ../tests/test_gpu_runtime_stubs.cpp ${TRANSLATOR_OBJECTS})
target_include_directories(tlg-shader-build PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(tlg-shader-build PRIVATE tlggpu)
if (WIN32)
    target_sources(tlg-shader-build PRIVATE ../src/compat_win.c)
    target_compile_options(tlg-shader-build PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-include ${PORT_DIR}/platform/window/tlg_win_compat.h>)
    target_link_libraries(tlg-shader-build PRIVATE onecore)
    # as tlg-probe: the guest addresses it maps recorded memory at stay free, and the translator's stack
    target_link_options(tlg-shader-build PRIVATE -Wl,--disable-high-entropy-va "SHELL:-Xlinker --stack -Xlinker 16777216,16777216")
else()
    target_link_options(tlg-shader-build PRIVATE -rdynamic) # libtlggpu.so finds the stand-ins in the program, as it finds the runtime in tlg-probe
    set_target_properties(tlg-shader-build PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
endif()

# Plays a frame the game recorded (TLG_TRACE_FRAME), without the game: tools/replay/README.md. A developer's tool, not in the packages: ninja -C out/gpu tlg-replay.
add_executable(tlg-replay EXCLUDE_FROM_ALL ../tools/replay/main.cpp ../tools/replay/trace_reader.cpp ../tools/replay/trace_play.cpp ../tools/replay/replay_memory.cpp
    ../tools/replay/replay_card.cpp ../tools/replay/replay_programs.cpp ../tools/replay/replay_picture.cpp ../tools/replay/replay_frame.cpp
    ../tools/replay/replay_crash.cpp ../tools/replay/replay_formats.cpp ${TRANSLATOR_OBJECTS})
target_include_directories(tlg-replay PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(tlg-replay PRIVATE tlggpu)
if (WIN32)
    target_sources(tlg-replay PRIVATE ../src/compat_win.c)
    target_compile_options(tlg-replay PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-include ${PORT_DIR}/platform/window/tlg_win_compat.h>)
    target_link_libraries(tlg-replay PRIVATE onecore)
else()
    target_link_options(tlg-replay PRIVATE -rdynamic) # as tlg-shader-build
    set_target_properties(tlg-replay PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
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
        ../src/isa_rewrite.c ../src/isa_emulate.c
        ../packaging/windows/tlg-probe.rc)
    set_target_properties(tlg-probe PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(tlg-probe PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror>)
    target_include_directories(tlg-probe PRIVATE .. ../src)
    target_link_libraries(tlg-probe PRIVATE tlggpu atrac9 onecore ws2_32 -pthread)
    # The PS4 range (64 GiB - 1 TiB) must stay free: no high-entropy ASLR for heaps and stacks.
    # The guest main thread runs on the process stack: 16 MiB, committed (no stack probes).
    target_link_options(tlg-probe PRIVATE -Wl,--disable-high-entropy-va "SHELL:-Xlinker --stack -Xlinker 16777216,16777216")
    if (TLG_PDB)
        target_link_options(tlg-probe PRIVATE -Wl,--pdb=) # tlg-probe.pdb next to the executable
    endif()
    # tlg: runtime unit tests (ninja -C out/gpu mp3-test services-test).
    add_executable(mp3-test EXCLUDE_FROM_ALL ../tests/test_mp3.c ../src/runtime_mp3.c ../src/compat_win.c)
    add_executable(services-test EXCLUDE_FROM_ALL ../tests/test_services.c ../src/compat_win.c)
    foreach(test mp3-test services-test)
        set_target_properties(${test} PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
        target_compile_options(${test} PRIVATE -Wall -Wextra -Werror)
        target_include_directories(${test} PRIVATE .. ../src)
        target_link_libraries(${test} PRIVATE atrac9 PkgConfig::FFMPEG -pthread)
    endforeach()
    add_executable(pad-map-test EXCLUDE_FROM_ALL ../tests/test_pad_map.c ../src/compat_win.c)
    set_target_properties(pad-map-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(pad-map-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(pad-map-test PRIVATE .. ../src)
    target_link_libraries(pad-map-test PRIVATE PkgConfig::SDL3 -pthread)
    add_executable(mouse-stick-test EXCLUDE_FROM_ALL ../tests/test_mouse_stick.c)
    set_target_properties(mouse-stick-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(mouse-stick-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    add_executable(audio-downmix-test EXCLUDE_FROM_ALL ../tests/test_audio_downmix.c ../src/compat_win.c)
    set_target_properties(audio-downmix-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(audio-downmix-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(audio-downmix-test PRIVATE .. ../src)
    target_link_libraries(audio-downmix-test PRIVATE PkgConfig::SDL3 -pthread)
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
    target_link_libraries(isa-stub-test PRIVATE -pthread)
    # Memory another program holds in the PS4 range at start-up (SpartanPort #1076).
    add_executable(memory-reserve-test EXCLUDE_FROM_ALL ../tests/test_memory_reserve.c ../src/compat_win.c)
    set_target_properties(memory-reserve-test PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_options(memory-reserve-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_include_directories(memory-reserve-test PRIVATE .. ../src)
    target_link_libraries(memory-reserve-test PRIVATE onecore -pthread)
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

# Explicit test targets; none launches the game, and only replay-test needs a Vulkan device.
include_directories(${CMAKE_CURRENT_SOURCE_DIR} ${PORT_DIR}) # "ui/...", "platform/...", "arico/..."
# The shipped shader list as Arico's own reader reads it.
add_executable(shader-list-reader-test EXCLUDE_FROM_ALL ../tests/test_shader_list_reader.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_compile_definitions(shader-list-reader-test PRIVATE TLG_SHIPPED_SHADER_LIST="${CMAKE_CURRENT_SOURCE_DIR}/../shader-list/shaders.tlgsl")
target_include_directories(shader-list-reader-test PRIVATE ../platform ../tools/shader-build ../arico/output)
target_link_libraries(shader-list-reader-test PRIVATE tlggpu)
# A shader the store lacks, built by the real tools/shader-build. The test is linked as the game is, without the translator.
add_executable(shader-miss-test EXCLUDE_FROM_ALL ../tests/test_shader_miss.cpp ../tests/test_gpu_runtime_stubs.cpp)
add_dependencies(shader-miss-test tlg-shader-build)
target_include_directories(shader-miss-test PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(shader-miss-test PRIVATE tlggpu)
if (WIN32)
    target_link_options(shader-miss-test PRIVATE -Wl,--disable-high-entropy-va "SHELL:-Xlinker --stack -Xlinker 16777216,16777216") # as tlg-probe
endif()
# Reading the fetch code, running a resource walk and the small added stages, without the translator.
add_executable(stage-helpers-test EXCLUDE_FROM_ALL ../tests/test_stage_helpers.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(stage-helpers-test PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(stage-helpers-test PRIVATE tlggpu)
if (WIN32)
    target_sources(stage-helpers-test PRIVATE ../src/compat_win.c)
endif()
add_executable(png-decode-test EXCLUDE_FROM_ALL ../tests/test_png_decode.cpp ../ui/tlg_png.cpp)
target_compile_options(png-decode-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(png-decode-test PRIVATE PkgConfig::FFMPEG)
# trims.h: counting from many threads, waiting for a lock (no game needed)
add_executable(trims-test EXCLUDE_FROM_ALL ../tests/test_trims.cpp ../arico/diag/switch_reader.cpp)
target_include_directories(trims-test PRIVATE ${PORT_DIR} ${PORT_DIR}/platform)
# ring_age_ledger.h: which values in the frame ring live longer than their memory (no game needed)
add_executable(ring-age-test EXCLUDE_FROM_ALL ../tests/test_ring_age.cpp)
target_include_directories(ring-age-test PRIVATE ${PORT_DIR} ${PORT_DIR}/platform)
target_compile_options(ring-age-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
# place_pool.h: the places of the constant buffers against a card some pictures behind (no game needed)
add_executable(place-pool-test EXCLUDE_FROM_ALL ../tests/test_place_pool.cpp)
target_include_directories(place-pool-test PRIVATE ${PORT_DIR} ${PORT_DIR}/platform)
target_compile_options(place-pool-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
# picks.h and address_map.h: the flat buffer search against a plain map, the settings lookup from 16 threads, the wetness rule (no game needed)
add_executable(picks-test EXCLUDE_FROM_ALL ../tests/test_picks.cpp ../arico/diag/switch_reader.cpp)
target_include_directories(picks-test PRIVATE ${PORT_DIR} ${PORT_DIR}/platform)
add_executable(upscaler-support-test EXCLUDE_FROM_ALL ../tests/test_upscaler_support.cpp
    ../platform/settings/tlg_settings.cpp)
target_compile_options(upscaler-support-test PRIVATE -UNDEBUG)
# tlg: the game's tlg.ini upscaler rule, for tests/test_backend_aa_env.py: ninja -C out/gpu tlg-ini-upscaler.
add_executable(tlg-ini-upscaler EXCLUDE_FROM_ALL ../tests/tlg_ini_upscaler.cpp
    ../platform/settings/tlg_settings.cpp)
add_executable(dev-keys-test EXCLUDE_FROM_ALL ../tests/test_dev_keys.cpp)
target_include_directories(dev-keys-test PRIVATE . ${PORT_DIR})
target_link_libraries(dev-keys-test PRIVATE PkgConfig::SDL3)
target_compile_options(dev-keys-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(switch-reader-test EXCLUDE_FROM_ALL ../tests/test_switch_reader.cpp ../arico/diag/switch_reader.cpp)
target_include_directories(switch-reader-test PRIVATE . ${PORT_DIR})
target_compile_options(switch-reader-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(device-interface-test EXCLUDE_FROM_ALL ../tests/test_device_interface.cpp)
target_include_directories(device-interface-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(device-interface-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(trace-file-test EXCLUDE_FROM_ALL ../tests/test_trace_file.cpp ../arico/diag/trace_file.cpp ../arico/device/device.cpp
    ../arico/diag/switch_reader.cpp ../tools/replay/trace_reader.cpp ../tools/replay/trace_play.cpp)
target_include_directories(trace-file-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(trace-file-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(copy-rules-test EXCLUDE_FROM_ALL ../tests/test_copy_rules.cpp)
target_include_directories(copy-rules-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(copy-rules-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(view-rules-test EXCLUDE_FROM_ALL ../tests/test_view_rules.cpp)
target_include_directories(view-rules-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(view-rules-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(shadow-timing-test EXCLUDE_FROM_ALL ../tests/test_shadow_timing.cpp)
target_include_directories(shadow-timing-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(shadow-timing-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(frame-rate-math-test EXCLUDE_FROM_ALL ../tests/test_frame_rate_math.cpp)
target_include_directories(frame-rate-math-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(frame-rate-math-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(sampler-rules-test EXCLUDE_FROM_ALL ../tests/test_sampler_rules.cpp)
target_include_directories(sampler-rules-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(sampler-rules-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(buffer-table-test EXCLUDE_FROM_ALL ../tests/test_buffer_table.cpp)
target_include_directories(buffer-table-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(buffer-table-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(game-memory-test EXCLUDE_FROM_ALL ../tests/test_game_memory.cpp)
target_include_directories(game-memory-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(game-memory-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(screen-rules-test EXCLUDE_FROM_ALL ../tests/test_screen_rules.cpp)
target_include_directories(screen-rules-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(screen-rules-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)

add_executable(driver-rules-test EXCLUDE_FROM_ALL ../tests/test_driver_rules.cpp)
target_include_directories(driver-rules-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(driver-rules-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(driver-work-test EXCLUDE_FROM_ALL ../tests/test_driver_work.cpp ../arico/device/driver_work.cpp ../arico/device/texture_map.cpp)
target_include_directories(driver-work-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(driver-work-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(particle-records-test EXCLUDE_FROM_ALL ../tests/test_particle_records.cpp)
target_include_directories(particle-records-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(particle-records-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(draw-rules-test EXCLUDE_FROM_ALL ../tests/test_draw_rules.cpp)
target_include_directories(draw-rules-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(draw-rules-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(device-route-test EXCLUDE_FROM_ALL ../tests/test_device_route.cpp ../arico/device/device.cpp ../arico/diag/switch_reader.cpp)
target_include_directories(device-route-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(device-route-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(lock-retry-test EXCLUDE_FROM_ALL ../tests/test_lock_retry.cpp)
target_include_directories(lock-retry-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(lock-retry-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(hook-calls-test EXCLUDE_FROM_ALL ../tests/test_hook_calls.cpp ../arico/device/hook_calls.cpp)
target_include_directories(hook-calls-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(hook-calls-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(stage-bindings-test EXCLUDE_FROM_ALL ../tests/test_stage_bindings.cpp ../arico/device/bindings.cpp)
target_include_directories(stage-bindings-test PRIVATE . ${PORT_DIR} ../platform)
target_compile_options(stage-bindings-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
add_executable(pass-listener-test EXCLUDE_FROM_ALL ../tests/test_pass_listener.cpp ../arico/vk/pass_listener.cpp)
add_executable(device-extension-hook-test EXCLUDE_FROM_ALL ../tests/test_device_extension_hook.cpp ../arico/vk/device_extension_hook.cpp)
add_executable(scene-rules-test EXCLUDE_FROM_ALL ../tests/test_scene_rules.cpp ../arico/vk/scene_rules.cpp)
add_executable(feature-calls-test EXCLUDE_FROM_ALL ../tests/test_feature_calls.cpp ../arico/vk/feature_calls.cpp)
add_executable(frame-features-test EXCLUDE_FROM_ALL ../tests/test_frame_features.cpp ../arico/device/frame_features.cpp)
foreach(plug_in_test pass-listener-test device-extension-hook-test scene-rules-test feature-calls-test frame-features-test)
    target_include_directories(${plug_in_test} PRIVATE . ${PORT_DIR} ../platform)
    target_compile_options(${plug_in_test} PRIVATE -UNDEBUG -Wall -Wextra -Werror)
    target_link_libraries(${plug_in_test} PRIVATE Vulkan::Headers)
endforeach()
add_executable(path-markers-test EXCLUDE_FROM_ALL ../tests/test_path_markers.cpp)
target_include_directories(path-markers-test PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_compile_options(path-markers-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(path-markers-test PRIVATE fmt::fmt)
add_executable(perf-overlay-test EXCLUDE_FROM_ALL ../tests/test_perf_overlay.cpp
    ../platform/settings/tlg_settings.cpp)
target_compile_options(perf-overlay-test PRIVATE -UNDEBUG)
add_executable(graphics-settings-test EXCLUDE_FROM_ALL ../tests/test_graphics_settings.cpp
    ../platform/settings/tlg_settings.cpp)
target_compile_options(graphics-settings-test PRIVATE -UNDEBUG)
add_executable(settings-snapshot-test EXCLUDE_FROM_ALL ../tests/test_settings_snapshot.cpp
    ../platform/settings/tlg_settings.cpp)
target_compile_options(settings-snapshot-test PRIVATE -UNDEBUG)
add_executable(trophy-test EXCLUDE_FROM_ALL ../tests/test_trophy.cpp ../ui/tlg_trophy.cpp ../platform/settings/tlg_settings.cpp)
target_compile_options(trophy-test PRIVATE -UNDEBUG)
# A ballot in a 64-thread compute shader, lowered for a graphics card with 32 threads per group.
add_executable(wave64-ballot-test EXCLUDE_FROM_ALL ../tests/test_wave64_ballot.cpp ../tests/test_gpu_runtime_stubs.cpp ${TRANSLATOR_OBJECTS})
target_include_directories(wave64-ballot-test PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(wave64-ballot-test PRIVATE tlggpu)
# The feather and grass programs' corrections for frame rates above 30
add_executable(rate-rules-test EXCLUDE_FROM_ALL ../tests/test_rate_rules.cpp ../tests/test_gpu_runtime_stubs.cpp ${TRANSLATOR_OBJECTS})
target_include_directories(rate-rules-test PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(rate-rules-test PRIVATE tlggpu)
# Every counter the picture gate reads is in the game's debug report
add_executable(report-keys-test EXCLUDE_FROM_ALL ../tests/test_report_keys.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_compile_definitions(report-keys-test PRIVATE TLG_SWEEP_TOOL="${PORT_DIR}/tools/vkb-sweep/sweep.py")
target_include_directories(report-keys-test PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(report-keys-test PRIVATE tlggpu)
# The counter files and the crash files in user/log, without the debug server
add_executable(counter-files-test EXCLUDE_FROM_ALL ../tests/test_counter_files.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(counter-files-test PRIVATE $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(counter-files-test PRIVATE tlggpu)
# A small frame through the game's recorder and then through tlg-replay. The one test that needs a graphics card; it is skipped where there is none.
set(REPLAY_TEST_SHADERS "")
foreach(shader comp vert frag)
    set(header ${CMAKE_CURRENT_BINARY_DIR}/replay-test-shaders/replay_test_${shader}.h)
    string(TOUPPER REPLAY_TEST_${shader} symbol)
    add_custom_command(OUTPUT ${header}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/replay-test-shaders
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -o ${header} --vn ${symbol} ${PORT_DIR}/tests/replay/replay_test.${shader}
        DEPENDS ${PORT_DIR}/tests/replay/replay_test.${shader} VERBATIM)
    list(APPEND REPLAY_TEST_SHADERS ${header})
endforeach()
add_executable(replay-test EXCLUDE_FROM_ALL ../tests/test_replay.cpp ../tools/replay/replay_memory.cpp ../tools/replay/replay_card.cpp ../tools/replay/replay_formats.cpp ${REPLAY_TEST_SHADERS} ${TRANSLATOR_OBJECTS})
add_dependencies(replay-test tlg-replay)
target_compile_definitions(replay-test PRIVATE TLG_REPLAY_TOOL="$<TARGET_FILE:tlg-replay>")
target_include_directories(replay-test PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/replay-test-shaders $<TARGET_PROPERTY:tlggpu,INCLUDE_DIRECTORIES>)
target_link_libraries(replay-test PRIVATE tlggpu)
if (NOT WIN32)
    target_link_options(replay-test PRIVATE -rdynamic) # as tlg-replay
    set_target_properties(replay-test PROPERTIES BUILD_RPATH "$ORIGIN")
endif()

if (WIN32)
    # Tests that link the static GPU library: the same forced Windows header as tlggpu, and the
    # loader's Windows helpers (tlg_setjmp, placeholder mappings) the library calls.
    foreach(test shader-list-reader-test shader-miss-test wave64-ballot-test rate-rules-test report-keys-test counter-files-test replay-test)
        target_sources(${test} PRIVATE ../src/compat_win.c)
        target_compile_options(${test} PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:-include ${PORT_DIR}/platform/window/tlg_win_compat.h>)
        target_link_libraries(${test} PRIVATE onecore)
    endforeach()
endif()

# Every *-test target above runs under ctest; `ninja tlg-tests` builds them all (build.sh --test
# builds and runs them). Only replay-test needs a Vulkan driver and a GPU; it is skipped without.
enable_testing()
get_property(TLG_TARGETS DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
list(FILTER TLG_TARGETS INCLUDE REGEX "-test$")
set(TLG_TEST_DATA ${CMAKE_CURRENT_SOURCE_DIR}/../tests/data)
set(TLG_TEST_ARGS_mp3-test ${TLG_TEST_DATA}/sine.mp3)
set(TLG_TEST_ARGS_isa-stub-test ${TLG_TEST_DATA}/isa_fixture.bin)
set(TLG_TEST_ARGS_settings-snapshot-test ${TLG_TEST_DATA}/settings_snapshot.txt)
add_custom_target(tlg-tests DEPENDS ${TLG_TARGETS})
foreach(test ${TLG_TARGETS})
    if (WIN32)
        target_sources(${test} PRIVATE ../tests/test_no_dialogs.c)
    endif()
    add_test(NAME ${test} COMMAND ${test} ${TLG_TEST_ARGS_${test}}
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(${test} PROPERTIES TIMEOUT 300)
endforeach()
if (TARGET sema-test)
    add_test(NAME sema-direct-test COMMAND sema-test WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(sema-direct-test PROPERTIES TIMEOUT 300 ENVIRONMENT TLG_DIRECT_WAIT=1)
endif()
set_tests_properties(replay-test PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu ENVIRONMENT TLG_VKB_RELEASE_AT_SUBMIT=1)
add_test(NAME shader-miss-no-tool-test COMMAND shader-miss-test no-tool WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(shader-miss-no-tool-test PROPERTIES TIMEOUT 300)
# None of the translator's sources is in the game program
set(TLG_GAME_PARTS "$<TARGET_PROPERTY:tlggpu,SOURCES>;$<TARGET_PROPERTY:tlggpu,LINK_LIBRARIES>")
if (TARGET tlg-probe) # Linux: build.sh links the program to libtlggpu.so
    string(APPEND TLG_GAME_PARTS ";$<TARGET_PROPERTY:tlg-probe,SOURCES>;$<TARGET_PROPERTY:tlg-probe,LINK_LIBRARIES>")
endif()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/game-parts.txt CONTENT "$<JOIN:${TLG_GAME_PARTS},\n>\n")
list(JOIN TRANSLATOR_SOURCES "\n" TRANSLATOR_LIST)
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/translator-sources.txt CONTENT "${TRANSLATOR_LIST}\n")
add_test(NAME translator-sources-test COMMAND ${CMAKE_COMMAND} -DGAME=${CMAKE_CURRENT_BINARY_DIR}/game-parts.txt
    -DTRANSLATOR_LIST=${CMAKE_CURRENT_BINARY_DIR}/translator-sources.txt -P ${CMAKE_CURRENT_SOURCE_DIR}/../tests/check_translator_sources.cmake)
