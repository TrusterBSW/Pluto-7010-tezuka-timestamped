/* udpburst : envoie des rafales UDP comme le pilote Soapy (n datagrammes par période), avec un écart réglable entre
 * datagrammes d'une même rafale, pour mesurer les débordements de réception du GEM de la carte (ethtool -S eth0 :
 * rx_overruns) sans srsenb. Port de destination fermé sur la carte : les trames passent quand même par le DMA du GEM.
 *
 * Usage : udpburst <ip> <port> <octets_par_datagramme> <datagrammes_par_rafale> <periode_us> <ecart_us> <secondes>
 *   ex. 25 PRB 8 bits : udpburst <ip-carte> 9 1472 8 1000 0 10     (8 600 paquets/s environ avec srsenb)
 *       même débit étalé : udpburst <ip-carte> 9 1472 8 1000 100 10
 *       25 PRB 16 bits : udpburst <ip-carte> 9 1472 16 1000 0 10
 * Compilation : gcc -O2 -o udpburst udpburst.c */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static void add_ns(struct timespec *t, long ns)
{
	t->tv_nsec += ns;
	while (t->tv_nsec >= 1000000000L) { t->tv_nsec -= 1000000000L; t->tv_sec++; }
}

static long diff_ns(const struct timespec *a, const struct timespec *b)
{
	return (a->tv_sec - b->tv_sec) * 1000000000L + (a->tv_nsec - b->tv_nsec);
}

int main(int argc, char **argv)
{
	if (argc < 8) {
		fprintf(stderr, "usage: %s <ip> <port> <octets> <par_rafale> <periode_us> <ecart_us> <secondes>\n", argv[0]);
		return 2;
	}
	const int size = atoi(argv[3]), n = atoi(argv[4]);
	const long period = atol(argv[5]) * 1000L, gap = atol(argv[6]) * 1000L;
	const double secs = atof(argv[7]);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)atoi(argv[2]));
	inet_pton(AF_INET, argv[1], &a.sin_addr);
	char *buf = calloc(1, (size_t)size);
	struct timespec next, now, t0;
	clock_gettime(CLOCK_MONOTONIC, &next);
	t0 = next;
	long long sent = 0, err = 0, late = 0;
	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (diff_ns(&now, &t0) > (long)(secs * 1e9)) break;
		for (int i = 0; i < n; i++) {
			if (i && gap) {   /* attente active : précision de quelques µs */
				struct timespec g = now;
				add_ns(&g, gap * i);
				struct timespec c;
				do clock_gettime(CLOCK_MONOTONIC, &c); while (diff_ns(&c, &g) < 0);
			}
			if (sendto(fd, buf, (size_t)size, 0, (struct sockaddr *)&a, sizeof a) == size) sent++; else err++;
		}
		add_ns(&next, period);
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (diff_ns(&now, &next) > 0) late++;
		else clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
	}
	printf("%lld datagrammes envoyés (%.0f /s), %lld erreurs, %lld rafales en retard\n", sent, sent / secs, err, late);
	return 0;
}
