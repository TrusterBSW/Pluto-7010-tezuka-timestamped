# Correctifs FPGA : émission 8 bits (`ip_cs8=1`) et voie TX2

Bitstream **v5** (`system_top.bin` du zip depuis le 2026-11-27) = v3 + les deux patches de ce dossier.
Sources : maia-sdr (F5OEO), branche `refactor` fbc289b + horodatage (branche `fishball-ts-ref`) +
`0001-…patch` (v4) + `0002-…patch` (v5). Le patch `axi_ad9361` (`maia-hdl/patches/adi-hdl/`) s'applique
dans le sous-module `adi-hdl` (`patch -p1`).

## Défauts corrigés

**v4 : émission 8 bits de la voie 1** (le cas `ip_cs8=1` de srsRAN). Le pilote n'active que le canal I et range
I et Q sur 8 bits dans le même mot de 16 bits ; le FPGA (logique CS8 de Tezuka) doit séparer les deux octets.
- `system_bd.tcl` choisissait le chemin 8 bits quand **I** était coupé (`din_enable_0`) au lieu de **Q**
  (`din_enable_1`), alors que la réception (`dout_enable_1`) teste bien Q : le chemin 8 bits n'était jamais pris ;
- le canal Q, absent du masque, était mis par le pilote noyau sur la source DDS, désactivée dans ce design
  (`DAC_DDS_DISABLE`) : Q sortait à zéro. Le patch `axi_ad9361` fait suivre à Q0 la donnée DMA quand I0 est seul
  actif (`dac_force_dma`).

Effet en v3 : le DAC recevait I = mot `{I8,Q8}` lu comme un seul nombre et Q = 0. Le signal émis était réel, avec
une image miroir aussi forte que la raie utile. La réception 8 bits et les modes 16 bits n'étaient pas touchés. Les
essais srsRAN 50 PRB du 08 et 09/11 (`TX_GAIN=0`) mesuraient le débit, la charge et les blocs TX en retard : ces
chiffres restent valables, mais le signal émis n'avait pas été contrôlé.

**v5 : voie TX2 (mode 2R2T)**, défaut déjà présent dans le bitstream Tezuka d'origine :
- la sortie des sélecteurs de la voie 2 n'était reliée à rien (`din_data_2/3` du FIFO DAC en l'air) : **TX2
  émettait des zéros dans tous les modes**, 16 bits compris. Elle est maintenant reliée en direct ;
- mode 8 bits de la voie 2 : `enable_in_1` de I et Q inversés, octets placés sur les bits 11..4 au lieu de 15..8
  (24 dB trop bas), pas de `dac_force_dma` sur Q1. Corrigés comme pour la voie 1.

Limites qui restent :
- TX2 ne passe pas par l'interpolateur ×32 de Tezuka (il n'a que deux voies) : avec l'interpolateur actif (bit 0 de
  `up_dac_gpio_out`, jamais utilisé avec l'horodatage), TX2 n'est pas filtrée ;
- 8 bits sur les deux voies à la fois : le pilote noyau refuse les masques I1 + I2 (0x5) ; une seule voie en 8 bits
  à la fois (comme le pilote Soapy `ip_cs8`, qui n'accepte qu'une voie).
- **Réception 8 bits (trouvé le 2026-11-28, corrigé dans la v6, installée sur la carte le 2026-11-28 ; sans effet sur la BLER 4G)** : v6 = v5 +
  `0003-…patch`, commit 690384b, VM `~/out/bit-v6/system_top.bit.bin`, sha256 1837acef…, 1 152 448 octets,
  WNS +0,091 ns / WHS +0,019 ns. Le zip reste en v5 ; sur le 7010, `bascule.sh 4g` charge la v6 depuis le 2026-11-28.
  Le défaut : `maia-hdl/projects/pluto/cs12_cs8.v` (logique Tezuka)
  arrondit par `sample[11:4] + 1` sans saturation. Un échantillon ADC de +2040 à +2047 donne 127 + 1 = 128, lu −128 :
  la crête positive devient une crête négative pleine échelle. Sans effet loin de la pleine échelle ; suspect pour la
  BLER montante de la 4G avec un téléphone proche (RX_GAIN 40-55). Correctif (v6) : saturer à 127
  quand `sample[11:4] == 127`.
