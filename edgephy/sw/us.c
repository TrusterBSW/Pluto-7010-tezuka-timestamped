/* edgephy_tx, upstream part (included by edgephy_tx.c): one EuroDOCSIS upstream channel taken
 * out of the ADC stream by the FPGA core edgephy_us (NCO, 48-tap FIR, decimation by 4: 10.428 MS/s,
 * 8- or 16-bit I/Q, 512-word blocks with the device tick), read from the RX DMA and sent to the
 * CMTS over UDP, docs/EDGEPHY.md ("Montant").
 *
 * Upstream data (UDP, board -> CMTS, port US_PORT, default 1102; destination US_DST, or else the
 * address that last sent a control request "EPHQ" / "EPHG"), one datagram per FPGA block (or
 * the part of it inside the gating windows), little-endian:
 *   struct us_dgram (32 bytes): u32 magic "EUS1" (0x31535545) | u32 seq (datagram counter)
 *   | u64 tick | u32 nsamp | u8 fmt (1: int8 I/Q, 2: int16 I/Q) | u8 decim (4) | u16 flags
 *   | u32 gaps (FPGA counter, not reliable: ignore) | u32 lost (FPGA blocks lost
 *   before this daemon, total), then nsamp x (I, Q).
 *   Sample k of the datagram belongs to device tick `tick + 4 k`: the newest ADC sample in it;
 *   the decimation filter (48 taps) centres it on tick + 4 k - 23.5. flags bit 0: samples
 *   missing just before this datagram (lost blocks or a gap), bit 1: gated (windows).
 * Gating (control port, CMTS -> board): "EPHG" u32 | u32 n | n x (u64 start_tick, u64 end_tick),
 *   ticks in ADC samples (41.712 MHz), windows in increasing order. With US_GATE=1 only the
 *   samples inside these windows are sent (the MAP intervals the CMTS expects bursts in); with
 *   US_GATE=0 (default) everything is sent (~167 Mbit/s in 8 bits).
 * Settings (conf file, HTTP /set): US_ENABLE, US_FREQ (channel centre), US_LO (RX LO, 0: auto
 *   = US_FREQ + 12 MHz, >= 70 MHz), US_RXGAIN (AD9363 manual gain, dB), US_LEVEL (digital gain,
 *   dB: 0 = ADC full scale -> output full scale), US_FMT (8 / 16), US_PORT, US_DST, US_GATE. */
#include <setjmp.h>
#include <sys/resource.h>
#include <sys/uio.h>

#define US_BASE 0x7C480000u
#define US_BLK 512
#define US_HDR 3
#define US_MAGIC 0x31535545u                /* "EUS1": FPGA block header and UDP datagram */
/* MAGIC_GATE ("EPHG") and us_peer: declared in edgephy_tx.c before the control thread */
#define US_DECIM 4
#define US_NWIN 4096

enum { U_CTRL = 0x00, U_STEP = 0x10, U_GAIN = 0x18, U_FMT8 = 0x20, U_BLOCKS = 0x28, U_GAPS = 0x38,
       U_PWR = 0x48 };

static volatile uint32_t *usregs;
static int us_present;
static struct {
    int enable;
    long long freq, lo;          /* lo: 0 = auto */
    double rxgain, level;
    int fmt, port, gate;
    char dst[64];
    double squelch;              /* US_GATE=2: dB above the noise floor */
} us = { 1, 60000000LL, 0, 20.0, 8.0, 8, 1102, 0, "", 6.0 }, us_req;
static int us_change;            /* bit 0 radio (freq, lo, rxgain), 1 core (level, fmt, freq), 2 dest */
static long long us_lo_rd;

static _Atomic unsigned long us_tick_jumps, us_dgrams, us_bytes, us_blocks, us_lost, us_resync, us_nodst, us_gated_out;
static struct iio_channel *us_rxv, *us_rxlo;

