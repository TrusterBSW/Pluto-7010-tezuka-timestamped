/* edgephy_tx - board side of the EuroDOCSIS edge PHY (docs/EDGEPHY.md): receives numbered J.83-A
 * groups from the CMTS (sdr-cmts) over UDP and feeds the FPGA core edgephy_ds through the TX DMA.
 *
 * Data (UDP, default port 1100), one datagram per group (IP fragmentation on a plain 1500 MTU):
 *   u32 magic "EPH1" (0x31485045 LE) | u64 group | u32 channel mask (bit c: channel c present)
 *   | popcount(mask) x 8 x 188 bytes (the 8 TS packets of each present channel, channel order)
 *   Absent channels are sent as null packets. Group n goes on air at device tick T0 + n * G
 *   (G = samples per group: 1632 * SPS in 256-QAM, 2176 * SPS in 64-QAM, SPS = 6), T0 being the
 *   tick of the first sample after the last (re)start (epoch). A group must reach the board
 *   before the core encodes it (~LEAD_MIN groups ahead of air time); later ones are dropped
 *   (rx_late), missing ones are sent as null packets by the FPGA.
 * Control (UDP, data port + 1): request "EPHQ" + u64 nonce -> reply struct ephy_reply (LE):
 *   tick now, T0, groups encoded, epoch, sample rate, counters. Lets the CMTS fit its clock on
 *   the device ticks (round-trip midpoint) and know where the core is.
 * HTTP API (default 8080): GET /status (JSON), GET /set?freq=HZ&att=DB&qam=64|256&mask=M&scale=S
 *   &invert=0|1&save=1 (qam / invert / restart=1 restart the core: new epoch, new T0).
 *
 * edgephy_tx -f FREQ_CH1_HZ [-a ATT_DB] [-q 256] [-m MASK] [-s SCALE] [-i INVERT] [-u PORT]
 *            [-p HTTP_PORT] [-c CONF] [-v]
 *   FREQ_CH1_HZ: centre of channel 1; channel k (1..4) at FREQ + (k-1) * 8 MHz; LO = FREQ + 12 MHz. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <iio.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TS 188
#define NCH 4
/* Ethernet frames per second the board can receive (fragments of 1480 bytes; 27/11 measurement:
 * 21 300/s (4 DS 256-QAM) and 22 365/s (6 DS 64-QAM) held, 25 560/s (5 DS 256-QAM) did not) */
#define MAX_FRAMES_PER_S 23000
#ifndef RX_NCH
#define RX_NCH NCH                         /* channels accepted on UDP (6: 6-DS load test, 4 go to the core) */
#endif
#define GRP_BYTES (8 * TS)                 /* one channel's group */
#define FRAME_WORDS (4 + 8 * TS)           /* header + one word per byte position */
#define RING 512                           /* groups (~120 ms in 256-QAM) */
#define LEAD_MIN 8                         /* a missing group is skipped when the core is this close */
#define SPS 6
#define SYMRATE 6.952e6
#define FS (SPS * SYMRATE)                 /* 41.712 MS/s */
#define DAC_GPIO_BASE 0x79024000u
#define GPIO_IN 0xB8
#define GPIO_OUT 0xBC
#define CORE_BASE 0x7C460000u              /* edgephy_ds AXI-Lite (maia-sdr UIO window) */
#define MAGIC_FRAME 0x45504859u            /* "EPHY", FPGA frame header */
#define MAGIC_DATA 0x31485045u             /* "EPH1", UDP datagram */
#define MAGIC_QUERY 0x51485045u            /* "EPHQ" */
#define MAGIC_REPLY 0x52485045u            /* "EPHR" */
#define EP_GS 22

/* edgephy_ds registers (HLS driver xedgephy_ds_hw.h) */
enum { R_CTRL = 0x00, R_EPOCH = 0x10, R_QAM = 0x18, R_MASK = 0x20, R_INV = 0x28, R_GAIN = 0x30,
       R_STEP0 = 0x38, R_GROUPS = 0x58, R_NULLS = 0x70, R_LATE = 0x80, R_EARLY = 0x90,
       R_RESYNC = 0xA0, R_SYNCERR = 0xB0 };

static volatile int stop;
static volatile uint32_t *dacregs, *core;
static pthread_mutex_t gpio_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t rd(int off) { return core[off / 4]; }
static uint32_t rd_core(int off) { return core[off / 4]; }
static inline void wr(int off, uint32_t v) { core[off / 4] = v; }

/* ---------------------------------------------------------------- settings */
static pthread_mutex_t api_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    long long freq;              /* channel 1 centre */
    double att, scale;
    int qam, invert;
    unsigned mask;
} cfg = { 0, 30, 0.3, 256, 1, 0xF }, req;
static int g_change;             /* bit 0 freq, 1 att, 2 core registers, 3 restart */
static int g_set_err;
static const char *g_conf = "/boot/edgephy.conf";
static struct timespec g_t_start;

/* ---------------------------------------------------------------- group ring */
typedef struct {
    _Atomic long long g;         /* group held, -1 = empty */
    uint32_t w[FRAME_WORDS];
} slot_t;
static slot_t *ring;
static _Atomic long long g_push;  /* next group the feeder pushes */
static _Atomic unsigned long rx_ok, rx_late, rx_early, rx_bad, skipped, pushed;
/* arrival margin (group number - group being encoded) histogram: <0, 0-7, 8-15, 16-31, 32-63,
 * 64-127, 128-255, >= 256 groups (one group = 234.75 us in 256-QAM, 313 us in 64-QAM) */
#define NHIST 8
static _Atomic unsigned long margin_hist[NHIST];
static _Atomic unsigned epoch;
static _Atomic unsigned long push_timeouts, tx_rebuilds, core_unsticks;   /* TX DMA: 1 s without a block back; buffer recreated; core freed */
static _Atomic unsigned long long t0_tick;
static _Atomic int started;

static void on_sig(int s) { (void)s; stop = 1; }

/* Both cores are busy with 4 channels downstream and the upstream (the network softirq alone takes
 * ~60 % of core 0, where every interrupt lands): the DMA completions, handled on core 0 too,
 * waited seconds and the TX DMA ran dry ("push: Connection timed out", 11/11). The two DMA
 * interrupts go to core 1, and ksoftirqd (deferred softirqs) above our real-time threads. */
static void tune_irqs(void)
{
    FILE *f = fopen("/proc/interrupts", "r");
    char line[256];
    while (f && fgets(line, sizeof line, f)) {
        int irq;
        if (sscanf(line, " %d:", &irq) == 1 && (strstr(line, "7c400000.dma") || strstr(line, "7c420000.dma"))) {
            char p[64];
            snprintf(p, sizeof p, "/proc/irq/%d/smp_affinity", irq);
            FILE *a = fopen(p, "w");
            if (a) {
                fputs("2\n", a);
                fclose(a);
            }
        }
    }
    if (f)
        fclose(f);
    for (int cpu = 0; cpu < 2; cpu++) {
        char cmd[96];
        snprintf(cmd, sizeof cmd, "chrt -f -p 40 $(pgrep -x ksoftirqd/%d) >/dev/null 2>&1", cpu);
        if (system(cmd) != 0) { }
    }
}

