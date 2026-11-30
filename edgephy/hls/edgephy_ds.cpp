/* Edge PHY downstream core: see edgephy_ds.h. Three processes per group (dataflow):
 *   encode : frame selection, randomizer, RS(204,188), Forney interleaver I=12 M=17, the 4 channels
 *            side by side (one 32-bit word = one byte position of the 4 channels, one per cycle);
 *   mapper : bytes -> m-tuples, differential coding of the 2 MSBs, QAM levels (odd integers);
 *   shaper : RRC alpha 0.15 polyphase (13 taps per phase, no DSP: 5-bit levels), conjugation,
 *            NCO shift per channel, sum, gain, saturation; two channels per cycle. */
#include "edgephy_ds.h"
#include "j83a_tables.h"

#ifndef __SYNTHESIS__
std::vector<sym4_t> *edgephy_sym_tap = nullptr;
#endif

#define NPOS (8 * 204)

/* fb * g[k+1] in GF(256): bit i = parity(fb & J83_RSM[k][i]) (constant masks: an XOR of <= 8 bits) */
static ap_uint<8> gf_mulg(ap_uint<8> fb, int k)
{
#pragma HLS inline
    ap_uint<8> r;
    for (int i = 0; i < 8; i++) {
        ap_uint<8> v = fb & ap_uint<8>(J83_RSM[k][i]);
        r[i] = ((v[0] ^ v[1]) ^ (v[2] ^ v[3])) ^ ((v[4] ^ v[5]) ^ (v[6] ^ v[7]));
    }
    return r;
}

static w32_t null_word(ap_uint<8> j)
{
#pragma HLS inline
    return j == 0 ? w32_t(0x47474747u) : j == 1 ? w32_t(0x1F1F1F1Fu) : j == 3 ? w32_t(0x10101010u)
                                                                       : w32_t(0xFFFFFFFFu);
}

