# sdr_ip_gadget optimisé (GSO UDP)

`sdr_ip_gadget` est le démon de Phil Greenland qui transporte les échantillons horodatés entre la
carte et le PC en UDP (`direct=1`). Version de base : [pgreenland/pluto-sdr-ip-gadget](https://github.com/pgreenland/pluto-sdr-ip-gadget)
commit `9b3864d`. Le binaire modifié est dans le ramdisk de l'image SD depuis la v0.2.0.

## Ce que change `sdr_ip_gadget-perf.patch`

| Changement | Effet |
|---|---|
| **UDP GSO** (`UDP_SEGMENT`) en réception RX | chaque tampon est remis au noyau en un seul message, découpé en paquets au dernier moment : la pile réseau n'est traversée qu'une fois pour ~40 paquets au lieu d'une fois par paquet. **Paquets identiques sur le réseau**, aucun changement côté PC. Repli automatique si le noyau refuse. |
| Réception TX par lots (`recvmmsg`) | après le premier paquet d'un tampon, les suivants sont lus d'un coup directement à leur place dans le tampon DMA (gain faible). |
| Cœur des threads réglable | `SDR_IP_GADGET_RX_CPU` / `SDR_IP_GADGET_TX_CPU` (défaut 1, comme l'original). Le cœur 0 fige le flux : ne pas l'utiliser. |

Désactivation pour comparer : `SDR_IP_GADGET_NO_GSO=1`, `SDR_IP_GADGET_NO_RECVMMSG=1`.

## Mesures (2026-11-08, carte sans overclock, srsRAN sur une VM en filaire)

Débit RX horodaté maximal (`SoapySDRUtil --rate`) :

| | Méch/s |
|---|---|
| gadget d'origine, 16 bits | 8,3 |
| gadget d'origine, overclock 950/600 | 11,4 |
| **GSO, 16 bits** | **12,2** |
| **GSO, 8 bits convertis par le FPGA** (`ip_cs8=1`) | **17,4** |

srsRAN 4G (moyenne sur 60 s, blocs TX arrivés en retard et rejetés par le FPGA) :

| | gadget d'origine | gadget v0.2.0 (GSO) |
|---|---|---|
| 25 PRB, 16 bits | cœur 0 74 %, **cœur 1 90 %** (147 blocs en retard / min) | cœur 0 65 %, **cœur 1 72 %** (0 / min) |
| 25 PRB, 8 bits | 48 %, 59 % (4 / min) | **41 %, 51 %** (1 / min) |
| 50 PRB, 8 bits | 75 %, **91 %**, saturé (152 / min) | **66 %, 72 %** (1 / min) |

Charge **réelle** mesurée par un compteur d'inactivité (un thread de priorité minimale par cœur, dont le
nombre d'itérations par seconde est comparé à celui de la carte au repos). Les pourcentages de `top` ou de
`/proc/stat` sont **faux** ici : le noyau compte le temps CPU par échantillonnage à chaque tic de 1 ms
(`CONFIG_TICK_CPU_ACCOUNTING`, `HZ=1000`) et le flux travaille lui aussi par tranches de 1 ms ; selon le
calage des deux horloges, qui dérive lentement, `top` affiche de 18 à 90 % pour la même charge.

Le mode 8 bits n'est pas dans le gadget : c'est le FPGA (logique CS8 de Tezuka, active quand le canal
Q est désactivé) qui range I et Q sur 8 bits ; le pilote SoapyPlutoSDR patché (`ip_cs8=1`, voir
`../../srsran/soapy-ip-cs8.patch`) n'ouvre que le canal 0. Voir [`../../srsran/README.md`](../../srsran/README.md).

## Compiler

```bash
git clone https://github.com/pgreenland/pluto-sdr-ip-gadget.git && cd pluto-sdr-ip-gadget && git checkout 9b3864d
patch -p1 < sdr_ip_gadget-perf.patch
patch -p1 < sdr_ip_gadget-zerofill.patch    # mode zéro, actif par défaut (voir plus bas)
# compilation croisée ARM avec libiio 0.26 (sysroot) :
mkdir build-arm && cd build-arm
cmake .. -DCMAKE_C_COMPILER=arm-linux-gnueabihf-gcc \
         -DCMAKE_C_FLAGS="-I<sysroot>/include -O2" -DCMAKE_EXE_LINKER_FLAGS="-L<sysroot>/lib"
make
```

## Mode zéro pour les datagrammes TX perdus (2026-11-30, installé sur le 7010 et dans le zip le 2026-11-30)

Installation : `uramdisk.image.xz` = ramdisk précédent du zip + une archive cpio ajoutée (`usr/sbin/sdr_ip_gadget`,
md5 20c0306f…, 0755 ; `.work/rd/extra3-zerofill.cpio`, en-tête u-boot recalculé par `.work/mkuimg.py`). Ramdisk md5
b2fbf420…, sha256 7aba035b…. Sur la carte : anciens fichiers gardés en `/boot/uramdisk.image.xz.avant-zf` (md5
095701de…) et `/boot/sdr_ip_gadget.avant-zf` (md5 341dca23…). Revenir en arrière : remettre `.avant-zf` à la place
de `uramdisk.image.xz` puis `reboot`, ou sans redémarrer : `SDR_IP_GADGET_ZEROFILL=0`. Zip régénéré (sha256 3f8f58f7…),
`system_top.bin` du zip toujours en v5.

`sdr_ip_gadget-zerofill.patch` (à appliquer après `sdr_ip_gadget-perf.patch`) : **par défaut** (mode 1, avec
horodatage), un bloc TX auquel il manque des datagrammes part quand même, à l'heure, les datagrammes manquants
remplacés par des zéros. `SDR_IP_GADGET_ZEROFILL=2` : tout le bloc incomplet est mis à zéro (silence) ;
`SDR_IP_GADGET_ZEROFILL=0` : comportement d'origine. D'origine, un bloc incomplet est jeté (le CNA rejoue alors ses 32 derniers échantillons
pendant tout le bloc) et une perte du dernier datagramme, ou deux datagrammes inversés, coûtent un bloc de plus.
Le mode zéro passe par `recvmsg` datagramme par datagramme (pas de lot `recvmmsg`) et écrit ses compteurs toutes les
5 s dans `/tmp/sdr_ip_gadget_tx.stats`. Le pilote Soapy envoie le dernier datagramme de chaque bloc avec
`sizeof(data_ip_hdr_t)` octets de trop (lus après son tampon) : le chemin d'origine les tronque, le mode zéro aussi
depuis la 2e version (la 1re, md5 667d51cd, rejetait ce datagramme et mettait 1/8 de chaque bloc à zéro).
`zerofill-test.c` : essai hors carte (`iio` simulé ; se compile avec la source patchée dans `../ip-gadget` et un
`iio.h` factice, `zerofill-test-iio.h` ; commandes en tête du fichier), blocs fabriqués comme Soapy ou rejeu d'une capture `tcpdump`. Résultat : modes 1 et 2 sans bloc
perdu ni invalide ; d'origine, 6 blocs perdus sur 7 dans le même scénario.
Rejeu d'une capture réelle (srsenb 25 PRB 8 bits, 20 000 datagrammes, 2 500 blocs) : sans perte, blocs identiques
bit à bit au chemin d'origine ; avec 0,46 % de datagrammes jetés exprès, mode 1 = 2 500 blocs, seuls les datagrammes
perdus à zéro, aucun faux (d'origine : 155 blocs perdus). Au passage : un tiers des datagrammes srsenb en 8 bits sont
entièrement nuls.
Essai avec le téléphone (2026-11-30, 25 PRB 8 bits) : d'origine DL 28 % / UL 41 % ; mode 2 : 17 % / 36 % ;
**mode 1 : 22 % / 2,6 %**, UL SNR 17,8 → 28,6 dB. La boucle du CNA sur les blocs jetés décalait le téléphone.

`sdr_ip_gadget-gsopace.patch` (**essayé, non retenu**) : émission RX de la carte lissée. `SDR_IP_GADGET_GSO_SEGS=n` (datagrammes par message
GSO, au lieu du tampon entier) et `SDR_IP_GADGET_TX_GAP_US=g` (écart entre messages). Le DMA du GEM est partagé entre
émission et réception : un tampon envoyé d'un coup retarde la réception et fait déborder son FIFO (essais `udpburst`).
Sans les variables, rien ne change. Résultat (25 PRB 8 bits, sans UE, rx_overruns sur 10 s) : d'origine +107,
GSO_SEGS 2 sans écart +105, GSO_SEGS 2 écart 100 µs +360, GSO_SEGS 4 écart 250 µs +608. Étaler l'émission de la
carte aggrave (elle chevauche alors plus de rafales entrantes) ; le lissage côté PC (Soapy, `tc fq`) n'aide pas non
plus. Les ~0,1-0,2 % de pertes restantes sont acceptées : le mode zéro les rend presque inoffensives.
Binaire ARM retenu (perf + mode zéro par défaut, sans lissage GSO) : VM `/tmp/gadget-def/ip-gadget/build-arm/sdr_ip_gadget`,
md5 20c0306f…. Essais précédents : 3020d739 (mode zéro v2 sur variable), d9a5fbfa (+ lissage GSO).

`udpburst.c` : rafales UDP vers un port fermé de la carte, pour mesurer `rx_overruns` sans srsenb.
