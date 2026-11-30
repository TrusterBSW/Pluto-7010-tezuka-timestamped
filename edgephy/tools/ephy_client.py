#!/usr/bin/env python3
"""PC side of the edge PHY (docs/EDGEPHY.md): talks to edgephy_tx on the board.

  EdgePhy(host).query()            -> dict (tick, t0, groups, epoch, counters...)
  EdgePhy(host).fit()              -> device tick <-> host monotonic clock (round-trip midpoint)
  EdgePhy(host).send(g, groups)    -> one J.83-A group: groups[c] = (8, 188) uint8 for c in 0..3

Test sender:
  ephy_client.py HOST status [--iface enp4s0]
  ephy_client.py HOST send [--seconds 10] [--lead-ms 4] [--ts FILE.ts ...]
      sends groups ahead of the core (lead-ms before they are needed), from TS files (one per
      channel, looped) or null packets; prints the board counters at the end.
"""
import argparse
import socket
import struct
import time

import numpy as np

MAGIC_DATA = 0x31485045
MAGIC_CHUNK = 0x32485045   # "EPH2": group in chunks of 1456 bytes, one Ethernet frame each (no IP fragments)
EP2_CH = 1456
ETHERTYPE = 0x88B5         # EPH2 over raw Ethernet (same segment as the board)
MAGIC_QUERY = 0x51485045
MAGIC_REPLY = 0x52485045
REPLY_FMT = "<IIQQQQIIIIII6I6Q"
REPLY_KEYS = ["magic", "version", "nonce", "tick", "t0", "groups", "epoch", "started", "sample_rate",
              "samples_per_group", "qam", "mask", "fpga_nulls", "fpga_late", "fpga_early", "fpga_resync",
              "fpga_syncerr", "dac_underflows", "rx_ok", "rx_late", "rx_early", "rx_bad", "skipped", "pushed"]
NULL_PKT = np.frombuffer(bytes([0x47, 0x1F, 0xFF, 0x10]) + b"\xff" * 184, np.uint8)


class EdgePhy:
    def __init__(self, host, port=1100, iface=None, proto="udp1", dst_mac=None, l2_iface=None):
        self.proto = proto
        self.addr = (host, port)
        if proto == "l2":          # raw Ethernet: needs root (CAP_NET_RAW) and the board's MAC
            if not l2_iface or not dst_mac:
                raise SystemExit("--proto l2 needs --iface and --dst-mac")
            self.sl = socket.socket(socket.AF_PACKET, socket.SOCK_RAW)
            self.sl.bind((l2_iface, 0))
            src = open(f"/sys/class/net/{l2_iface}/address").read().strip()
            self.l2hdr = bytes.fromhex(dst_mac.replace(":", "")) + bytes.fromhex(src.replace(":", "")) + \
                struct.pack(">H", ETHERTYPE)
        self.ctl = (host, port + 1)
        self.sd = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sd.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
        self.sc = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        if iface:                  # force a link (e.g. the wired one when Wi-Fi is on the same subnet)
            for s in (self.sd, self.sc):
                s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, iface.encode())
        self.sc.settimeout(0.2)
        self.nonce = 0
        self.ref = None            # (host time, device tick) of the best round trip
        self.fs = None

    def query(self, tries=5):
        """one control round trip: the reply dict, with 'rtt' and 'host_mid' (host monotonic).
        A lost request or reply (UDP) is retried."""
        for k in range(tries):
            try:
                return self._query1()
            except socket.timeout:
                if k == tries - 1:
                    raise

    def _query1(self):
        self.nonce += 1
        t1 = time.monotonic()
        self.sc.sendto(struct.pack("<IQ", MAGIC_QUERY, self.nonce), self.ctl)
        while True:
            data, _ = self.sc.recvfrom(512)
            t2 = time.monotonic()
            r = dict(zip(REPLY_KEYS, struct.unpack(REPLY_FMT, data[:struct.calcsize(REPLY_FMT)])))
            if r["magic"] == MAGIC_REPLY and r["nonce"] == self.nonce:
                r["rtt"], r["host_mid"] = t2 - t1, (t1 + t2) / 2
                return r

    def fit(self, n=20):
        """device tick at host time: keeps the round trip with the smallest rtt."""
        best = None
        for _ in range(n):
            r = self.query()
            if best is None or r["rtt"] < best["rtt"]:
                best = r
        self.ref = (best["host_mid"], best["tick"])
        self.fs = best["sample_rate"]
        return best

    def tick_at(self, host_t):
        return self.ref[1] + (host_t - self.ref[0]) * self.fs

    def send(self, g, groups, mask=0xF):
        data = [np.ascontiguousarray(groups[c], np.uint8).tobytes() for c in range(len(groups)) if mask >> c & 1]
        if self.proto == "udp1":   # one datagram per group (IP fragments)
            self.sd.sendto(struct.pack("<IQI", MAGIC_DATA, g, mask) + b"".join(data), self.addr)
            return
        pay = b"".join(data)
        cnt = (len(pay) + EP2_CH - 1) // EP2_CH
        for i in range(cnt):
            ch = struct.pack("<IIIBBBB", MAGIC_CHUNK, g & 0xFFFFFFFF, g >> 32, mask, i, cnt, 0) + \
                pay[i * EP2_CH:(i + 1) * EP2_CH]
            if self.proto == "udp2":
                self.sd.sendto(ch, self.addr)
            else:
                self.sl.send(self.l2hdr + ch)