- **Pilote SoapyPluto, émission 16 bits** (hors FPGA) : `(int16_t)(x × 32767,999f)` sans saturation
  (`PlutoSDR_TXStreamerIPGadget.cpp`). Une crête de srsenb au-delà de ±1 change de signe. Le chemin 8 bits
  (`soapy-ip-cs8.patch`) sature, lui.

## Vérification (2026-11-27, rebouclage numérique AD9363)

Tonalités émises puis relues après le rebouclage interne de l'AD9363 (`loopback=1`), 3,84 Méch/s.

**1R1T, pilote Soapy** (`cs8loop.cpp`, tonalité à +fs/8) :

| Bitstream | TX | RX | Q reçu | Image −fs/8 / raie | Bruit hors raie |
|---|---|---|---|---|---|
| v3 | 16 bits | 16 bits | oui | −180 dB | −67 dB |
| v3 | **8 bits** | 16 bits | **0** | **0 dB** | −42 dB |
| v4, v5 | 8 bits | 16 bits | oui | −180 dB | −44 dB (quantification 8 bits, amplitude 0,5) |
| v4, v5 | 8 bits | 8 bits | oui | −180 dB | — |
| v4, v5 | 16 bits | 16 / 8 bits | oui | −180 dB | inchangé |

**2R2T, libiio** (`iioloop.c` lancé par `suite2.sh` ; TX1 à +fs/8, TX2 à +3fs/16, niveau attendu −6 dBFS) :

| Bitstream | TX1 → RX1 (16 et 8 bits) | TX2 16 bits → RX2 | TX2 8 bits → RX2 (16 / 8 bits) | Fuite d'une voie sur l'autre |
|---|---|---|---|---|
| v4 | −6 dBFS, correct | **rien (RX2 = 0)** | **rien** | — |
| v5 | −6 dBFS, correct | −6 dBFS, image < −150 dB | −6 dBFS, image −107 dB | aucune |

**srsRAN 4G autonome** (EPC + eNodeB dans le conteneur `srsran/`, `TX_GAIN=0`, VM sans autre charge), carte
suivie toutes les 10 s (blocs TX rejetés par le FPGA, datagrammes UDP perdus) :

| Essai | v4 | v5 |
|---|---|---|
| 50 PRB, 8 bits (`IP_CS8=1`), 10 min : blocs TX rejetés | 85 | 100 |
| 25 PRB, 16 bits, 3 min : blocs TX rejetés | 76 | 42 |
| UDP perdus, erreurs srsRAN | 0, 0 | 0, 0 |

Même ordre que le test d'1 h du 09/11 en v3 (33 rejets sur ses 10 premières minutes, 261 sur l'heure).
Attention à la VM partagée : un premier essai v4 fait pendant une compilation Vivado d'une autre session a
donné 3 985 rejets en 10 min (srsRAN privé de processeur), à ne pas confondre avec un défaut de la carte.

Timing : v4 WNS +0,046 ns / WHS +0,018 ns ; v5 WNS +0,184 ns / WHS +0,007 ns.

## Outils

- `cs8loop.cpp` (Soapy) : `g++ -O2 -o cs8loop cs8loop.cpp -lSoapySDR -lpthread`, puis
  `cs8loop "driver=plutosdr,hostname=<ip>,direct=1,timestamp_every=0,loopback=1" <tx_cs8 0|1> 0.5 <rx_cs8 0|1>` ;
- `iioloop.c` (libiio, deux voies) : `gcc -O2 -o iioloop iioloop.c -liio -lm`, puis
  `iioloop ip:<ip> <masque TX> <masque RX> 0.5` (masques sur voltage0..3 = I1 Q1 I2 Q2 ; I seul = 8 bits ; carte en
  `fw_setenv mode 2r2t` pour la voie 2). Il remet `timestamp_every` à 0 (registre 0xBC du cœur, adresse
  `0x800000BC` : sans le bit 0x80000000, l'accès part sur le SPI de l'AD9363).

