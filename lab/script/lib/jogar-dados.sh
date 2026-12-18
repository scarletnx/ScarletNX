# lib/jogar-dados.sh: the data of the game (<id>_data: exefs and RomFS) in the app on the iPhone. snx-etapas.sh sources it.
# Fernando, 2026-12-10: the passes must run with no person. With the data on the iPhone, the game ini gets source= empty,
# and the game does not read the dump in the Files app. iOS loses the access to that dump on each launch, and the
# launcher then asks for the file in the picker. No script can answer the picker, and two pre-flights stopped there.

# _dados_faltam ID PACK: the files of PACK/ID_data that the iPhone does not have, or has with another size, one a line
_dados_faltam() {
    local id=$1 pack=$2 d f n r
    # a pipe, not a process substitution (the descritores case): the loop only prints
    (cd "$pack" && find "${id}_data" -type d | sort) | while IFS= read -r d; do
        r=$(limite 30 afcclient $(rede) -u "$UDID" --container "$BUNDLE" -- ls -l "Documents/recompiled/$id/$d" 2>/dev/null </dev/null) || r=""
        for f in "$pack/$d"/*; do
            [ -f "$f" ] || continue
            n=$(wc -c < "$f" | tr -d ' ')
            printf '%s\n' "$r" | awk -v n="$n" -v b="${f##*/}" '$5 == n && $NF == b {f=1} END {exit !f}' ||
                printf '%s\n' "${f#"$pack"/}"
        done
    done
}

# ios_garante_dados ID: sends the files that are missing (one time, up to 30 min for the RomFS of 5 GB), then sets
# IOS_SEM_SOURCE=1, so ios_fps empties source= in the game ini. With no pack on the Mac, or with no answer from the
# iPhone, IOS_SEM_SOURCE stays empty, and the game uses the source= of its ini, as before
ios_garante_dados() {
    local id=$1 pack=$PACKS/$1 f falta t0
    IOS_SEM_SOURCE=""
    [ -d "$pack/${id}_data" ] || { aviso "iPhone: o Mac nao tem $pack/${id}_data: o jogo usa o source= do ini"; return 0; }
    # an iPhone that does not answer must not look like an iPhone with no data: that sends 5 GB again
    limite 30 afcclient $(rede) -u "$UDID" --container "$BUNDLE" -- ls "Documents/recompiled/$id" >/dev/null 2>&1 ||
        { aviso "iPhone: nao li Documents/recompiled/$id: o jogo usa o source= do ini"; return 0; }
    falta=$(_dados_faltam "$id" "$pack")
    if [ -n "$falta" ]; then
        info "iPhone: mando $(printf '%s\n' "$falta" | wc -l | tr -d ' ') arquivo(s) de ${id}_data (uma vez so, ate 30 min)..."
        # fd 3: devicectl, the fallback of phone_put, reads stdin
        while IFS= read -r f <&3; do
            t0=$(date +%s)
            limite 20 afcclient $(rede) -u "$UDID" --container "$BUNDLE" -- mkdir "Documents/recompiled/$id/$(dirname "$f")" >/dev/null 2>&1
            (cd "$pack" && phone_put "$f" "Documents/recompiled/$id/$f") ||
                { aviso "iPhone: $f nao foi (o Wi-Fi caiu?): o jogo usa o source= do ini nesta run"; return 0; }
            info "iPhone: $f ($(( $(date +%s) - t0 )) s)"
        done 3<<< "$falta"
    fi
    IOS_SEM_SOURCE=1
}
