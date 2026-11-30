/* Edge PHY upstream DDC, see edgephy_us.h. Three dataflow stages: mixer (one ADC sample per
 * cycle), decimator (one output every 8 cycles: 4 inputs, 48 symmetric taps on 6 multipliers),
 * packer (gain, 8 or 16 bits, header). One call = one 512-word block (auto-restart). */
#include "edgephy_us.h"
#include "us_tables.h"

struct mix_t {
    ap_int<16> i, q;
    ap_uint<64> tick;
};

struct dec_t {
    ap_int<16> i, q;
    ap_uint<64> tick;
    ap_uint<1> gap;
};

static ap_int<16> sinq_lookup(const short tab[1024], ap_uint<12> p)
{
#pragma HLS inline
    ap_uint<10> a = p.range(9, 0);
    ap_uint<10> ia = p[10] ? ap_uint<10>(1023 - a) : a;
    ap_int<16> v = tab[ia];
    return p[11] ? ap_int<16>(-v) : v;
}

static ap_int<16> sat16(ap_int<48> x)
{
#pragma HLS inline
    return x > 32767 ? ap_int<16>(32767) : x < -32767 ? ap_int<16>(-32767) : ap_int<16>(x);
}

static void mixer(hls::stream<us_in_t> &in_s, hls::stream<mix_t> &mix_s, ap_uint<32> step, int n)
{
    static const short sin_a[1024] = US_SINQ_INIT;
    static const short sin_b[1024] = US_SINQ_INIT;
    static ap_uint<32> phase = 0;
mix:
    for (int k = 0; k < n; k++) {
#pragma HLS pipeline II = 1
        us_in_t w = in_s.read();
        ap_int<16> xi = w.range(15, 0), xq = w.range(31, 16);
        ap_uint<12> p = phase.range(31, 20);
        ap_int<16> s = sinq_lookup(sin_a, p);
        ap_int<16> c = sinq_lookup(sin_b, ap_uint<12>(p + 1024));     /* cos = sin(p + pi/2) */
        /* x e^{-j phase} = (xi c + xq s) + j (xq c - xi s) */
        ap_int<34> yi = ap_int<34>(xi * c) + ap_int<34>(xq * s);
        ap_int<34> yq = ap_int<34>(xq * c) - ap_int<34>(xi * s);
        mix_t m;
        m.i = sat16((yi + 2048) >> 12);
        m.q = sat16((yq + 2048) >> 12);
        m.tick = w.range(95, 32);
        mix_s.write(m);
        phase += step;
    }
}

static void decim(hls::stream<mix_t> &mix_s, hls::stream<dec_t> &dec_s, int n)
{
    static const ap_int<18> h[US_NT / 2] = US_FIR_INIT;
    static ap_int<16> di[US_NT], dq[US_NT];
#pragma HLS array_partition variable = di complete
#pragma HLS array_partition variable = dq complete
#pragma HLS array_partition variable = h complete
    static ap_uint<64> last = 0;
    static bool first = true;
dec:
    for (int k = 0; k < n; k++) {
#pragma HLS pipeline II = 8
#pragma HLS allocation operation instances = mul limit = 6
        ap_uint<1> gap = 0;
        ap_uint<64> t = 0;
        for (int j = 0; j < US_DECIM; j++) {
            mix_t m = mix_s.read();
            if (!first && m.tick != last + 1)
                gap = 1;
            first = false;
            last = m.tick;
            t = m.tick;
            for (int u = US_NT - 1; u > 0; u--) {
                di[u] = di[u - 1];
                dq[u] = dq[u - 1];
            }
            di[0] = m.i;
            dq[0] = m.q;
        }
        ap_int<44> ai = 0, aq = 0;
        for (int u = 0; u < US_NT / 2; u++) {
            ap_int<17> si = di[u] + di[US_NT - 1 - u], sq = dq[u] + dq[US_NT - 1 - u];
            ap_int<35> pi = h[u] * si, pq = h[u] * sq;
            ai += pi;
            aq += pq;
        }
        dec_t d;
        d.i = sat16((ai + (1 << 16)) >> 17);
        d.q = sat16((aq + (1 << 16)) >> 17);
        d.tick = t;
        d.gap = gap;
        dec_s.write(d);
    }
}