/* ---- encode ----------------------------------------------------------------------------- */
static void encode(hls::stream<w32_t> &ts_in, hls::stream<w32_t> &bytes, ap_uint<8> epoch,
                   ap_uint<64> *groups, ap_uint<32> *nulls, ap_uint<32> *late, ap_uint<32> *early,
                   ap_uint<32> *resync, ap_uint<32> *syncerr)
{
    static ap_uint<64> gc = 0;
    static bool have_hdr = false;
    static ap_uint<64> hdr_g = 0;
    static ap_uint<32> n_null = 0, n_late = 0, n_early = 0, n_resync = 0, n_sync = 0;
    static w32_t il[EP_IL_N];
    static ap_uint<12> wp = 0;
    static ap_uint<4> tm = 0;          /* stream byte index mod 12 */
#pragma HLS bind_storage variable = il type = ram_2p impl = bram
#pragma HLS dependence variable = il inter false
    /* frame intake, never blocking on a header (7020, 2026-11-28): hn = header words taken (1..3 after the
     * magic), skip = words still to discard (payload of a dropped frame). Before, the 3 words after the magic
     * were read blocking, and an epoch change dropped a waiting header but left its 1504 words in the stream:
     * a restart under load could leave the core waiting for words inside a frame, group counter frozen
     * (7020 11/27 22:26, /set of sdr-cmts at full load). */
    static ap_uint<2> hn = 0;
    static ap_uint<12> skip = 0;
    static ap_uint<32> hlo = 0;
    static ap_uint<8> last_ep = 0;
    if (epoch != last_ep) {              /* restart: group 0, empty interleaver (as sdr-cmts) */
        last_ep = epoch;
        gc = 0;
        if (have_hdr)                    /* the waiting frame's payload is still in the stream */
            skip += 8 * 188;
        else if (hn != 0)                /* inside a header: its last words, then the payload */
            skip += ap_uint<12>(4 - hn) + 8 * 188;
        have_hdr = false;
        hn = 0;
        n_null = n_late = n_early = n_resync = n_sync = 0;
        wp = 0;
        tm = 0;
    CLR:
        for (int k = 0; k < EP_IL_N; k++) {
#pragma HLS pipeline II = 1
            il[k] = 0;
        }
    }

    /* frame for this group? */
    bool use = false;
SELECT:
    for (int it = 0; it < EP_SEL_MAX; it++) {   /* one word per pass at most, only when one is there */
#pragma HLS pipeline II = 1
        if (have_hdr) {
            if (hdr_g < gc || hdr_g > gc + EP_MAX_AHEAD) {
                if (hdr_g < gc) n_late++;
                else n_early++;
                skip = 8 * 188;          /* its payload, read as it comes */
                have_hdr = false;
                continue;
            }
            if (hdr_g == gc) {
                use = true;
                have_hdr = false;
            }
            break;                       /* hdr_g > gc: nulls now, the frame waits */
        }
        if (ts_in.empty()) break;
        w32_t w = ts_in.read();
        if (skip != 0) {
            skip--;
        } else if (hn == 0) {
            if (w == EP_MAGIC) hn = 1;
            else n_resync++;
        } else if (hn == 1) {
            hlo = w;
            hn = 2;
        } else if (hn == 2) {
            hdr_g = (w, hlo);
            hn = 3;
        } else {                         /* flags */
            hn = 0;
            have_hdr = true;
        }
    }
    if (!use) n_null++;

    /* RS(204,188) per lane: LFSR; during the 16 parity bytes the feedback is 0 and the register
     * shifts its parity out (reg[0]), leaving it all zero for the next packet */
    static ap_uint<8> reg[EP_NCH][16];
#pragma HLS array_partition variable = reg complete dim = 0
    ap_uint<3> pkt = 0;
    ap_uint<8> j = 0;
    ap_uint<11> pi = 0;                  /* pkt * 188 + j (PRBS index) */
ENC:
    for (int i = 0; i < NPOS; i++) {
#pragma HLS pipeline II = 1
        const bool data = j < 188;
        w32_t in = 0;
        if (data) in = use ? ts_in.read() : null_word(j);
        if (data && j == 0 && in != w32_t(0x47474747u)) n_sync++;
        ap_uint<8> m = data ? ap_uint<8>(J83_PRBS[pi]) : ap_uint<8>(0);
        w32_t out;
        for (int c = 0; c < EP_NCH; c++) {
            ap_uint<8> b = in.range(8 * c + 7, 8 * c) ^ m;
            if (pkt == 0 && j == 0) b = 0xB8;           /* inverted sync of the group */
            out.range(8 * c + 7, 8 * c) = data ? b : reg[c][0];
            ap_uint<8> fb = data ? ap_uint<8>(b ^ reg[c][0]) : ap_uint<8>(0);
            for (int k = 0; k < 15; k++) reg[c][k] = reg[c][k + 1] ^ gf_mulg(fb, k);
            reg[c][15] = gf_mulg(fb, 15);
        }
        /* Forney: y[t] = x[t - 204 * (t mod 12)] */
        ap_uint<12> d = 204 * tm;
        ap_uint<12> ra = wp >= d ? ap_uint<12>(wp - d) : ap_uint<12>(wp + (EP_IL_N - d));
        w32_t y = tm == 0 ? out : il[ra];
        il[wp] = out;
        wp = wp == EP_IL_N - 1 ? ap_uint<12>(0) : ap_uint<12>(wp + 1);
        tm = tm == 11 ? ap_uint<4>(0) : ap_uint<4>(tm + 1);
        bytes.write(y);
        if (data) pi++;
        if (j == 203) {
            j = 0;
            pkt++;
        } else {
            j++;
        }
    }
    gc++;
    *groups = gc;
    *nulls = n_null;
    *late = n_late;
    *early = n_early;
    *resync = n_resync;
    *syncerr = n_sync;
}

/* ---- mapper ----------------------------------------------------------------------------- */
/* Gray-decoded magnitude 2 * gray(bits) + 1 of 1 to 3 bits, MSB first */
static ap_int<5> gray_level(ap_uint<3> b, int nb)
{
#pragma HLS inline
    ap_uint<3> v;
    v[nb - 1] = b[nb - 1];
    for (int i = nb - 2; i >= 0; i--) v[i] = v[i + 1] ^ b[i];
    if (nb < 3) v[2] = 0;
    if (nb < 2) v[1] = 0;
    return ap_int<5>(2 * v.to_int() + 1);
}

/* level of a symbol: low bits in quadrant 1 (j83a.qam_table: Q from the odd-ranked bits b_{q-1},
 * b_{q-3}..., I from b_{q-2}, b_{q-4}...), then rotated by j^r (r = rotation after the differential
 * coding: quadrant IQ_OF_ROT[r]) */