/* the two axi_dmac register files (RX 0x7C400000, TX 0x7C420000) and the cores, to the log:
 * diagnostics of a DMA stall (11/11) */
static volatile uint32_t *dma_rx, *dma_tx;
static uint32_t rd_core(int off);
static void dma_dump(const char *why)
{
    static const int offs[] = { 0x084, 0x088, 0x400, 0x404, 0x408, 0x40c, 0x418, 0x428, 0x42c, 0x434, 0x438,
                                0x43c, 0x440, 0x444 };
    for (int k = 0; k < 3; k++) {
        char line[512];
        int n = snprintf(line, sizeof line, "%s (%d): groups %u nulls %u late %u gpio 0x%08x |", why, k,
                         rd_core(0x58), rd_core(0x70), rd_core(0x80), dacregs[0xBC / 4]);
        for (int d = 0; d < 2; d++) {
            volatile uint32_t *r = d ? dma_rx : dma_tx;
            n += snprintf(line + n, sizeof line - n, " %s", d ? "RX" : "TX");
            for (unsigned i = 0; r && i < sizeof offs / sizeof offs[0]; i++)
                n += snprintf(line + n, sizeof line - n, " %03x=%x", offs[i], r[offs[i] / 4]);
        }
        fprintf(stderr, "%s\n", line);
        usleep(100000);
    }
}

static long long groups_now(void)
{
    uint32_t lo, hi, lo2;
    do {
        hi = rd(R_GROUPS + 4);
        lo = rd(R_GROUPS);
        lo2 = rd(R_GROUPS + 4);
    } while (hi != lo2);
    return ((long long)hi << 32) | lo;
}

static uint32_t status(int sel)
{
    uint32_t v = dacregs[GPIO_OUT / 4];
    dacregs[GPIO_OUT / 4] = (v & ~0x3Cu) | (uint32_t)sel << 2;
    usleep(5);
    return dacregs[GPIO_IN / 4];
}

static unsigned long long tick_now(void)
{
    pthread_mutex_lock(&gpio_lock);
    status(0);
    uint32_t v = dacregs[GPIO_OUT / 4];
    dacregs[GPIO_OUT / 4] = (v & ~0x3Cu) | 3u << 2;     /* sel 0 -> 3: snapshot */
    usleep(2);
    uint32_t lo = dacregs[GPIO_IN / 4];
    uint32_t hi = status(4);
    pthread_mutex_unlock(&gpio_lock);
    return ((unsigned long long)hi << 32) | lo;
}

static uint32_t status_locked(int sel)
{
    pthread_mutex_lock(&gpio_lock);
    uint32_t v = status(sel);
    pthread_mutex_unlock(&gpio_lock);
    return v;
}

static int sym_per_group(int qam) { return qam == 256 ? 1632 : 2176; }

/* ---------------------------------------------------------------- UDP data */
/* 8 null packets, for the channels absent from a datagram */
static uint8_t null_group[GRP_BYTES];
static void null_group_init(void)
{
    memset(null_group, 0xFF, sizeof null_group);
    for (int i = 0; i < 8; i++) {
        null_group[i * TS] = 0x47;
        null_group[i * TS + 1] = 0x1F;
        null_group[i * TS + 2] = 0xFF;
        null_group[i * TS + 3] = 0x10;
    }
}

/* 4 x 4 byte transpose, 4 positions per step: w[k + j] = ch0[k + j] | ch1[k + j] << 8 | ... */
static void transpose4(uint32_t *w, const uint8_t *const ch[NCH])
{
    for (int k = 0; k < GRP_BYTES; k += 4) {
        uint32_t a, b, c, d;
        memcpy(&a, ch[0] + k, 4);
        memcpy(&b, ch[1] + k, 4);
        memcpy(&c, ch[2] + k, 4);
        memcpy(&d, ch[3] + k, 4);
        uint32_t t0 = (a & 0x00FF00FFu) | ((b & 0x00FF00FFu) << 8);       /* a0 b0 a2 b2 */
        uint32_t t1 = ((a >> 8) & 0x00FF00FFu) | (b & 0xFF00FF00u);       /* a1 b1 a3 b3 */
        uint32_t u0 = (c & 0x00FF00FFu) | ((d & 0x00FF00FFu) << 8);       /* c0 d0 c2 d2 */
        uint32_t u1 = ((c >> 8) & 0x00FF00FFu) | (d & 0xFF00FF00u);       /* c1 d1 c3 d3 */
        w[k] = (t0 & 0xFFFFu) | (u0 << 16);
        w[k + 1] = (t1 & 0xFFFFu) | (u1 << 16);
        w[k + 2] = (t0 >> 16) | (u0 & 0xFFFF0000u);
        w[k + 3] = (t1 >> 16) | (u1 & 0xFFFF0000u);
    }
}

static void put_group(const uint8_t *b, size_t n)
{
    if (n < 16 || *(const uint32_t *)b != MAGIC_DATA) {
        atomic_fetch_add(&rx_bad, 1);
        return;
    }
    long long g;
    uint32_t mask;
    memcpy(&g, b + 4, 8);
    memcpy(&mask, b + 12, 4);
    mask &= (1u << RX_NCH) - 1;
    if (n != 16 + (size_t)__builtin_popcount(mask) * GRP_BYTES) {
        atomic_fetch_add(&rx_bad, 1);
        return;
    }
    long long m = g - groups_now(), lim = 8;
    int hb = 0;
    if (m >= 0)
        for (hb = 1; hb < NHIST - 1 && m >= lim; hb++)
            lim <<= 1;
    atomic_fetch_add(&margin_hist[hb], 1);
    long long gp = atomic_load(&g_push);
    if (g < gp) {
        atomic_fetch_add(&rx_late, 1);
        return;
    }
    if (g >= gp + RING) {
        atomic_fetch_add(&rx_early, 1);
        return;
    }
    slot_t *s = &ring[g % RING];
    atomic_store(&s->g, -1);
    s->w[0] = MAGIC_FRAME;
    s->w[1] = (uint32_t)g;
    s->w[2] = (uint32_t)(g >> 32);
    s->w[3] = 0;
    /* transpose: word k = byte k of the group, channel c in byte lane c (absent channel: null packets) */
    const uint8_t *ch[NCH];
    const uint8_t *p = b + 16;
    for (int c = 0; c < RX_NCH; c++) {
        if (c < NCH)
            ch[c] = mask >> c & 1 ? p : null_group;
        if (mask >> c & 1)
            p += GRP_BYTES;
    }
    transpose4(s->w + 4, ch);
#if RX_NCH > NCH
    /* load test: also copy the whole group, as a 6-DS daemon would into the DMA buffer
     * (EPHY_COPY=1; the 6-DS core would transpose itself) */
    static int copy_all = -1;
#ifndef EPHY_COPY_DEFAULT
#define EPHY_COPY_DEFAULT 0
#endif
    if (copy_all < 0)
        copy_all = getenv("EPHY_COPY") ? atoi(getenv("EPHY_COPY")) : EPHY_COPY_DEFAULT;
    if (copy_all) {
        static uint8_t scratch[RX_NCH * GRP_BYTES];
        memcpy(scratch, b + 16, n - 16);
        __asm__ volatile("" : : "r"(scratch) : "memory");
    }
#endif
    atomic_store(&s->g, g);
    atomic_fetch_add(&rx_ok, 1);
}

