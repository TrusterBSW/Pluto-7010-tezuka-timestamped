/* Edge PHY, upstream: digital down-converter of one EuroDOCSIS upstream channel for the Fishball /
 * Pluto+ (xc7z010), docs/EDGEPHY.md ("Montant"). The PC (sdr-cmts) demodulates the bursts; the
 * board takes the channel out of the ADC stream, decimates it and timestamps it with the same
 * sample counter (tick) as the downstream, so every upstream sample has an exact device time.
 *
 * in_s  : one ADC sample per element (41.712 Msps), bits 15:0 I, 31:16 Q (axi_ad9361 data, 12-bit
 *         values sign-extended), 95:32 tick of that sample (64-bit counter of the ADC strobe).
 * chain : NCO (32-bit phase, 4096-point sine) y = x e^{-j phase}, phase += step;
 *         48-tap symmetric FIR, decimation by 4 (10.428 Msps; pass band 0-3.3 MHz, stop band
 *         from 7.23 MHz at -84 dB); gain; 8-bit or 16-bit I/Q.
 * out_s : 64-bit words to the RX DMA (FIFO interface, no back pressure). One call = one block of
 *         US_BLK = 512 words: 3 header words, then US_BLK - 3 payload words.
 *           w0: bits 31:0 0x31535545 ("EUS1"), 39:32 format (1: 8-bit I/Q, 2: 16-bit I/Q),
 *               47:40 decimation (4), 63:48 block number (low 16 bits)
 *           w1: tick of the newest ADC sample in the first output sample of the block; output
 *               sample k of the block: tick + 4 k (FIR centre: tick + 4 k - 23.5)
 *           w2: bits 31:0 gaps (ADC samples missing in the input, total), 63:32 gain
 *           payload: samples in time order, little-endian: 8-bit: I0 Q0 I1 Q1 ... (4 per word,
 *               2036 per block); 16-bit: I0 Q0 ... (2 per word, 1018 per block)
 * Scale : y = FIR output, 16-bit; an ADC full-scale complex tone (amplitude 2048) gives |y| =
 *         16383. Output sample = sat((y * gain) >> 16): 8-bit, ADC full scale -> 127: gain 508;
 *         16-bit, ADC full scale -> 32767: gain 131068 (max gain 2^24 - 1).
 * pwr   : sum of |y|^2 over the last block (y before the gain): mean = pwr / samples per block.
 */
#pragma once

#include <ap_int.h>
#include <hls_stream.h>

#define US_BLK 512
#define US_HDR 3
#define US_MAGIC 0x31535545u          /* "EUS1" */
#define US_DECIM 4

typedef ap_uint<96> us_in_t;
typedef ap_uint<64> us_word_t;

void edgephy_us(hls::stream<us_in_t> &in_s, hls::stream<us_word_t> &out_s,
                ap_uint<32> step,         /* NCO: channel offset / 41.712 MHz x 2^32 */
                ap_uint<24> gain,
                ap_uint<1> fmt8,          /* 1: 8-bit I/Q, 0: 16-bit I/Q */
                ap_uint<32> *blocks,      /* blocks written since reset */
                ap_uint<32> *gaps,        /* ADC samples missing in the input stream */
                ap_uint<64> *pwr);        /* sum of |y|^2 over the last block */
