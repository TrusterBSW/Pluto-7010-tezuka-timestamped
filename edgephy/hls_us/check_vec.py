"""Parse edgephy_us csim output (tb_out.u64), check headers / ticks, demodulate the burst with
sdr-cmts (BurstDemod at 10.428 Msps) and compare with the sent segment."""
import os, sys
# sdr-cmts (cmts/...): $SDR_CMTS, or a clone next to this repository named SDR-CMTS or Docsis
_here = os.path.dirname(os.path.abspath(__file__))
_cands = [os.environ.get("SDR_CMTS", "")] + [os.path.join(_here, "..", "..", "..", d) for d in ("SDR-CMTS", "Docsis")]
sys.path.insert(0, next((c for c in _cands if c and os.path.isdir(os.path.join(c, "cmts"))), _cands[-1]))
import numpy as np
from cmts import docsis_mac as mac, us_phy
d = sys.argv[1] if len(sys.argv) > 1 else "vec"
ref = np.load(f"{d}/ref.npy", allow_pickle=True).item()
w = np.fromfile(f"{d}/tb_out.u64", np.uint64).reshape(-1, 512)
ok = True
fmt8 = ref["fmt8"]; per = 2036 if fmt8 else 1018
xs, ticks = [], []
for b, blk in enumerate(w):
    h0 = int(blk[0]); tk = int(blk[1]); h2 = int(blk[2])
    if h0 & 0xFFFFFFFF != 0x31535545 or (h0 >> 32) & 0xFF != (1 if fmt8 else 2) or (h0 >> 40) & 0xFF != 4 or h0 >> 48 != b:
        print("header KO", b, hex(h0)); ok = False
    ticks.append(tk)
    pay = blk[3:].tobytes()
    v = np.frombuffer(pay, np.int8 if fmt8 else np.int16).astype(np.float32).reshape(-1, 2)
    xs.append((v[:, 0] + 1j * v[:, 1]) / (127 if fmt8 else 32767))
    print(f"bloc {b:2d} tick {tk} gaps {h2 & 0xFFFFFFFF} gain {h2 >> 32}")
dt = np.diff(ticks)
exp = np.full(dt.size, 4 * per); exp[ref["gap_at"] // (4 * per):] = exp[0]
gb = ref["gap_at"] // (4 * per)
print("tick steps", sorted(set(dt.tolist())), "(expected", 4 * per, "and", 4 * per + 3, "after the gap)")
ok &= ticks[0] == ref["tick0"] + 3 and all(x in (4 * per, 4 * per + 3) for x in dt)
x = np.concatenate(xs[:gb]).astype(np.complex64)
fs = 41.712e6 / 4
mac.configure_upstream("atdma", 6)
IUC = mac.IUC_ADV_LONG
dm = us_phy.BurstDemod(fs, 5.12e6)
# the burst's first symbol at ADC sample `start` = tick tick0 + start; output sample k <-> tick
# ticks[0] + 4 k - 23.5 (FIR centre)
s_out = (ref["tick0"] + ref["start"] - (ticks[0] - 23.5)) / 4
G = ref["G"]; prof = us_phy.profiles()[IUC]
b = dm.detect(x, IUC, s_out - 6, s_out + 6, max_frame=int(G * prof.bps / 8) + 64, grant_syms=G, eq_key=1, seg=True)
if b is None or b.frame is None:
    print("burst NOT decoded"); ok = False
else:
    s0 = ref["seg"]; good = b.frame[:len(s0)] == s0[:len(b.frame)] and len(b.frame) >= len(s0) - 16
    if not good:
        dif = [i for i in range(min(len(s0), len(b.frame))) if s0[i] != b.frame[i]]
        print("  sent", len(s0), "got", len(b.frame), "first diffs", dif[:5], len(dif), b.frame[:12].hex(), s0[:12].hex())
    terr = (b.t - s_out) * 4 / 41.712e6 * 1e9
    print(f"burst decoded: {'same bytes' if good else 'DIFFERENT BYTES'} ({len(b.frame)} bytes), MER {b.mer:.1f} dB, "
          f"power {b.power_db:.1f} dBFS, timing vs tick {terr:+.1f} ns, freq {b.freq:+.0f} Hz, inverted {b.inverted}")
    ok &= good and b.mer > 30 and abs(terr) < 30
print("PASS" if ok else "FAIL")
