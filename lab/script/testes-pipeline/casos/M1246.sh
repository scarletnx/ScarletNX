# caso M1246: checar todas as probes logo depois de atualizar a base, e gravar cada passo do fps_base_build no build-fps.txt
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    H=$OUT/M1246-repo; rm -rf "$H"; mkdir -p "$H"
    git init -q "$H"
    git -C "$H" config user.email "t@t"
    git -C "$H" config user.name "t"
    git -C "$H" config commit.gpgsign false
    printf '%s\n' "linha 1" "linha 2" "linha 3" > "$H/a.c"
    git -C "$H" add a.c && git -C "$H" commit -qm "base inicial"
    head_base=$(git -C "$H" rev-parse --short=9 HEAD)
    
    # Criar probes falsas
    PDIR=$OUT/M1246-probes; rm -rf "$PDIR"; mkdir -p "$PDIR"
    # probe 1: aplica na base
    cat << 'EOF' > "$PDIR/ok.patch"
diff --git a/a.c b/a.c
--- a/a.c
+++ b/a.c
@@ -1,3 +1,4 @@
 linha 1
+linha probe ok
 linha 2
 linha 3
EOF
    # probe 2: falha na base
    cat << 'EOF' > "$PDIR/quebrada.patch"
diff --git a/a.c b/a.c
--- a/a.c
+++ b/a.c
@@ -1,3 +1,3 @@
-linha inexistente
+linha quebrada
 linha 2
 linha 3
EOF

    # Arquivo de MELHORIAS falso
    F_MD=$OUT/M1246-MELHORIAS.md
    printf '%s\n' "# MELHORIAS" "- **M1**, aberta: entrada anterior" > "$F_MD"

    # Teste 1: porta_probes.py --checa-probes abre entrada de prioridade 9 para probe quebrada
    python3 -I "$HERE/porta_probes.py" "$H" "$PDIR" --checa-probes --categoria "Script" --md "$F_MD"
    echo "entradas criadas: $(grep -c '^\- \*\*M' "$F_MD")"
    grep -E '^\- \*\*M|prioridade:|chave:' "$F_MD" | sed "s/$head_base/HEADBASE/g"

    # Teste 2: fps_base_build escreve passos em build-fps.txt
    RUN=$OUT/M1246-run; rm -rf "$RUN"; mkdir -p "$RUN"
    TESTE=$H
    SRC=$H
    limpa_teste() { echo "limpeza ok"; return 0; }
    apply_base() { echo "base ok"; return 0; }
    probe_patch() { echo "$PDIR/ok.patch"; }
    aplica_lab() { echo "aplicou probe $2"; return 0; }
    wait_machine_free() { :; }
    antes_de_pesar() { return 1; }  # pula a compilacao real no teste
    eval "$(awk '/^fps_base_build\(\) *\{/,/^}/' "$HERE/lib/jogar-fps.sh")"
    fps_base_build || :
    echo "build-fps existe: $([ -f "$RUN/build-fps.txt" ] && echo sim)"
    cat "$RUN/build-fps.txt"
) > "$OUT/M1246.txt" 2>&1
printf '%s\n' "checa_probes: quebrada.patch falhou em M1246-repo, M2 aberta" \
    "entradas criadas: 2" \
    "- **M1**, aberta: entrada anterior" \
    "- **M2**, aberta: Corrigir a probe quebrada para a M1246-repo (HEADBASE), porque ela nao aplica." \
    "  - chave: probe-falha:M1246-probes:quebrada:HEADBASE" \
    "  - prioridade: 9" \
    "build-fps existe: sim" \
    "limpeza ok" \
    "base ok" \
    "aplicou probe $OUT/M1246-probes/ok.patch" \
    "aplicou probe $OUT/M1246-probes/ok.patch" > "$OUT/M1246.esperado"
compara M1246 "$OUT/M1246.txt" "$OUT/M1246.esperado" || falhas=$((falhas + 1))
