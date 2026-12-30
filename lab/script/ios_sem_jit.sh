#!/bin/bash
# ios_sem_jit.sh GAME [--tree DIR] [--base iphone] [--keep] [--no-recompile] [--no-install]
#
# The no-JIT test (Fernando, 2026-11-02): the game's code linked into the iOS app before signing, so the app runs with
# no JIT, no StikDebug and no LocalDevVPN. main.c already has the weak hook snx_module_static ("a build that links a
# game's code into the runtime defines it"). The steps:
#   1. the macOS recompiler of the tree, with probes/_ios-macho.patch (SNX_IOS_TRIPLE: Mach-O objects, not ELF)
#   2. the game's pack in Mach-O (recompile-ios.sh with PACKS=~/Documents/ScarletNX/lab/packs-ios-static)
#   3. the pack's objects in one archive, the runtime helpers (rtlib.c) in Mach-O, and snx_module_static()
#   4. the iOS app of the tree, in build/ios-static, linked with them, then the IPA (out-static/)
#   5. the signature and the install on the iPhone (apple-resign.sh)
# --keep: the tree as the caller prepared it (snx-etapas.sh: the base, the lab patches, the probes), with no reset
# before or after, and no lock of its own (the pass holds it). _ios-macho goes on only when it is not there yet.
# --base iphone: the tree goes to origin/main with the commits of the branch iphone on top and the probes that are
# always on (snx-etapas.sh probes_sempre), as the iPhone passes use. Without it, the tree stays as it is.
# The tree keeps the lab patches (_autorun-ios: the game opens from Documents/autorun.txt). The game stays listed by
# its pack in Documents/recompiled/<id>/, and the runtime runs the linked code in place of the pack's.
# Never share the IPA: it holds the game's code. Time: 20 to 40 minutes, 10 with --no-recompile.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio ios_sem_jit "$(cd "$(dirname "$0")" && pwd)" "$@"; }
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh" > /dev/null 2>&1
. "$HERE/pesado.sh"
game="" tree=$HOME/Documents/ScarletNX/lab/wt-revert recompile=1 install=1 base="" keep=""
while [ $# -gt 0 ]; do
    case $1 in
    --tree) tree=$2; shift ;;
    --base) base=$2; shift ;;
    --keep) keep=1 ;;
    --no-recompile) recompile= ;;
    --no-install) install= ;;
    -h | --help) sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) game=$1 ;;
    esac
    shift
done
[ -n "$game" ] || { echo "ios_sem_jit.sh: diga o jogo (ZA ou um title ID)"; exit 2; }
id=$(game_id "$game")
st=$HOME/Documents/ScarletNX/lab/static/$id
mkdir -p "$st"
say() { printf '== %s %s\n' "$(date +%H:%M)" "$*"; }
die() { printf '== %s PAROU: %s\n' "$(date +%H:%M)" "$*"; exit 1; }

if [ -z "$keep" ]; then
pesado_pega "ios_sem_jit $id" 5400
trap 'type log_fim >/dev/null 2>&1 && log_fim ios_sem_jit $?; pesado_solta' EXIT
# the lab patches on the tree: the Mach-O triple of the recompiler and the autorun of the app
git -C "$tree" checkout -q -- .
fi
if [ -n "$keep" ]; then
    for p in "$HERE"/probes/_ios-macho.patch "$HERE"/probes/_autorun-ios.patch; do
        git -C "$tree" apply --check "$p" 2> /dev/null && { git -C "$tree" apply "$p" || die "$(basename "$p") nao aplica em $tree"; }
    done