/* gating windows: ring written by the control thread, read by the upstream thread */
static struct { uint64_t a, b; } us_win[US_NWIN];
static _Atomic unsigned us_win_w, us_win_r;
static _Atomic unsigned long us_win_n, us_win_drop;

static inline uint32_t urd(int off) { return usregs[off / 4]; }
static inline void uwr(int off, uint32_t v) { usregs[off / 4] = v; }

static sigjmp_buf us_probe_jb;
static void us_probe_bus(int s) { (void)s; siglongjmp(us_probe_jb, 1); }

/* the upstream core exists in this bitstream? (an older edge PHY bitstream has nothing at
 * US_BASE: the read faults) */
static int us_probe(int mfd)
{
    usregs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, US_BASE);
    if (usregs == MAP_FAILED)
        return 0;
    struct sigaction sa = { .sa_handler = us_probe_bus }, old;
    sigaction(SIGBUS, &sa, &old);
    int ok = 0;
    if (!sigsetjmp(us_probe_jb, 1)) {
        uint32_t c = urd(U_CTRL);
        uwr(U_FMT8, 1);
        ok = (urd(U_FMT8) & 1) == 1 && c != 0xFFFFFFFFu;
    }
    sigaction(SIGBUS, &old, NULL);
    return ok;
}

static long long us_lo_of(long long freq, long long lo)
{
    if (lo > 0)
        return lo;
    lo = freq + 12000000LL;
    return lo < 70000000LL ? 70000000LL : lo;
}

static uint32_t us_gain_of(double level_db, int fmt)
{
    /* ADC full-scale complex tone -> |y| = 16383 at the FIR output; out = (y * gain) >> 16 */
    double full = fmt == 8 ? 127.0 : 32767.0;
    double g = full / 16383.0 * 65536.0 * pow(10.0, level_db / 20.0);
    return g > 16777215.0 ? 16777215u : (uint32_t)lround(g);
}

static void us_core_regs(void)
{
    long long lo = us_lo_of(us.freq, us.lo);
    double off = (double)(us.freq - lo);
    uwr(U_STEP, (uint32_t)(int32_t)llround(off / FS * 4294967296.0));
    uwr(U_GAIN, us_gain_of(us.level, us.fmt));
    uwr(U_FMT8, us.fmt == 8);
}

/* RX side of the AD9363: LO, manual gain, analog bandwidth (the sample rate is the TX one) */
static int us_radio(void)
{
    int err = 0;
    long long lo = us_lo_of(us.freq, us.lo);
    if (llabs(us.freq - lo) > 17000000LL) {
        fprintf(stderr, "upstream: channel %.3f MHz too far from the RX LO %.3f MHz (17 MHz max)\n",
                us.freq / 1e6, lo / 1e6);
        err = 1;
    }
    if (wr_attr_ll(us_rxlo, "frequency", lo) < 0)
        err = 1;
    wr_attr_ll(us_rxlo, "powerdown", 0);
    iio_channel_attr_write(us_rxv, "gain_control_mode", "manual");
    if (iio_channel_attr_write_double(us_rxv, "hardwaregain", us.rxgain) < 0)
        err = 1;
    wr_attr_ll(us_rxv, "rf_bandwidth", 36000000LL);
    iio_channel_attr_read_longlong(us_rxlo, "frequency", &us_lo_rd);
    return err ? -1 : 0;
}

static void us_gpio(int on)
{
    pthread_mutex_lock(&gpio_lock);
    uint32_t g = dacregs[GPIO_OUT / 4];
    dacregs[GPIO_OUT / 4] = on ? (g | 0x40u) : (g & ~0x40u);
    pthread_mutex_unlock(&gpio_lock);
}

