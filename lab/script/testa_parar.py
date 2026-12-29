#!/usr/bin/env python3
# testa_parar.py: the self-check of parar.py and lib/parar.sh (M544) in a pseudo-terminal, with no pass. It checks:
# an arrow key does not open the question, Esc opens it, the answer 1 writes the first level, parar_pausa gives the
# terminal back in its normal mode, the answer of "continuar" removes the request, and parar_solta restores the terminal.
# Prints "testa_parar: ok" or the first failure, and exits 1 on a failure.
import os
import pty
import select
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = r'''
HERE=$1
. "$HERE/lib/parar.sh"
HERE=$2   # the stop file goes into the temporary folder
cp "$1/parar.py" "$HERE/parar.py"
parar_vigia etapa="no fim da etapa" rodada="no fim da rodada"
echo "PRONTO $(stty -a | grep -o -- '-*icanon' | head -1)"
for _ in $(seq 1 100); do parar_pedido etapa && break; sleep 0.1; done
parar_pedido etapa && echo "PEDIDO $(cat "$PARAR_ARQ")"
parar_pausa; echo "PAUSA $(stty -a | grep -o -- '-*icanon' | head -1)"; parar_volta
for _ in $(seq 1 100); do parar_pedido || break; sleep 0.1; done
parar_pedido || echo "CANCELADO"
parar_solta
echo "FIM $(stty -a | grep -o -- '-*icanon' | head -1)"
'''


def le_ate(fd, texto, prazo=8.0):
    buf = b""
    fim = time.monotonic() + prazo
    while texto.encode() not in buf:
        falta = fim - time.monotonic()
        if falta <= 0 or not select.select([fd], [], [], falta)[0]:
            return buf.decode(errors="replace"), False
        try:
            buf += os.read(fd, 4096)
        except OSError:
            break
    return buf.decode(errors="replace"), texto.encode() in buf


def falha(msg, saida):
    print("testa_parar: FALHOU: %s\n%s" % (msg, saida[-600:]))
    sys.exit(1)


tmp = tempfile.mkdtemp()
# a pass that runs this test (option 8 of the menu) exports its own PARAR_ARQ, and then parar_vigia starts no reader
for k in ("PARAR_ARQ", "PARAR_PID"):
    os.environ.pop(k, None)
pid, fd = pty.fork()
if pid == 0:
    os.execv("/bin/bash", ["/bin/bash", "-c", SCRIPT, "bash", HERE, tmp])
s, ok = le_ate(fd, "PRONTO")
if not ok:
    falha("o leitor nao comecou", s)
time.sleep(0.5)   # the reader puts the terminal in its mode
os.write(fd, b"\x1b[A")   # an arrow: ESC and 2 more bytes at once
s, ok = le_ate(fd, "quando parar", 1.0)
if ok:
    falha("a seta abriu a pergunta", s)
os.write(fd, b"\x1b")
s, ok = le_ate(fd, "Escolha")
if not ok:
    falha("o Esc nao abriu a pergunta", s)
os.write(fd, b"1")
s, ok = le_ate(fd, "PAUSA")
if "PEDIDO etapa" not in s:
    falha("a resposta 1 nao gravou etapa", s)
if "PAUSA icanon" not in s:
    falha("parar_pausa nao devolveu o modo normal", s)
time.sleep(0.5)
os.write(fd, b"\x1b")
s, ok = le_ate(fd, "Escolha")
if not ok:
    falha("o segundo Esc nao abriu a pergunta", s)
os.write(fd, b"4")   # 2 levels, then agora (3) and continuar (4)
s, ok = le_ate(fd, "FIM")
if "CANCELADO" not in s:
    falha("continuar nao cancelou o pedido", s)
if "FIM icanon" not in s:
    falha("parar_solta nao devolveu o modo normal", s)
os.waitpid(pid, 0)
print("testa_parar: ok")
