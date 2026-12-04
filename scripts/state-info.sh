#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
#
# What a save state holds, read from its 512-byte header. Nothing is loaded and nothing is written: a player's states are
# read here, never changed.
#
#   state-info.sh <game folder>            every state in its states/
#   state-info.sh <state file> [...]       the ones named
#   state-info.sh --verify <folder|file>   also decompress every section, which is the check the reader makes on load
#
# The verdict answers the question a session asks before a run: does this state load on this build, at this game's code?
# It compares the header with the game folder's <id>.abi (the code that was compiled) and with the layout of the state
# file in this source tree.

set -u

usage() {
    echo "usage: $0 <game folder> | <state file> [...]" >&2
    exit 2
}

verify=0
if [ "${1:-}" = "--verify" ]; then verify=1; shift; fi
[ $# -ge 1 ] || usage

# The source tree that holds this script, for the layout the state file must have.
here=$(dirname "$0")
root=$(cd "$here/.." 2>/dev/null && pwd) || root=""
format_now=""
if [ -n "$root" ] && [ -f "$root/src/common/utilities/state_header.h" ]; then
    format_now=$(sed -n 's/^#define SNX_STATE_FORMAT[[:space:]]*\([0-9][0-9]*\).*/\1/p' \
        "$root/src/common/utilities/state_header.h" | head -1)
fi

u32() { od -An -tu4 -j "$2" -N 4 -v "$1" 2>/dev/null | tr -d ' \n'; }
u64() { od -An -tu8 -j "$2" -N 8 -v "$1" 2>/dev/null | tr -d ' \n'; }
str() { dd if="$1" bs=1 skip="$2" count="$3" 2>/dev/null | tr -d '\000'; }

# Every section's bytes decompressed and their content checksums tested, which is what the reader does as it loads. zstd
# writes those checksums, so the host's zstd tests them; without it the body stays unchecked and the line says so.
verify_body() {
    f=$1
    if ! command -v zstd >/dev/null 2>&1; then
        echo "  verify  UNCHECKED: zstd is not on PATH, and the reader's checksums are zstd's (install it: brew install zstd)"
        return 0
    fi
    table=$(u64 "$f" 48); ns=$(u32 "$f" 56)
    case "$ns" in ''|*[!0-9]*) echo "  verify  UNCHECKED: its table cannot be read"; return 0;; esac
    i=0; bad=0
    while [ "$i" -lt "$ns" ]; do
        at=$((table + i * 40))
        tag=$(dd if="$f" bs=1 skip="$at" count=8 2>/dev/null | tr -d '\000')
        off=$(u64 "$f" $((at + 16))); stored=$(u64 "$f" $((at + 24))); plain=$(u64 "$f" $((at + 32)))
        if tail -c "+$((off + 1))" "$f" | head -c "$stored" | zstd -t >/dev/null 2>&1; then
            printf '  %-8s ok, %s of content\n' "${tag:-?}" "$(size "$plain")"
        else
            printf '  %-8s FAILS its checksum at %s\n' "${tag:-?}" "$(size "$off")"
            bad=$((bad + 1))
        fi
        i=$((i + 1))
    done
    if [ "$bad" = 0 ]; then
        echo "  verify  every section's frames and content checksums hold"
    else
        echo "  verify  $bad section(s) do not verify: the reader would refuse this state"
    fi
    return 0
}

# The sections and their table: a state whose file is shorter than the table says is damaged, and the reader would refuse
# it after a load attempt. Every entry is a tag, a schema, an offset, the bytes on disk and the bytes it stands for.
body_check() {
    f=$1; bytes=$2
    table=$(u64 "$f" 48); ns=$(u32 "$f" 56)
    if [ -z "$table" ] || [ -z "$ns" ] || [ "$ns" -gt 64 ]; then
        echo "  body    NOT READABLE: its section table is damaged"
        return 1
    fi
    i=0; end=0
    while [ "$i" -lt "$ns" ]; do
        at=$((table + i * 40))
        off=$(u64 "$f" $((at + 16)))
        stored=$(u64 "$f" $((at + 24)))
        if [ -z "$off" ] || [ -z "$stored" ]; then
            echo "  body    NOT READABLE: its section table is damaged"
            return 1
        fi
        [ $((off + stored)) -gt "$end" ] && end=$((off + stored))
        i=$((i + 1))
    done
    tabend=$((table + ns * 40))
    if [ "$end" -gt "$bytes" ] || [ "$tabend" -gt "$bytes" ]; then
        printf '  body    TRUNCATED: its table needs %s, the file holds %s\n' "$(size "$end")" "$(size "$bytes")"
        return 1
    fi
    printf '  body    %d section%s, complete (the reader checks each frame as it decompresses)\n' \
        "$ns" "$([ "$ns" = 1 ] || echo s)"
    return 0
}