static ap_int<8> sat8(ap_int<48> x)
{
#pragma HLS inline
    return x > 127 ? ap_int<8>(127) : x < -127 ? ap_int<8>(-127) : ap_int<8>(x);
}

static void packer(hls::stream<dec_t> &dec_s, hls::stream<us_word_t> &out_s, ap_uint<24> gain,
                   ap_uint<1> fmt8, int n, ap_uint<32> *blocks, ap_uint<32> *gaps, ap_uint<64> *pwr)
{
    static ap_uint<32> nblk = 0, ngap = 0;
    ap_uint<64> acc = 0;
    us_word_t w = 0;
    dec_t d0;
    /* iterations 0-2: header (the first sample is read at 0 for its tick), then the samples */
pack:
    for (int k = 0; k < n + US_HDR; k++) {
#pragma HLS pipeline II = 1
        if (k == 0) {
            d0 = dec_s.read();
            if (d0.gap)
                ngap++;
            us_word_t h0 = 0;
            h0.range(31, 0) = US_MAGIC;
            h0.range(39, 32) = fmt8 ? 1 : 2;
            h0.range(47, 40) = US_DECIM;
            h0.range(63, 48) = nblk.range(15, 0);
            out_s.write(h0);
        } else if (k == 1) {
            out_s.write(d0.tick);
        } else if (k == 2) {
            us_word_t h2 = 0;
            h2.range(31, 0) = ngap;
            h2.range(55, 32) = gain;
            out_s.write(h2);
        } else {
            int s = k - US_HDR;
            dec_t d = d0;
            if (s > 0) {
                d = dec_s.read();
                if (d.gap)
                    ngap++;
            }
            ap_int<32> ii = d.i * d.i, qq = d.q * d.q;
            acc += ap_uint<64>(ap_uint<31>(ii)) + ap_uint<64>(ap_uint<31>(qq));
            ap_int<25> g = gain;
            ap_int<41> pi = d.i * g, pq = d.q * g;           /* one DSP48 each */
            ap_int<48> vi = pi >> 16, vq = pq >> 16;
            if (fmt8) {
                int lane = s & 3;
                w.range(16 * lane + 7, 16 * lane) = ap_uint<8>(sat8(vi));
                w.range(16 * lane + 15, 16 * lane + 8) = ap_uint<8>(sat8(vq));
                if (lane == 3)
                    out_s.write(w);
            } else {
                int lane = s & 1;
                w.range(32 * lane + 15, 32 * lane) = ap_uint<16>(sat16(vi));
                w.range(32 * lane + 31, 32 * lane + 16) = ap_uint<16>(sat16(vq));
                if (lane == 1)
                    out_s.write(w);
            }
        }
    }
    nblk++;
    *blocks = nblk;
    *gaps = ngap;
    *pwr = acc;
}

void edgephy_us(hls::stream<us_in_t> &in_s, hls::stream<us_word_t> &out_s, ap_uint<32> step,
                ap_uint<24> gain, ap_uint<1> fmt8, ap_uint<32> *blocks, ap_uint<32> *gaps,
                ap_uint<64> *pwr)
{
#pragma HLS interface axis port = in_s
#pragma HLS interface axis port = out_s
#pragma HLS interface s_axilite port = step
#pragma HLS interface s_axilite port = gain
#pragma HLS interface s_axilite port = fmt8
#pragma HLS interface s_axilite port = blocks
#pragma HLS interface s_axilite port = gaps
#pragma HLS interface s_axilite port = pwr
#pragma HLS interface s_axilite port = return
#pragma HLS dataflow
    hls::stream<mix_t, 16> mix_s;
    hls::stream<dec_t, 8> dec_s;
    int n = fmt8 ? (US_BLK - US_HDR) * 4 : (US_BLK - US_HDR) * 2;   /* output samples */
    int n_in = n * US_DECIM;
    mixer(in_s, mix_s, step, n_in);
    decim(mix_s, dec_s, n);
    packer(dec_s, out_s, gain, fmt8, n, blocks, gaps, pwr);
}