/* real-time priority for the threads on the sample clock's path (they sleep most of the time:
 * blocking receive, blocking DMA push, 100 us naps) */
static void set_rt(const char *who, int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0)
        fprintf(stderr, "(%s thread: no real-time priority)\n", who);
}

static void *udp_thread(void *arg)
{
    int port = (int)(intptr_t)arg;
    /* core 0 takes the Ethernet interrupt and the fragment reassembly: receive on core 1 */
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(1, &cs);
    if (pthread_setaffinity_np(pthread_self(), sizeof cs, &cs) != 0)
        fprintf(stderr, "(udp thread: cannot pin to cpu 1)\n");
    set_rt("udp", 10);
    int fd = socket(AF_INET, SOCK_DGRAM, 0), one = 1, rcv = 8 << 20;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        perror("bind data");
        stop = 1;
        return NULL;
    }
    struct timeval tv = { 0, 200000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    enum { NMSG = 16, DGRAM = 16 + RX_NCH * GRP_BYTES + 64 };
    static uint8_t bufs[NMSG][DGRAM];
    struct mmsghdr msgs[NMSG];
    struct iovec iov[NMSG];
    while (!stop) {
        for (int k = 0; k < NMSG; k++) {
            iov[k].iov_base = bufs[k];
            iov[k].iov_len = DGRAM;
            memset(&msgs[k].msg_hdr, 0, sizeof msgs[k].msg_hdr);
            msgs[k].msg_hdr.msg_iov = &iov[k];
            msgs[k].msg_hdr.msg_iovlen = 1;
        }
        int got = recvmmsg(fd, msgs, NMSG, MSG_WAITFORONE, NULL);
        for (int k = 0; k < got; k++)
            put_group(bufs[k], msgs[k].msg_len);
    }
    close(fd);
    return NULL;
}

/* upstream (us.c, included further down) */
#define MAGIC_GATE 0x47485045u              /* "EPHG" */
static _Atomic uint32_t us_peer;
static void us_gate_msg(const uint8_t *q, ssize_t n);

/* ---------------------------------------------------------------- UDP control */
struct ephy_reply {
    uint32_t magic, version;
    uint64_t nonce;
    uint64_t tick, t0, groups;     /* tick now (sampled during this request), T0, groups encoded */
    uint32_t epoch, started;
    uint32_t sample_rate, samples_per_group;
    uint32_t qam, mask;
    uint32_t fpga_nulls, fpga_late, fpga_early, fpga_resync, fpga_syncerr, dac_underflows;
    uint64_t rx_ok, rx_late, rx_early, rx_bad, skipped, pushed;
} __attribute__((packed));

static void *ctl_thread(void *arg)
{
    int port = (int)(intptr_t)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        perror("bind control");
        return NULL;
    }
    struct timeval tv = { 0, 200000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    /* above the receive / feeder / upstream threads: with no real-time throttling on this kernel
     * (sched_rt_runtime_us = -1) a normal thread can wait seconds under load, and the CMTS clock
     * fit needs the replies (4.5 s without one at the start of a 205 Mbit/s feed, 11/11) */
    set_rt("control", 30);
    while (!stop) {
        static uint8_t q[65536];
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(fd, q, sizeof q, 0, (struct sockaddr *)&from, &fl);
        if (n >= 8 && *(uint32_t *)q == MAGIC_GATE) {           /* upstream gating windows */
            atomic_store(&us_peer, from.sin_addr.s_addr);
            us_gate_msg(q, n);
            continue;
        }
        if (n < 12 || *(uint32_t *)q != MAGIC_QUERY)
            continue;
        atomic_store(&us_peer, from.sin_addr.s_addr);          /* upstream samples go there */
        struct ephy_reply r = { .magic = MAGIC_REPLY, .version = 1 };
        memcpy(&r.nonce, q + 4, 8);
        r.tick = tick_now();
        r.t0 = atomic_load(&t0_tick);
        r.groups = (uint64_t)groups_now();
        r.epoch = atomic_load(&epoch);
        r.started = atomic_load(&started);
        pthread_mutex_lock(&api_lock);
        r.qam = cfg.qam;
        r.mask = cfg.mask;
        pthread_mutex_unlock(&api_lock);
        r.sample_rate = (uint32_t)FS;
        r.samples_per_group = sym_per_group(r.qam) * SPS;
        r.fpga_nulls = rd(R_NULLS);
        r.fpga_late = rd(R_LATE);
        r.fpga_early = rd(R_EARLY);
        r.fpga_resync = rd(R_RESYNC);
        r.fpga_syncerr = rd(R_SYNCERR);
        r.dac_underflows = status_locked(2) & 0xFFFF;
        r.rx_ok = rx_ok;
        r.rx_late = rx_late;
        r.rx_early = rx_early;
        r.rx_bad = rx_bad;
        r.skipped = skipped;
        r.pushed = pushed;
        sendto(fd, &r, sizeof r, 0, (struct sockaddr *)&from, fl);
    }
    close(fd);
    return NULL;
}

/* ---------------------------------------------------------------- core control */
static uint32_t gain_of(double scale, int qam, unsigned mask)
{
    int n = __builtin_popcount(mask);
    double e = qam == 256 ? 170.0 : 42.0;
    double g = 32767.0 * (1 << EP_GS) * scale / (sqrt(n ? n : 1) * 65536.0 * sqrt(e));
    return g > 262143 ? 262143 : (uint32_t)lround(g);
}

static void core_regs(void)
{
    wr(R_QAM, cfg.qam == 256);
    wr(R_MASK, cfg.mask & 0xF);
    wr(R_INV, cfg.invert ? 1 : 0);
    wr(R_GAIN, gain_of(cfg.scale, cfg.qam, cfg.mask));
    for (int c = 0; c < NCH; c++) {
        double off = (c - 1.5) * 8e6;
        long long st = llround(off / FS * 4294967296.0);
        wr(R_STEP0 + 8 * c, (uint32_t)st);
    }
}

