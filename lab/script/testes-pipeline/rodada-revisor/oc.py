# a fake oc for testa-pipeline.sh: the "simples" and "claro" lenses find a problem, the others say OK (MOCK_GERAL)
import os


def ask(q, *a):
    if "only one thing" in q and "simpler change" in q:
        return "PROBLEM: step 2 repeats align_up of bits.h", "x/fake"
    if "only one thing" in q and "never saw this project" in q:
        return "PROBLEM: step 1 names no value", "x/fake"
    return (os.environ.get("MOCK_GERAL", "OK") if "only one thing" not in q else "OK"), "x/fake"


ask_claude = ask
# level 1 asks the models of FREE that wrote no patch (validate_step.py, USADOS)
FREE, CLAUDE = ["x/fake"], ["fake-claude"]


def ordena(models):
    return list(models)


# level 2 (2026-11-15): the local reviewer through pede_local. The answer names no model: the caller gives the name
REVISOR_LOCAL_TIMEOUT = 1


def pede_local(body, timeout, url=None):
    return {"message": {"content": "OK"}}


# as the real oc.pede_local_com_memoria: no memory in the windows, RuntimeError (the caller asks the online models)
def pede_local_com_memoria(body, timeout, url=None):
    import memoria_mac
    if not memoria_mac.espera(body.get("model", ""), memoria_mac.MAX_JANELAS):
        raise RuntimeError("sem memoria em %d janelas" % memoria_mac.MAX_JANELAS)
    return pede_local(body, timeout, url)