/* control thread: "EPHG" windows */
static void us_gate_msg(const uint8_t *q, ssize_t n)
{
    if (n < 8)
        return;
    uint32_t k;
    memcpy(&k, q + 4, 4);
    if ((ssize_t)(8 + 16 * (size_t)k) > n)
        k = (uint32_t)((n - 8) / 16);
    for (uint32_t i = 0; i < k; i++) {
        unsigned w = atomic_load(&us_win_w), r = atomic_load(&us_win_r);
        if (w - r >= US_NWIN) {
            atomic_fetch_add(&us_win_drop, 1);
            break;
        }
        memcpy(&us_win[w % US_NWIN].a, q + 8 + 16 * i, 8);
        memcpy(&us_win[w % US_NWIN].b, q + 16 + 16 * i, 8);
        atomic_store(&us_win_w, w + 1);
        atomic_fetch_add(&us_win_n, 1);
    }
}

struct us_dgram {
    uint32_t magic, seq;
    uint64_t tick;
    uint32_t nsamp;
    uint8_t fmt, decim;
    uint16_t flags;
    uint32_t gaps, lost;
} __attribute__((packed));

static int us_fd = -1;
static struct sockaddr_in us_to;

static int us_dest(void)
{
    uint32_t ip = 0;
    pthread_mutex_lock(&api_lock);
    if (us.dst[0]) {
        struct in_addr in;
        if (inet_pton(AF_INET, us.dst, &in) == 1)
            ip = in.s_addr;
    }
    int port = us.port;
    pthread_mutex_unlock(&api_lock);
    if (!ip)
        ip = atomic_load(&us_peer);
    if (!ip)
        return 0;
    us_to.sin_family = AF_INET;
    us_to.sin_port = htons(port);
    us_to.sin_addr.s_addr = ip;
    return 1;
}

static void us_send(uint64_t tick, const uint8_t *p, uint32_t ns, int fmt, uint16_t flags, uint32_t gaps)
{
    static uint32_t seq;
    if (!ns)
        return;
    if (!us_dest()) {
        atomic_fetch_add(&us_nodst, 1);
        return;
    }
    struct us_dgram h = { US_MAGIC, seq++, tick, ns, (uint8_t)(fmt == 8 ? 1 : 2), US_DECIM, flags, gaps,
                          (uint32_t)atomic_load(&us_lost) };
    size_t bps = fmt == 8 ? 2 : 4;
    struct iovec iov[2] = { { &h, sizeof h }, { (void *)p, ns * bps } };
    struct msghdr m = { .msg_name = &us_to, .msg_namelen = sizeof us_to, .msg_iov = iov, .msg_iovlen = 2 };
    if (sendmsg(us_fd, &m, 0) > 0) {
        atomic_fetch_add(&us_dgrams, 1);
        atomic_fetch_add(&us_bytes, sizeof h + ns * bps);
    }
}

/* US_GATE=2, energy gate ("squelch"): a block goes out when its power (8-bit samples, every 4th)
 * is US_SQUELCH dB above the noise floor (running minimum, slowly rising), with the block before
 * and the block after it (a burst across a block boundary, the preamble just before). Nothing is
 * sent on an idle channel: the CPU of the board cannot send the continuous stream next to 4
 * downstream channels (both cores saturated, 11/11). */