/* Restart defect (2026-11-27, ported from the 7020's cmts_tx on 2026-11-30): a daemon started again without a
 * reboot got a TX DMA that "stalls". The core reads a whole frame (header, then 8 x 188 words) with blocking
 * reads. When a daemon stops (or dies), the DMA block in flight is dropped and the core is left in the middle of
 * a frame: it waits for words that never come, its group counter stands still, and the epoch written by the next
 * daemon only applies at its next group, which never starts: no group 0, no T0, and the feeder, comparing with
 * the frozen group counter of the old run, never pushes (DMA idle, "feed stalled").
 * Cure, at start: a core that is busy (not idle) with a group counter standing still is fed zeros (no frame
 * magic: read as resync) until it finishes that group; at stop: the DMA is only cut once the core has taken
 * every frame pushed (core_drain). */
static int core_unstick(struct iio_buffer *buf)
{
    if (rd(R_CTRL) & 0x4)
        return 0;                                          /* ap_idle: nothing pending */
    long long g0 = groups_now();
    usleep(3000);                                          /* > 10 groups */
    if (groups_now() != g0)
        return 0;                                          /* running (previous daemon died between frames) */
    fprintf(stderr, "core left in the middle of a group by the previous daemon: flushing it\n");
    for (int k = 0; k < 4; k++) {
        memset(iio_buffer_start(buf), 0, FRAME_WORDS * sizeof(uint32_t));
        if (iio_buffer_push(buf) < 0)
            break;
        usleep(3000);
        if (groups_now() != g0 || (rd(R_CTRL) & 0x4))
            return 1;
    }
    fprintf(stderr, "core still stuck after the flush: TX DMA blocked, reboot the board\n");
    dma_dump("unstick");
    return -1;
}

/* TX DMA stall under full load (7020, 2026-11-27): every transfer done, but no block came back for 1 s (libiio
 * timeout). The frame was enqueued before the wait timed out (libiio 0.26 local_get_buffer), so pushing again
 * only waits again for a free block. Two more seconds; then the TX buffer is recreated (the driver's queue is
 * reset), the epoch kept. */
static ssize_t push_recover(struct iio_device *dds, struct iio_buffer **pbuf)
{
    atomic_fetch_add(&push_timeouts, 1);
    dma_dump("push timed out");
    ssize_t r = -ETIMEDOUT;
    for (int k = 0; k < 2 && !stop && r == -ETIMEDOUT; k++)
        r = iio_buffer_push(*pbuf);
    if (r >= 0) {
        fprintf(stderr, "TX DMA: block back after a timeout, going on (epoch %u)\n", atomic_load(&epoch));
        return r;
    }
    if (r != -ETIMEDOUT || stop)
        return r;
    fprintf(stderr, "TX DMA: no block back for 3 s: recreating the TX buffer (epoch %u kept)\n", atomic_load(&epoch));
    atomic_fetch_add(&tx_rebuilds, 1);
    iio_buffer_destroy(*pbuf);
    *pbuf = iio_device_create_buffer(dds, FRAME_WORDS, false);
    if (!*pbuf) {
        fprintf(stderr, "cannot recreate the TX buffer: %s\n", strerror(errno));
        return -EIO;
    }
    if (core_unstick(*pbuf) < 0)                           /* in case the core was left inside a frame */
        return -EIO;
    dma_dump("after the TX buffer rebuild");
    return 0;
}

/* before cutting the DMA: let the core take every frame already pushed (each push is a whole frame),
 * so that it is not left in the middle of one (see core_unstick) */
static void core_drain(void)
{
    long long last = atomic_load(&g_push) - 1;
    if (!atomic_load(&started) || last < 0)
        return;
    for (int k = 0; k < 400 && groups_now() <= last; k++)  /* frames are pushed <= ~30 ms ahead */
        usleep(1000);
    wr(R_CTRL, 0);                                         /* no auto-restart: ends after this group */
    for (int k = 0; k < 20 && !(rd(R_CTRL) & 0x4); k++)
        usleep(1000);
}

/* (re)start: bridge on (waits for the core's group 0), then start the core or bump its epoch;
 * T0 when the bridge reports it started */
static int core_restart(void)
{
    /* the frames still queued in the DMA first (the feeder, our caller, pushes no more meanwhile): an epoch
     * change with a frame half read left the core waiting inside a frame (7020, 11/27 22:26:29) */
    core_drain();
    atomic_store(&started, 0);
    pthread_mutex_lock(&gpio_lock);
    uint32_t g = dacregs[GPIO_OUT / 4];
    dacregs[GPIO_OUT / 4] = g & ~0x3Eu;                   /* bridge off: FIFOs flushed */
    usleep(1000);
    dacregs[GPIO_OUT / 4] = (g & ~0x3Fu) | 0x2u;          /* bridge on, waiting for group 0 */
    pthread_mutex_unlock(&gpio_lock);
    usleep(1000);
    core_regs();
    /* the core keeps its epoch register across daemon runs: always move to a new value */
    unsigned ep = atomic_load(&epoch), ep_reg = rd(R_EPOCH) & 0xFF;
    if ((ep & 0xFF) != ep_reg)
        ep = ep_reg;
    ep++;
    atomic_store(&epoch, ep);
    atomic_store(&g_push, 0);
    for (int i = 0; i < RING; i++)
        atomic_store(&ring[i].g, -1);
    wr(R_EPOCH, ep & 0xFF);
    if (!(rd(R_CTRL) & 0x80))
        wr(R_CTRL, 0x81);                                  /* ap_start + auto_restart */
    for (int k = 0; k < 500; k++) {                         /* 1024 samples + group 0: < 1 ms */
        usleep(1000);
        if (status_locked(2) >> 31) {
            uint32_t lo = status_locked(0), hi = status_locked(1);
            atomic_store(&t0_tick, ((unsigned long long)hi << 32) | lo);
            atomic_store(&started, 1);
            fprintf(stderr, "edgephy_tx: core started, epoch %u, T0 = %llu\n", ep,
                    (unsigned long long)atomic_load(&t0_tick));
            return 0;
        }
    }
    fprintf(stderr, "edgephy_tx: core did not start (bridge never saw group 0)\n");
    return -1;
}

/* ---------------------------------------------------------------- HTTP API */
/* board identity for sdr-cmts (multi-board CMTS): MAC of eth0, hw_serial of the IIO context */
static char g_board_mac[32] = "", g_board_serial[64] = "";
static void board_ident(struct iio_context *ctx)
{
    FILE *f = fopen("/sys/class/net/eth0/address", "r");
    if (f) {
        if (fgets(g_board_mac, sizeof g_board_mac, f))
            g_board_mac[strcspn(g_board_mac, "\r\n")] = 0;
        fclose(f);
    }
    const char *v = ctx ? iio_context_get_attr_value(ctx, "hw_serial") : NULL;
    if (v)
        snprintf(g_board_serial, sizeof g_board_serial, "%s", v);
    for (char *c = g_board_serial; *c; c++)
        if (*c == '"' || *c == '\\' || (unsigned char)*c < 32) *c = '_';
}

