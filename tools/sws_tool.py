"""Cliente do gravador telink-sws-esp32.

SPDX-License-Identifier: MIT
Copyright (c) 2026 grosseirao

Uso:
  python tools/sws_tool.py --port COM13 info
  python tools/sws_tool.py --port COM13 dump [--out arquivo.bin] [--size 0x100000] [--lento]
  python tools/sws_tool.py --port COM13 diag

O dump lê a flash inteira duas vezes, compara os SHA-256 e só então grava o
arquivo final e um .sha256 ao lado. Se as leituras divergirem, nada é salvo
como final e os dois arquivos ficam para análise.
"""
import argparse
import hashlib
import os
import sys
import time

import serial

CHUNK = 4096


class Sws:
    def __init__(self, port):
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout = port, 2000000, 5
        self.s.dtr = self.s.rts = False  # não reiniciar o ESP32 ao abrir a porta
        self.s.open()
        self.retries = 0
        self.mode = "A"  # A = leitura automática (rápida); F = byte a byte (lenta)
        time.sleep(0.3)
        self.s.reset_input_buffer()

    def cmd(self, text, timeout=60):
        """Envia um comando e devolve (linhas de dados, comentários, ok)."""
        self.s.write(text.encode())
        data, notes = [], []
        t = time.time()
        while time.time() - t < timeout:
            line = self.s.readline().decode(errors="replace").strip()
            if not line:
                continue
            if line == "S":
                return data, notes, True
            if line in ("E", "?"):
                return data, notes, False
            (notes if line.startswith("#") else data).append(line)
        raise TimeoutError(f"sem resposta ao comando {text[:12]!r}")

    def init(self, tries=5):
        notes = []
        for _ in range(tries):
            _, n, ok = self.cmd("i")
            notes += n
            if ok:
                return True, notes
        return False, notes

    def jedec(self):
        d, _, ok = self.cmd("J")
        return d[0] if ok and d else None

    def read_flash(self, addr, n, tries=6):
        """Lê n bytes da flash. Em erro, relê o bloco inteiro (o comando READ recomeça em addr)."""
        for k in range(tries):
            data, _, ok = self.cmd(f"{self.mode}{addr:06x}{n:04x}", timeout=120)
            raw = bytes.fromhex(data[0]) if data else b""
            if ok and len(raw) == n:
                return raw
            self.retries += 1
            if k >= 2:
                self.init()
        raise IOError(f"erro lendo a flash em 0x{addr:06x} após {tries} tentativas")


def size_from_jedec(jedec):
    """O terceiro byte do JEDEC ID costuma ser log2 da capacidade (ex.: 0x14 -> 1 MB)."""
    try:
        cap = int(jedec[4:6], 16)
        if 0x10 <= cap <= 0x18:
            return 1 << cap
    except (TypeError, ValueError):
        pass
    return None


def dump_once(sws, size, path):
    t0 = time.time()
    with open(path, "wb") as f:
        for a in range(0, size, CHUNK):
            f.write(sws.read_flash(a, min(CHUNK, size - a)))
            done = min(a + CHUNK, size)
            rate = done / max(time.time() - t0, 1e-3)
            eta = (size - done) / rate
            print(f"\r  0x{done:06x}/0x{size:06x}  {rate/1024:5.1f} KB/s  faltam {eta:5.0f} s", end="", flush=True)
    print()
    h = hashlib.sha256(open(path, "rb").read()).hexdigest()
    print(f"  SHA-256 {h}  (releituras: {sws.retries})")
    return h


def main():
    ap = argparse.ArgumentParser(description="Cliente do gravador telink-sws-esp32")
    ap.add_argument("--port", required=True, help="porta serial do ESP32 (ex.: COM13, /dev/ttyACM0)")
    ap.add_argument("op", choices=["info", "diag", "dump"])
    ap.add_argument("--size", type=lambda x: int(x, 0), help="tamanho a ler (padrão: detectado pelo JEDEC)")
    ap.add_argument("--out", help="arquivo de saída do dump (padrão: dumps/flash-AAAAMMDD-HHMMSS.bin)")
    ap.add_argument("--lento", action="store_true", help="lê byte a byte (comando F), mais lento")
    a = ap.parse_args()

    sws = Sws(a.port)
    if a.lento:
        sws.mode = "F"
    ok, notes = sws.init()
    for n in notes:
        print(n)
    if not ok:
        print("Falha ao conectar no alvo (SOC ID diferente de 0x5562). Veja a seção de problemas no README.")
        if a.op != "diag":
            sys.exit(1)

    if a.op == "info":
        j = sws.jedec()
        size = size_from_jedec(j)
        print(f"JEDEC da flash: {j or '?'}" + (f"  ({size // 1024} KB)" if size else ""))
        print(f"Primeiros 32 bytes: {sws.read_flash(0, 32).hex()}")
    elif a.op == "diag":
        _, notes, _ = sws.cmd("d")
        print("\n".join(notes))
    else:
        size = a.size or size_from_jedec(sws.jedec())
        if not size:
            print("Não consegui detectar o tamanho da flash; use --size.")
            sys.exit(1)
        stamp = time.strftime("%Y%m%d-%H%M%S")
        final = a.out or os.path.join("dumps", f"flash-{stamp}.bin")
        os.makedirs(os.path.dirname(os.path.abspath(final)), exist_ok=True)
        f1, f2 = final + ".leitura1", final + ".leitura2"
        print(f"Lendo {size // 1024} KB, duas vezes.")
        print("Leitura 1:")
        h1 = dump_once(sws, size, f1)
        print("Leitura 2:")
        sws.init()
        h2 = dump_once(sws, size, f2)
        if h1 != h2:
            print("ERRO: as duas leituras são diferentes. Os dois arquivos foram mantidos para análise.")
            sys.exit(2)
        if os.path.exists(final):
            print(f"ERRO: {final} já existe. Nada foi sobrescrito; as leituras estão em {f1}.")
            sys.exit(3)
        os.replace(f1, final)
        os.remove(f2)
        with open(final + ".sha256", "w") as f:
            f.write(f"{h1} *{os.path.basename(final)}\n")
        print(f"OK: as duas leituras conferem.\nArquivo: {final}")


if __name__ == "__main__":
    main()
