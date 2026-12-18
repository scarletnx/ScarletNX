# investigate.py: runs investigate/parte-NN.py in order, in this module's namespace (M1261). The parts are slices of the old file.
import glob, os
HERE = os.path.dirname(os.path.abspath(__file__))
for _p in sorted(glob.glob(os.path.join(HERE, "investigate", "parte-*.py"))):
    with open(_p, encoding="utf-8") as _f:
        exec(compile(_f.read(), _p, "exec"), globals())