def ts_source(path):
    d = np.fromfile(path, np.uint8)
    d = d[: d.size // 188 * 188].reshape(-1, 188)
    d = d[d[:, 0] == 0x47]
    i = 0
    while True:
        if i + 8 > len(d):
            i = 0
        yield d[i:i + 8]
        i += 8


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host")
    ap.add_argument("cmd", choices=["status", "send"])
    ap.add_argument("--seconds", type=float, default=10)
    ap.add_argument("--lead-ms", type=float, default=4.0)
    ap.add_argument("--ts", nargs="*", default=[])
    ap.add_argument("--iface", help="network interface to use (e.g. enp4s0)")
    ap.add_argument("--proto", choices=["udp1", "udp2", "l2"], default="udp1",
                    help="udp1: one datagram per group (fragmented); udp2: EPH2 chunks over UDP; l2: EPH2 over Ethernet")
    ap.add_argument("--dst-mac", help="board MAC for --proto l2")
    ap.add_argument("--nch", type=int, default=4, help="channels per group (6: 6-DS load test, daemon built with RX_NCH=6)")
    a = ap.parse_args()
    # l2: control stays on UDP (any route), data on the raw interface given by --iface
    ep = EdgePhy(a.host, iface=None if a.proto == "l2" else a.iface, proto=a.proto, dst_mac=a.dst_mac,
                 l2_iface=a.iface)
    if a.cmd == "status":
        r = ep.fit()
        for k in REPLY_KEYS[3:]:
            print(f"{k:18s} {r[k]}")
        print(f"rtt min {r['rtt'] * 1e3:.3f} ms")
        return
    r = ep.fit()
    G, fs, t0 = r["samples_per_group"], r["sample_rate"], r["t0"]
    srcs = [ts_source(p) for p in a.ts] + [None] * (a.nch - len(a.ts))
    mask = (1 << a.nch) - 1
    nul = np.tile(NULL_PKT, (8, 1))
    lead = a.lead_ms * 1e-3 * fs
    start = time.monotonic()
    g = None
    sent = 0
    last_fit = start
    while time.monotonic() - start < a.seconds:
        now = time.monotonic()
        if now - last_fit > 1.0:
            rf = ep.fit(5)
            last_fit = now
            if rf["t0"] != t0 or rf["samples_per_group"] != G:   # core restarted (new epoch): renumber
                print(f"core restarted (epoch {rf['epoch']}): new T0 {rf['t0']}")
                G, t0, g = rf["samples_per_group"], rf["t0"], None
        tk = ep.tick_at(now)
        g_air = int((tk - t0) // G)                  # group on air now
        g_due = int((tk + lead - t0) // G)           # send up to this one
        if g is None or g < g_air + 1:
            g = g_air + 1
        while g <= g_due:
            ep.send(g, [next(s) if s else nul for s in srcs], mask)
            g += 1
            sent += 1
        time.sleep(0.0005)
    time.sleep(0.05)
    r = ep.query()
    print(f"sent {sent} groups ({sent * a.nch * 8 * 188 * 8 / a.seconds / 1e6:.1f} Mbit/s for {a.nch} channels)")
    for k in ("groups", "fpga_nulls", "fpga_late", "fpga_early", "fpga_resync", "fpga_syncerr", "dac_underflows",
              "rx_ok", "rx_late", "rx_early", "rx_bad", "skipped", "pushed"):
        print(f"{k:18s} {r[k]}")


if __name__ == "__main__":
    main()
