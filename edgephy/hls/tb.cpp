/* csim of edgephy_ds against sdr-cmts (vectors from ref/gen_ref.py): symbols bit-exact, samples MER.
 * usage: tb DIR   (DIR holds tb_cfg.txt, tb_in.u32, ref_sym.i8, ref_iq.cf32) */
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "edgephy_ds.h"

template <class T> static std::vector<T> load(const std::string &p)
{
    std::vector<T> v;
    FILE *f = fopen(p.c_str(), "rb");
    if (!f) { perror(p.c_str()); exit(2); }
    T x;
    while (fread(&x, sizeof x, 1, f) == 1) v.push_back(x);
    fclose(f);
    return v;
}

int main(int argc, char **argv)
{
    std::string d = argc > 1 ? argv[1] : ".";
    int sps, qam, G, gain, inv, mask;
    unsigned st[4];
    FILE *f = fopen((d + "/tb_cfg.txt").c_str(), "r");
    if (!f || fscanf(f, "%d %d %d %d %d %d %u %u %u %u", &sps, &qam, &G, &gain, &inv, &mask, &st[0], &st[1], &st[2], &st[3]) != 10) {
        fprintf(stderr, "tb_cfg.txt\n");
        return 2;
    }
    fclose(f);
    if (sps != EDGEPHY_SPS) { fprintf(stderr, "vectors for sps %d, core %d\n", sps, EDGEPHY_SPS); return 2; }
    auto in = load<uint32_t>(d + "/tb_in.u32");
    auto rs = load<int8_t>(d + "/ref_sym.i8");
    auto rq = load<float>(d + "/ref_iq.cf32");

    int fail = 0;
  for (int ep = 0; ep < 2; ep++) {          /* run 2: restart (epoch 1), same frames from group 0 */
    hls::stream<w32_t> ts_in("ts_in");
    hls::stream<iq_t> iq_out("iq_out");
    for (uint32_t w : in) ts_in.write(w);
    printf("--- epoch %d\n", ep);
    std::vector<sym4_t> tap;
    edgephy_sym_tap = &tap;
    ap_uint<64> groups;
    ap_uint<32> nulls, late, early, resync, syncerr;
    std::vector<float> out;
    int tuser_bad = 0;
    for (int g = 0; g < G; g++) {
        edgephy_ds(ts_in, iq_out, ep, qam == 256, mask, inv, gain, st[0], st[1], st[2], st[3], &groups, &nulls,
                   &late, &early, &resync, &syncerr);
        while (!iq_out.empty()) {
            iq_t ow = iq_out.read();
            w32_t o = ow.data;
            if (ow.user != (out.empty() ? 1 : 0)) {
                printf("FAIL TUSER at sample %zu\n", out.size() / 2);
                tuser_bad++;
            }
            out.push_back(ap_int<16>(o.range(15, 0)).to_int() / 32767.0f);
            out.push_back(ap_int<16>(o.range(31, 16)).to_int() / 32767.0f);
        }
    }
    printf("groups %llu nulls %u late %u early %u resync %u syncerr %u, words left %d\n",
           (unsigned long long)groups, (unsigned)nulls, (unsigned)late, (unsigned)early, (unsigned)resync,
           (unsigned)syncerr, (int)ts_in.size());
    if (tuser_bad) fail = 1;
    if (!(groups == G && nulls == 1 && late == 1 && early == 1 && resync == 2 && syncerr == 0)) {
        printf("FAIL counters\n");
        fail = 1;
    }
    /* symbols */
    size_t nsym = rs.size() / 8, bad = 0;
    if (tap.size() != nsym) { printf("FAIL %zu symbols, ref %zu\n", tap.size(), nsym); fail = 1; }
    for (size_t i = 0; i < nsym && i < tap.size(); i++)
        for (int c = 0; c < 4; c++) {
            int si = ap_int<5>(tap[i].range(10 * c + 4, 10 * c)).to_int();
            int sq = ap_int<5>(tap[i].range(10 * c + 9, 10 * c + 5)).to_int();
            if (si != rs[8 * i + 2 * c] || sq != rs[8 * i + 2 * c + 1]) {
                if (bad < 5) printf("sym %zu ch %d: %d%+dj ref %d%+dj\n", i, c, si, sq, rs[8 * i + 2 * c], rs[8 * i + 2 * c + 1]);
                bad++;
            }
        }
    printf("symbols: %zu x 4, %zu different\n", nsym, bad);
    if (bad) fail = 1;
    /* samples */
    if (out.size() != rq.size()) { printf("FAIL %zu samples, ref %zu\n", out.size() / 2, rq.size() / 2); fail = 1; }
    double ps = 0, pe = 0, me = 0;
    for (size_t i = 0; i < out.size() && i < rq.size(); i++) {
        double e = out[i] - rq[i];
        ps += rq[i] * rq[i];
        pe += e * e;
        me = fabs(e) > me ? fabs(e) : me;
    }
    double mer = 10 * log10(ps / pe);
    printf("samples: %zu, MER vs sdr-cmts %.1f dB, max error %.2e FS, rms %.3f FS\n", out.size() / 2, mer, me,
           sqrt(ps / (out.size() / 2)));
    if (mer < 55) fail = 1;
    FILE *fo = fopen("out_iq.cf32", "wb");
    if (fo) { fwrite(out.data(), 4, out.size(), fo); fclose(fo); }
  }
    /* run 3 (7020, 2026-11-28): restart with a frame waiting (header read, payload in the stream), then a header
     * that arrives in two halves: no blocking read, no resync, counters as expected */
    {
        hls::stream<w32_t> ts_in("ts_in3");
        hls::stream<iq_t> iq_out("iq_out3");
        std::vector<sym4_t> tap;
        edgephy_sym_tap = &tap;
        ap_uint<64> groups;
        ap_uint<32> nulls, late, early, resync, syncerr;
        auto frame = [&](unsigned long long g, int from, int to) {   /* words [from, to) of the frame of group g */
            for (int k = from; k < to; k++) {
                uint32_t w = k == 0 ? EP_MAGIC : k == 1 ? (uint32_t)g : k == 2 ? (uint32_t)(g >> 32) : k == 3 ? 0u
                           : ((k - 4) % 188 == 0 ? 0x47474747u : 0x1F1F1F1Fu);
                ts_in.write(w);
            }
        };
        const int FW = 4 + 8 * 188;
        auto run = [&](int ep, int n) {
            for (int g = 0; g < n; g++) {
                edgephy_ds(ts_in, iq_out, ep, qam == 256, mask, inv, gain, st[0], st[1], st[2], st[3], &groups,
                           &nulls, &late, &early, &resync, &syncerr);
                while (!iq_out.empty()) (void)iq_out.read();
            }
            printf("epoch %d: groups %llu nulls %u late %u early %u resync %u syncerr %u, words left %d\n", ep,
                   (unsigned long long)groups, (unsigned)nulls, (unsigned)late, (unsigned)early, (unsigned)resync,
                   (unsigned)syncerr, (int)ts_in.size());
        };
        printf("--- run 3\n");
        frame(1000, 0, FW);              /* a frame far ahead: its header is read, it waits */
        run(2, 1);
        for (int g = 0; g < 4; g++) frame(g, 0, FW);
        run(3, 4);                       /* restart: the waiting payload is skipped, groups 0..3 used */
        if (!(groups == 4 && nulls == 0 && late == 0 && early == 0 && resync == 0 && syncerr == 0 && ts_in.size() == 0)) {
            printf("FAIL run 3, restart with a frame waiting\n");
            fail = 1;
        }
        frame(0, 0, 2);                  /* magic and group lo only */
        run(4, 1);                       /* group 0: nulls, no blocking read */
        frame(0, 2, FW);
        frame(1, 0, FW);
        frame(2, 0, FW);
        run(4, 2);                       /* frame 0 now late, 1 and 2 used */
        if (!(groups == 3 && nulls == 1 && late == 1 && early == 0 && resync == 0 && syncerr == 0 && ts_in.size() == 0)) {
            printf("FAIL run 3, header in two halves\n");
            fail = 1;
        }
    }
    printf(fail ? "TEST FAILED\n" : "TEST PASSED\n");
    return fail;
}