static ap_uint<10> level(ap_uint<6> low, ap_uint<2> r, bool q256)
{
#pragma HLS inline
    ap_uint<3> qb, ib;
    ap_int<5> x, y;
    if (q256) {
        qb[2] = low[5]; ib[2] = low[4]; qb[1] = low[3]; ib[1] = low[2]; qb[0] = low[1]; ib[0] = low[0];
        x = gray_level(ib, 3);
        y = gray_level(qb, 3);
    } else {
        qb[1] = low[3]; ib[1] = low[2]; qb[0] = low[1]; ib[0] = low[0]; qb[2] = 0; ib[2] = 0;
        x = gray_level(ib, 2);
        y = gray_level(qb, 2);
    }
    ap_int<5> li, lq;
    switch (r) {
    case 0: li = x; lq = y; break;
    case 1: li = -y; lq = x; break;          /* * j */
    case 2: li = -x; lq = -y; break;
    default: li = y; lq = -x; break;         /* * -j */
    }
    ap_uint<10> o;
    o.range(4, 0) = ap_uint<5>(li);
    o.range(9, 5) = ap_uint<5>(lq);
    return o;
}

static void mapper(hls::stream<w32_t> &bytes, hls::stream<sym4_t> &syms, ap_uint<1> qam256,
                   ap_uint<8> epoch)
{
    static ap_uint<2> rot[EP_NCH] = {0, 0, 0, 0};
    static ap_uint<8> last_ep = 0;
    if (epoch != last_ep) {
        last_ep = epoch;
        for (int c = 0; c < EP_NCH; c++) rot[c] = 0;
    }
    static const ap_uint<2> DROT[4] = {0, 3, 1, 2};       /* AB -> rotation increment */
#pragma HLS array_partition variable = rot complete
    const int nsym = qam256 ? 1632 : 2176;
    ap_uint<6> keep[EP_NCH];
#pragma HLS array_partition variable = keep complete
    ap_uint<2> k = 0;
MAP:
    for (int s = 0; s < nsym; s++) {
#pragma HLS pipeline II = 1
#pragma HLS loop_tripcount min = 1632 max = 2176
        w32_t w = 0;
        if (qam256 || k != 3) w = bytes.read();
        sym4_t o;
        for (int c = 0; c < EP_NCH; c++) {
            ap_uint<8> b = w.range(8 * c + 7, 8 * c);
            ap_uint<8> v;                                    /* m-bit symbol, MSB first */
            if (qam256) {
                v = b;
            } else if (k == 0) {
                v = b >> 2;
                keep[c] = b & 3;
            } else if (k == 1) {
                v = (keep[c] << 4) | (b >> 4);
                keep[c] = b & 15;
            } else if (k == 2) {
                v = (keep[c] << 2) | (b >> 6);
                keep[c] = b & 63;
            } else {
                v = keep[c];
            }
            ap_uint<2> ab = qam256 ? ap_uint<2>(v >> 6) : ap_uint<2>(v >> 4);
            ap_uint<2> r = rot[c] + DROT[ab];
            rot[c] = r;
            o.range(10 * c + 9, 10 * c) = level(v.range(5, 0), r, qam256);
        }
#ifndef __SYNTHESIS__
        if (edgephy_sym_tap) edgephy_sym_tap->push_back(o);
#endif
        syms.write(o);
        k++;
    }
}

/* ---- shaper ----------------------------------------------------------------------------- */
static ap_int<16> sinq_lookup(const short tab[1024], ap_uint<12> p)
{
#pragma HLS inline
    ap_uint<10> a = p.range(9, 0);
    ap_uint<10> ia = p[10] ? ap_uint<10>(1023 - a) : a;
    ap_int<16> v = tab[ia];
    return p[11] ? ap_int<16>(-v) : v;
}

/* odd level x in [-15, 15] -> (sign, a) with x = (1 - 2 sign)(2a + 1) */
static ap_uint<5> sa_of(ap_int<5> x)
{
#pragma HLS inline
    ap_int<5> h = (x - 1) >> 1;                 /* a, or -a-1 when negative */
    ap_uint<3> a = ap_uint<3>(h.range(2, 0)) ^ (x[4] ? ap_uint<3>(7) : ap_uint<3>(0));
    return (ap_uint<1>(1), ap_uint<1>(x[4]), a);
}

