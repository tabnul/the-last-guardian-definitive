#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
out=out
mkdir -p "$out"
# Windows: MSYS2 CLANG64 (packages in packaging/windows/README.md). The GPU library is static
# there and CMake links tlg-probe.exe as well; LTO off by default.
# TLG_PGO (Clang): generate = instrumented build in out/gpu-pgogen, copied to
# out/tlg-probe-pgogen.exe (play it, then TLG_PGO=merge); use, off. Default: use when the
# profile exists.
# The profile: pgo/tlggpu.profdata. TLG_PGO=merge makes it from the recordings (pgo/*.profraw).
# New profile: TLG_PGO=generate, play a few minutes of ordinary gameplay (the recording is written every 30 s),
# then TLG_PGO=merge. Record again after larger code changes.
# A changed profile rebuilds everything (Ninja does not see it as an input).
# --test also builds and runs the CMake tests (out/gpu, ctest). TLG_TEST_NO_GPU=1 skips the ones
# that need a GPU and a Vulkan driver (CI machines have neither) and the ci-skip ones.
prof=pgo/tlggpu.profdata
pgo_merge() {
    llvm-profdata merge -o "$prof" pgo/*.profraw
    echo "Merged into $PWD/$prof"
}
# Clean the build folder when the PGO mode or the profile changed since its last build.
pgo_stamp() {
    local dir=$1 prof=$2 now
    now="$pgo $(cksum < "$prof" 2>/dev/null || echo none)"
    if [[ -f $dir/pgo-profile.stamp && $(cat "$dir/pgo-profile.stamp") != "$now" ]]; then
        ninja -C "$dir" -t clean >/dev/null 2>&1 || true
    fi
    mkdir -p "$dir"
    echo "$now" > "$dir/pgo-profile.stamp"
}
# This port's changes to UniversalScalers-Vulkan (gpu/patches/fsr-vulkan), applied to its working tree once.
# --ignore-whitespace: a Windows checkout (core.autocrlf=true, the CI default) turns the
# submodule files into CRLF while these patches stay LF (.gitattributes); CRLF vs LF context
# must not make the patch fail.
patch_fsr_vulkan() {
    local lib=gpu/third_party/fsr-vulkan file=src/ffx_vk_fsr4_v07.c patch
    # The two earlier forms of patch 0001 (it also printed driver statistics) left exactly one of these
    # files: take it back, so that the patch of today applies. A file with other changes is not touched.
    case $(tr -d '\r' < $lib/$file | git hash-object --stdin) in
        4bcfe7fc7f59e91113713c75122638470427f815) git -C $lib checkout -- $file ;;
        cc38e65c620caf7e28fed5b7e4f8539f4337337a) git -C $lib checkout -- $file include/ffx_vk_fsr4_v07.h ;;
    esac
    for patch in gpu/patches/fsr-vulkan/*.patch; do
        if ! git -C $lib apply --ignore-whitespace --reverse --check "$PWD/$patch" 2>/dev/null; then
            git -C $lib apply --ignore-whitespace "$PWD/$patch"
        fi
    done
}
run_cmake_tests() {
    # tlg-ini-upscaler: the helper tests/test_backend_aa_env.py asks for the game's own answer.
    if ! ninja -C $out/gpu tlg-tests tlg-ini-upscaler > $out/tests-build.log 2>&1; then
        grep -v '^\[' $out/tests-build.log | tail -40 >&2
        echo "Test build failed (full log: $out/tests-build.log)" >&2; exit 1
    fi
    local args=(--test-dir $out/gpu --output-on-failure -j "$(nproc)")
    # ci-skip: known failures on CI machines (gpu/CMakeLists.txt says why).
    if [[ -n ${TLG_TEST_NO_GPU:-} ]]; then args+=(-LE '^(gpu|ci-skip)$'); fi
    ctest "${args[@]}"
}
# Windows: the programs behind tests/test_runtime.py, test_sema.py and test_content.py, linked from the
# loader's own object files (all but its main) and library list, so nothing has to be repeated here.
run_windows_runtime_tests() {
    local test libs loader objects opts=(-std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc)
    libs=$(awk '/^build tlg-probe\.exe:/ {found=1} found && /LINK_LIBRARIES =/ {sub(/.*LINK_LIBRARIES = /, ""); print; exit}' $out/gpu/build.ninja)
    loader=$(cd $out/gpu && find CMakeFiles/tlg-probe.dir -name '*.c.obj' ! -name probe.c.obj)
    if [[ -z $libs || -z $loader ]]; then echo "No tlg-probe link line in $out/gpu/build.ninja." >&2; exit 1; fi
    for test in runtime sema content; do
        objects=$loader
        if [[ $test == content ]]; then objects=$(grep -E '/(runtime_content|compat_win)\.c\.obj$' <<< "$loader"); fi
        clang "${opts[@]}" -c "tests/test_$test.c" -o "$out/gpu/$test-test.obj"
        # shellcheck disable=SC2086 # word lists
        (cd $out/gpu && clang++ -s -Wl,--disable-high-entropy-va -Xlinker --stack -Xlinker 16777216,16777216 \
            "$test-test.obj" $objects $libs -o "../$test-test.exe")
        "$out/$test-test.exe" > "$out/$test-test.log" 2>&1 || { cat "$out/$test-test.log" >&2; echo "$test-test failed" >&2; exit 1; }
        echo "$test-test: passed"
    done
}
case $(uname -s) in
MINGW*|MSYS*)
    # shellcheck source=msys2-env.sh
    source ./msys2-env.sh
    for tool in clang cmake ninja pkg-config; do
        command -v "$tool" >/dev/null || { echo "Need $tool from MSYS2 CLANG64 (packaging/windows/README.md)." >&2; exit 1; }
    done
    if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h ||
          ! -f gpu/third_party/xbyak/xbyak/xbyak.h ]]; then
        git submodule update --init --recursive
    fi
    patch_fsr_vulkan
    pgo=${TLG_PGO:-}
    mkdir -p pgo
    if [[ $pgo == merge ]]; then pgo_merge; exit 0; fi
    if [[ -z $pgo ]]; then
        if [[ -f $prof ]]; then pgo=use; else pgo=off; fi
    fi
    dir=$out/gpu
    if [[ $pgo == generate ]]; then dir=$out/gpu-pgogen; fi
    pgo_stamp "$dir" "$prof"
    echo "PGO profile: $prof"
    cmake -S gpu -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTLG_PGO="$pgo" -DTLG_PGO_DIR="$PWD/pgo" \
        -DTLG_PGO_FILE="$PWD/$prof" \
        -DTLG_LTO="${TLG_LTO:-OFF}" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ >/dev/null
    echo "GPU library and loader: PGO $pgo, LTO ${TLG_LTO:-OFF}"
    if [[ $pgo == generate ]]; then
        if ! ninja -C "$dir" tlg-probe > $out/gpu-build.log 2>&1; then
            grep -v '^\[' $out/gpu-build.log | tail -40 >&2
            echo "Build failed (full log: $out/gpu-build.log)" >&2; exit 1
        fi
        cp "$dir/tlg-probe.exe" $out/tlg-probe-pgogen.exe
        echo "Built $PWD/$out/tlg-probe-pgogen.exe (instrumented)"
        exit 0
    fi
    if ! ninja -C $out/gpu tlg-probe tlg-shader-build tlg-gpu-capabilities tlg-play tlg-pad-tool tlg-music-tool > $out/gpu-build.log 2>&1; then
        grep -v '^\[' $out/gpu-build.log | tail -40 >&2
        echo "Build failed (full log: $out/gpu-build.log)" >&2; exit 1
    fi
    cp $out/gpu/tlg-probe.exe $out/gpu/tlg-shader-build.exe $out/gpu/tlg-gpu-capabilities.exe $out/gpu/tlg-play.exe $out/gpu/tlg-pad-tool.exe $out/gpu/tlg-music-tool.exe $out/
    echo "Built $PWD/$out/tlg-probe.exe"
    if [[ ${1:-} == --test ]]; then run_windows_runtime_tests; run_cmake_tests; fi
    exit 0
    ;;
esac
if [[ -z ${CC:-} ]]; then
    CC=$(command -v cc || command -v gcc || true)
    if [[ -z $CC ]]; then
        for candidate in /nix/store/*-gcc-wrapper-*/bin/gcc; do
            if [[ -x $candidate ]]; then CC=$candidate; break; fi
        done
    fi
fi
if [[ -z ${CC:-} ]]; then echo 'Install GCC/Clang or set CC.' >&2; exit 1; fi
# Dependencies come from pkg-config (Vulkan loader/headers, SDL3). On NixOS the
# environment is provided by shell.nix; re-enter it automatically if needed.
if ! { command -v pkg-config >/dev/null && pkg-config --exists vulkan sdl3 && command -v cmake >/dev/null && command -v ninja >/dev/null; }; then
    if [[ -z ${TLG_IN_NIX_SHELL:-} ]] && command -v nix-shell >/dev/null; then
        exec env TLG_IN_NIX_SHELL=1 nix-shell shell.nix --run "bash build.sh $*"
    fi
    echo 'Need pkg-config with vulkan and sdl3, cmake and ninja (see shell.nix).' >&2; exit 1
fi
read -r -a includes <<< "$(pkg-config --cflags vulkan sdl3 libavcodec libavutil libswscale)"
read -r -a libraries <<< "$(pkg-config --libs vulkan sdl3 libavcodec libavutil libswscale)"
# GPU library (shadPS4 video core + drivers), built by CMake into out/gpu/libtlggpu.so.
# TLG_PGO (Clang, same profile as Windows): use = build with pgo/tlggpu.profdata, generate =
# instrumented build writing pgo/*.profraw while the game runs, merge = profraw into profdata,
# off. Default: use when pgo/tlggpu.profdata exists and clang++ can read it (the profile is
# written by MSYS2 Clang on Windows; an older Clang cannot read a newer profile).
# TLG_LTO=OFF disables link-time optimization.
pgo=${TLG_PGO:-}
mkdir -p pgo
if [[ $pgo == merge ]]; then pgo_merge; exit 0; fi
if [[ -z $pgo ]]; then
    pgo=off
    if [[ -f $prof ]]; then
        if ! command -v clang++ >/dev/null; then
            echo 'PGO off: profile found but clang++ is not installed.' >&2
        elif ! echo 'int main(){return 0;}' | clang++ -x c++ -fprofile-use="$PWD/$prof" \
                -Wno-profile-instr-unprofiled -o /dev/null - 2>/dev/null; then
            echo "PGO off: $(clang++ --version | head -1) cannot read $prof (needs a newer Clang)." >&2
        else
            pgo=use
        fi
    fi
fi
pgo_compiler=()
if [[ $pgo != off ]]; then pgo_compiler=(-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++); fi
# Submodules (git clone --recursive, or: git submodule update --init)
if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h ]]; then
    git submodule update --init --recursive
