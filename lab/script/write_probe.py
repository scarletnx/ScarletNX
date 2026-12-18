# write_probe.py: runs write_probe_partes/parte-NN.py in order, in this module's namespace (M1262). The parts are slices of the old file.
import glob, os
HERE = os.path.dirname(os.path.abspath(__file__))
for _p in sorted(glob.glob(os.path.join(HERE, "write_probe_partes", "parte-*.py"))):
    with open(_p, encoding="utf-8") as _f:
        exec(compile(_f.read(), _p, "exec"), globals())