static ap_int<16> sat16(ap_int<48> x)
{
#pragma HLS inline
    return x > 32767 ? ap_int<16>(32767) : x < -32767 ? ap_int<16>(-32767) : ap_int<16>(x);
}

static void shaper(hls::stream<sym4_t> &syms, hls::stream<iq_t> &iq_out, ap_uint<8> epoch, ap_uint<1> qam256,
                   ap_uint<4> en_mask, ap_uint<1> invert, ap_uint<18> gain, ap_uint<32> step0,
                   ap_uint<32> step1, ap_uint<32> step2, ap_uint<32> step3)
{
#if EP_FIR_LUT
    /* (nz, sign, a): x = nz ? (1-2s)(2a+1) : 0 (nz = 0: start-up state, as sdr-cmts' zero tail) */
    static ap_uint<5> dli[EP_NCH][J83_NTAPS], dlq[EP_NCH][J83_NTAPS];
#pragma HLS array_partition variable = J83_RRCM complete dim = 0
#else
    static ap_int<5> dli[EP_NCH][J83_NTAPS], dlq[EP_NCH][J83_NTAPS];
#endif
#pragma HLS array_partition variable = dli complete dim = 0
#pragma HLS array_partition variable = dlq complete dim = 0
    static ap_uint<32> ph[EP_NCH] = {0, 0, 0, 0};
#pragma HLS array_partition variable = ph complete
    static const short sin_a[1024] = J83_SINQ_INIT;   /* one dual-port ROM per channel pair lane */
    static const short sin_b[1024] = J83_SINQ_INIT;
    static ap_uint<8> last_ep = 0;
    static bool first = true;          /* next group is group 0 */
    if (epoch != last_ep) {
        last_ep = epoch;
        first = true;
        for (int c = 0; c < EP_NCH; c++) {
            ph[c] = 0;
            for (int t = 0; t < J83_NTAPS; t++) {
                dli[c][t] = 0;
                dlq[c][t] = 0;
            }
        }
    }
    const bool mark = first;
    first = false;
    ap_uint<32> step[EP_NCH] = {step0, step1, step2, step3};
#pragma HLS array_partition variable = step complete
    const int nsamp = (qam256 ? 1632 : 2176) * EDGEPHY_SPS;
    ap_int<28> acc_i = 0, acc_q = 0;
    int p = 0;
SHAPE:
    for (int it = 0; it < 2 * nsamp; it++) {
#pragma HLS pipeline II = 1
#pragma HLS loop_tripcount min = 2 * 1632 * EDGEPHY_SPS max = 2 * 2176 * EDGEPHY_SPS
        const bool half = it & 1;
        if (!half && p == 0) {
            sym4_t s = syms.read();
            for (int c = 0; c < EP_NCH; c++) {
                for (int t = J83_NTAPS - 1; t > 0; t--) {
                    dli[c][t] = dli[c][t - 1];
                    dlq[c][t] = dlq[c][t - 1];
                }
#if EP_FIR_LUT
                dli[c][0] = sa_of(ap_int<5>(s.range(10 * c + 4, 10 * c)));
                dlq[c][0] = sa_of(ap_int<5>(s.range(10 * c + 9, 10 * c + 5)));
#else
                dli[c][0] = ap_int<5>(s.range(10 * c + 4, 10 * c));
                dlq[c][0] = ap_int<5>(s.range(10 * c + 9, 10 * c + 5));
#endif
            }
        }
        ap_int<28> si = 0, sq = 0;
        for (int u = 0; u < 2; u++) {
            const int c0 = u, c1 = 2 + u;             /* this cycle: channel c0 or c1 */
            ap_int<24> fi = 0, fq = 0;
#if EP_FIR_LUT
            /* level x = (1 - 2s)(2a + 1): product = +-J83_RRCM[t][p*8+a] (constants in LUTs, no DSP);
             * -v = ~v + 1: the +1s are added once at the end */
            ap_uint<4> ni = 0, nq = 0;
            for (int t = 0; t < J83_NTAPS; t++) {
                ap_uint<5> xi = half ? dli[c1][t] : dli[c0][t];
                ap_uint<5> xq = half ? dlq[c1][t] : dlq[c0][t];
                ap_uint<6> ai = (ap_uint<3>(p), xi.range(2, 0)), aq = (ap_uint<3>(p), xq.range(2, 0));
                ap_int<24> vi = J83_RRCM[t][ai], vq = J83_RRCM[t][aq];
                const bool z = t == J83_NTAPS - 1 && p != 0;        /* tap 12: phase 0 only */
                const bool si_ = xi[3] && xi[4], sq_ = xq[3] && xq[4];
                if (z || !xi[4]) vi = 0;
                if (z || !xq[4]) vq = 0;
                fi += si_ ? ap_int<24>(~vi) : vi;
                fq += sq_ ? ap_int<24>(~vq) : vq;
                ni += si_;
                nq += sq_;
            }
            fi += ni;
            fq += nq;
#else
            for (int t = 0; t < J83_NTAPS; t++) {
                ap_int<18> h = t == J83_NTAPS - 1 ? ap_int<18>(p == 0 ? J83_RRC[0][J83_NTAPS - 1] : 0)
                                                  : ap_int<18>(J83_RRC[p][t]);
                ap_int<5> xi = half ? dli[c1][t] : dli[c0][t];
                ap_int<5> xq = half ? dlq[c1][t] : dlq[c0][t];
                ap_int<23> pi = h * xi, pq = h * xq;
                fi += pi;
                fq += pq;
            }
#endif
            if (invert) fq = -fq;
            const int c = half ? c1 : c0;
            ap_uint<12> pa = ph[c].range(31, 20);
            ap_int<16> sn = u == 0 ? sinq_lookup(sin_a, pa) : sinq_lookup(sin_b, pa);
            ap_int<16> cs = u == 0 ? sinq_lookup(sin_a, ap_uint<12>(pa + 1024)) : sinq_lookup(sin_b, ap_uint<12>(pa + 1024));
            ap_int<41> mi = fi * cs - fq * sn, mq = fi * sn + fq * cs;
            ph[c] += step[c];
            if (en_mask[c]) {
                si += ap_int<26>(mi >> 15);
                sq += ap_int<26>(mq >> 15);
            }
        }
        acc_i += si;
        acc_q += sq;
        if (half) {
            ap_int<48> oi = (acc_i * ap_int<19>(gain)) >> EP_GS, oq = (acc_q * ap_int<19>(gain)) >> EP_GS;
            iq_t o;
            o.data.range(15, 0) = ap_uint<16>(sat16(oi));
            o.data.range(31, 16) = ap_uint<16>(sat16(oq));
            o.user = mark && it == 1;
            o.keep = -1;
            o.strb = -1;
            o.last = 0;
            iq_out.write(o);
            acc_i = 0;
            acc_q = 0;
            p = p == EDGEPHY_SPS - 1 ? 0 : p + 1;
        }
    }
}

