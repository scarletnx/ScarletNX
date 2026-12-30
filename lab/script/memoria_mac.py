#!/usr/bin/env python3
# memoria_mac.py MODEL: wait until a local Ollama model fits in the memory of the Mac (Fernando, 2026-11-03: a large
# local model made the Mac almost stop while he worked). A model of more than 9B runs only when the peak of the memory
# that the Mac uses in a window of 5 min stays below 19 GB. Otherwise it watches another window of 5 min, and again.
# Fernando, 2026-11-03: the Mac uses 16.5 GB with only the Conductor open, so below 19 GB nothing else of his is open
# (the first rule, peak plus the model at 30 GB at most, let no critic run). A model that Ollama has loaded already
# runs at once: its memory is in the peak. A model of 9B or less runs at once.
# Env: SNX_MEM_PISO_GB (19), SNX_MEM_JANELA_S (300), SNX_MEM_MAX_JANELAS (2, only for a caller with a fallback), SNX_MEM_AMOSTRA_S (15), SNX_MEM_GATE=0 turns it off, and so does
# the file .trava-memoria-desligada beside this one.
# The lines of each wait go to stderr and to memoria_mac.log beside this file.
# In a terminal, the key i ends the wait at once (Fernando, 2026-11-04). He asked for Cmd+Shift+Enter, but the
# terminal does not send Cmd to the program, so the key is i, with no Enter. With no terminal (nohup), no key.
import json, os, re, select, subprocess, sys, termios, time, tty, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
GB = 10 ** 9
PISO = float(os.environ.get("SNX_MEM_PISO_GB", "19")) * GB
JANELA = float(os.environ.get("SNX_MEM_JANELA_S", "300"))
# the windows that a caller with a fallback waits before it gives up (2026-11-04, M108: 10 windows of 300 s, 49 min,
# for the ideas of a 27B model, and the generator waited two times more)
MAX_JANELAS = int(os.environ.get("SNX_MEM_MAX_JANELAS", "2"))
AMOSTRA = float(os.environ.get("SNX_MEM_AMOSTRA_S", "15"))
MAX_B = 9.0   # billions of parameters: a model above this waits for memory


def usada():
    """The memory that the Mac uses, in bytes: active, wired and compressed pages (as Activity Monitor counts it)."""
    out = subprocess.run(["vm_stat"], capture_output=True, text=True).stdout
    page = int(re.search(r"page size of (\d+) bytes", out).group(1))
    n = {k: int(v) for k, v in re.findall(r"^Pages ([a-z ]+?):\s+(\d+)\.", out, re.M)}
    return (n.get("active", 0) + n.get("wired down", 0) + n.get("occupied by compressor", 0)) * page


def _get(path):
    with urllib.request.urlopen("http://localhost:11434" + path, timeout=10) as r:
        return json.load(r)


def modelo(name):
    """(billions of parameters, size in bytes, loaded) of an Ollama model, or None when Ollama does not know it."""
    tag = next((m for m in _get("/api/tags").get("models", []) if m["name"] == name), None)
    if not tag:
        return None
    ps = tag.get("details", {}).get("parameter_size") or ""
    # the size in the name first: "qwen3.5-abliterated:9b" is a 9B model, though its card says 9.7B
    m = re.search(r"[:\-](\d+(?:\.\d+)?)b\b", name, re.I) or re.match(r"([\d.]+)\s*B", ps)
    # shortcut: with no parameter size and no size in the name, the file size decides (a 9B model at Q4 is near 6 GB)
    b = float(m.group(1)) if m else tag["size"] / GB * 1.5
    loaded = any(x.get("name") == name or x.get("model") == name for x in _get("/api/ps").get("models", []))
    return b, tag["size"], loaded


def cabe(pico, loaded):
    """True when a large model can run: Ollama has it already, or the Mac used less than PISO in the window."""
    return loaded or pico < PISO


def log(text):
    line = "%s memoria_mac: %s" % (time.strftime("%H:%M:%S"), text)
    print(line, file=sys.stderr, flush=True)
    try:
        with open(os.path.join(HERE, "memoria_mac.log"), "a", encoding="utf-8") as f:
            f.write(line + "\n")
    except OSError:
        pass


# the gate off while this file exists (Fernando, 2026-11-04: "pode ignorar a trava de memoria"): a pass that runs
# already keeps its environment, so SNX_MEM_GATE=0 cannot reach it. The wait checks it again at each window
DESLIGA = os.path.join(HERE, ".trava-memoria-desligada")
# the run of melhorias-todas.sh (SNX_MELHORIAS_RUN) whose wait gave up: the next call of the same run skips the local
# model at once while the memory is still above PISO, so that the 10 min of waiting do not repeat on each entry
DESISTIU = os.path.join(HERE, ".memoria-desistiu")
RUN = os.environ.get("SNX_MELHORIAS_RUN", "")