- `tsloop.cpp` (Soapy, chemin horodaté `direct=1`, 2026-11-28) : continuité des échantillons TX et RX en rebouclage
  numérique (`loopback=1`), avec écritures TX horodatées comme srsenb (lecture RX puis écriture à t_rx + avance).
  Compare chaque échantillon au signal émis connu (retard et réponse du rebouclage estimés) et situe chaque défaut
  dans les blocs TX et RX. `tsloop "driver=plutosdr,hostname=<ip>,direct=1,timestamp_every=5760,loopback=1[,ip_cs8=1]" 3 7.68e6 5760 0.1 2`
  (dernier argument : avance en ms) ; `tsloop sim 3` vérifie l'analyse sans carte. Les essais de rebouclage plus haut
  avaient `timestamp_every=0` : le chemin horodaté n'y était pas vérifié au niveau des échantillons.
  Depuis le 2026-11-29 (VM `/tmp/tsl3/tsloop`, sha256 99d84943…), le retard est mesuré par FFT, signé, sur 8
  fenêtres (on garde la plus cohérente ; test refusé si le motif est introuvable), le seuil d'erreur vient du résidu
  d'une fenêtre saine, et chaque long événement est classé : bloc absent (boucle du DAC, voir ci-dessous), bloc
  N-k rejoué, flux décalé, I/Q permutés, contenu sans rapport. Les versions précédentes prenaient le retard sur le
  début de la capture : quand le démarrage manquait de blocs TX, retard faux et « 0 défaut » sans valeur (d'où les
  retards de 64 à 3 934 relevés). Seuls les essais au retard ~55-64 étaient valables.
- **Bloc TX absent = boucle, pas silence** : le FIFO du DAC (`util_rfifo`, 32 entrées, `axi_ad9361_dac_fifo`) est
  lu à chaque échantillon mais écrit seulement quand le upack fournit une donnée valide. Quand le flux manque (bloc
  rejeté, ou jamais arrivé), le DAC rejoue en boucle les 32 derniers échantillons, avec un niveau comparable au signal
  (après remise à zéro, la mémoire vaut 0 : capture constante). Le upack met bien ses sorties à 0 en cas de manque,
  mais ces zéros ne sont pas écrits. Correctif possible dans `system_bd.tcl` : écrire aussi les mots de manque
  (silence réel).
- **Ce que le module d'horodatage TX ne peut pas faire** (lecture de `util_upack2_timestamp.v`) : jouer un bloc en
  retard. L'en-tête est contrôlé à l'entrée du module ; s'il devient en retard pendant qu'il attend de la place dans le
  FIFO de 16 mots, le bloc est jeté. Une fois accepté, le premier mot est retenu jusqu'à son instant. Le retard
  possible se limite à ce qui est devant lui (~80 échantillons en 8 bits), et un décalage se reporterait sur tous les
  blocs suivants. La logique CS8 est en aval, échantillon par échantillon, sans notion de bloc.
  Essai du 2026-11-29 (8 bits, avance 2,0 ms) : ~225 blocs TX remplacés par un contenu sans rapport avec le motif
  (cohérence 0,05 : la signature d'un bloc absent en simulation ; la détection de la boucle n'était pas encore dans
  ce binaire), pour 95 rejets comptés par le FPGA sur tout l'essai. Le compteur `0x790240B8` ne voit donc pas tous les blocs manquants : une partie
  n'arrive jamais au DMA. Cause trouvée le 2026-11-30 : la carte réseau (GEM du Zynq-7000) perd des datagrammes
  (rx_overruns) et `sdr_ip_gadget` jetait alors tout le bloc. Corrigé par le mode zéro du gadget et le lissage de
  l'envoi dans le pilote Soapy : voir `../sdr_ip_gadget/README.md` et `../../srsran/README.md`.
- **Fenêtre « trop tôt » du FPGA en émission** (`util_upack2_timestamp.v`) : un bloc horodaté plus de 16 ×
  `timestamp_every` mots de 64 bits dans le futur, quand il arrive DMA au repos, est rejeté. Soit **3 ms en 8 bits** et
  6 ms en 16 bits à 7,68 Méch/s (1,5 et 3 ms à 15,36). srsenb émet à t_rx + 4 ms : sans effet en flux continu, mais un
  réaccrochage après un trou d'émission peut coûter quelques blocs en 8 bits. Une première version de tsloop (avance de
  10 ms) a été faussée par cette fenêtre.
- `0003-proposition-cs12_cs8-saturation.patch` : correctif de la réception 8 bits (voir les limites ci-dessus),
  appliqué dans la v6 (commit 690384b).
- Fenêtre « trop tôt » aux débits de srsenb : srsRAN utilise par défaut des débits réduits (25 PRB = 5,76 Méch/s,
  `timestamp_every` 5 760 = une sous-trame), soit 4 ms en 8 bits. Les durées ci-dessus sont à 7,68 Méch/s (tsloop).

Les outils se compilent dans l'image Docker `srsran/`, qui contient SoapySDR et libiio.