elif [ -n "$base" ]; then
    # origin/main + the commits of the branch (the merge-base diff, as snx-etapas.sh aceitos_diff) + the probes
    git -C "$tree" fetch -q origin && git -C "$tree" checkout -q --detach origin/main || die "a main nao veio"
    git -C "$tree" diff "$(git -C "$tree" merge-base "$base" origin/main)" "$base" -- src tests cmake dist CMakeLists.txt > "$st/base.diff"
    if [ -s "$st/base.diff" ] && ! git -C "$tree" apply --recount "$st/base.diff" 2> /dev/null; then
        # commit por commit, e so o que nao aplica fica de fora (2026-11-02: a main ganhou o conserto de um deles)
        for c in $(git -C "$tree" rev-list --reverse "$(git -C "$tree" merge-base "$base" origin/main)..$base"); do
            git -C "$tree" show --format= "$c" -- src tests cmake dist CMakeLists.txt > "$st/one.diff"
            [ -s "$st/one.diff" ] && { git -C "$tree" apply --recount "$st/one.diff" 2> /dev/null ||
                say "o commit $(git -C "$tree" log -1 --format=%h "$c") de $base nao aplica na main: ficou de fora"; }
        done
    fi
    for p in "$HERE"/probes/*.patch; do
        # the other lab patches with "_" too (_probe-ns: the clock of the probes, 2026-11-02): the build that left it
        # out stopped on probe_ns in nvdec.c. _ios-macho and _autorun-ios go on below
        case $(basename "$p" .patch) in _ios-macho | _autorun-ios | pcs-at | auto-*) continue ;; esac
        # with less context (-C1) when a new main moved the lines around the probe (2026-11-02)
        git -C "$tree" apply --recount "$p" 2> /dev/null || git -C "$tree" apply --recount -C1 "$p" 2> /dev/null ||
            say "$(basename "$p" .patch) nao aplica: ficou de fora"
    done
fi
[ -n "$keep" ] || for p in "$HERE"/probes/_ios-macho.patch "$HERE"/probes/_autorun-ios.patch; do
    git -C "$tree" apply "$p" || die "$(basename "$p") nao aplica em $tree"
done
say "arvore: $(git -C "$tree" describe --always --dirty --abbrev=8)"

if [ -n "$recompile" ]; then
    say "1. o recompilador de macOS"
    (cd "$tree" && cmake --preset macos -DLLVM_DIR="$LLVM_MACOS" > /dev/null && nice -n 10 cmake --build --preset macos --parallel "$JOBS") \
        > "$st/build-macos.txt" 2>&1 || die "build de macOS ($st/build-macos.txt)"
    say "2. o pacote do jogo em Mach-O"
    SRC=$tree PACKS=$HOME/Documents/ScarletNX/lab/packs-ios-static SNX_IOS_TRIPLE=arm64-apple-ios16.0 nice -n 10 \
        "$HOME/Documents/ScarletNX/lab/iphone/recompile-ios.sh" "$id" > "$st/recompile.txt" 2>&1 || die "recompile ($st/recompile.txt)"
fi
pack=$HOME/Documents/ScarletNX/lab/packs-ios-static/$id/${id}_code.snxobj
[ -f "$pack" ] || die "sem o pacote Mach-O $pack: rode sem --no-recompile"

say "3. a biblioteca do jogo, os helpers e a entrada"
rm -rf "$st/objs" && mkdir -p "$st/objs"
python3 -I - "$pack" "$st/objs" <<'PY' || die "o pacote nao abriu"
import os, struct, sys
with open(sys.argv[1], "rb") as f:
    if f.read(8) != b"snx-objs":
        sys.exit("not a pack")
    n = struct.unpack("<Q", f.read(8))[0]
    for i in range(n):
        size = struct.unpack("<Q", f.read(8))[0]
        open(os.path.join(sys.argv[2], "o%04d.o" % i), "wb").write(f.read(size))
PY
file "$st/objs/o0000.o" | grep -q "Mach-O" || die "os objetos do pacote nao sao Mach-O (o _ios-macho.patch entrou no recompilador?)"
rm -f "$st/libgame.a"
xcrun ar rcs "$st/libgame.a" "$st"/objs/*.o || die "ar"
rm -rf "$st/objs"
sdk=$(xcrun --sdk iphoneos --show-sdk-path)
# rtlib.c as the iOS build compiles it (src/common/cpu/recompiler/llvm/CMakeLists.txt, -std=gnu23 since main moved to C23), with the Mach-O triple
clang -arch arm64 -isysroot "$sdk" -std=gnu23 -D_FORTIFY_SOURCE=0 -O2 -fvisibility=hidden -w -fno-semantic-interposition \
    -foptimize-sibling-calls -fno-stack-protector -mno-outline-atomics -fPIC --target=arm64-apple-ios16.0 \
    -I "$tree/src" -c "$tree/src/common/cpu/recompiler/llvm/rtlib.c" -o "$st/rtlib.o" 2> "$st/rtlib.txt" ||
    die "rtlib.c ($st/rtlib.txt)"
printf '%s\n' '/* LAB (ios_sem_jit.sh): the game linked into the app, for main.c weak snx_module_static */' \
    'struct SnxModule;' 'const struct SnxModule* snx_module(void);' \
    'const struct SnxModule* snx_module_static(void);' \
    'const struct SnxModule* snx_module_static(void) { return snx_module(); }' \
    '/* the route list of the pack (2026-11-05): main.c with static-routes.patch reads it, as load_pack does */' \
    'struct SnxRoutes;' 'const struct SnxRoutes* snx_routes(void);' 'const struct SnxRoutes* snx_routes_static(void);' \
    'const struct SnxRoutes* snx_routes_static(void) { return snx_routes(); }' > "$st/entrada.c"
clang -arch arm64 -isysroot "$sdk" --target=arm64-apple-ios16.0 -O2 -c "$st/entrada.c" -o "$st/entrada.o" || die "entrada.c"

say "4. o app de iOS com o jogo ligado (build/ios-static)"
(cd "$tree" && cmake --preset ios -B build/ios-static -DLLVM_DIR="$LLVM_IOS" -DSNX_MOLTENVK="$MOLTENVK_IOS" \
    "-DCMAKE_EXE_LINKER_FLAGS=$st/entrada.o $st/rtlib.o $st/libgame.a" > /dev/null &&
    nice -n 10 cmake --build build/ios-static --parallel "$JOBS") > "$st/build-ios.txt" 2>&1 ||
    die "build de iOS ($st/build-ios.txt: $(grep -m1 -E 'error|duplicate symbol|Undefined' "$st/build-ios.txt" | cut -c1-160))"
rm -rf "$tree/out-static"
(cd "$tree" && cpack --config build/ios-static/CPackConfig.cmake -B out-static > /dev/null) || die "cpack"
ipa=$tree/out-static/ScarletNX-ios-arm64.ipa
[ -f "$ipa" ] || die "sem o IPA em $tree/out-static"
say "IPA: $ipa ($(du -h "$ipa" | cut -f1))"
[ -n "$keep" ] || git -C "$tree" checkout -q -- .
[ -n "$install" ] || exit 0

say "5. assinar e instalar no iPhone"
out=$HOME/Documents/ScarletNX/lab/ios-signed-static/$(date +%Y-%m-%d_%H%M)
mkdir -p "$out"
sh "$tree/scripts/apple-resign.sh" "$ipa" --team "$TEAM" --bundle "$BUNDLE" --identity "$IDENTITY" --device "$UDID" \
    --out "$out" > "$st/install.txt" 2>&1 || die "assinatura ou instalacao ($st/install.txt: $(tail -2 "$st/install.txt" | tr '\n' ' ' | cut -c1-160))"
say "instalado: o app com $id dentro, sem JIT ($out)"
