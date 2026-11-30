#!/usr/bin/env python3
"""PC side of the edge PHY upstream (docs/EDGEPHY.md, "Montant"): receives the "EUS1" datagrams of
edgephy_tx (one upstream channel, 10.428 MS/s, int8 or int16 I/Q, device tick per datagram).

  us_client.py HOST [--seconds 5] [--port 1102] [--iface enp4s0] [--save out.npz] [--gate-test]

Registers with the board by sending control requests (EPHQ, UDP 1101: the board sends the upstream
to the last address that asked), checks the datagram numbers and the ticks (sample k of a datagram
= tick + 4 k), prints the rate, the level (dBFS of the 8/16-bit output) and the losses.
--gate-test: sends EPHG windows (1 ms every 5 ms) and checks that only those come back
(the board must run with US_GATE=1: /set?us_gate=1).
--save: the samples (complex64, holes filled with zeros) and the tick of sample 0.
"""
import argparse
import socket
import struct
import time

import numpy as np

from ephy_client import EdgePhy

HDR = struct.Struct("<IIQIBBHII")
MAGIC = 0x31535545
MAGIC_GATE = 0x47485045
DECIM = 4


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host")
    ap.add_argument("--seconds", type=float, default=5)
    ap.add_argument("--port", type=int, default=1102)
    ap.add_argument("--iface")
    ap.add_argument("--save")
    ap.add_argument("--gate-test", action="store_true")
    a = ap.parse_args()
    ep = EdgePhy(a.host, iface=a.iface)
    r = ep.fit(5)                                       # also registers us as the upstream peer
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32 << 20)
    if a.iface:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, a.iface.encode())
    s.bind(("", a.port))
    s.settimeout(0.5)
    windows = []
    if a.gate_test:
        fs = r["sample_rate"]
        t0 = int(ep.tick_at(time.monotonic()) + 0.05 * fs)
        for k in range(int(a.seconds / 0.005)):
            w0 = t0 + int(k * 0.005 * fs)
            windows.append((w0, w0 + int(0.001 * fs)))
        for i in range(0, len(windows), 200):
            ch = windows[i:i + 200]
            ep.sc.sendto(struct.pack("<II", MAGIC_GATE, len(ch)) + b"".join(struct.pack("<QQ", *w) for w in ch), ep.ctl)
    n = nbytes = bad = 0
    last_seq = None
    seq_lost = 0
    ticks = []
    chunks = []
    pw = []
    flags_seen = 0
    start = time.monotonic()
    last_q = start
    first_tick = None
    while time.monotonic() - start < a.seconds:
        if time.monotonic() - last_q > 1.0:
            ep.query()
            last_q = time.monotonic()
        try:
            d = s.recv(65536)
        except socket.timeout:
            continue
        if len(d) < HDR.size:
            bad += 1
            continue
        magic, seq, tick, ns, fmt, decim, flags, gaps, lost = HDR.unpack_from(d)
        if magic != MAGIC or decim != DECIM or fmt not in (1, 2):
            bad += 1
            continue
        bps = 2 if fmt == 1 else 4
        if len(d) != HDR.size + ns * bps:
            bad += 1
            continue
        if last_seq is not None and seq != (last_seq + 1) & 0xFFFFFFFF:
            seq_lost += (seq - last_seq - 1) & 0xFFFFFFFF
        last_seq = seq
        n += 1
        nbytes += len(d)
        flags_seen |= flags
        v = np.frombuffer(d, np.int8 if fmt == 1 else np.int16, offset=HDR.size).astype(np.float32)
        x = (v[0::2] + 1j * v[1::2]) / (127.0 if fmt == 1 else 32767.0)
        pw.append(np.mean(np.abs(x) ** 2))
        ticks.append((tick, ns, gaps, lost, flags))
        if first_tick is None:
            first_tick = tick
        if a.save:
            chunks.append((tick, x.astype(np.complex64)))
    dt = time.monotonic() - start
    print(f"{n} datagrams, {nbytes * 8 / dt / 1e6:.1f} Mbit/s, numbers lost {seq_lost}, bad {bad}, "
          f"flags seen 0x{flags_seen:x}")
    if not ticks:
        return
    # ticks: continuous unless gated / lost
    jumps = 0
    for (t1, n1, *_), (t2, *_r) in zip(ticks, ticks[1:]):
        if t2 != t1 + DECIM * n1:
            jumps += 1
    tk_now = ep.query()["tick"]
    lat_ms = (tk_now - (ticks[-1][0] + DECIM * ticks[-1][1])) / r["sample_rate"] * 1e3
    print(f"tick jumps {jumps} (0 when continuous), FPGA gaps {ticks[-1][2]}, blocks lost on the board {ticks[-1][3]}, "
          f"samples {sum(t[1] for t in ticks)} = {sum(t[1] for t in ticks) * DECIM / r['sample_rate']:.3f} s of signal")
    print(f"level {10 * np.log10(np.mean(pw) + 1e-20):.1f} dBFS (min {10 * np.log10(min(pw) + 1e-20):.1f}, "
          f"max {10 * np.log10(max(pw) + 1e-20):.1f}); last sample ~{lat_ms:.1f} ms before the end (incl. query)")
    if a.gate_test:
        inside = outside = 0
        for t, ns_, *_ in ticks:
            for k0 in (t, t + DECIM * (ns_ - 1)):
                if any(w0 <= k0 < w1 + DECIM for w0, w1 in windows):
                    inside += 1
                else:
                    outside += 1
        got = sum(t[1] for t in ticks) * DECIM
        exp = sum(w1 - w0 for w0, w1 in windows if w0 >= ticks[0][0] and w1 <= ticks[-1][0] + DECIM * ticks[-1][1])
        print(f"gate: {len(windows)} windows sent, datagram edges inside {inside} / outside {outside}, "
              f"samples received {got} vs windows {exp} ({got / max(exp, 1):.3f})")
    if a.save:
        t0 = chunks[0][0]
        tot = (chunks[-1][0] - t0) // DECIM + len(chunks[-1][1])
        y = np.zeros(tot, np.complex64)
        for t, x in chunks:
            k = (t - t0) // DECIM
            y[k:k + len(x)] = x
        np.savez(a.save, x=y, tick0=t0, fs=r["sample_rate"] / DECIM)
        print(f"saved {a.save}: {tot} samples from tick {t0}")


if __name__ == "__main__":
    main()
