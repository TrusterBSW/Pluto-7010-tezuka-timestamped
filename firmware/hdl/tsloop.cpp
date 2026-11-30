// tsloop : continuité des échantillons sur le chemin horodaté (sdr_ip_gadget, direct=1), émission ET réception,
// en rebouclage numérique de l'AD9363 (loopback=1 : rien ne sort sur l'antenne).
//
// Principe : comme srsenb, une boucle lit la réception horodatée et écrit l'émission à t_rx + avance. On émet un
// bruit complexe filtré connu (motif de P = 65 536 échantillons, indexé par le tick d'émission). On estime le retard
// et la réponse du rebouclage (FIR 41 coefficients, moindres carrés), puis on compare chaque échantillon reçu au
// signal attendu. Un échantillon perdu, dupliqué, mis à zéro ou abîmé fait un « événement ». Chaque événement est
// situé dans le bloc TX (phase depuis le premier bloc émis, à quelques échantillons près : retard des filtres) et
// dans le bloc RX (phase depuis le premier bloc lu). Un bloc TX absent (rejeté par le FPGA) donne un long événement
// à ~0. Vérifie aussi la continuité des horodatages RX.
// Avance : le FPGA rejette comme « trop tôt » un bloc à plus de 16 × timestamp_every mots de 64 bits dans le futur
// (util_upack2_timestamp, TIMESTAMP_LIMIT_EVERY_MULTIPLE) : 3 ms en 8 bits, 6 ms en 16 bits à 7,68 Méch/s.
// « tsloop sim » : capture simulée (démarrage et un bloc absents, bloc à 0, bloc N-4 rejoué, bloc décalé de 4, bloc I/Q permutés, un glitch par
// bloc), pour vérifier l'analyse sans carte. Les longs événements non nuls sont classés (contenu de quel instant ?).
//
// Usage : tsloop "<args Soapy>" [secondes=3] [fs=7.68e6] [bloc=5760] [ampl_rms=0.1] [avance_ms=2]
//   ex. tsloop "driver=plutosdr,hostname=<ip-carte>,direct=1,timestamp_every=5760,loopback=1,ip_cs8=1"
//   (srsenb arrêté ; le bloc doit être égal à timestamp_every)
// Compilation (image Docker srsran/) : g++ -O2 -o tsloop tsloop.cpp -lSoapySDR -lpthread
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Time.hpp>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <string>
#include <vector>

typedef std::complex<float> cf;
typedef std::complex<double> cd;

// FFT radix 2 en place (taille puissance de 2)
static void fft(std::vector<cd> &a, bool inv)
{
	const size_t n = a.size();
	for (size_t i = 1, j = 0; i < n; i++) {
		size_t bit = n >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i < j) std::swap(a[i], a[j]);
	}
	for (size_t len = 2; len <= n; len <<= 1) {
		const double ang = 2 * M_PI / double(len) * (inv ? 1 : -1);
		for (size_t i = 0; i < n; i += len)
			for (size_t j = 0; j < len / 2; j++) {
				const cd w = std::polar(1.0, ang * double(j));
				const cd u = a[i + j], v = a[i + j + len / 2] * w;
				a[i + j] = u + v; a[i + j + len / 2] = u - v;
			}
	}
	if (inv) for (auto &x : a) x /= double(n);
}

