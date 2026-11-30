# Edge PHY EuroDOCSIS pour le Fishball 7010 (Zynq 7010 + AD9363)

La carte sert de couche physique descendante (« edge PHY ») au CMTS logiciel **sdr-cmts** (dépôt SDR-CMTS) : le PC
garde la MAC DOCSIS, le provisionnement et la démodulation ; le FPGA fait le J.83-A de 4 canaux de 8 MHz contigus,
la mise en forme RRC, le décalage et la somme des canaux. Usage actuel : **descendants supplémentaires du CMTS du
Pluto 7020** (le 7020 fait l'edge PHY complet, montant compris).

**Résultat (2026-11-30)** : 8 DS (7020 + 7010) à **343-364 Mbit/s**, le 7010 sur 362-386 MHz, sdr-cmts lancé avec
`--ds-gap 306e6:48e6`. Limite mesurée du 7010 : **4 DS en 256-QAM** (~205 Mbit/s, ~23 000 trames/s, limité par le
coût par trame du pilote Ethernet sur le cœur 0) ; 6 DS ne passent qu'en 64-QAM.

## Contenu

| Chemin | Rôle |
|---|---|
| `hls/edgephy_ds.{h,cpp}`, `tb.cpp`, `run_hls.tcl` | cœur descendant (Vitis HLS, 100 MHz) : 4 × J.83-A (RS, entrelaceur, embrouilleur), RRC α 0,15 sans multiplieur, NCO par canal, somme, gain |
| `hls/*.avant-relance` | version du cœur contenue dans le bitstream actuel (voir « Relance » plus bas) |
| `hls_us/` | cœur montant (un canal décimé par 4, 8/16 bits, horodaté) ; plus utilisé sur le 7010 (`US_ENABLE=0`) |
| `hdl/` | pont d'échantillons (`edgephy_bridge.v`, T0 et tick), pont montant, block design à ajouter au projet `pluto` de maia-hdl (`edgephy_bd.tcl`) |
| `ref/gen_ref.py` | tables `j83a_tables.h` et vecteurs de csim, générés par sdr-cmts lui-même (variable `SDR_CMTS` ou clone voisin) |
| `sw/edgephy_tx_relance.c` (+ `us.c`) | **démon installé sur la carte** (`/boot/edgephy_tx`, md5 9aa8af6f) |
| `sw/edgephy_tx.c` | variante expérimentale EPH2 (trames Ethernet brutes 0x88B5, 6 canaux), jamais installée, sans le correctif de relance |
| `board/` | `S99edgephy` (lancement au démarrage, relance si le démon s'arrête), `edgephy.conf` |
| `tools/` | `ephy_client.py` (client et émetteur de test), `idlemeter.c` (charge CPU réelle), outils du montant |

Non publiés ici : le bitstream (`system_top_edgephy.bin`) et les binaires ; les vecteurs de csim se régénèrent avec
`ref/gen_ref.py` (descendant) et `hls_us/gen_vec.py` (montant).

## Protocole (démon `edgephy_tx`)

- `edgephy_tx -f FREQ_CANAL1 [-a ATT] [-q 64|256] [-m MASQUE] [-s SCALE] [-i 0|1] [-u 1100] [-p 8080] [-c edgephy.conf]` :
  canal k à FREQ + (k−1) × 8 MHz, LO = FREQ + 12 MHz, 41,712 Méch/s (6 échantillons par symbole).
- **Données**, UDP 1100 : un datagramme par groupe J.83-A, `EPH1` | groupe (u64) | masque (u32) | 8 × 188 octets
  par canal. Le démon les range par numéro, les transpose et les pousse dans le DMA dans l'ordre ; un groupe absent
  à temps devient 8 paquets nuls (le flux reste verrouillé).
- **Contrôle**, UDP 1101 : `EPHQ` + nonce → tick, T0, groupes encodés, epoch, compteurs. Groupe n à l'antenne :
  tick T0 + n × 9792 (256-QAM) ou 13 056 (64-QAM).
- **HTTP** 8080 : `/status` (JSON : compteurs FPGA et DMA, marge d'arrivée, températures, identité de la carte),
  `/set?freq=&att=&qam=&mask=&scale=&invert=&restart=1&save=1`.
- Sur la carte : `/boot/edgephy_tx`, `S99edgephy`, `edgephy.conf`, `system_top_edgephy.bin` ; l'atténuation TX
  démarre à **89,75 dB** (rien n'émet). FREQ par défaut 306 MHz : sous le minimum garanti de l'AD9363 (325 MHz).

## Relance du démon (corrigé le 2026-11-30)

Défaut : relancer le cœur sous charge (`/set?restart=1`, ou `qam` / `invert`, ou un démon tué pendant l'émission)
pouvait le laisser au milieu d'une trame. Ses lectures sont bloquantes : il attendait des mots qui ne venaient plus,
son compteur de groupes restait figé, le pont ne voyait jamais le groupe 0, et plus rien n'était poussé jusqu'au
redémarrage de la carte.

Correctif (`sw/edgephy_tx_relance.c`, repris de `cmts_tx` du 7020 sur la base exacte du démon installé avant) :
- `core_drain` : à l'arrêt normal et avant chaque relance, le cœur finit toutes les trames déjà poussées ;
- `core_unstick` : au démarrage (après un `kill -9`), un cœur occupé au compteur figé reçoit des zéros jusqu'à finir
  son groupe ; la surveillance fait de même si le cœur se fige en marche ;
- `push_recover` : si le DMA ne rend plus de tampon pendant 1 s, deux nouvelles tentatives, puis tampon recréé ;
- relance réessayée trois fois ; compteurs `dma.push_timeouts`, `tx_rebuilds`, `core_unsticks` dans `/status`.

Essai sur la carte (alimentation 4 DS 256-QAM par `ephy_client.py`, atténuation 89,75 dB) :

| Démon | 15 `kill -9` + relance | 10 `/set?restart=1` sous charge |
|---|---|---|
| ancien (md5 6c71fc1c) | 15 OK | **10 bloqués** (« core did not start ») |
| corrigé (md5 9aa8af6f) | 15 OK | **10 OK** |

Le démon corrigé a aussi débloqué, à son premier démarrage, le cœur laissé figé par l'ancien ; cinq cycles
lancement / `/set` / arrêt (SIGTERM ou `kill -9`) / relance sont passés sans erreur FPGA ni DMA. Juste après un
`kill -9`, le noyau garde le tampon DMA environ 1 s (« Device or resource busy ») : `S99edgephy` attend 3 s.

**Cœur HLS** : la version du 7020 (entrée de trames non bloquante, `EP_SEL_MAX`, cas « run 3 » du banc de test) est
portée dans `hls/` (ancienne en `*.avant-relance`), **ni simulée ni construite** : avec le démon corrigé, elle n'est
pas nécessaire pour ce défaut ; elle rendrait la relance sûre côté matériel.

## Construire

- csim / synthèse : `python3 ref/gen_ref.py hls/vec6 --sps 6` (tables + vecteurs ; sdr-cmts requis), puis dans
  `hls/` : `STEP=csim vitis_hls -f run_hls.tcl` (`STEP=all` pour exporter l'IP).
- Démon : `arm-linux-gnueabihf-gcc -O2 -I<sysroot>/include -L<sysroot>/lib -o edgephy_tx sw/edgephy_tx_relance.c
  -liio -lpthread -lm` (sysroot avec la libiio 0.26 de l'image Tezuka ; `us.c` est inclus par le source). Avec gcc
  11.4 (Ubuntu 22.04), on retrouve exactement le binaire installé (md5 9aa8af6f).