void edgephy_ds(hls::stream<w32_t> &ts_in, hls::stream<iq_t> &iq_out, ap_uint<8> epoch, ap_uint<1> qam256,
                ap_uint<4> en_mask, ap_uint<1> invert, ap_uint<18> gain, ap_uint<32> step0,
                ap_uint<32> step1, ap_uint<32> step2, ap_uint<32> step3, ap_uint<64> *groups,
                ap_uint<32> *nulls, ap_uint<32> *late, ap_uint<32> *early, ap_uint<32> *resync,
                ap_uint<32> *syncerr)
{
#pragma HLS interface axis port = ts_in
#pragma HLS interface axis port = iq_out
#pragma HLS interface s_axilite port = epoch
#pragma HLS interface s_axilite port = qam256
#pragma HLS interface s_axilite port = en_mask
#pragma HLS interface s_axilite port = invert
#pragma HLS interface s_axilite port = gain
#pragma HLS interface s_axilite port = step0
#pragma HLS interface s_axilite port = step1
#pragma HLS interface s_axilite port = step2
#pragma HLS interface s_axilite port = step3
#pragma HLS interface s_axilite port = groups
#pragma HLS interface s_axilite port = nulls
#pragma HLS interface s_axilite port = late
#pragma HLS interface s_axilite port = early
#pragma HLS interface s_axilite port = resync
#pragma HLS interface s_axilite port = syncerr
#pragma HLS interface s_axilite port = return
#pragma HLS dataflow
    hls::stream<w32_t, 64> bytes;
    hls::stream<sym4_t, 64> syms;
    encode(ts_in, bytes, epoch, groups, nulls, late, early, resync, syncerr);
    mapper(bytes, syms, qam256, epoch);
    shaper(syms, iq_out, epoch, qam256, en_mask, invert, gain, step0, step1, step2, step3);
}
