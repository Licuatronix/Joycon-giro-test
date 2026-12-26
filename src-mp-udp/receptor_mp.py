#!/usr/bin/env python3
"""Receptor PC del multiplayer minimo GonDog74 v1.3-mp.

Escucha UDP (default 31417) los JSON que manda la Switch 10/s y muestra
posicion/forward/estados de Link, con velocidad derivada de pos.
Uso:  python3 receptor_mp.py [puerto] [--raw] [--log archivo.jsonl]
      python3 receptor_mp.py --selftest
"""
import json
import math
import socket
import sys
import time


def fmt(pkt, prev, prev_t):
    n = pkt.get("n")
    if not pkt.get("valid"):
        return f"n={n} valid=0 scan={pkt.get('scan')} hits={pkt.get('hits')} " \
               f"groups={pkt.get('groups')} fails={pkt.get('fails')} " \
               f"reopens={pkt.get('reopens')}"
    pos = pkt["pos"]
    fwd = pkt["fwd"]
    vel = ""
    if prev is not None and prev_t is not None:
        dt = time.time() - prev_t
        if dt > 0:
            d = math.dist(pos, prev)
            vel = f" vel={d / dt:.2f} m/s"
    states = ",".join(pkt.get("states", []))
    return (f"n={n} pos=[{pos[0]:.2f} {pos[1]:.2f} {pos[2]:.2f}] "
            f"fwd=[{fwd[0]:.2f} {fwd[1]:.2f} {fwd[2]:.2f}]{vel} "
            f"states={states}")


def selftest():
    samples = [
        {"mp": "OOT-GONDOG74 v1.3-mp", "n": 0, "t_ms": 0, "valid": 0,
         "scan": "scan", "hits": 3, "groups": 1, "fails": 0, "reopens": 0},
        {"mp": "OOT-GONDOG74 v1.3-mp", "n": 1, "t_ms": 100, "valid": 1,
         "pos": [1.0, 2.0, 3.0], "fwd": [0.0, 0.0, 1.0],
         "states": ["Wait", "SchedulerMain"],
         "nodes": {"Wait": [2, 0, 255, 0, 0]},
         "scan": "track", "hits": 9, "groups": 2, "fails": 0,
         "reopens": 0},
    ]
    for s in samples:
        line = fmt(json.loads(json.dumps(s)), None, None)
        print(line)
        assert "n=" in line
    print("selftest OK")
    return 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    raw = "--raw" in argv
    log_path = None
    port = 31417
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == "--log" and i + 1 < len(argv):
            log_path = argv[i + 1]
            i += 2
        elif a.isdigit():
            port = int(a)
            i += 1
        else:
            i += 1
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", port))
    print(f"receptor_mp: escuchando UDP {port} (Ctrl-C para salir)")
    log = open(log_path, "a", encoding="utf-8") if log_path else None
    prev, prev_t, count, t0 = None, None, 0, time.time()
    try:
        while True:
            data, addr = sock.recvfrom(4096)
            count += 1
            try:
                pkt = json.loads(data.decode("utf-8", "replace"))
            except ValueError:
                print(f"{addr[0]}: datagrama no-JSON {data[:80]!r}")
                continue
            if log:
                log.write(json.dumps(pkt) + "\n")
                log.flush()
            if raw:
                print(data.decode("utf-8", "replace"))
            else:
                print(fmt(pkt, prev, prev_t))
            if pkt.get("valid"):
                prev, prev_t = pkt["pos"], time.time()
            if count % 100 == 0:
                print(f"-- {count} paquetes, {count / (time.time() - t0):.1f}/s")
    except KeyboardInterrupt:
        print(f"\n{count} paquetes recibidos")
    finally:
        if log:
            log.close()
        sock.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
