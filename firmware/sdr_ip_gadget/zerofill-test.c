#define _GNU_SOURCE
/* Essai hors carte du mode zéro (SDR_IP_GADGET_ZEROFILL) avec iio simulé.
 *   test <mode 0|1|2>              : blocs fabriqués exactement comme le pilote Soapy (dernier datagramme trop long),
 *                                    pertes et inversions injectées ; vérifie le contenu de chaque bloc.
 *   test <mode> <capture.pcap> [pertes_pour_mille] [blocs.bin]
 *                                  : rejoue une vraie capture (tcpdump sur la VM vers la carte, srsenb 25 PRB 8 bits),
 *                                    en jetant au hasard des datagrammes si demandé ; écrit les blocs envoyés au DMA
 *                                    (à comparer entre le chemin d'origine, mode 0, et le mode zéro).
 * Compilation (PC x86, pas besoin de libiio) :
 *   git clone https://github.com/pgreenland/pluto-sdr-ip-gadget.git ip-gadget && cd ip-gadget && git checkout 9b3864d
 *   patch -p1 < ../sdr_ip_gadget-perf.patch && patch -p1 < ../sdr_ip_gadget-zerofill.patch && cd ..
 *   mkdir -p inc && cp zerofill-test-iio.h inc/iio.h && mkdir -p test && cp zerofill-test.c test/test.c
 *   gcc -O1 -Iinc -Iip-gadget -o zftest test/test.c ip-gadget/utils.c ip-gadget/epoll_loop.c -lpthread
 * Résultats du 2026-11-30 : voir README.md (mode zéro). */
#include <stdio.h>
#include <arpa/inet.h>
#include <fcntl.h>
#undef _GNU_SOURCE
#include "../ip-gadget/thread_write.c"

#define BS (5760 + 4)       /* échantillons de 16 bits par tampon iio, en-tête compris (8 bits CS8, 25 PRB) */
static uint8_t bufs[4][BS * 2];
static int cur = 0, pushed = 0;
static uint8_t out[4096][BS * 2];
struct iio_context *iio_create_local_context(void){return 0;}
struct iio_device *iio_context_find_device(const struct iio_context *c, const char *n){return 0;}
unsigned int iio_device_get_channels_count(const struct iio_device *d){return 0;}
struct iio_channel *iio_device_get_channel(const struct iio_device *d, unsigned int i){return 0;}
void iio_channel_disable(struct iio_channel *c){} void iio_channel_enable(struct iio_channel *c){}
const char *iio_channel_get_id(const struct iio_channel *c){return "";} bool iio_channel_is_scan_element(const struct iio_channel *c){return 0;}
struct iio_buffer *iio_device_create_buffer(const struct iio_device *d, size_t n, bool c){return 0;}
ssize_t iio_buffer_step(const struct iio_buffer *b){return 2;} void iio_buffer_destroy(struct iio_buffer *b){}
void iio_context_destroy(struct iio_context *c){}
void *iio_buffer_start(const struct iio_buffer *b){return bufs[cur];}
ssize_t iio_buffer_push(struct iio_buffer *b)
{
	if (pushed < 4096) memcpy(out[pushed], bufs[cur], BS * 2);
	pushed++;
	cur = (cur + 1) & 3;
	memset(bufs[cur], 0xEE, BS * 2);   /* contenu périmé du bloc mmap suivant */
	return BS * 2;
}
bool debug = false;

static int mode, sv[2];
static state_t s;
static THREAD_WRITE_Args_t a;
static int run(void) { return mode ? handle_socket_zf(&s) : handle_socket(&s); }