def _desistiu():
    try:
        return bool(RUN) and open(DESISTIU, encoding="utf-8").read().strip() == RUN
    except OSError:
        return False


def _marca_desistiu(sim):
    try:
        if sim:
            with open(DESISTIU, "w", encoding="utf-8") as f:
                f.write(RUN + "\n")
        elif os.path.exists(DESISTIU):
            os.remove(DESISTIU)
    except OSError:
        pass
# the key j: the gate off for the rest of the script that the person started (snx-etapas.sh exports this file, one for
# each start of the script). Fernando, 2026-11-04: "a letra j sirva para pular todos os checks de memoria"
PULA = os.environ.get("SNX_MEM_PULA", "")


def _tty():
    """The Terminal of this process (ttys000), or "". """
    try:
        return subprocess.run(["ps", "-o", "tty=", "-p", str(os.getpid())], capture_output=True, text=True,
                              timeout=5).stdout.strip().replace("?", "")
    except Exception:
        return ""


# the key j also holds for the Terminal where the person pressed it: a pass that started before SNX_MEM_PULA existed
# has no PULA, and its j did only what i does (2026-11-04 19:47). snx-etapas.sh removes this file of its Terminal at its
# start, so a new start begins with the gate on
_T = _tty()
PULA_TTY = os.path.join(HERE, "testes", ".memoria-pulada-tty-" + _T) if _T else ""


def tecla(segundos):
    """Wait up to segundos for the key i or j on the terminal: "i", "j", or "" when no key came. Others are dropped."""
    try:
        fd = os.open("/dev/tty", os.O_RDONLY | os.O_NONBLOCK)
    except OSError:
        time.sleep(segundos)
        return ""
    try:
        old = termios.tcgetattr(fd)
    except termios.error:
        os.close(fd)
        time.sleep(segundos)
        return ""
    # 2026-11-16: a worker of melhorias-paralelo.sh runs in its own process group, in the background. Its setcbreak
    # stopped it (SIGTTOU), with .llm-local.lock held, and the other two workers waited for 4 hours. The keys are only
    # for the process in the foreground
    if os.tcgetpgrp(fd) != os.getpgrp():
        os.close(fd)
        time.sleep(segundos)
        return ""
    try:
        tty.setcbreak(fd)
        fim = time.time() + segundos
        while (falta := fim - time.time()) > 0:
            if select.select([fd], [], [], falta)[0]:
                try:
                    k = os.read(fd, 64).strip().lower()[:1]
                    if k in (b"i", b"j"):
                        return k.decode()
                except BlockingIOError:
                    pass
        return ""
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, old)
        os.close(fd)


def na_tela(texto):
    """One line on the Terminal: the stderr of the callers goes to a file, and the person saw no answer to the key
    (2026-11-04)."""
    try:
        with open("/dev/tty", "w") as t:
            t.write("%s \033[1;32m%s\033[0m\n" % (time.strftime("%H:%M"), texto))
    except OSError:
        pass


