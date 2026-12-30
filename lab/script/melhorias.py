# melhorias.py: loader for melhorias/parte-NN.py (M1258)
import glob, os
HERE = os.path.dirname(os.path.abspath(__file__))
for _p in sorted(glob.glob(os.path.join(HERE, "melhorias", "parte-*.py"))):
    with open(_p, encoding="utf-8") as _f:
        exec(compile(_f.read(), _p, "exec"), globals())
