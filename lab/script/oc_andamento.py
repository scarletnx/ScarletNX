"""oc_andamento.py (M1272): the progress log of the model calls of oc.ask, for lib/hora.pl.

A step that waits up to 600 s for each model showed only "ainda rodando, sem saida ha N min". Now, when SNX_ANDAMENTO
names a file (andamento in lib/config.sh), each call writes lines into a log next to it, and the path of that log goes
into SNX_ANDAMENTO, so hora.pl gives the last line each minute:
    13:02:11 aplica_melhoria: opencode-go/glm-5.3 (1 de 9), 0 min de 600 s     (before the call)
    13:06:11 aplica_melhoria: opencode-go/glm-5.3 (1 de 9), 4 min de 600 s     (each minute of the call)
    13:12:11 aplica_melhoria: opencode-go/glm-5.3 timeout em 600 s             (after the call)
Without SNX_ANDAMENTO nothing is written. SNX_OC_ANDAMENTO_PASSO: seconds between the minute lines (60; the self-test
uses 1).
"""
import os, threading, time

_E = {"pont": None, "antes": None, "log": None, "parar": None, "fio": None, "modelo": None}


def _escreve(texto):
    try:
        with open(_E["log"], "a", encoding="utf-8") as f:
            f.write("%s %s\n" % (time.strftime("%H:%M:%S"), texto))
    except OSError:
        pass


def _minutos(etapa, modelo, pos, total, limite, t0, parar, passo):
    while not parar.wait(passo):
        _escreve("%s: %s (%d de %d), %d min de %d s" % (etapa, modelo, pos, total, int((time.time() - t0) / 60), limite))


def inicio(etapa, modelo, pos, total, limite):
    """Before a call: the line of the model, and the thread of the minute lines."""
    fim(None, None)
    pont = os.environ.get("SNX_ANDAMENTO")
    if not pont:
        return
    try:
        if _E["pont"] != pont:
            _E["pont"] = pont
            _E["log"] = os.path.join(os.path.dirname(os.path.abspath(pont)), "oc-andamento.log")
        with open(pont, encoding="utf-8") as f:
            _E["antes"] = f.read()
        with open(pont, "w", encoding="utf-8") as f:
            f.write(_E["log"] + "\n")
    except OSError:
        _E["pont"] = None
        return
    _E["modelo"] = (etapa, modelo)
    _escreve("%s: %s (%d de %d), 0 min de %d s" % (etapa, modelo, pos, total, limite))
    try:
        passo = float(os.environ.get("SNX_OC_ANDAMENTO_PASSO") or 60)
    except ValueError:
        passo = 60.0
    _E["parar"] = threading.Event()
    _E["fio"] = threading.Thread(target=_minutos, args=(etapa, modelo, pos, total, limite, time.time(), _E["parar"],
                                                        passo), daemon=True)
    _E["fio"].start()


def fim(t0, res):
    """After a call: stop the minute lines, write the result and the time, and give the pointer back."""
    if _E["parar"]:
        _E["parar"].set()
        _E["parar"] = None
    if not _E["pont"] or not _E["modelo"]:
        return
    etapa, modelo = _E["modelo"]
    _E["modelo"] = None
    if t0 is not None:
        _escreve("%s: %s %s em %d s" % (etapa, modelo, "ok" if res == "ok" else res, time.time() - t0))
    try:
        if _E["antes"] is not None:
            with open(_E["pont"], "w", encoding="utf-8") as f:
                f.write(_E["antes"])
    except OSError:
        pass