def destaque(name, desde, pico=None):
    """A box on the Terminal for each wait. Its stderr can be a file (melhorias.py > melhorias.txt): on 2026-11-04 a
    round waited 47 min with no line on the screen. Fernando asked for the wait and the i key in a box"""
    agora = "" if pico is None else ", o pico dos ultimos %.0f s foi %.1f GB" % (JANELA, pico / GB)
    linhas = ["%s AGUARDANDO A MEMORIA DO MAC LIBERAR (ha %d min)" % (time.strftime("%H:%M"), (time.time() - desde) // 60),
              "%s precisa do Mac abaixo de %.0f GB%s" % (name, PISO / GB, agora),
              "Aperte i neste Terminal para ignorar a trava so nesta espera",
              "Aperte j para ignorar todas as travas de memoria ate o script terminar"]
    w = max(len(l) for l in linhas) + 2
    box = ["\033[1;30;43m" + " " * (w + 2) + "\033[0m"] + \
          ["\033[1;30;43m  " + l.ljust(w) + "\033[0m" for l in linhas] + ["\033[1;30;43m" + " " * (w + 2) + "\033[0m"]
    try:
        with open("/dev/tty", "w") as t:
            t.write("\n" + "\n".join(box) + "\n\n")
    except OSError:
        pass


# the keys of parar.py, the reader of the pass (lib/parar.sh exports PARAR_ARQ): .mem-j turns the gate off, and a .mem-i
# newer than a wait ends that wait
PARAR = os.environ.get("PARAR_ARQ", "")


def desligada():
    return (os.environ.get("SNX_MEM_GATE") == "0" or os.path.exists(DESLIGA) or bool(PULA and os.path.exists(PULA))
            or bool(PULA_TTY and os.path.exists(PULA_TTY)) or bool(PARAR and os.path.exists(PARAR + ".mem-j")))


def tecla_i(desde):
    """True when parar.py took the key i after desde."""
    try:
        return bool(PARAR) and os.path.getmtime(PARAR + ".mem-i") >= desde
    except OSError:
        return False


def espera(name, max_janelas=None):
    """Return True when the model fits. Never raises: a fault of this check must not stop a round. With max_janelas,
    return False after that many windows with no room: the caller then uses another model. With no max_janelas (the
    callers with no other model), it waits as long as it must."""
    if desligada():
        return True
    try:
        info = modelo(name)
    except Exception as ex:
        log("%s: sem resposta do Ollama (%s), roda sem a trava" % (name, str(ex)[:80]))
        return True
    if not info or info[0] <= MAX_B:
        return True
    b, size, loaded = info
    agora = usada()
    if cabe(agora, loaded):
        # no window when the Mac has room now, or Ollama has the model already
        log("%s (%.0fB, %.1f GB%s): usa %.1f GB agora, abaixo de %.0f GB, roda" % (
            name, b, size / GB, ", ja carregado" if loaded else "", agora / GB, PISO / GB))
        _marca_desistiu(False)   # the memory fell: the next wait is a new one
        return True
    if max_janelas is not None and _desistiu():
        log("%s (%.0fB, %.1f GB): usa %.1f GB, acima de %.0f GB, e a espera anterior desta execucao desistiu: nao espera, o chamador usa outro modelo" % (
            name, b, size / GB, agora / GB, PISO / GB))
        return False
    desde = time.time()
    destaque(name, desde)
    log("%s (%.0fB): espera a memoria (pico abaixo de %.0f GB em %.0f s). Aperte i para ignorar a trava nesta espera, ou j para todas ate o script terminar" % (
        name, b, PISO / GB, JANELA))
    janelas = 0
    while True:
        if desligada():
            log("%s: a trava esta desligada (%s), roda" % (name, os.path.basename(DESLIGA)))
            return True
        pico, fim = 0, time.time() + JANELA
        while True:
            pico = max(pico, usada())
            if time.time() >= fim:
                break
            k = tecla(AMOSTRA) or ("i" if tecla_i(desde) else "")
            if k == "j":
                # j: this model and every later one run now, with no wait for memory and never Opus in their place
                for f in (PULA, PULA_TTY):
                    if f:
                        try:
                            open(f, "w").close()
                        except OSError:
                            pass
                log("%s: a pessoa apertou j, todas as travas de memoria ficam fora ate o script terminar" % name)
                na_tela("Tecla j: %s roda agora, e os proximos modelos tambem rodam sem esperar a memoria" % name)
                return True   # not None: for a caller with max_janelas, a false value means "use Opus" (M108)
            if k:
                log("%s: a pessoa apertou %s, roda sem esperar a trava" % (name, k))
                na_tela("Tecla i: %s roda agora, sem esperar a memoria" % name)
                return True
        try:
            _, _, loaded = modelo(name) or info   # loaded in the window by another call
        except Exception:
            pass   # no answer from Ollama: keeps the loaded of before
        if cabe(pico, loaded):
            log("%s (%.0fB, %.1f GB%s): pico de %.1f GB em %.0f s, abaixo de %.0f GB, roda" % (
                name, b, size / GB, ", ja carregado" if loaded else "", pico / GB, JANELA, PISO / GB))
            return True
        janelas += 1
        if max_janelas is not None and janelas >= max_janelas:
            log("%s (%.0fB, %.1f GB): pico de %.1f GB em %.0f s, e ja foram %d janelas: desiste, o chamador usa outro modelo" % (
                name, b, size / GB, pico / GB, JANELA, janelas))
            _marca_desistiu(True)
            return False
        log("%s (%.0fB, %.1f GB): pico de %.1f GB em %.0f s, de %.0f GB ou mais, espera mais %.0f s" % (
            name, b, size / GB, pico / GB, JANELA, PISO / GB, JANELA))
        destaque(name, desde, pico)


if __name__ == "__main__":
    espera(sys.argv[1])
