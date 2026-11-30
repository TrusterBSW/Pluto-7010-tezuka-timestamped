"""sdr-cmts burst demod (64-QAM ATDMA 5.12 Msym/s) vs RX rate and sample format."""
import os, sys
# sdr-cmts (cmts/...): $SDR_CMTS, or a clone next to this repository named SDR-CMTS or Docsis
_here = os.path.dirname(os.path.abspath(__file__))
_cands = [os.environ.get("SDR_CMTS", "")] + [os.path.join(_here, "..", "..", "..", d) for d in ("SDR-CMTS", "Docsis")]
sys.path.insert(0, next((c for c in _cands if c and os.path.isdir(os.path.join(c, "cmts"))), _cands[-1]))
import numpy as np
from cmts import docsis_mac as mac, us_phy
mac.configure_upstream("atdma", 6)
SYM = 5.12e6; IUC = mac.IUC_ADV_LONG
prof = us_phy.profiles()[IUC]; pts, bps = us_phy.constellation(prof); t, k = prof.fec_t, prof.fec_k
def layout_for(g):
    fill = int(round(g - prof.guard - prof.preamble.size)) * bps // 8
    n = -(-fill // (k + 2 * t)); last = fill - (n - 1) * (k + 2 * t) - 2 * t
    return [k] * (n - 1) + ([min(last, k)] if last >= 16 else [])
def burst(fs, g, rng, snr, lvl, bits):
    sps = fs / SYM; lay = layout_for(g)
    seg = mac.seg_header(1, 0, req=0) + rng.integers(0, 256, sum(lay) - 8, dtype=np.uint8).tobytes()
    data, pos = b"", 0
    for n in lay:
        b = seg[pos:pos + n]; pos += n
        data += prof.rs.encode(bytes(us_phy._BITREV[np.frombuffer(b, np.uint8)]))
    bb = us_phy.scramble(np.unpackbits(np.frombuffer(data, np.uint8)), prof.seed)
    bb = np.concatenate([bb, np.zeros(-bb.size % bps, np.uint8)])
    sym = np.concatenate([prof.preamble, pts[bb.reshape(-1, bps) @ (1 << np.arange(bps - 1, -1, -1))]])
    sym = np.convolve(sym, [1.0, 0.04 - 0.03j, 0.01j])[:sym.size]
    start = 300.0 + rng.random(); n_out = int(start + (g + 60) * sps)
    x = us_phy.synth(sym, sps, start, n_out)
    x *= 10 ** (lvl / 20) / np.sqrt(np.mean(np.abs(x[int(start):int(start + g * sps)]) ** 2))   # rms at lvl dBFS
    x += (rng.standard_normal(n_out) + 1j * rng.standard_normal(n_out)) / np.sqrt(2) * 10 ** ((lvl - snr) / 20)
    if bits:
        q = 2 ** (bits - 1) - 1
        x = (np.clip(np.round(x.real * q), -q, q) + 1j * np.clip(np.round(x.imag * q), -q, q)) / q
    return x.astype(np.complex64), start, seg
rng = np.random.default_rng(3)
for fs, name in [(41.712e6 / 3, "/3 13,9"), (41.712e6 / 4, "/4 10,4"), (41.712e6 / 5, "/5 8,34")]:
    for bits, lvl in [(0, -20), (12, -20), (8, -12), (8, -18)]:
        d = us_phy.BurstDemod(fs, SYM); ok = 0; mer = []; terr = []
        for i in range(12):
            g = 120 * 128 - 200
            x, s, seg = burst(fs, g, rng, 35.0, lvl, bits)
            b = d.detect(x, IUC, s - 4, s + 4, max_frame=int(g * bps / 8) + 64, grant_syms=g, eq_key=1, seg=True)
            if b is not None and b.frame is not None and b.frame[:len(seg)] == seg[:len(b.frame)] and len(b.frame) >= len(seg) - 16:
                ok += 1; mer.append(b.mer); terr.append((b.t - s) / fs * 1e9)
        print(f"fs {name} Méch/s, {'float' if not bits else str(bits) + ' bits'} a {lvl} dBFS : {ok}/12 decodees, "
              f"MER {np.mean(mer) if mer else 0:.1f} dB, erreur temps {np.mean(terr) if terr else 0:+.1f} ± {np.std(terr) if terr else 0:.1f} ns", flush=True)
