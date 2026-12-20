#!/bin/sh
# Run inside the same local tools image as the SW5 backend. Mount the
# unmodified backends and pinned upstream read-only. No source tree writes.
set -eu
export BCX_TREE=/backends/SW5 BCX_UP=/up BCX_OUT=/out/lib
TOOLS="$BCX_TREE/native-harmonyos/tools/texture_cache"
mkdir -p "$BCX_OUT"
tr -d '\r' < "$BCX_TREE/native-harmonyos/sw5/bcpack/build_libbcx.sh" | sh
for game in za totk ksa oot mkw; do
    case "$game" in
        za)   folder=LZA; flag=ZA ;;
        totk) folder=NativeGames-harmonyos; flag=V143 ;;
        ksa)  folder=KSA; flag=KSA ;;
        oot)  folder=OOT; flag=OOT ;;
        mkw)  folder=MKW; flag=MKW ;;
    esac
    root="/tmp/layout-$game"
    mkdir -p "$root/nvn" "$root/tex"
    for path in nvn/nvn_tex.c nvn/nvn_tex.h tex/nvn_deswizzle.c tex/nvn_deswizzle.h; do
        src=third_party/d2r_gfx/gfx/$path
        local="/backends/$folder/native-harmonyos/overlay/$src"
        if test -f "$local"; then cp "$local" "$root/$path"
        else cp "/up/$src" "$root/$path"; fi
    done
    set -- "-DTOTK_GAME_$flag=1"
    case "$game" in oot|mkw) set -- "$@" -DGAME_NS2=1 ;; esac
    gcc -std=c11 -O3 -shared -fPIC -Wl,-z,defs "$@" -I"$root" \
        "$TOOLS/surface_linear.c" "$root/nvn/nvn_tex.c" "$root/tex/nvn_deswizzle.c" \
        -o "$BCX_OUT/linear-$game.so"
done
