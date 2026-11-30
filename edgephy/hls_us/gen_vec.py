"""Test vectors for edgephy_us: a 64-QAM ATDMA segment burst (sdr-cmts us_phy, 5.12 Msym/s)
at 60 MHz received with the RX LO at 72 MHz (-12 MHz), ADC 41.712 Msps 12 bits, plus noise,
an out-of-band carrier (+6 MHz, 10 dB above the burst) and a burst on the image (+12 MHz)."""
import os, sys
# sdr-cmts (cmts/...): $SDR_CMTS, or a clone next to this repository named SDR-CMTS or Docsis
_here = os.path.dirname(os.path.abspath(__file__))
_cands = [os.environ.get("SDR_CMTS", "")] + [os.path.join(_here, "..", "..", "..", d) for d in ("SDR-CMTS", "Docsis")]
sys.path.insert(0, next((c for c in _cands if c and os.path.isdir(os.path.join(c, "cmts"))), _cands[-1]))
import numpy as np
from cmts import docsis_mac as mac, us_phy
FS, SYM, OFF = 41.712e6, 5.12e6, -12e6
out = sys.argv[1] if len(sys.argv) > 1 else "vec"
fmt8 = int(sys.argv[2]) if len(sys.argv) > 2 else 1
os.makedirs(out, exist_ok=True)
mac.configure_upstream("atdma", 6)
IUC = mac.IUC_ADV_LONG
prof = us_phy.profiles()[IUC]; pts, bps = us_phy.constellation(prof); t, k = prof.fec_t, prof.fec_k
rng = np.random.default_rng(5)
G = 80 * 128 - 200
fill = int(round(G - prof.guard - prof.preamble.size)) * bps // 8
n = -(-fill // (k + 2 * t)); last = fill - (n - 1) * (k + 2 * t) - 2 * t
lay = [k] * (n - 1) + ([min(last, k)] if last >= 16 else [])
seg = mac.seg_header(1, 0, req=0) + rng.integers(0, 256, sum(lay) - 8, dtype=np.uint8).tobytes()
data, pos = b"", 0
for m in lay:
    b = seg[pos:pos + m]; pos += m
    data += prof.rs.encode(bytes(us_phy._BITREV[np.frombuffer(b, np.uint8)]))
bb = us_phy.scramble(np.unpackbits(np.frombuffer(data, np.uint8)), prof.seed)
bb = np.concatenate([bb, np.zeros(-bb.size % bps, np.uint8)])
sym = np.concatenate([prof.preamble, pts[bb.reshape(-1, bps) @ (1 << np.arange(bps - 1, -1, -1))]])
sps = FS / SYM
start = 20000.3                                     # ADC sample of the first symbol centre
N = 8144 * 18
x = us_phy.synth(sym, sps, start, N)
x /= np.sqrt(np.mean(np.abs(x[int(start):int(start + sym.size * sps)]) ** 2))
nn = np.arange(N)
x = x * np.exp(2j * np.pi * OFF / FS * nn)
lvl = 10 ** (-20 / 20)                              # burst rms -20 dBFS (ADC full scale 2048)
y = lvl * x
y += lvl * 10 ** (10 / 20) * np.exp(2j * np.pi * (OFF + 6e6) / FS * nn)            # carrier, +10 dB
im = us_phy.synth(pts[rng.integers(0, 64, sym.size)], sps, start + 500, N)
y += lvl * im / np.sqrt(np.mean(np.abs(im[25000:60000]) ** 2)) * np.exp(-2j * np.pi * OFF / FS * nn)   # image
y += lvl * 10 ** (-38 / 20) * (rng.standard_normal(N) + 1j * rng.standard_normal(N)) / np.sqrt(2)
q = np.clip(np.round(y * 2048), -2047, 2047)
np.stack([q.real, q.imag], 1).astype(np.int16).tofile(f"{out}/tb_in.i16")
tick0 = 1_000_000_007
step = int(round(OFF / FS * 2 ** 32)) % 2 ** 32       # y = x e^{-j phase}: channel offset -> DC
gain = int(round((508 if fmt8 else 131068) * 10 ** (8 / 20)))     # burst at -12 dBFS of the output
gap_at = 8144 * 16 + 100                            # 3 samples lost in block 16 (after the burst)
open(f"{out}/tb_cfg.txt", "w").write(f"{tick0} {step} {gain} {fmt8} {gap_at}\n")
np.save(f"{out}/ref.npy", dict(start=start, tick0=tick0, seg=seg, G=G, fmt8=fmt8, gap_at=gap_at), allow_pickle=True)
print("burst", sym.size, "symbols, ADC peak", np.abs(q).max(), "step", step, "gain", gain)