fi
patch_fsr_vulkan
pgo_stamp $out/gpu "$prof"
echo "PGO profile: $prof"
cmake -S gpu -B $out/gpu -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTLG_PGO="$pgo" \
    -DTLG_LTO="${TLG_LTO:-ON}" -DTLG_PGO_DIR="$PWD/pgo" -DTLG_PGO_FILE="$PWD/$prof" "${pgo_compiler[@]}" >/dev/null
echo "GPU library: PGO $pgo, LTO ${TLG_LTO:-ON}"
# A failed GPU build must stop here: an older libtlggpu.so would otherwise be used silently.
# tlg-shader-build stays next to libtlggpu.so: the engine looks for it there.
if ! ninja -C $out/gpu tlggpu tlg-shader-build > $out/gpu-build.log 2>&1; then
    grep -v '^\[' $out/gpu-build.log | tail -40 >&2
    echo "GPU library build failed (full log: $out/gpu-build.log)" >&2; exit 1
fi
# $ORIGIN/gpu: packaged copies keep the library next to the binary without patching it.
gpu=(-L$out/gpu -ltlggpu -Wl,-rpath,'$ORIGIN/gpu' -Wl,-rpath,"$PWD/$out/gpu" -rdynamic)
runtime=(src/runtime*.c)
# Third-party decoders: compiled once, without this project's -Werror policy.
atrac9=(third_party/LibAtrac9/C/src/*.c)
if [[ ! -f $out/libatrac9.a || -n $(find third_party/LibAtrac9/C/src -newer $out/libatrac9.a -name '*.c') ]]; then
    rm -rf $out/atrac9 && mkdir -p $out/atrac9
    for source in "${atrac9[@]}"; do "$CC" -std=c99 -O2 -g -w -c "$source" -o "$out/atrac9/$(basename "${source%.c}").o"; done
    ar rcs $out/libatrac9.a $out/atrac9/*.o
fi
# isa_emulate runs inside guest code: no XMM/YMM.
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mgeneral-regs-only -c src/isa_emulate.c -o $out/isa_emulate.o
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -no-pie "${includes[@]}" -I. -Isrc src/probe.c "${runtime[@]}" src/input_timing.c src/cpu_check.c src/vulkan_smoke.c $out/isa_emulate.o src/isa_rewrite.c $out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o $out/tlg-probe
echo "Built $PWD/$out/tlg-probe"
# GPU check for the launcher (live_resolution=auto): links only the Vulkan loader.
"$CC" -std=c11 -O2 -Wall -Wextra -Werror tools/gpu_capabilities.c "${libraries[@]}" -o $out/tlg-gpu-capabilities
# Controller helper for the launcher's Controller page: links only SDL3.
"$CC" -std=c11 -O2 -Wall -Wextra -Werror "${includes[@]}" tools/pad_tool.c "${libraries[@]}" -o $out/tlg-pad-tool
# Menu music helper for the launcher (the game's own snd0.at9): SDL3 and LibAtrac9.
"$CC" -std=c11 -O2 -Wall -Wextra -Werror "${includes[@]}" -Ithird_party/LibAtrac9/C/src tools/music_tool.c $out/libatrac9.a "${libraries[@]}" -lm -o $out/tlg-music-tool
if [[ ${1:-} == --test ]]; then
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad.c "${libraries[@]}" -lm -o $out/pad-test
    $out/pad-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad_map.c "${libraries[@]}" -lm -o $out/pad-map-test
    $out/pad-map-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror tests/test_mouse_stick.c -lm -o $out/mouse-stick-test
    $out/mouse-stick-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -UNDEBUG tests/test_camera_hold.c -o $out/camera-hold-test
    $out/camera-hold-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror "${includes[@]}" tests/test_deck_echo.c "${libraries[@]}" -o $out/deck-echo-test
    $out/deck-echo-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_runtime.c "${runtime[@]}" $out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o $out/runtime-test
    $out/runtime-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_file_mods.c tests/zarchive_stub.c -o $out/file-mods-test
    $out/file-mods-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_japanese_language.c tests/zarchive_stub.c -o $out/japanese-language-test
    $out/japanese-language-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_sema.c "${runtime[@]}" $out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o $out/sema-test
    $out/sema-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -Isrc tests/test_rwlock_rp.c -o $out/rwlock-rp-test
    $out/rwlock-rp-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_freeze.c "${runtime[@]}" $out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o $out/freeze-test
    $out/freeze-test
    "$CC" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_content.c src/runtime_content.c -o $out/content-test
    $out/content-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_mp3.c src/runtime_mp3.c $out/libatrac9.a -lm "${libraries[@]}" -o $out/mp3-test
    $out/mp3-test tests/data/sine.mp3
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_services.c -o $out/services-test
    $out/services-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_ngs2.c src/runtime_ngs2.c $out/libatrac9.a -lm -o $out/ngs2-test
    $out/ngs2-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mbmi -mlzcnt -mmovbe -I. -Isrc tests/test_isa_emulate.c $out/isa_emulate.o -o $out/isa-emulate-test
    $out/isa-emulate-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -c src/isa_rewrite.c -I. -Isrc -o $out/isa_rewrite.o
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mbmi -mlzcnt -I. -Isrc tests/test_isa_stub.c $out/isa_rewrite.o $out/isa_emulate.o -o $out/isa-stub-test
    $out/isa-stub-test tests/data/isa_fixture.bin
    # Windows red-zone protection: patched fixture functions survive a Windows-like clobber below rsp.
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_red_zone.c $out/isa_rewrite.o $out/isa_emulate.o -o $out/red-zone-test
    $out/red-zone-test tests/data/red_zone_image.bin tests/data/red_zone_table.bin
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -UNDEBUG -I. -Isrc tests/test_cpu_check.c -o $out/cpu-check-test
    $out/cpu-check-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_input_timing.c -o $out/input-timing-test
    $out/input-timing-test
    run_cmake_tests
fi
