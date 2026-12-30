# caso M1263: a dupla revisao do juiz recebe o diff, e nao o marcador com NUL (embedded null byte)
casos=$((casos + 1))
(   unset SNX_CLAUDE
    cat > "$OUT/M1263.py" <<'PY'
import sys, types, tempfile
here = sys.argv[1]
sys.path.insert(0, here)
sys.argv = ["aplica_melhoria.py", tempfile.mkstemp()[1]]   # its top level needs a file
src = open(here + "/aplica_melhoria.py").read()
src = src[:src.index("for _s in (signal.SIGHUP")]   # the module without main()
oc = types.ModuleType("oc"); seen = []
oc.FREE = []; oc._ONLINE_FALHOU = False
oc.copia_leitura = lambda d: tempfile.mkdtemp()
oc.online_primeiro = lambda name, system, user, **k: (seen.append(user), ("OK", "falso/r"))[1]
sys.modules["oc"] = oc
ns = {"__file__": here + "/aplica_melhoria.py", "__name__": "caso"}
exec(compile(src, ns["__file__"], "exec"), ns)
ns["QUEM"][0] = "p/m"
r = ns["review"]({"ideia": "x", "mudanca": "y"}, ["categoria.py", "oc.py"])
print("revisao:", r, "revisores:", len(seen), "com NUL:", sum("\0" in u for u in seen))
PY
    python3 -I "$OUT/M1263.py" "$HERE" 2>/dev/null
) > "$OUT/M1263.txt" 2>&1
printf '%s\n' "revisao: None revisores: 2 com NUL: 0" > "$OUT/M1263.esperado"
compara M1263 "$OUT/M1263.txt" "$OUT/M1263.esperado" || falhas=$((falhas + 1))