static _Atomic unsigned long us_sq_sent, us_sq_idle;
static double us_floor = -1, us_pw_last;
static void us_squelch(uint64_t tick, const uint8_t *pay, uint32_t ns, int fmt, uint16_t flags, uint32_t gaps)
{
    static uint8_t prev[(US_BLK - US_HDR) * 8];
    static uint64_t prev_tick;
    static uint32_t prev_ns;
    static int have_prev, prev_sent, post;
    size_t bps = fmt == 8 ? 2 : 4;
    double acc = 0;
    if (fmt == 8) {
        const int8_t *x = (const int8_t *)pay;
        for (uint32_t k = 0; k < ns; k += 4)
            acc += x[2 * k] * x[2 * k] + x[2 * k + 1] * x[2 * k + 1];
    } else {
        const int16_t *x = (const int16_t *)pay;
        for (uint32_t k = 0; k < ns; k += 4)
            acc += ((double)x[2 * k] * x[2 * k] + (double)x[2 * k + 1] * x[2 * k + 1]) / 65536.0;
    }
    double pw = acc / (ns / 4) + 1e-3;
    us_pw_last = pw;
    if (us_floor < 0 || pw < us_floor)
        us_floor = pw;
    else
        us_floor += (pw - us_floor) / 4096;                /* follows a rising floor in ~1 s */
    int hot = pw > us_floor * pow(10.0, us.squelch / 10);
    if (hot) {
        if (have_prev && !prev_sent)
            us_send(prev_tick, prev, prev_ns, fmt, (uint16_t)(flags | 2), gaps);
        us_send(tick, pay, ns, fmt, (uint16_t)(flags | 2), gaps);
        post = 1;
        prev_sent = 1;
        atomic_fetch_add(&us_sq_sent, 1);
    } else if (post) {
        us_send(tick, pay, ns, fmt, (uint16_t)(flags | 2), gaps);
        post = 0;
        prev_sent = 1;
    } else {
        prev_sent = 0;
        atomic_fetch_add(&us_sq_idle, 1);
    }
    memcpy(prev, pay, ns * bps);
    prev_tick = tick;
    prev_ns = ns;
    have_prev = 1;
}

/* one FPGA block (512 words, aligned copy) */
static void us_block(const uint64_t *b)
{
    static int have_last;
    static uint16_t last_seq;
    static uint32_t last_gaps, last_ns;
    static uint64_t last_tick;
    int fmt = ((b[0] >> 32) & 0xFF) == 1 ? 8 : 16;
    uint16_t sq = (uint16_t)(b[0] >> 48);
    uint64_t tick = b[1];
    uint32_t gaps = (uint32_t)b[2];
    uint16_t flags = 0;
    if (have_last && sq != (uint16_t)(last_seq + 1)) {
        atomic_fetch_add(&us_lost, (uint16_t)(sq - last_seq - 1));
        flags |= 1;
    }
    /* continuity from the block ticks (the core's per-sample gap counter is not reliable: it
     * counts every sample on the board, 11/11) */
    uint32_t ns_blk = fmt == 8 ? (US_BLK - US_HDR) * 4 : (US_BLK - US_HDR) * 2;
    if (have_last && sq == (uint16_t)(last_seq + 1) && tick != last_tick + (uint64_t)US_DECIM * last_ns) {
        atomic_fetch_add(&us_tick_jumps, 1);
        flags |= 1;
    }
    have_last = 1;
    last_seq = sq;
    last_tick = tick;
    last_ns = ns_blk;
    (void)last_gaps;
    atomic_fetch_add(&us_blocks, 1);
    uint32_t ns = fmt == 8 ? (US_BLK - US_HDR) * 4 : (US_BLK - US_HDR) * 2;
    const uint8_t *pay = (const uint8_t *)(b + US_HDR);
    size_t bps = fmt == 8 ? 2 : 4;
    if (!us.gate) {
        us_send(tick, pay, ns, fmt, flags, gaps);
        return;
    }
    if (us.gate == 2) {
        us_squelch(tick, pay, ns, fmt, flags, gaps);
        return;
    }
    /* gated: the parts of [tick, tick + 4 ns) inside the windows */
    uint64_t end = tick + (uint64_t)US_DECIM * ns;
    unsigned r = atomic_load(&us_win_r), w = atomic_load(&us_win_w);
    while (r != w && us_win[r % US_NWIN].b <= tick)       /* windows already past */
        r++;
    atomic_store(&us_win_r, r);
    int sent = 0;
    for (unsigned i = r; i != w && us_win[i % US_NWIN].a < end; i++) {
        uint64_t a = us_win[i % US_NWIN].a > tick ? us_win[i % US_NWIN].a : tick;
        uint64_t z = us_win[i % US_NWIN].b < end ? us_win[i % US_NWIN].b : end;
        if (z <= a)
            continue;
        uint32_t k0 = (uint32_t)((a - tick) / US_DECIM), k1 = (uint32_t)((z - tick + US_DECIM - 1) / US_DECIM);
        us_send(tick + (uint64_t)US_DECIM * k0, pay + k0 * bps, k1 - k0, fmt, (uint16_t)(flags | 2), gaps);
        flags = 0;
        sent = 1;
    }
    if (!sent)
        atomic_fetch_add(&us_gated_out, 1);
}

