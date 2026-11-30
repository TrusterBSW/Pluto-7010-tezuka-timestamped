/* Edge PHY, downstream: EuroDOCSIS 3.0 / DVB-C (ITU-T J.83 annex A) modulator for 4 bonded
 * 8 MHz channels, for the Fishball / Pluto+ (xc7z010). Same output as sdr-cmts' software chain
 * (cmts/j83a.py J83AEncoder + PulseShaper, cmts/dsdsp.c shape_mix), see docs/EDGEPHY.md.
 *
 * One call = one J.83-A randomization group (8 TS packets per channel, all channels in step):
 * 1632 symbols per channel in 256-QAM, 2176 in 64-QAM, x EDGEPHY_SPS samples. The core runs
 * with auto-restart (ap_ctrl_hs + AUTO_RESTART): configuration is taken at group boundaries.
 *
 * ts_in : 32-bit words. A frame = header (EP_MAGIC, group lo, group hi, flags = 0) then
 *         8 x 188 words; word k = byte k of the 8 packets of the group, channel c in byte lane c.
 *         Group n of the air is frame n when it is waiting at that group's turn; otherwise
 *         null packets are sent (frame arriving later: dropped as late). Garbage before a
 *         header is skipped (resync counter).
 * iq_out: one sample per word, I bits 15:0, Q bits 31:16, all channels summed; TUSER marks the
 *         first sample of group 0 (first call after start-up, or after epoch changed): the bridge
 *         starts the DAC on it and latches the tick T0 of that sample.
 * Reset: ap_rst_n is the AXI reset (never toggled: an AXI-Lite slave in reset hangs the CPU);
 *         the data path restarts when the epoch register changes (taken at a group boundary).
 * Air time: group n starts at sample n * symbols_per_group * EDGEPHY_SPS of the core output;
 *         the HDL latches the device tick of sample 0 (docs/EDGEPHY.md, time base). */
#pragma once

#include <ap_int.h>
#include <ap_axi_sdata.h>
#include <hls_stream.h>

#ifndef EDGEPHY_SPS
#define EDGEPHY_SPS 6
#endif
#ifndef EP_FIR_LUT
#define EP_FIR_LUT 1                  /* 1: FIR without DSP (odd multiples in LUTs), 0: DSP */
#endif
#define EP_NCH 4
#define EP_MAGIC 0x45504859u          /* "EPHY" */
#define EP_GS 22                      /* out = (acc * gain) >> EP_GS */
#define EP_MAX_AHEAD 65536            /* frames further ahead than this (~15 s) are dropped */
#define EP_SEL_MAX 8192               /* intake words per group at most (> 5 frames; a group is ~23 000 cycles) */
#define EP_IL_N 2448                  /* interleaver buffer: 12 x 204 bytes (>= 11 x 204 + 1) */

typedef ap_uint<32> w32_t;
typedef ap_uint<40> sym4_t;           /* 4 channels x (I 5 bits, Q 5 bits), odd integer levels */
typedef ap_axiu<32, 1, 0, 0> iq_t;    /* TUSER = 1 on the first sample of group 0 after a (re)start */

void edgephy_ds(hls::stream<w32_t> &ts_in, hls::stream<iq_t> &iq_out,
                ap_uint<8> epoch,         /* changed: restart (group 0, counters, NCO, filters) */
                ap_uint<1> qam256,        /* 1: 256-QAM, 0: 64-QAM (all channels) */
                ap_uint<4> en_mask,       /* bit c: channel c on air (0: no carrier) */
                ap_uint<1> invert,        /* conjugate the shaped baseband (sdr-cmts "invert") */
                ap_uint<18> gain,
                ap_uint<32> step0, ap_uint<32> step1, ap_uint<32> step2, ap_uint<32> step3,
                ap_uint<64> *groups,      /* groups sent since reset (= next group number) */
                ap_uint<32> *nulls,       /* groups sent as null packets (no frame in time) */
                ap_uint<32> *late,        /* frames dropped: group already sent */
                ap_uint<32> *early,       /* frames dropped: more than EP_MAX_AHEAD ahead */
                ap_uint<32> *resync,      /* words skipped looking for a header */
                ap_uint<32> *syncerr);    /* packets whose first byte (any lane) was not 0x47 */

#ifndef __SYNTHESIS__
#include <vector>
extern std::vector<sym4_t> *edgephy_sym_tap;   /* csim: symbols as mapped (nullptr: off) */
#endif