int main(int argc, char **argv)
{
	mode = atoi(argv[1]);
	socketpair(AF_UNIX, SOCK_DGRAM, 0, sv);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	int big = 4 << 20;
	setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
	setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
	memset(&a, 0, sizeof a); a.input_fd = sv[1]; a.timestamping_enabled = true; a.iio_buffer_size = BS;
	memset(&s, 0, sizeof s); s.thread_args = &a; s.sample_size = 2; s.iio_buffer_size = BS * 2;
	s.buffer_size_samples = BS - 4; s.zf_mode = mode;
	for (int i = 0; i < 4; i++) memset(bufs[i], 0xEE, BS * 2);

	if (argc > 2) {
		/* capture pcap (Ethernet, IPv4, UDP) */
		FILE *f = fopen(argv[2], "rb");
		if (!f) { perror(argv[2]); return 1; }
		uint8_t gh[24], rh[16];
		static uint8_t pkt[70000];
		if (fread(gh, 1, 24, f) != 24) return 1;
		long n = 0;
		while (fread(rh, 1, 16, f) == 16) {
			uint32_t incl; memcpy(&incl, rh + 8, 4);
			if (incl > sizeof pkt || fread(pkt, 1, incl, f) != incl) break;
			if (incl < 42 || pkt[12] != 0x08 || pkt[13] != 0x00 || pkt[23] != 17) continue;
			size_t ihl = (size_t)(pkt[14] & 15) * 4, u = 14 + ihl;
			uint16_t ulen = (uint16_t)((pkt[u + 4] << 8) | pkt[u + 5]);
			if (u + ulen > incl) continue;   /* datagramme tronqué par la capture (snaplen) */
			send(sv[0], pkt + u + 8, ulen - 8, 0);
			if (++n % 32 == 0) run();
		}
		run();
		printf("mode %d : %ld datagrammes rejoués, %d blocs envoyés au DMA\n", mode, n, pushed);
		for (int p = 0; p < pushed && p < 4096; p++) {
			uint32_t hsh = 2166136261u;
			for (int j = 8; j < BS * 2; j++) hsh = (hsh ^ out[p][j]) * 16777619u;
			printf("  ts %llu  %08x\n", (unsigned long long)*(uint64_t *)out[p], hsh);
		}
		printf("  stats : complets %llu, complétés %llu (%llu datagrammes), mis à zéro %llu, périmés %llu, invalides %llu\n",
			s.zf_complete, s.zf_filled_blocks, s.zf_filled_dgrams, s.zf_zero_blocks, s.zf_stale, s.zf_bad);
		return 0;
	}

	/* Blocs fabriqués comme PlutoSDR_TXStreamerIPGadget.cpp (thread_func) */
	const size_t pay = 1472 - sizeof(data_ip_hdr_t), data = (BS - 4) * 2;
	const int cnt = (int)((data + pay - 1) / pay);
	static uint8_t blk[(BS - 4) * 2 + 64];
	/* 0 : ok ; 1 : datagramme 3 perdu ; 2 : dernier perdu ; 3 : datagramme 0 perdu ; 4 : 5 et 6 inversés ;
	   5 : le dernier arrive en premier ; 6 : ok */
	for (int b = 0; b < 7; b++) {
		for (size_t j = 0; j < sizeof blk; j++) blk[j] = (uint8_t)(b * 16 + 1 + (j < data ? j / pay : 15));
		int order[64]; for (int i = 0; i < cnt; i++) order[i] = i;
		if (b == 4) { order[5] = 6; order[6] = 5; }
		if (b == 5) { for (int i = 0; i < cnt; i++) order[i] = (i + cnt - 1) % cnt; }
		for (int k = 0; k < cnt; k++) {
			int i = order[k];
			if ((b == 1 && i == 3) || (b == 2 && i == cnt - 1) || (b == 3 && i == 0)) continue;
			uint8_t pkt[2048]; data_ip_hdr_t *h = (data_ip_hdr_t *)pkt;
			memset(h, 0, sizeof *h); h->magic = SDR_IP_GADGET_MAGIC; h->seqno = 1000000 + (uint64_t)b * (BS - 4);
			h->block_index = (uint8_t)i; h->block_count = (uint8_t)cnt;
			/* comme Soapy : le dernier datagramme porte sizeof(data_ip_hdr_t) octets de plus (lus après le tampon) */
			size_t len = (i + 1 < cnt) ? pay : sizeof(data_ip_hdr_t) + (data % pay);
			memcpy(pkt + sizeof *h, blk + (size_t)i * pay, len);
			send(sv[0], pkt, sizeof *h + len, 0);
		}
		run();
	}
	run();
	printf("mode %d : %d datagrammes par bloc, %d blocs envoyés au DMA\n", mode, cnt, pushed);
	for (int p = 0; p < pushed; p++) {
		uint64_t ts = *(uint64_t *)out[p]; int b = (int)((ts - 1000000) / (BS - 4));
		printf("  bloc %d :", b);
		for (int i = 0; i < cnt; i++) {
			size_t off = 8 + (size_t)i * pay, len = (i + 1 < cnt) ? pay : data - (size_t)(cnt - 1) * pay;
			int v = out[p][off], ok = 1;
			for (size_t j = 0; j < len; j++) if (out[p][off + j] != v) ok = 0;
			printf(" %s", !ok ? "MÉLANGÉ" : v == 0 ? "0" : v == b * 16 + 1 + i ? "ok" : "FAUX");
		}
		printf("\n");
	}
	printf("  stats : complets %llu, complétés %llu (%llu datagrammes), mis à zéro %llu, périmés %llu, invalides %llu\n",
		s.zf_complete, s.zf_filled_blocks, s.zf_filled_dgrams, s.zf_zero_blocks, s.zf_stale, s.zf_bad);
	return 0;
}