/* RX DMA driven by this daemon, not by the kernel: with an IIO RX buffer and the IIO TX buffer of
 * the downstream both running, the kernel stopped submitting transfers to both DMAs within a
 * second (the hardware idle, all transfers done, 11/11). The RX axi_dmac is programmed here,
 * the two ring halves in turn, interrupts masked, into the memory reserved for Maia's recordings (unused by this
 * image), and the reader follows its current write address (debug register). Nothing must open
 * the cf-ad9361-lpc IIO buffer meanwhile (iiod clients). */
#define US_RING_PHYS 0x06000000u           /* reserved-memory maia_sdr_recording (256 MB) */
#define US_RING_SIZE (8u << 20)            /* 8 MB = ~400 ms of 8-bit samples */
enum { D_IRQ_MASK = 0x080, D_CTRL = 0x400, D_SUBMIT = 0x408, D_FLAGS = 0x40c, D_DEST = 0x410, D_XLEN = 0x418,
       D_CUR_DEST = 0x434 };
static int us_mfd = -1, us_recfd = -1;
static volatile uint32_t *us_dmac;
static const volatile uint64_t *us_ring;
static _Atomic unsigned long us_overrun;

static void us_parse(const volatile uint64_t *p, size_t n)
{
    static uint64_t blk[US_BLK];
    static int have;                                       /* words of the current block in blk[] */
    size_t i = 0;
    while (i < n) {
        if (have == 0) {                                   /* looking for a header */
            uint64_t h = p[i];
            if ((uint32_t)h != US_MAGIC || ((h >> 40) & 0xFF) != US_DECIM || ((h >> 32) & 0xFF) == 0 ||
                ((h >> 32) & 0xFF) > 2) {
                atomic_fetch_add(&us_resync, 1);
                i++;
                continue;
            }
        }
        size_t room = (size_t)(US_BLK - have), k = room < n - i ? room : n - i;
        memcpy(blk + have, (const void *)(p + i), k * 8);  /* uncached ring -> cached copy */
        have += (int)k;
        i += k;
        if (have == US_BLK) {
            us_block(blk);
            have = 0;
        }
    }
}

static int us_dma_start(void)
{
    us_dmac = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, us_mfd, 0x7C400000u);
    us_ring = mmap(NULL, US_RING_SIZE, PROT_READ, MAP_SHARED, us_mfd, US_RING_PHYS);
    if (us_dmac == MAP_FAILED || us_ring == MAP_FAILED) {
        fprintf(stderr, "upstream: cannot map the RX DMA / ring: %s\n", strerror(errno));
        return -1;
    }
    us_dmac[D_CTRL / 4] = 0;                               /* disable: drops any kernel transfer */
    usleep(1000);
    us_dmac[D_CTRL / 4] = 1;
    us_dmac[D_IRQ_MASK / 4] = 3;                           /* no interrupt for the kernel driver */
    us_dmac[D_FLAGS / 4] = 0;
    return 0;
}

/* this DMA has no cyclic mode (CYCLIC = 0 in the design): the two halves of the ring are
 * submitted in turn, a new request each time the previous one has been taken (the DMA queues a
 * few), so the writes go round the ring without a gap */