static double read_num(const char *path, double scale)
{
    FILE *f = fopen(path, "r");
    double v = 0;
    if (f) {
        if (fscanf(f, "%lf", &v) != 1)
            v = 0;
        fclose(f);
    }
    return v * scale;
}

static time_t time_now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

static int wr_attr_ll(struct iio_channel *ch, const char *a, long long v);
static int qparam(const char *q, const char *key, char *val, size_t n);
#include "us.c"

/* /set?...&save=1: rewrites the FREQ ATT QAM MASK SCALE INVERT lines of the conf file in place,
 * keeping every other line (comments, ENABLE, ports...); missing keys are appended. */
static void conf_save(void)
{
    enum { NK = 16 };
    static const char *keys[NK] = { "FREQ=", "ATT=", "QAM=", "MASK=", "SCALE=", "INVERT=", "US_ENABLE=", "US_FREQ=",
                                    "US_LO=", "US_RXGAIN=", "US_LEVEL=", "US_FMT=", "US_PORT=", "US_DST=", "US_GATE=",
                                    "US_SQUELCH=" };
    char val[NK][64], tmp[256], line[512];
    int done[NK] = { 0 };
    pthread_mutex_lock(&api_lock);
    snprintf(val[0], 64, "%lld", cfg.freq);
    snprintf(val[1], 64, "%.2f", cfg.att);
    snprintf(val[2], 64, "%d", cfg.qam);
    snprintf(val[3], 64, "%u", cfg.mask);
    snprintf(val[4], 64, "%.4f", cfg.scale);
    snprintf(val[5], 64, "%d", cfg.invert);
    snprintf(val[6], 64, "%d", us.enable);
    snprintf(val[7], 64, "%lld", us.freq);
    snprintf(val[8], 64, "%lld", us.lo);
    snprintf(val[9], 64, "%.1f", us.rxgain);
    snprintf(val[10], 64, "%.1f", us.level);
    snprintf(val[11], 64, "%d", us.fmt);
    snprintf(val[12], 64, "%d", us.port);
    snprintf(val[13], 64, "%s", us.dst);
    snprintf(val[14], 64, "%d", us.gate);
    snprintf(val[15], 64, "%.1f", us.squelch);
    int nk = us_present ? NK : 6;
    pthread_mutex_unlock(&api_lock);
    snprintf(tmp, sizeof tmp, "%s.tmp", g_conf);
    FILE *out = fopen(tmp, "w");
    if (!out)
        return;
    FILE *in = fopen(g_conf, "r");
    while (in && fgets(line, sizeof line, in)) {
        int k;
        for (k = 0; k < nk && strncmp(line, keys[k], strlen(keys[k])); k++)
            ;
        if (k < nk) {
            if (!done[k])
                fprintf(out, "%s%s\n", keys[k], val[k]);
            done[k] = 1;
        } else {
            fputs(line, out);
        }
    }
    if (in)
        fclose(in);
    for (int k = 0; k < nk; k++)
        if (!done[k])
            fprintf(out, "%s%s\n", keys[k], val[k]);
    fclose(out);
    rename(tmp, g_conf);
    if (system("sync") != 0) { }
}

static int qparam(const char *q, const char *key, char *val, size_t n)
{
    size_t kl = strlen(key);
    for (const char *p = q; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            size_t i = 0;
            p += kl + 1;
            while (*p && *p != '&' && *p != ' ' && i + 1 < n)
                val[i++] = *p++;
            val[i] = 0;
            return 1;
        }
    }
    return 0;
}

static long long g_lo_rd;

