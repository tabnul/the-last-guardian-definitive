#!/usr/bin/env bash
# Stops packaging when the staged folder holds a file that must not ship: game files, console
# firmware, official art, or anything a player made (saves, caches, settings, logs).
set -euo pipefail
dest=$1
forbidden=$(find "$dest" \( -iname eboot.bin -o -iname sce_module -o -iname sce_sys -o -iname savedata \
    -o -iname '*.psarc' -o -iname '*.sprx' -o -iname '*.prx' -o -iname '*.pkg' -o -iname '*.sfo' \
    -o -iname icon0.png -o -iname 'pic0.png' -o -iname 'pic1.png' -o -iname 'playgo-chunk*' \
    -o -iname boot-linked.bin -o -iname content.bin -o -iname tlg.ini -o -iname settings.json \
    -o -iname '*.log' -o \( -iname '*.spv' -not -path '*/fsr4_shaders/*' \) -o -path '*/user/*' \) -print)
if [[ -n $forbidden ]]; then
    echo "Package holds files that must not ship:" >&2
    echo "$forbidden" >&2
    exit 1
fi
# RecompLauncher's easy setup needs its manifest at the top of the package.
if [[ ! -f "$dest/recomplauncher.json" ]]; then
    echo "Package lacks recomplauncher.json at its top" >&2
    exit 1
fi
# The game starts its shader builder from the folder of its engine module: out/ on Windows, out/gpu/ on Linux.
if [[ -f "$dest/out/tlg-probe.exe" ]]; then builder=out/tlg-shader-build.exe; else builder=out/gpu/tlg-shader-build; fi
if [[ ! -x "$dest/$builder" ]]; then
    echo "Package lacks $builder (or it may not be run)" >&2
    exit 1
fi
echo "Package check: no game, firmware or player files."
