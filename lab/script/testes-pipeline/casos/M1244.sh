# caso M1244: valida_item.sh faz as checagens mecanicas de uma rodada do implementa.py, e so um patch que passa em todas chega na revisao do Claude
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    export GIT_CONFIG_GLOBAL=/dev/null
    A=$OUT/M1244; rm -rf "$A"; mkdir -p "$A/repo/src/nx"
    git -C "$A/repo" init -q -b main
    git -C "$A/repo" config user.name t; git -C "$A/repo" config user.email t@t
    git -C "$A/repo" config commit.gpgsign false
    cat > "$A/repo/src/nx/main.c" <<'EOF'
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <stdlib.h>
int main(void) {
    return 0;
}
EOF
    cat > "$A/repo/build.sh" <<'EOF'
#!/bin/sh
cc -c src/nx/main.c -o /dev/null
EOF
    chmod +x "$A/repo/build.sh"
    git -C "$A/repo" add -A; git -C "$A/repo" commit -q -m "base"

    cat > "$A/item.txt" <<'EOF'
STEP 1: implement feature
file: src/nx/main.c
check: compile
EOF

    # 1. Patch que nao compila:
    cat > "$A/bad_compile.diff" <<'EOF'
--- a/src/nx/main.c
+++ b/src/nx/main.c
@@ -4,3 +4,4 @@
 int main(void) {
+    this_does_not_compile syntax_error ;;;
     return 0;
 }
EOF

    # 2. Patch com getenv novo (fora da lista permitida):
    cat > "$A/bad_getenv.diff" <<'EOF'
--- a/src/nx/main.c
+++ b/src/nx/main.c
@@ -4,3 +4,4 @@
 int main(void) {
+    const char *x = getenv("UNAPPROVED_VAR"); (void)x;
     return 0;
 }
EOF

    # 3. Patch bom:
    cat > "$A/good.diff" <<'EOF'
--- a/src/nx/main.c
+++ b/src/nx/main.c
@@ -4,3 +4,4 @@
 int main(void) {
+    const char *h = getenv("HOME"); (void)h;
     return 0;
 }
EOF

    # Teste 1: validacao direta do patch que nao compila (recusado antes da revisao)
    "$HERE/valida_item.sh" "$A/item.txt" "$A/repo" "$A/bad_compile.diff" > "$A/out_bad_compile.txt" 2>&1 || true
    echo "bad_compile rc: $(grep -c 'recusado antes da revisao: build falhou' "$A/out_bad_compile.txt")"

    # Teste 2: validacao direta do patch com getenv fora da lista (recusado antes da revisao)
    "$HERE/valida_item.sh" "$A/item.txt" "$A/repo" "$A/bad_getenv.diff" > "$A/out_bad_getenv.txt" 2>&1 || true
    echo "bad_getenv rc: $(grep -c 'recusado antes da revisao: regra CLAUDE.md: getenv fora da lista' "$A/out_bad_getenv.txt")"

    # Teste 3: validacao direta do patch bom (aprovado para revisao)
    "$HERE/valida_item.sh" "$A/item.txt" "$A/repo" "$A/good.diff" > "$A/out_good.txt" 2>&1 || true
    echo "good rc: $(grep -c 'valida_item: pronto para revisao do Claude' "$A/out_good.txt")"
    git -C "$A/repo" checkout -q main; git -C "$A/repo" reset -q --hard HEAD

    # Teste 3b: clang-format (falso, que recusa) e -fwrapv: recusados antes da revisao
    mkdir -p "$A/fakebin"; printf '#!/bin/sh\necho "clang-format: %s" "$*" >&2\nexit 1\n' > "$A/fakebin/clang-format"; chmod +x "$A/fakebin/clang-format"
    PATH="$A/fakebin:$PATH" "$HERE/valida_item.sh" "$A/item.txt" "$A/repo" "$A/good.diff" > "$A/out_fmt.txt" 2>&1 || true
    echo "clang-format recusou: $(grep -c 'recusado antes da revisao: clang-format falhou' "$A/out_fmt.txt")"
    git -C "$A/repo" checkout -q main; git -C "$A/repo" reset -q --hard HEAD
    cat > "$A/bad_wrapv.diff" <<'EOF2'
--- a/build.sh
+++ b/build.sh
@@ -1,2 +1,3 @@
 #!/bin/sh
 cc -c src/nx/main.c -o /dev/null
+# cc -fwrapv -c x.c
EOF2
    "$HERE/valida_item.sh" "$A/item.txt" "$A/repo" "$A/bad_wrapv.diff" > "$A/out_wrapv.txt" 2>&1 || true
    echo "wrapv recusou: $(grep -c -- '-fwrapv proibido' "$A/out_wrapv.txt")"
    git -C "$A/repo" checkout -q main; git -C "$A/repo" reset -q --hard HEAD

    # Teste 4: loop multi-rodadas com mock do implementa.py
    cat > "$A/mock_impl.py" <<'PY'
import sys, os
saida = next(x.split("=", 1)[1] for x in sys.argv if x.startswith("--saida="))
pula = next((x.split("=", 1)[1] for x in sys.argv if x.startswith("--pula=")), "")
p_dir = os.environ["TEST_DIR"]
if not pula:
    diff = open(os.path.join(p_dir, "bad_compile.diff")).read()
    model = "mock/model-bad-compile"
elif "mock/model-bad-getenv" not in pula:
    diff = open(os.path.join(p_dir, "bad_getenv.diff")).read()
    model = "mock/model-bad-getenv"
else:
    diff = open(os.path.join(p_dir, "good.diff")).read()
    model = "mock/model-good"

open(saida, "w").write(diff)
print("modelo: %s" % model)
print("patch: %s" % saida)
PY

    TEST_DIR="$A" SNX_IMPLEMENTA_PY="$A/mock_impl.py" "$HERE/valida_item.sh" "$A/item.txt" "$A/repo" > "$A/out_loop.txt" 2>&1 || true
    echo "loop rodadas: $(grep -c 'valida_item: rodada' "$A/out_loop.txt")"
    echo "loop build falhou: $(grep -c 'recusado antes da revisao: build falhou' "$A/out_loop.txt")"
    echo "loop getenv falhou: $(grep -c 'recusado antes da revisao: regra CLAUDE.md: getenv fora da lista' "$A/out_loop.txt")"
    echo "loop aprovado: $(grep -c 'valida_item: patch aprovado nas checagens mecanicas (modelo: mock/model-good)' "$A/out_loop.txt")"
    echo "loop pronto revisao: $(grep -c 'valida_item: pronto para revisao do Claude' "$A/out_loop.txt")"
    echo "branch ativa: $(git -C "$A/repo" branch --show-current | sed 's/-[0-9]*$//')"
) > "$OUT/M1244.txt" 2>&1

printf '%s\n' "bad_compile rc: 1" "bad_getenv rc: 1" "good rc: 1" "clang-format recusou: 1" "wrapv recusou: 1" \
    "loop rodadas: 3" "loop build falhou: 1" "loop getenv falhou: 1" \
    "loop aprovado: 1" "loop pronto revisao: 1" "branch ativa: valida-item" > "$OUT/M1244.esperado"
compara M1244 "$OUT/M1244.txt" "$OUT/M1244.esperado" || falhas=$((falhas + 1))