static void *http_thread(void *arg)
{
    int port = (int)(intptr_t)arg;
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 4) < 0) {
        perror("http bind");
        return NULL;
    }
    struct timeval tv = { 0, 300000 };
    setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (!stop) {
        int c = accept(ls, NULL, NULL);
        if (c < 0)
            continue;
        struct timeval ctv = { 0, 500000 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &ctv, sizeof ctv);
        char rq[2048] = "", body[8192];
        ssize_t n = recv(c, rq, sizeof rq - 1, 0);
        if (n <= 0) {
            close(c);
            continue;
        }
        rq[n] = 0;
        char path[512] = "";
        sscanf(rq, "%*s %511s", path);
        char *q = strchr(path, '?');
        if (q)
            *q++ = 0;
        int code = 200, len = 0;
        if (!strcmp(path, "/status")) {
            unsigned long long tk = tick_now();
            long long gr = groups_now();
            uint32_t unf = status_locked(2);
            pthread_mutex_lock(&api_lock);
            len = snprintf(body, sizeof body,
                "{\"uptime_s\":%ld,\"freq_ch1_hz\":%lld,\"lo_hz\":%lld,\"attenuation_db\":%.2f,\"qam\":%d,"
                "\"mask\":%u,\"scale\":%.4f,\"invert\":%d,\"sample_rate\":%.0f,\"samples_per_group\":%d,"
                "\"epoch\":%u,\"started\":%d,\"t0\":%llu,\"tick\":%llu,\"groups\":%lld,\"push_group\":%lld,"
                "\"fpga\":{\"nulls\":%u,\"late\":%u,\"early\":%u,\"resync\":%u,\"syncerr\":%u,\"dac_underflows\":%u},"
                "\"rx\":{\"ok\":%lu,\"late\":%lu,\"early\":%lu,\"bad\":%lu,\"skipped\":%lu,\"pushed\":%lu},"
                "\"rx_margin_groups\":{\"<0\":%lu,\"0-7\":%lu,\"8-15\":%lu,\"16-31\":%lu,\"32-63\":%lu,"
                "\"64-127\":%lu,\"128-255\":%lu,\">=256\":%lu},"
                "\"temp_zynq_c\":%.1f,\"temp_ad9363_c\":%.1f,"
                "\"dma\":{\"push_timeouts\":%lu,\"tx_rebuilds\":%lu,\"core_unsticks\":%lu},\"ds\":{\"slots\":%d,\"max_frames_per_s\":%d},\"board\":{\"id\":\"%s\",\"serial\":\"%s\"}}\n",
                (long)(time_now_s() - g_t_start.tv_sec), cfg.freq, g_lo_rd, cfg.att, cfg.qam, cfg.mask, cfg.scale,
                cfg.invert, FS, sym_per_group(cfg.qam) * SPS, atomic_load(&epoch), atomic_load(&started),
                (unsigned long long)atomic_load(&t0_tick), tk, gr, (long long)atomic_load(&g_push),
                rd(R_NULLS), rd(R_LATE), rd(R_EARLY), rd(R_RESYNC), rd(R_SYNCERR), unf & 0xFFFF,
                rx_ok, rx_late, rx_early, rx_bad, skipped, pushed,
                margin_hist[0], margin_hist[1], margin_hist[2], margin_hist[3], margin_hist[4], margin_hist[5],
                margin_hist[6], margin_hist[7],
                read_num("/sys/bus/iio/devices/iio:device1/in_temp0_raw", 1) * 503.975 / 4096 - 273.15,
                read_num("/sys/bus/iio/devices/iio:device0/in_temp0_input", 0.001), push_timeouts, tx_rebuilds, core_unsticks,
                NCH, MAX_FRAMES_PER_S, g_board_mac,
                g_board_serial);
            if (len > 2 && len < (int)sizeof body) {
                len -= 2;                                      /* "}\n" -> , "us":{...} } */
                len += snprintf(body + len, sizeof body - len, ",");
                len += us_json(body + len, sizeof body - len);
                len += snprintf(body + len, sizeof body - len, "}\n");
            }
            pthread_mutex_unlock(&api_lock);
        } else if (!strcmp(path, "/set")) {
            char v[64];
            int any = 0, save = 0;
            pthread_mutex_lock(&api_lock);
            req = cfg;
            if (q && qparam(q, "freq", v, sizeof v)) {
                long long f = (long long)atof(v);
                if (f >= 70000000LL && f <= 6000000000LL) { req.freq = f; g_change |= 1; any = 1; }
            }
            if (q && qparam(q, "att", v, sizeof v)) {
                double at = atof(v);
                if (at >= 0 && at <= 89.75) { req.att = at; g_change |= 2; any = 1; }
            }
            if (q && qparam(q, "mask", v, sizeof v)) {
                req.mask = (unsigned)strtoul(v, NULL, 0) & 0xF; g_change |= 4; any = 1;
            }
            if (q && qparam(q, "scale", v, sizeof v)) {
                double s = atof(v);
                if (s > 0 && s <= 1) { req.scale = s; g_change |= 4; any = 1; }
            }
            if (q && qparam(q, "qam", v, sizeof v)) {
                int m = atoi(v);
                if (m == 64 || m == 256) { req.qam = m; g_change |= 8; any = 1; }
            }
            if (q && qparam(q, "invert", v, sizeof v)) {
                req.invert = atoi(v) ? 1 : 0; g_change |= 8; any = 1;
            }
            if (q && qparam(q, "restart", v, sizeof v) && atoi(v)) { g_change |= 8; any = 1; }
            if (q && us_present && us_set(q))
                any = 1;
            if (q && qparam(q, "save", v, sizeof v) && atoi(v))
                save = 1;
            pthread_mutex_unlock(&api_lock);
            for (int k = 0; k < 100 && (g_change || us_change); k++)   /* applied by the monitor */
                usleep(20000);
            if (save)
                conf_save();
            if (g_set_err)
                any = 0;
            pthread_mutex_lock(&api_lock);
            len = snprintf(body, sizeof body, "{\"ok\":%s,\"freq_ch1_hz\":%lld,\"attenuation_db\":%.2f,\"qam\":%d,"
                           "\"mask\":%u,\"scale\":%.4f,\"invert\":%d,\"epoch\":%u,\"t0\":%llu,\"saved\":%s}\n",
                           any ? "true" : "false", cfg.freq, cfg.att, cfg.qam, cfg.mask, cfg.scale, cfg.invert,
                           atomic_load(&epoch), (unsigned long long)atomic_load(&t0_tick), save ? "true" : "false");
            pthread_mutex_unlock(&api_lock);
            if (!any)
                code = 400;
        } else {
            code = 404;
            len = snprintf(body, sizeof body, "{\"error\":\"GET /status or /set?freq=&att=&qam=&mask=&scale=&invert=&restart=1"
                           "&us_enable=&us_freq=&us_lo=&us_rxgain=&us_level=&us_fmt=8|16&us_gate=&us_port=&us_dst=&save=1\"}\n");
        }
        char hdr[256];
        int hl = snprintf(hdr, sizeof hdr, "HTTP/1.0 %d %s\r\nContent-Type: application/json\r\n"
                          "Content-Length: %d\r\nConnection: close\r\n\r\n",
                          code, code == 200 ? "OK" : code == 400 ? "Bad Request" : "Not Found", len);
        if (send(c, hdr, hl, MSG_NOSIGNAL) > 0)
            send(c, body, len, MSG_NOSIGNAL);
        close(c);
    }
    close(ls);
    return NULL;
}

/* ---------------------------------------------------------------- main */
static int wr_attr_ll(struct iio_channel *ch, const char *a, long long v)
{
    int r = iio_channel_attr_write_longlong(ch, a, v);
    if (r < 0)
        fprintf(stderr, "cannot set %s = %lld: %s\n", a, v, strerror(-r));
    return r;
}

static void conf_load(void)
{
    FILE *f = fopen(g_conf, "r");
    char line[256];
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "FREQ=", 5) && cfg.freq == 0) cfg.freq = atoll(line + 5);
        else if (!strncmp(line, "ATT=", 4)) cfg.att = atof(line + 4);
        else if (!strncmp(line, "QAM=", 4)) cfg.qam = atoi(line + 4) == 64 ? 64 : 256;
        else if (!strncmp(line, "MASK=", 5)) cfg.mask = (unsigned)strtoul(line + 5, NULL, 0) & 0xF;
        else if (!strncmp(line, "SCALE=", 6)) cfg.scale = atof(line + 6);
        else if (!strncmp(line, "INVERT=", 7)) cfg.invert = atoi(line + 7) ? 1 : 0;
        else us_conf_line(line);
    }
    fclose(f);
}

/* ---------------------------------------------------------------- radio settings and checks */
static struct {
    struct iio_device *phy;
    struct iio_channel *txv, *txlo;
    long long fs, fs_rd, lo;
    int verbose;
} rad;
static _Atomic int g_restart_req;  /* set by monitor_thread, core_restart() done by the feeder */
static _Atomic int g_unstick_req;  /* core frozen inside a frame: set by monitor_thread, core_unstick() by the feeder */

static void request_restart(void)
{
    atomic_store(&g_restart_req, 1);
    for (int k = 0; k < 400 && atomic_load(&g_restart_req) && !stop; k++)
        usleep(5000);
    for (int k = 0; k < 200 && !atomic_load(&started) && !stop; k++)  /* core_restart() running */
        usleep(5000);
}