# A unix time as the local clock reads it, on BSD date and on GNU date.
when() {
    date -r "$1" '+%Y-%m-%d %H:%M' 2>/dev/null || date -d "@$1" '+%Y-%m-%d %H:%M' 2>/dev/null || echo "?"
}

# h:mm:ss.mmm of guest time, and "3.2 GiB" of a file, for a line a person reads.
guest() {
    s=$(( $1 / 1000000000 )); ms=$(( ($1 % 1000000000) / 1000000 ))
    printf '%d:%02d:%02d.%03d' $((s / 3600)) $(((s % 3600) / 60)) $((s % 60)) "$ms"
}
size() {
    b=$1
    if [ "$b" -ge 1073741824 ]; then
        printf '%d.%d GiB' $((b / 1073741824)) $(( (b % 1073741824) * 10 / 1073741824 ))
    else
        printf '%d MiB' $((b / 1048576))
    fi
}

# The game's own stamp: its .abi holds the ABI and the stamp on the first line, then the line that says how the code was made.
abi_want=""
stamp_want=""
folder_of() {
    d=$(dirname "$1")
    [ "$(basename "$d")" = "states" ] && d=$(dirname "$d")
    echo "$d"
}

total_n=0
total_b=0

report() {
    f=$1
    [ -f "$f" ] || { echo "  $f: no such file"; return; }
    bytes=$(wc -c < "$f" | tr -d ' ')
    total_n=$((total_n + 1))
    total_b=$((total_b + bytes))
    magic=$(dd if="$f" bs=1 count=8 2>/dev/null)
    if [ "$magic" != "SNXSTATE" ]; then
        echo "  $f: not a save state (its first 8 bytes are not SNXSTATE)"
        return
    fi
    folder=$(folder_of "$f")
    name=$(basename "$f")
    title=$(u64 "$f" 16)
    abi=$(u32 "$f" 12)
    fmt=$(u32 "$f" 8)
    gns=$(u64 "$f" 32)
    created=$(u64 "$f" 24)
    tw=$(u32 "$f" 40)
    th=$(u32 "$f" 44)

    abi_want=""
    if [ -f "$folder/$(basename "$folder").abi" ]; then
        abi_want=$(sed -n '1p' "$folder/$(basename "$folder").abi" | tr -d ' \r' | cut -d' ' -f1)
    fi

    printf '%s  (%s)\n' "$name" "$(size "$bytes")"
    printf '  guest   %s of gameplay, saved %s\n' "$(guest "$gns")" "$(when "$created")"
    printf '  title   0x%016x\n' "$title"
    printf '  layout  %s%s\n' "$fmt" "${format_now:+ (this source tree writes $format_now)}"
    printf '  code    ABI %s%s\n' "$abi" "${abi_want:+ (this game was compiled as ABI $abi_want)}"
    printf '  stamp   %s\n' "$(str "$f" 160 64)"
    printf '  runtime %s\n' "$(str "$f" 64 96)"
    printf '  thumb   %sx%s\n' "$tw" "$th"
    body_ok=1
    body_check "$f" "$bytes" || body_ok=0
    [ "$verify" = 1 ] && verify_body "$f"

    verdict=""
    [ "$body_ok" = 0 ] && verdict="damaged: the file is shorter than its own table says, so the reader would refuse it"
    [ -z "$verdict" ] && [ -n "$format_now" ] && [ "$fmt" != "$format_now" ] && verdict="another layout of the state file: save it again on this build"
    [ -z "$verdict" ] && [ -n "$abi_want" ] && [ "$abi" != "$abi_want" ] && verdict="saved by a ScarletNX whose recompiled code differs (ABI $abi, not $abi_want): save it again"
    if [ -z "$verdict" ]; then
        printf '  verdict it loads here: the layout, the code and this game agree\n'
    else
        printf '  verdict NOT this build: %s\n' "$verdict"
    fi
    printf '  load it cd "%s" && scripts/state-run.sh "%s" load <ms>:%s\n' \
        "$root" "$folder" "$(basename "$f" | sed 's/^.*\.\([0-9][0-9]*\)\.snxstate$/\1/')"
}

if [ -d "$1" ]; then
    d=$1
    [ -d "$d/states" ] && d=$d/states
    found=0
    for f in "$d"/*.snxstate; do
        [ -f "$f" ] || continue
        report "$f"
        found=1
    done
    if [ "$found" = 1 ]; then
        printf '  %d state%s, %s in all' "$total_n" "$([ "$total_n" = 1 ] || echo s)" "$(size "$total_b")"
        printf ' (delete the ones this session wrote when the work ends)\n'
    else
        echo "  no .snxstate in $d"
    fi
else
    for f in "$@"; do
        report "$f"
    done
fi