int main(int argc, char **argv)
{
	if (argc < 2) { fprintf(stderr, "usage: %s <args> [s=3] [fs=7.68e6] [bloc=5760] [rms=0.1] [avance_ms=2]\n", argv[0]); return 2; }
	const double secs = argc > 2 ? atof(argv[2]) : 3.0;
	const double fs = argc > 3 ? atof(argv[3]) : 7.68e6;
	const long blk = argc > 4 ? atol(argv[4]) : 5760;
	const float rms = argc > 5 ? atof(argv[5]) : 0.1f;
	const double lead_ms = argc > 6 ? atof(argv[6]) : 2.0;   // avance de l'émission sur la réception
	const size_t P = 65536, SF = size_t(lrint(fs / 1000.0));   // période du motif ; écritures d'1 ms comme srsenb

	// motif périodique : bruit gaussien filtré (passe-bas circulaire, ±0,3 fs), normalisé, crêtes < 1
	std::mt19937 rng(1234);
	std::normal_distribution<float> g(0.f, 1.f);
	std::vector<cf> w(P), pat(P);
	for (auto &x : w) x = cf(g(rng), g(rng));
	const int L = 63;
	std::vector<float> h(L);
	for (int k = 0; k < L; k++) {
		double t = k - (L - 1) / 2.0, s = t == 0 ? 0.6 : sin(M_PI * 0.6 * t) / (M_PI * t);
		h[k] = float(s * (0.54 - 0.46 * cos(2 * M_PI * k / (L - 1))));
	}
	double p = 0;
	for (size_t n = 0; n < P; n++) {
		cf a = 0;
		for (int k = 0; k < L; k++) a += h[k] * w[(n + P - k) % P];
		pat[n] = a; p += std::norm(a);
	}
	float sc = rms / sqrt(p / P), pk = 0;
	for (auto &x : pat) { x *= sc; pk = std::max(pk, std::max(fabsf(x.real()), fabsf(x.imag()))); }
	printf("motif : P=%zu, rms=%.3f, crête=%.3f\n", P, rms, pk);

	const size_t N = size_t(secs * fs);
	std::vector<cf> rxb(N + SF), txb(SF);
	long long tick0 = -1, expect = -1, txtick0 = -1;
	std::vector<size_t> cidx;        // début de chaque segment RX continu (index dans rxb)
	std::vector<long long> ctick;    // tick de son premier échantillon
	long tsjumps = 0, tsjump_max = 0, nread = 0, rxerr = 0, txpart = 0, txerr = 0, txok = 0;
	int firsterr[4] = {0, 0, 0, 0}, nfe = 0;
	const bool sim = std::string(argv[1]) == "sim";
	if (sim) {
		// Simulation (validation de l'analyse sans carte) : rebouclage = retard 37 + petit filtre + quantification
		// 8 bits, avec un bloc TX absent et des glitchs d'un échantillon tous les 0,75 ms + 100.
		const long long D = 37;
		txtick0 = 1000000 + 7680 * 10;
		long long t0 = 1000000;
		cidx.push_back(0); ctick.push_back(t0);
		for (size_t n = 0; n < N + SF; n++) {
			long long tt = t0 + (long long)n - D;
			cf v = 0;
			if (tt >= txtick0) {
				const float hh[3] = {0.25f, 0.9f, -0.12f};
				for (int k = 0; k < 3; k++) {
					long long q = tt - k;
					if (q >= txtick0) v += hh[k] * pat[size_t((q - txtick0) % (long long)P)];
				}
				long long txk = (tt - txtick0) / blk;
				if (txk == 500 || txk == 600) {                       // contenu d'un autre instant
					v = 0;
					const long long dq = txk == 500 ? 4 * blk : 4;    // 500 : bloc N-4 (ancien tampon) ; 600 : +4 éch.
					for (int k = 0; k < 3; k++) {
						long long q = tt - k - dq;
						if (q >= txtick0) v += hh[k] * pat[size_t((q - txtick0) % (long long)P)];
					}
				}
				if (txk == 700) v = cf(v.imag(), v.real());          // I et Q permutés
				if (txk < 20 || txk == 800) {                         // bloc absent : boucle des 32 derniers éch.
					const long long b0 = txtick0 + txk * blk;
					v = 0;
					for (int k = 0; k < 3; k++) {
						long long q = b0 - 32 + (((tt - k - b0) % 32) + 32) % 32;
						if (q >= txtick0) v += hh[k] * pat[size_t((q - txtick0) % (long long)P)];
						else v += hh[k] * pat[size_t(1000 + (((tt - k - b0) % 32) + 32) % 32)];  // démarrage : vieux contenu
					}
				}
				if (txk == 400) v = 0;                                // bloc TX rejeté
			}
			v = cf(roundf(v.real() * 128) / 128, roundf(v.imag() * 128) / 128);
			if (((t0 + (long long)n) % blk) == 100 && n > 300000) v = -v; // glitch à la phase RX 100
			rxb[n] = v;
		}
		nread = long(N / SF);
	} else {
	SoapySDR::Device *dev = SoapySDR::Device::make(argv[1]);
	dev->setSampleRate(SOAPY_SDR_RX, 0, fs);
	dev->setSampleRate(SOAPY_SDR_TX, 0, fs);
	SoapySDR::Stream *rx = dev->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32, {0});
	SoapySDR::Stream *tx = dev->setupStream(SOAPY_SDR_TX, SOAPY_SDR_CF32, {0});
	const size_t mtx = dev->getStreamMTU(tx), mrx = dev->getStreamMTU(rx);
	printf("MTU TX %zu, RX %zu échantillons ; écritures de %zu (comme srsenb)\n", mtx, mrx, SF);
	dev->activateStream(rx);
	dev->activateStream(tx);

	// Une seule boucle, comme srsenb : lire SF échantillons RX (horodatés), puis écrire SF échantillons TX
	// horodatés à t_rx + LEAD. L'émission suit donc le rythme réel. Le motif TX est indexé par le tick
	// d'émission (modulo P) : une écriture perdue laisse un trou visible au lieu de décaler tout le motif.
	// Avance TX : le FPGA rejette un bloc horodaté plus de 16 × timestamp_every (en mots de 64 bits) dans le futur
	// quand il arrive DMA au repos, soit 3 ms en 8 bits et 6 ms en 16 bits à 7,68 Méch/s : rester en dessous.
	const long long LEAD = SoapySDR::timeNsToTicks((long long)(lead_ms * 1e6), fs);
	size_t got = 0;
	while (got < N) {
		void *b[] = {rxb.data() + got};
		int fl = 0; long long tn = 0;
		int r = dev->readStream(rx, b, std::min(SF, N - got), fl, tn, 1000000);
		if (r <= 0) { rxerr++; if (nfe < 4) firsterr[nfe++] = r; continue; }
		nread++;
		if (!(fl & SOAPY_SDR_HAS_TIME)) { fprintf(stderr, "lecture RX sans horodatage (timestamp_every ?)\n"); return 1; }
		long long tk = SoapySDR::timeNsToTicks(tn, fs);
		if (tick0 < 0) tick0 = tk - (long long)got;
		if (expect >= 0 && tk != expect) { tsjumps++; tsjump_max = std::max(tsjump_max, labs(long(tk - expect))); }
		if (expect < 0 || tk != expect) { cidx.push_back(got); ctick.push_back(tk); }
		expect = tk + r;
		got += r;
		// émission de r échantillons, horodatés tk + LEAD, en bouclant sur les écritures partielles
		long long tt = tk + LEAD;
		if (txtick0 < 0) txtick0 = tt;
		for (int i = 0; i < r; i++) txb[i] = pat[size_t((tt - txtick0 + i) % (long long)P)];
		size_t done = 0;
		while (done < (size_t)r) {
			const void *bt[] = {txb.data() + done};
			int ft = SOAPY_SDR_HAS_TIME;
			int w = dev->writeStream(tx, bt, r - done, ft, SoapySDR::ticksToTimeNs(tt + (long long)done, fs), 100000);
			if (w <= 0) { txerr++; if (nfe < 4) firsterr[nfe++] = w; break; }
			if ((size_t)w < (size_t)r - done) txpart++;
			done += w; txok += w;
		}
	}
	dev->deactivateStream(tx); dev->deactivateStream(rx);
	dev->closeStream(tx); dev->closeStream(rx);
	SoapySDR::Device::unmake(dev);

	}

	// diagnostic brut de la capture
	{
		double a = 0; long same = 0;
		for (size_t n = 1; n < N; n++) { a += std::norm(rxb[n]); if (rxb[n] == rxb[n - 1]) same++; }
		printf("lectures RX %ld (erreurs %ld), TX : %ld échantillons acceptés, %ld écritures partielles, %ld en erreur",
			nread, rxerr, txok, txpart, txerr);
		if (nfe) { printf(" ; premiers codes :"); for (int i = 0; i < nfe; i++) printf(" %d", firsterr[i]); }
		printf("\ncapture : rms %.4f (attendu ~%.3f × gain du rebouclage), %.1f %% d'échantillons égaux au précédent\n",
			sqrt(a / N), rms, 100.0 * same / N);
	}

	// début du signal rebouclé (puissance > moitié de la puissance attendue, en moyenne sur 256)
	size_t s0 = 0;
	for (size_t n = 256; n < N; n += 64) {
		double a = 0;
		for (size_t k = n - 256; k < n; k++) a += std::norm(rxb[k]);
		if (a / 256 > 0.25 * rms * rms * 0.01) { s0 = n + 2048; break; }   // seuil large : le gain du rebouclage n'est pas 1
	}
	if (!s0 || s0 + 2 * P >= N) { fprintf(stderr, "signal rebouclé introuvable (loopback=1 ? TX rejeté ?)\n"); return 1; }
	{
		long same = 0;
		for (size_t n = s0 + 1; n < s0 + 4096; n++) if (rxb[n] == rxb[n - 1]) same++;
		if (same > 2048) { fprintf(stderr, "capture constante après le début : le TX n'arrive pas (test non valide)\n"); return 1; }
	}

	// tick de l'échantillon n (segments continus de la capture)
	auto tickof = [&](size_t n) {
		size_t c = size_t(std::upper_bound(cidx.begin(), cidx.end(), n) - cidx.begin()) - 1;
		return ctick[c] + (long long)(n - cidx[c]);
	};
	auto patat = [&](long long txtick) { return pat[size_t((((txtick - txtick0) % (long long)P) + P) % P)]; };
	printf("segments RX continus : %zu ; horodatages RX : %ld sauts (max %ld échantillons)\n", cidx.size(), tsjumps, tsjump_max);

	// Corrélation circulaire (FFT) des échantillons rxb[a..b) avec le motif : décalage L (signé, modulo P) tel que
	// rx(t) ~ motif(t - dref - L), cohérence |c| / sqrt(E_rx E_motif) (1 = identique à un gain près), gain au pic.
	std::vector<cd> PF(P);
	double patpow = 0;
	for (size_t i = 0; i < P; i++) { PF[i] = cd(pat[i]); patpow += std::norm(pat[i]); }
	patpow /= double(P);
	fft(PF, false);
	struct xc { long long L; double coh; cd gain; };
	auto xcorr = [&](size_t a, size_t b, long long dref, bool cj) {
		std::vector<cd> X(P, 0.0);
		double ex = 0;
		for (size_t n = a; n < b; n++) {
			const long long i = (((tickof(n) - dref - txtick0) % (long long)P) + P) % P;
			const cd v = cj ? std::conj(cd(rxb[n])) : cd(rxb[n]);
			X[size_t(i)] += v; ex += std::norm(v);
		}
		fft(X, false);
		for (size_t k = 0; k < P; k++) X[k] *= std::conj(PF[k]);
		fft(X, true);
		size_t m = 0;
		for (size_t k = 1; k < P; k++) if (std::norm(X[k]) > std::norm(X[m])) m = k;
		const double cnt = double(b - a);
		return xc{m > P / 2 ? (long long)m - (long long)P : (long long)m,
			std::abs(X[m]) / sqrt(ex * cnt * patpow + 1e-30), X[m] / (cnt * patpow)};
	};

	// 1) retard du rebouclage D (tick RX = tick TX + D), signé, au début et à la fin de la capture
	//    sur 8 fenêtres réparties ; on garde la plus cohérente. Une fenêtre sans motif (bloc TX absent : le DAC
	//    rejoue alors ses derniers échantillons, ce n'est pas du silence) donne une cohérence ~0,05 et un L au hasard.
	const size_t W = 8192;
	const int NW = 8;
	xc dw[NW];
	size_t aw[NW];
	int ib = 0;
	printf("retard du rebouclage par fenêtre (L / cohérence) :");
	for (int i = 0; i < NW; i++) {
		const size_t a = s0 + size_t(i) * ((N - 64 - W - s0) / (NW - 1));
		aw[i] = a;
		dw[i] = xcorr(a, a + W, 0, false);
		if (dw[i].coh > dw[ib].coh) ib = i;
		printf(" %lld/%.2f", dw[i].L, dw[i].coh);
	}
	printf("\n");
	const long bestd = long(dw[ib].L);
	if (dw[ib].coh < 0.3) { fprintf(stderr, "motif émis introuvable dans la capture (cohérence max %.2f) : test non valide\n", dw[ib].coh); return 1; }
	int nbad = 0, ndiff = 0;
	for (int i = 0; i < NW; i++) { if (dw[i].coh < 0.3) nbad++; else if (dw[i].L != bestd) ndiff++; }
	printf("retard retenu : %ld échantillons ; %d fenêtre(s) sans le motif, %d avec un autre retard ; "
	       "tick RX du premier échantillon %lld, premier tick TX %lld\n", bestd, nbad, ndiff, ctick[0], txtick0);
	if (ndiff) printf("  ATTENTION : retard différent selon la fenêtre (dérive des horodatages ou flux TX décalé)\n");

	// 2) réponse du rebouclage (filtres de l'AD9363) : FIR de K coefficients par moindres carrés,
	//    sur la fenêtre de 30 000 échantillons qui donne le plus petit résidu (parmi 12)
	const int K = 41, C = K / 2;
	auto xat = [&](size_t n, int k) { return patat(tickof(n) - bestd + C - k); };
	std::vector<std::complex<double>> hbest(K);
	double rbest = 1e300;
	for (int wi = 0; wi < 12; wi++) {
		size_t a0 = s0 + K + size_t(wi) * 200000;
		if (a0 + 30000 >= N) break;
		std::vector<std::complex<double>> R(K * K, 0.0), pv(K, 0.0), h(K);
		for (size_t n = a0; n < a0 + 30000; n++) {
			std::complex<double> x[K];
			for (int k = 0; k < K; k++) x[k] = std::complex<double>(xat(n, k));
			for (int i = 0; i < K; i++) {
				pv[i] += std::conj(x[i]) * std::complex<double>(rxb[n]);
				for (int j = 0; j < K; j++) R[i * K + j] += std::conj(x[i]) * x[j];
			}
		}
		// Gauss avec pivot partiel
		for (int i = 0; i < K; i++) {
			int pi = i;
			for (int r = i + 1; r < K; r++) if (std::abs(R[r * K + i]) > std::abs(R[pi * K + i])) pi = r;
			if (pi != i) { for (int j = 0; j < K; j++) std::swap(R[i * K + j], R[pi * K + j]); std::swap(pv[i], pv[pi]); }
			for (int r = i + 1; r < K; r++) {
				std::complex<double> f = R[r * K + i] / R[i * K + i];
				for (int j = i; j < K; j++) R[r * K + j] -= f * R[i * K + j];
				pv[r] -= f * pv[i];
			}
		}
		for (int i = K - 1; i >= 0; i--) {
			std::complex<double> t = pv[i];
			for (int j = i + 1; j < K; j++) t -= R[i * K + j] * h[j];
			h[i] = t / R[i * K + i];
		}
		double res = 0;
		for (size_t n = a0; n < a0 + 30000; n++) {
			std::complex<double> y = 0;
			for (int k = 0; k < K; k++) y += h[k] * std::complex<double>(xat(n, k));
			res += std::norm(std::complex<double>(rxb[n]) - y);
		}
		if (res < rbest) { rbest = res; hbest = h; }
	}

	// 3) erreur par échantillon contre le signal attendu (motif émis, filtré par la réponse estimée)
	std::vector<float> e(N, 0.f);
	double se = 0, sp = 0;
	for (size_t n = s0 + K; n < N; n++) {
		std::complex<double> y = 0;
		for (int k = 0; k < K; k++) y += hbest[k] * std::complex<double>(xat(n, k));
		e[n] = float(std::norm(std::complex<double>(rxb[n]) - y));
		se += e[n]; sp += std::norm(y);
	}
	std::vector<float> srt(e.begin() + s0 + K, e.end());
	std::nth_element(srt.begin(), srt.begin() + srt.size() / 2, srt.end());
	// référence d'erreur = résidu de la fenêtre saine du FIR (la médiane de toute la capture ne vaut plus rien
	// quand beaucoup de blocs manquent)
	const float med = float(rbest / 30000.0);
	const float thr = std::max(med * 100.f, float(sp / (N - s0 - K)) * 1e-4f);   // +20 dB sur la médiane, et au moins −40 dB du signal
	const double dur = double(N - s0 - K) / fs;
	printf("analyse : %.2f s ; erreur moyenne contre le signal attendu %.1f dB sous le signal (médiane %.1f dB)\n",
		dur, -10 * log10(se / sp + 1e-30), -10 * log10(med / (sp / (N - s0 - K)) + 1e-30));

	// 4) événements (échantillons au-dessus du seuil, regroupés s'ils sont à moins de 32 échantillons)
	struct ev { long long t; long len; double erx; size_t n0; };
	std::vector<ev> evs;
	long long rx0 = ctick[0];
	for (size_t n = s0 + K; n < N; n++) {
		if (e[n] <= thr) continue;
		long long t = tickof(n);
		if (!evs.empty() && t - (evs.back().t + evs.back().len) < 32) { evs.back().len = long(t - evs.back().t + 1); evs.back().erx += std::norm(rxb[n]); }
		else evs.push_back({t, 1, std::norm(rxb[n]), n});
	}
	long nlong = 0, nzero = 0, bad = 0;
	std::map<long, long> htx, hrx;
	for (auto &v : evs) {
		bad += v.len;
		bool zero = v.erx / v.len < 0.01 * sp / (N - s0 - K);
		if (v.len >= 1000) { nlong++; if (zero) nzero++; continue; }
		htx[long((((v.t - bestd - txtick0) % blk) + blk) % blk) / 32]++;
		hrx[long((((v.t - rx0) % blk) + blk) % blk) / 32]++;
	}
	printf("défauts : %zu événements (%.1f /s), %ld échantillons touchés ; dont %ld longs (>= 1000 éch.), %ld de ceux-ci à ~0 "
	       "(bloc TX absent : rejeté par le FPGA ou trou d'émission)\n", evs.size(), evs.size() / dur, bad, nlong, nzero);
	printf("premiers événements (tick, longueur, phase bloc TX, phase bloc RX) :");
	for (size_t i = 0; i < evs.size() && i < 10; i++)
		printf(" [%lld %ld tx%lld rx%lld]", evs[i].t, evs[i].len, (((evs[i].t - bestd - txtick0) % blk) + blk) % blk,
			(((evs[i].t - rx0) % blk) + blk) % blk);
	printf("\n");
	auto top = [&](std::map<long, long> &h, const char *nom) {
		std::vector<std::pair<long, long>> v(h.begin(), h.end());
		std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second > b.second; });
		printf("courts, position dans le bloc %s (tranches de 32) :", nom);
		for (size_t i = 0; i < v.size() && i < 6; i++) printf(" %ld-%ld:%ld", v[i].first * 32, v[i].first * 32 + 31, v[i].second);
		printf("\n");
	};
	if (!htx.empty()) { top(htx, "TX"); top(hrx, "RX"); }

	// 5) nature des longs événements non nuls : avec quel instant du motif le contenu reçu coïncide-t-il ?
	//    L = 0 : bon instant (gain ou phase changés) ; L = k × bloc : contenu du bloc N-k (k > 0 : ancien tampon
	//    rejoué ; k < 0 : bloc futur joué trop tôt) ; petit L : flux décalé de L échantillons ; cohérence faible :
	//    contenu sans rapport (octets décalés, données étrangères) ; « I/Q » : meilleure cohérence sur le conjugué.
	if (nlong > nzero) {
		const xc ref = xcorr(aw[ib], aw[ib] + W, bestd, false);
		printf("longs non nuls (référence : cohérence %.2f sur un passage sain) :\n", ref.coh);
		std::map<std::string, long> cls;
		int shown = 0;
		for (auto &v : evs) {
			if (v.len < 1000 || v.erx / v.len < 0.01 * sp / (N - s0 - K)) continue;
			const size_t a = v.n0 + 16, b = std::min(v.n0 + size_t(v.len) - 16, a + W);
			const xc c0 = xcorr(a, b, bestd, false), c1 = xcorr(a, b, bestd, true);
			char nom[96];
			const xc &c = c1.coh > c0.coh ? c1 : c0;
			const char *iq = c1.coh > c0.coh ? "I/Q permutés ou conjugués, " : "";
			// bloc absent : le FIFO du DAC (util_rfifo, 32 entrées) n'est plus écrit mais toujours lu, il rejoue
			// ses 32 derniers échantillons en boucle ; on cherche une période de 16, 32 ou 64
			double per = 0; int pbest = 0;
			for (int pp : {16, 32, 64}) {
				cd acc = 0; double en = 0;
				for (size_t n = a + pp; n < b; n++) { acc += cd(rxb[n]) * std::conj(cd(rxb[n - pp])); en += std::norm(rxb[n]); }
				const double q = std::abs(acc) / (en + 1e-30);
				if (q > per) { per = q; pbest = pp; }
			}
			if (c.coh < 0.3 * ref.coh && per > 0.8)
				snprintf(nom, sizeof nom, "bloc absent, le DAC rejoue %d échantillons en boucle", pbest);
			else if (c.coh < 0.3 * ref.coh) snprintf(nom, sizeof nom, "sans rapport avec le motif (période %d : %.2f)", pbest, per);
			else if (llabs(c.L) <= 2) snprintf(nom, sizeof nom, "%sbon instant, gain relatif %.2f phase %.0f°", iq,
				std::abs(c.gain / ref.gain), std::arg(c.gain / ref.gain) * 180 / M_PI);
			else {
				const long long k = llround(double(c.L) / double(blk));
				if (k != 0 && llabs(c.L - k * blk) <= 8) snprintf(nom, sizeof nom, "%scontenu du bloc N%+lld", iq, -k);
				else snprintf(nom, sizeof nom, "%sdécalé de %+lld échantillons", iq, c.L);
			}
			// regroupement : on retire les valeurs (gain, phase) du nom de classe
			std::string k2(nom);
			size_t g = k2.find(", gain");
			if (g == std::string::npos) g = k2.find(" (période");
			cls[g == std::string::npos ? k2 : k2.substr(0, g)]++;
			if (shown++ < 12)
				printf("  [tick %lld, %ld éch., phase TX %lld, phase RX %lld] %s (cohérence %.2f, L=%+lld)\n", v.t, v.len,
					(((v.t - bestd - txtick0) % blk) + blk) % blk, (((v.t - rx0) % blk) + blk) % blk, nom, c.coh, c.L);
		}
		printf("bilan des longs non nuls :");
		for (auto &kv : cls) printf(" [%s : %ld]", kv.first.c_str(), kv.second);
		printf("\n");
	}
	printf("lecture : longs à ~0 = blocs TX absents ; courts groupés en phase TX = frontière de bloc TX ; groupés en phase RX "
	       "= frontière de bloc RX ; répartis = autre cause (rangement des échantillons, horloge)\n");
	return 0;
}
