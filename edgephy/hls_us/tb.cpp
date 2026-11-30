/* csim: ADC samples from gen_vec.py (tb_in.i16, tb_cfg.txt) through edgephy_us, blocks to
 * tb_out.u64 (checked by check_vec.py with sdr-cmts' burst demodulator). */
#include "edgephy_us.h"
#include <cstdio>
#include <vector>
int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    char p[512];
    snprintf(p, sizeof p, "%s/tb_cfg.txt", dir);
    FILE *f = fopen(p, "r");
    unsigned long long tick0; unsigned step, gain, fmt8, gap_at;
    if (!f || fscanf(f, "%llu %u %u %u %u", &tick0, &step, &gain, &fmt8, &gap_at) != 5) { printf("cfg?\n"); return 1; }
    fclose(f);
    snprintf(p, sizeof p, "%s/tb_in.i16", dir);
    f = fopen(p, "rb");
    std::vector<short> x;
    short b[2];
    while (f && fread(b, 2, 2, f) == 2) { x.push_back(b[0]); x.push_back(b[1]); }
    if (f) fclose(f);
    long ns = x.size() / 2;
    int n_out = fmt8 ? (US_BLK - US_HDR) * 4 : (US_BLK - US_HDR) * 2;
    long per_call = (long)n_out * US_DECIM;
    long calls = ns / per_call;
    hls::stream<us_in_t> in_s;
    hls::stream<us_word_t> out_s;
    snprintf(p, sizeof p, "%s/tb_out.u64", dir);
    FILE *o = fopen(p, "wb");
    ap_uint<32> blocks, gaps; ap_uint<64> pwr;
    unsigned long long t = tick0;
    long i = 0;
    for (long c = 0; c < calls; c++) {
        for (long k = 0; k < per_call; k++, i++) {
            if (i == (long)gap_at) t += 3;            /* 3 ADC samples lost */
            us_in_t w = 0;
            w.range(15, 0) = ap_uint<16>(x[2 * i]);
            w.range(31, 16) = ap_uint<16>(x[2 * i + 1]);
            w.range(95, 32) = t++;
            in_s.write(w);
        }
        edgephy_us(in_s, out_s, step, gain, fmt8, &blocks, &gaps, &pwr);
        int nw = 0;
        while (!out_s.empty()) { unsigned long long v = out_s.read(); fwrite(&v, 8, 1, o); nw++; }
        if (nw != US_BLK) { printf("FAIL: call %ld wrote %d words\n", c, nw); return 1; }
    }
    fclose(o);
    printf("%ld calls, blocks %u, gaps %u, last pwr %llu, input left %d\n", calls, (unsigned)blocks,
           (unsigned)gaps, (unsigned long long)pwr, (int)in_s.size());
    return in_s.size() ? 1 : 0;
}