static void us_dma_feed(void)
{
    static unsigned half;
    for (int k = 0; k < 4 && us_dmac[D_SUBMIT / 4] == 0; k++) {
        us_dmac[D_DEST / 4] = US_RING_PHYS + (half & 1) * (US_RING_SIZE / 2);
        us_dmac[D_XLEN / 4] = US_RING_SIZE / 2 - 1;
        us_dmac[D_SUBMIT / 4] = 1;
        half++;
    }
}

static void us_dma_stop(void)
{
    if (us_dmac && us_dmac != MAP_FAILED)
        us_dmac[D_CTRL / 4] = 0;
}

static void *us_thread(void *arg)
{
    (void)arg;
    /* NOT real-time: sending ~21 MB/s needs the kernel's network softirq work (ksoftirqd, a normal
     * thread), which a real-time sender starves (half the rate, 11/11). */
    if (setpriority(PRIO_PROCESS, 0, -5) != 0) { }
    us_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int snd = 4 << 20;
    setsockopt(us_fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
    if (us_dma_start() < 0)
        return NULL;
    us_recfd = open("/dev/maia-sdr-recording", O_RDONLY);
    if (us_recfd < 0)
        fprintf(stderr, "upstream: /dev/maia-sdr-recording: %s (cached reads of the ring)\n", strerror(errno));
    uint32_t rd_off = 0;
    int synced = 0;
    while (!stop) {
        us_dma_feed();
        usleep(2000);
        uint32_t cur = us_dmac[D_CUR_DEST / 4];
        if (cur < US_RING_PHYS || cur >= US_RING_PHYS + US_RING_SIZE)
            continue;
        /* stay one block behind the address being written (bursts in flight) */
        uint32_t w = (cur - US_RING_PHYS + US_RING_SIZE - US_BLK * 8) % US_RING_SIZE & ~7u;
        if (!synced) {                                     /* start from the current position */
            rd_off = w;
            synced = 1;
            continue;
        }
        uint32_t avail = (w - rd_off + US_RING_SIZE) % US_RING_SIZE;
        if (avail > US_RING_SIZE / 2) {                    /* reader too late: the DMA went round */
            atomic_fetch_add(&us_overrun, 1);
            rd_off = w;
            continue;
        }
        while (avail) {
            uint32_t k = rd_off + avail > US_RING_SIZE ? US_RING_SIZE - rd_off : avail;
            if (us_recfd >= 0) {
                /* through the Maia driver: each mmap invalidates L1 and L2 over the range, so the
                 * CPU never reads a stale cache line of an earlier lap */
                uint32_t a = rd_off & ~4095u, z = (rd_off + k + 4095u) & ~4095u;
                const volatile uint64_t *m = mmap(NULL, z - a, PROT_READ, MAP_SHARED, us_recfd, a);
                if (m == MAP_FAILED) {
                    fprintf(stderr, "upstream: maia-sdr-recording mmap: %s (cached reads from now on)\n",
                            strerror(errno));
                    close(us_recfd);
                    us_recfd = -1;
                    continue;
                }
                us_parse(m + (rd_off - a) / 8, k / 8);
                munmap((void *)m, z - a);
            } else {
                us_parse(us_ring + rd_off / 8, k / 8);
            }
            rd_off = (rd_off + k) % US_RING_SIZE;
            avail -= k;
        }
    }
    us_dma_stop();
    return NULL;
}

static int us_json(char *o, size_t n)
{
    uint32_t lo = us_present ? urd(U_PWR) : 0, hi = us_present ? urd(U_PWR + 4) : 0;
    double pw = ((double)hi * 4294967296.0 + lo) / (us.fmt == 8 ? 2036.0 : 1018.0);
    double dbfs = 10 * log10(pw / (16383.0 * 16383.0) + 1e-20);
    char peer[32] = "";
    uint32_t ip = atomic_load(&us_peer);
    if (ip)
        inet_ntop(AF_INET, &ip, peer, sizeof peer);
    return snprintf(o, n,
        "\"us\":{\"present\":%d,\"enable\":%d,\"freq_hz\":%lld,\"lo_hz\":%lld,\"rxgain_db\":%.1f,\"level_db\":%.1f,"
        "\"fmt\":%d,\"gate\":%d,\"port\":%d,\"dst\":\"%s\",\"peer\":\"%s\",\"sample_rate\":%.0f,"
        "\"fpga\":{\"blocks\":%u,\"gaps\":%u,\"power_dbfs\":%.1f},"
        "\"blocks\":%lu,\"lost\":%lu,\"tick_jumps\":%lu,\"resync_words\":%lu,\"dgrams\":%lu,\"bytes\":%lu,\"no_dest\":%lu,"
        "\"windows\":%lu,\"windows_dropped\":%lu,\"blocks_gated_out\":%lu,\"ring_overruns\":%lu,"
        "\"squelch\":{\"db\":%.1f,\"floor_dbfs\":%.1f,\"last_dbfs\":%.1f,\"hot_blocks\":%lu,\"idle_blocks\":%lu}}",
        us_present, us.enable, us.freq, us_lo_rd, us.rxgain, us.level, us.fmt, us.gate, us.port, us.dst, peer,
        FS / US_DECIM, us_present ? urd(U_BLOCKS) : 0, us_present ? urd(U_GAPS) : 0, dbfs,
        us_blocks, us_lost, us_tick_jumps, us_resync, us_dgrams, us_bytes, us_nodst, us_win_n, us_win_drop, us_gated_out, us_overrun,
        us.squelch, 10 * log10((us_floor > 0 ? us_floor : 1e-3) / (us.fmt == 8 ? 16129.0 : 16383.0)),
        10 * log10((us_pw_last > 0 ? us_pw_last : 1e-3) / (us.fmt == 8 ? 16129.0 : 16383.0)), us_sq_sent, us_sq_idle);
}

/* HTTP /set: us_enable us_freq us_lo us_rxgain us_level us_fmt us_gate us_port us_dst */
static int us_set(const char *q)
{
    char v[64];
    int any = 0;
    us_req = us;
    if (qparam(q, "us_freq", v, sizeof v)) { us_req.freq = (long long)atof(v); us_change |= 3; any = 1; }
    if (qparam(q, "us_lo", v, sizeof v)) { us_req.lo = (long long)atof(v); us_change |= 3; any = 1; }
    if (qparam(q, "us_rxgain", v, sizeof v)) { us_req.rxgain = atof(v); us_change |= 1; any = 1; }
    if (qparam(q, "us_level", v, sizeof v)) { us_req.level = atof(v); us_change |= 2; any = 1; }
    if (qparam(q, "us_fmt", v, sizeof v)) { us_req.fmt = atoi(v) == 16 ? 16 : 8; us_change |= 2; any = 1; }
    if (qparam(q, "us_gate", v, sizeof v)) { us_req.gate = atoi(v) == 2 ? 2 : atoi(v) ? 1 : 0; us_change |= 4; any = 1; }
    if (qparam(q, "us_squelch", v, sizeof v)) { us_req.squelch = atof(v); us_change |= 4; any = 1; }
    if (qparam(q, "us_port", v, sizeof v)) { us_req.port = atoi(v); us_change |= 4; any = 1; }
    if (qparam(q, "us_dst", v, sizeof v)) { snprintf(us_req.dst, sizeof us_req.dst, "%s", v); us_change |= 4; any = 1; }
    if (qparam(q, "us_enable", v, sizeof v)) { us_req.enable = atoi(v) ? 1 : 0; us_change |= 4; any = 1; }
    return any;
}

/* monitor thread: apply a /set (us_change), check the RX LO every second */
static void us_apply(void)
{
    if (!us_change)
        return;
    pthread_mutex_lock(&api_lock);
    int ch = us_change;
    us = us_req;
    us_change = 0;
    pthread_mutex_unlock(&api_lock);
    if (ch & 1)
        if (us_radio() < 0)
            g_set_err = 1;
    if (ch & 2)
        us_core_regs();
    us_gpio(us.enable);
}

static void us_check(void)
{
    long long lo = 0;
    if (iio_channel_attr_read_longlong(us_rxlo, "frequency", &lo) == 0 && llabs(lo - us_lo_rd) > 1000) {
        fprintf(stderr, "warning: RX LO changed by someone else (%lld), restored\n", lo);
        us_radio();
    }
}

static void us_conf_line(const char *line)
{
    if (!strncmp(line, "US_ENABLE=", 10)) us.enable = atoi(line + 10) ? 1 : 0;
    else if (!strncmp(line, "US_FREQ=", 8)) us.freq = atoll(line + 8);
    else if (!strncmp(line, "US_LO=", 6)) us.lo = atoll(line + 6);
    else if (!strncmp(line, "US_RXGAIN=", 10)) us.rxgain = atof(line + 10);
    else if (!strncmp(line, "US_LEVEL=", 9)) us.level = atof(line + 9);
    else if (!strncmp(line, "US_FMT=", 7)) us.fmt = atoi(line + 7) == 16 ? 16 : 8;
    else if (!strncmp(line, "US_PORT=", 8)) us.port = atoi(line + 8);
    else if (!strncmp(line, "US_GATE=", 8)) us.gate = atoi(line + 8) == 2 ? 2 : atoi(line + 8) ? 1 : 0;
    else if (!strncmp(line, "US_SQUELCH=", 11)) us.squelch = atof(line + 11);
    else if (!strncmp(line, "US_DST=", 7)) {
        snprintf(us.dst, sizeof us.dst, "%s", line + 7);
        us.dst[strcspn(us.dst, "\r\n \t")] = 0;
    }
}

/* main: after the TX setup */
static void us_start(int mfd, struct iio_context *ctx, struct iio_device *phy)
{
    us_mfd = mfd;
    us_present = us_probe(mfd);
    if (!us_present) {
        fprintf(stderr, "upstream: no edgephy_us core in this bitstream (downstream only)\n");
        return;
    }
    us_rxv = iio_device_find_channel(phy, "voltage0", false);
    us_rxlo = iio_device_find_channel(phy, "altvoltage0", true);
    struct iio_device *rx = iio_context_find_device(ctx, "cf-ad9361-lpc");
    if (!us_rxv || !us_rxlo || !rx) {
        fprintf(stderr, "upstream: RX IIO devices not found\n");
        us_present = 0;
        return;
    }
    us_radio();
    us_core_regs();
    if (!(urd(U_CTRL) & 0x80))
        uwr(U_CTRL, 0x81);                                 /* ap_start + auto_restart */
    us_gpio(us.enable);
    fprintf(stderr, "upstream: channel %.3f MHz, RX LO %.3f MHz, gain %.1f dB, level %+.1f dB, %d bits, %s, "
                    "UDP port %d -> %s\n", us.freq / 1e6, us_lo_rd / 1e6, us.rxgain, us.level, us.fmt,
            us.gate == 2 ? "squelch (bursts only)" : us.gate ? "gated (EPHG windows)" : "continuous", us.port, us.dst[0] ? us.dst : "the control client");
    static pthread_t th;
    if (getenv("EDGEPHY_NO_US_THREAD")) {                  /* debug: core on, RX DMA left to others */
        fprintf(stderr, "upstream: EDGEPHY_NO_US_THREAD set, RX DMA not read by this daemon\n");
        return;
    }
    pthread_create(&th, NULL, us_thread, NULL);
}

static void us_stop(void)
{
    if (!us_present)
        return;
    us_gpio(0);
    us_dma_stop();
}