static void *monitor_thread(void *arg)
{
    (void)arg;
    struct timespec tp, tl;
    clock_gettime(CLOCK_MONOTONIC, &tl);
    while (!stop) {
        usleep(20000);
        if (g_change) {
            pthread_mutex_lock(&api_lock);
            g_set_err = 0;
            int ch = g_change;
            if (ch & 1) {
                rad.lo = req.freq + 12000000LL;
                if (wr_attr_ll(rad.txlo, "frequency", rad.lo) < 0)
                    g_set_err = 1;
                iio_channel_attr_read_longlong(rad.txlo, "frequency", &g_lo_rd);
                cfg.freq = req.freq;
            }
            if (ch & 2) {
                if (iio_channel_attr_write_double(rad.txv, "hardwaregain", -req.att) < 0)
                    g_set_err = 1;
                cfg.att = req.att;
            }
            cfg.mask = req.mask;
            cfg.scale = req.scale;
            cfg.qam = req.qam;
            cfg.invert = req.invert;
            pthread_mutex_unlock(&api_lock);
            if (ch & 8)
                request_restart();
            else if (ch & 4)
                core_regs();                               /* taken at the next group */
            g_change = 0;
        }
        if (us_present)
            us_apply();
        {   /* core frozen inside a frame: its group counter stands still while it runs (it counts groups at the
             * sample rate, nulls when it has no frame, except when a read waits for words that never come) */
            static long long last_g = -1;
            static int frozen;
            long long gn = groups_now();
            if (!atomic_load(&started) || gn != last_g || (rd(R_CTRL) & 0x4) || atomic_load(&g_unstick_req)) {
                frozen = 0;
            } else if (++frozen == 3) {                     /* 60 ms = 255 groups in 256-QAM */
                fprintf(stderr, "core frozen at group %lld (inside a frame): flushing it\n", gn);
                dma_dump("core frozen");
                atomic_store(&g_unstick_req, 1);
                frozen = 0;
            }
            last_g = gn;
        }
        {   /* downstream stalled while frames wait (pushed not moving for 150 ms): DMA registers */
            static unsigned long last_pushed;
            static int still, dumped;
            unsigned long pu = atomic_load(&pushed);
            if (pu != last_pushed || pu == 0) {
                still = 0;
                last_pushed = pu;
            } else if (++still == 8 && dumped < 2) {
                dumped++;
                dma_dump("feed stalled");
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &tp);
        if ((tp.tv_sec - tl.tv_sec) + (tp.tv_nsec - tl.tv_nsec) * 1e-9 < 1.0)
            continue;
        tl = tp;
        char ensm[32] = "";
        if (iio_device_attr_read(rad.phy, "ensm_mode", ensm, sizeof ensm) > 0 && strncmp(ensm, "fdd", 3)) {
            fprintf(stderr, "warning: AD9363 ENSM was '%s', set back to fdd\n", ensm);
            iio_device_attr_write(rad.phy, "ensm_mode", "fdd");
            if (system("eco pause >/dev/null 2>&1") != 0) { }
        }
        long long pd = 0, f = 0;
        if (iio_channel_attr_read_longlong(rad.txlo, "powerdown", &pd) == 0 && pd) {
            fprintf(stderr, "warning: TX LO was powered down, powered up again\n");
            wr_attr_ll(rad.txlo, "powerdown", 0);
        }
        if (iio_channel_attr_read_longlong(rad.txv, "sampling_frequency", &f) == 0 && f != rad.fs_rd) {
            fprintf(stderr, "warning: sample rate changed by someone else (%lld), restored; core restarted\n", f);
            wr_attr_ll(rad.txv, "sampling_frequency", rad.fs);
            wr_attr_ll(rad.txlo, "frequency", rad.lo);
            iio_channel_attr_write_double(rad.txv, "hardwaregain", -cfg.att);
            request_restart();
        }
        if (us_present)
            us_check();
        pthread_mutex_lock(&gpio_lock);
        uint32_t gw = dacregs[GPIO_OUT / 4];
        pthread_mutex_unlock(&gpio_lock);
        if ((gw & 0x3u) != 0x2u) {
            fprintf(stderr, "warning: DAC GPIO overwritten (0x%08x), core restarted\n", gw);
            request_restart();
        }
        if (rad.verbose)
            fprintf(stderr, "groups %lld push %lld | rx ok %lu late %lu early %lu bad %lu | skipped %lu | "
                            "FPGA nulls %u late %u early %u resync %u | unf %u\n",
                    groups_now(), (long long)atomic_load(&g_push), rx_ok, rx_late, rx_early, rx_bad,
                    skipped, rd(R_NULLS), rd(R_LATE), rd(R_EARLY), rd(R_RESYNC), status_locked(2) & 0xFFFF);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int verbose = 0, opt, http_port = 8080, udp_port = 1100;
    long long freq = 0;
    double att = -1, scale = -1;
    int qam = 0, invert = -1;
    long mask = -1;
    while ((opt = getopt(argc, argv, "f:a:q:m:s:i:u:p:c:v")) != -1) {
        switch (opt) {
        case 'f': freq = (long long)atof(optarg); break;
        case 'a': att = atof(optarg); break;
        case 'q': qam = atoi(optarg); break;
        case 'm': mask = strtol(optarg, NULL, 0); break;
        case 's': scale = atof(optarg); break;
        case 'i': invert = atoi(optarg); break;
        case 'u': udp_port = atoi(optarg); break;
        case 'p': http_port = atoi(optarg); break;
        case 'c': g_conf = optarg; break;
        case 'v': verbose = 1; break;
        default: goto usage;
        }
    }
    conf_load();
    if (freq) cfg.freq = freq;
    if (att >= 0) cfg.att = att;
    if (qam == 64 || qam == 256) cfg.qam = qam;
    if (mask >= 0) cfg.mask = (unsigned)mask & 0xF;
    if (scale > 0) cfg.scale = scale;
    if (invert >= 0) cfg.invert = invert ? 1 : 0;
    if (cfg.freq <= 0) {
usage:
        fprintf(stderr, "usage: edgephy_tx -f FREQ_CH1_HZ [-a ATT_DB] [-q 64|256] [-m MASK] [-s SCALE] [-i 0|1]\n"
                        "                  [-u UDP_PORT] [-p HTTP_PORT] [-c CONF] [-v]\n");
        return 1;
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    int mfd = open("/dev/mem", O_RDWR | O_SYNC);
    if (mfd < 0) {
        perror("/dev/mem");
        return 1;
    }
    dacregs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, DAC_GPIO_BASE);
    core = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, CORE_BASE);
    dma_rx = mmap(NULL, 4096, PROT_READ, MAP_SHARED, mfd, 0x7C400000u);
    dma_tx = mmap(NULL, 4096, PROT_READ, MAP_SHARED, mfd, 0x7C420000u);
    if (dma_rx == MAP_FAILED) dma_rx = NULL;
    if (dma_tx == MAP_FAILED) dma_tx = NULL;
    if (dacregs == MAP_FAILED || core == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    uint32_t gpio_orig = dacregs[GPIO_OUT / 4];
    uint32_t magic = status_locked(5);
    if (magic != MAGIC_FRAME) {
        /* other bitstreams use this register (timestamp_every in the 4G one): put it back */
        dacregs[GPIO_OUT / 4] = gpio_orig;
        fprintf(stderr, "edgephy_tx: this bitstream is not the edge PHY one (status 5 = 0x%08x)\n", magic);
        return 1;
    }
    if (system("eco pause >/dev/null 2>&1") != 0)         /* no automatic radio sleep while we run */
        fprintf(stderr, "(eco pause failed, ignored)\n");
    tune_irqs();
    null_group_init();
    ring = calloc(RING, sizeof *ring);
    for (int i = 0; i < RING; i++)
        atomic_store(&ring[i].g, -1);

    struct iio_context *ctx = iio_create_local_context();
    struct iio_device *phy = ctx ? iio_context_find_device(ctx, "ad9361-phy") : NULL;
    struct iio_device *dds = ctx ? iio_context_find_device(ctx, "cf-ad9361-dds-core-lpc") : NULL;
    if (!phy || !dds) {
        fprintf(stderr, "IIO devices not found\n");
        return 1;
    }
    board_ident(ctx);
    struct iio_channel *txv = iio_device_find_channel(phy, "voltage0", true);
    struct iio_channel *txlo = iio_device_find_channel(phy, "altvoltage1", true);
    long long lo = cfg.freq + 12000000LL, fs = (long long)llround(FS);
    iio_channel_attr_write_double(txv, "hardwaregain", -cfg.att);
    wr_attr_ll(txv, "sampling_frequency", fs);
    wr_attr_ll(txv, "rf_bandwidth", 34000000LL);
    wr_attr_ll(txlo, "frequency", lo);
    long long fs_rd = 0;
    iio_channel_attr_read_longlong(txv, "sampling_frequency", &fs_rd);
    iio_channel_attr_read_longlong(txlo, "frequency", &g_lo_rd);
    fprintf(stderr, "edgephy_tx: channels 1-4 at %.3f..%.3f MHz (mask 0x%x), LO %.6f MHz, %lld S/s (asked %lld), "
                    "%d-QAM, attenuation %.2f dB, scale %.3f, invert %d\n",
            cfg.freq / 1e6, (cfg.freq + 24e6) / 1e6, cfg.mask, g_lo_rd / 1e6, fs_rd, fs, cfg.qam, cfg.att,
            cfg.scale, cfg.invert);
    if (fs_rd != fs)
        fprintf(stderr, "warning: sample rate %lld instead of %lld: device ticks no longer match the symbol clock\n",
                fs_rd, fs);

    struct iio_channel *c0 = iio_device_find_channel(dds, "voltage0", true);
    struct iio_channel *c1 = iio_device_find_channel(dds, "voltage1", true);
    iio_channel_enable(c0);
    iio_channel_enable(c1);
    iio_device_set_kernel_buffers_count(dds, 16);           /* <= 16 groups queued (~3.8 ms) */
    struct iio_buffer *buf = iio_device_create_buffer(dds, FRAME_WORDS, false);   /* one frame per push */
    if (!buf) {
        fprintf(stderr, "cannot create TX buffer: %s\n", strerror(errno));
        return 1;
    }
    pthread_mutex_lock(&gpio_lock);                        /* bridge on for the flush (DAC still silent) */
    dacregs[GPIO_OUT / 4] = (dacregs[GPIO_OUT / 4] & ~0x3Fu) | 0x2u;
    pthread_mutex_unlock(&gpio_lock);
    usleep(1000);
    if (core_unstick(buf) < 0)
        stop = 1;
    else if (core_restart() < 0)
        stop = 1;
    clock_gettime(CLOCK_MONOTONIC, &g_t_start);
    us_start(mfd, ctx, phy);
    pthread_t th_udp, th_ctl, th_http;
    pthread_create(&th_udp, NULL, udp_thread, (void *)(intptr_t)udp_port);
    pthread_create(&th_ctl, NULL, ctl_thread, (void *)(intptr_t)(udp_port + 1));
    if (http_port > 0)
        pthread_create(&th_http, NULL, http_thread, (void *)(intptr_t)http_port);

    rad.phy = phy;
    rad.txv = txv;
    rad.txlo = txlo;
    rad.fs = fs;
    rad.fs_rd = fs_rd;
    rad.lo = lo;
    rad.verbose = verbose;
    pthread_t th_mon;
    pthread_create(&th_mon, NULL, monitor_thread, NULL);

    mlockall(MCL_CURRENT | MCL_FUTURE);
    set_rt("feeder", 20);
    /* feeder: only pushes frames (radio settings and checks are in monitor_thread: an AD9363 SPI
     * access takes milliseconds and the DMA queue holds 3.8 ms) */
    while (!stop) {
        if (atomic_exchange(&g_unstick_req, 0)) {
            atomic_fetch_add(&core_unsticks, 1);
            if (core_unstick(buf) < 0)                     /* zeros until it finishes the group */
                break;
        }
        if (atomic_exchange(&g_restart_req, 0)) {         /* new epoch: T0 and group 0 again */
            /* a failed restart used to be ignored: the daemon ran on with started = 0 and pushed nothing more */
            for (int k = 0; k < 3 && !stop && core_restart() < 0; k++) {
                fprintf(stderr, "edgephy_tx: core restart %d failed\n", k + 1);
                if (core_unstick(buf) < 0)                 /* left inside a frame: zeros, then again */
                    break;
            }
            if (!atomic_load(&started)) {
                fprintf(stderr, "edgephy_tx: the core does not start again: exiting\n");
                break;
            }
        }
        /* next group to push: the one the core will need first (skip what it already passed,
         * give up on a missing group when the core gets within LEAD_MIN of it) */
        long long gp = atomic_load(&g_push), gc = groups_now();
        if (gp < gc) {
            atomic_fetch_add(&skipped, (unsigned long)(gc - gp));
            gp = gc;
            atomic_store(&g_push, gp);
        }
        slot_t *s = &ring[gp % RING];
        if (atomic_load(&s->g) == gp) {
            memcpy(iio_buffer_start(buf), s->w, sizeof s->w);
            atomic_store(&s->g, -1);
            atomic_store(&g_push, gp + 1);
            ssize_t r = iio_buffer_push(buf);              /* blocks while the DMA queue is full */
            if (r == -ETIMEDOUT && !stop)
                r = push_recover(dds, &buf);
            if (r < 0) {
                fprintf(stderr, "push: %s\n", strerror((int)-r));
                dma_dump("push failed");
                break;
            }
            atomic_fetch_add(&pushed, 1);
        } else if (gp < gc + LEAD_MIN) {
            atomic_fetch_add(&skipped, 1);                 /* not here in time: nulls on air */
            atomic_store(&g_push, gp + 1);
        } else {
            usleep(100);
        }
    }
    stop = 1;
    pthread_join(th_mon, NULL);
    iio_channel_attr_write_double(txv, "hardwaregain", -89.75);
    core_drain();                                          /* the core takes every frame pushed: not left inside one */
    iio_buffer_destroy(buf);
    iio_channel_attr_write_double(txv, "hardwaregain", -89.75);
    wr(R_CTRL, 0);                                         /* no auto-restart: the core stops */
    us_stop();
    pthread_mutex_lock(&gpio_lock);
    dacregs[GPIO_OUT / 4] &= ~0x3Eu;
    pthread_mutex_unlock(&gpio_lock);
    iio_context_destroy(ctx);
    if (system("eco reprise >/dev/null 2>&1") != 0) { }
    fprintf(stderr, "edgephy_tx: stopped, core off, TX attenuation 89.75 dB\n");
    return 0;
}
