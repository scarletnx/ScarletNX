#!/usr/bin/env python3
# parar.py ARQ CHAVE=TEXTO...: the key reader of a pass (M544, Fernando 2026-11-07 and 2026-11-10). lib/parar.sh starts it.
# Ctrl+Esc (or Esc: the terminal sends the same byte, 0x1b) asks when the pass stops. Each CHAVE=TEXTO is one level,
# in order, and "agora" and "continuar" come after them. A level goes into ARQ, and the scripts read it at their
# checkpoints (parar_pedido). "agora" sends SIGINT to the foreground group of the terminal, the same as Ctrl+C.
# An arrow or an F key also starts with ESC, but more bytes come in less than 50 ms: the reader ignores them.
# The key is not a signal: the game, the models and the build continue while the question waits.
# While ARQ.pausa exists (parar_pausa, a read of the menu), the terminal is back in its normal mode and the reader
# does not read. The reader stops when the script that started it ends.
import os
import select
import signal
import sys
import termios
import time
import tty

arq = sys.argv[1]
niveis = [a.split("=", 1) for a in sys.argv[2:]]
ops = niveis + [["agora", "agora (o mesmo que o Ctrl+C)"], ["continuar", "continuar (cancela um pedido de antes)"]]
PRAZO = 15   # seconds, then the first option
fd = os.open("/dev/tty", os.O_RDWR)
orig = termios.tcgetattr(fd)
pai = os.getppid()
cru = False


def modo_cru(liga):
    global cru
    if liga and not cru:
        tty.setcbreak(fd, termios.TCSANOW)   # no echo, no line buffer. Ctrl+C still makes SIGINT
    elif not liga and cru:
        termios.tcsetattr(fd, termios.TCSANOW, orig)
    cru = liga


def diz(s):
    os.write(fd, s.replace("\n", "\r\n").encode())


# the keys i and j of the memory wait (memoria_mac.py): this reader takes every key of the terminal, and a worker of
# melhorias-paralelo.sh runs in the background, so neither can read them (Fernando, 2026-11-18). j: the gate off until the
# script ends. i: each wait that started before the key ends now
MEM_I, MEM_J = arq + ".mem-i", arq + ".mem-j"


def tecla_memoria(k):
    if k == b"j":
        for f in (MEM_J, os.environ.get("SNX_MEM_PULA", "")):
            if f:
                open(f, "w").close()
        diz("\n== Tecla j: as travas de memoria ficam fora ate o script terminar.\n")
    else:
        open(MEM_I, "w").close()
        diz("\n== Tecla i: as esperas de memoria de agora acabam, e os modelos rodam.\n")


def fim(*_):
    modo_cru(False)
    for f in (arq, arq + ".pausa", MEM_I, MEM_J):
        try:
            os.unlink(f)
        except OSError:
            pass
    sys.exit(0)


def tem_byte(t):
    return bool(select.select([fd], [], [], t)[0])


def pedido():
    try:
        return open(arq).read().strip()
    except OSError:
        return ""


def grava(chave):
    with open(arq + ".tmp", "w") as f:
        f.write(chave + "\n")
    os.replace(arq + ".tmp", arq)


def pergunta():
    atual = pedido()
    texto = dict(niveis).get(atual, "")
    diz("\n== Ctrl+Esc: quando parar?%s\n" % (" (pedido de agora: parar %s)" % texto if texto else ""))
    for i, (_, t) in enumerate(ops, 1):
        diz("  %d) %s%s\n" % (i, "parar " if i <= len(niveis) else "", t))
    diz("Escolha (1-%d, em %d s vale a 1): " % (len(ops), PRAZO))
    limite = time.monotonic() + PRAZO
    esc = 0
    while True:
        falta = limite - time.monotonic()
        if falta <= 0 or not tem_byte(falta):
            esc = 1
            break
        b = os.read(fd, 1)
        if b.isdigit() and 1 <= int(b) <= len(ops):
            esc = int(b)
            break
    chave, t = ops[esc - 1]
    diz("%d\n" % esc)
    if chave == "continuar":
        try:
            os.unlink(arq)
        except OSError:
            pass
        diz("== A passada continua, sem pedido de parada.\n")
    elif chave == "agora":
        diz("== Parando agora.\n")
        modo_cru(False)
        os.killpg(os.tcgetpgrp(fd), signal.SIGINT)
    else:
        grava(chave)
        diz("== Pedido: parar %s. Ctrl+Esc de novo muda o pedido, e o Ctrl+C para agora.\n" % t)


signal.signal(signal.SIGTERM, fim)
signal.signal(signal.SIGHUP, fim)
while True:
    if os.getppid() != pai:   # the script ended (also kill -9): the terminal goes back to its normal mode
        fim()
    if os.path.exists(arq + ".pausa"):
        modo_cru(False)
        time.sleep(0.05)
        continue
    modo_cru(True)
    if not tem_byte(0.1):
        continue
    b = os.read(fd, 1)
    if b.lower() in (b"i", b"j"):
        tecla_memoria(b.lower())
        continue
    if b != b"\x1b":
        continue   # other keys: no echo and no effect, as before for the keys typed during a pass
    if tem_byte(0.05):   # an arrow or an F key: the rest of its bytes
        while tem_byte(0.01):
            os.read(fd, 64)
        continue
    pergunta()
