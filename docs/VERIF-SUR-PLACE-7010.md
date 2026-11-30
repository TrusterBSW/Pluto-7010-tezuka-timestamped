# Carte absente du réseau : vérifications sur place

Rédigé le 2026-11-29 : le Fishball 7010 avait décroché pendant un essai srsRAN en 16 bits à 25 PRB (« No route to
host ») et ne revenait pas après deux coupures de courant de 20 s (aucune entrée ARP, aucun bail DHCP pour la MAC
`00:60:88:…`). Issue : il est revenu après une coupure de 60 s (120 s une autre fois). Ce n'était pas un plantage :
au-delà d'environ 15 000 datagrammes/s reçus, la réception Ethernet de la carte (GEM du Zynq-7000) se fige, noyau
vivant. Rester en 8 bits à partir de 25 PRB (réglage par défaut de `srsran/`).
Si la carte ne revient pas, **suspects, dans l'ordre :** alimentation ou PoE, carte SD (coupures franches carte
allumée), surchauffe ou matériel.

Ne rien réparer avant d'avoir noté l'état et, pour la SD, fait une image de sauvegarde.

## 1. Regarder avant de toucher

- LED d'alimentation de la carte : allumée ou éteinte ?
- LED de lien Ethernet, sur la prise de la carte et sur le port du switch.
- PoE : état et puissance du port côté switch ou injecteur, LED du séparateur PoE éventuel.
- Dissipateur : brûlant ? Si oui, laisser refroidir 15 min avant le reste (pas de ventilateur).

## 2. Un démarrage avec la console série

Brancher l'USB du FT2232 de la carte sur un PC, puis :

```bash
picocom -b 115200 --logfile 7010-boot.log /dev/ttyUSB1   # sinon /dev/ttyUSB0 ; 8N1, sans contrôle de flux
```

Couper puis remettre l'alimentation du 7010 et garder tout le journal (`7010-boot.log`).

| Ce qu'on voit | Lecture | Suite |
|---|---|---|
| Rien, LED d'alimentation éteinte | alimentation ou PoE | mesurer la tension, essayer une autre alimentation |
| Rien, LED allumée | le premier chargeur ne démarre pas (SD mal enfoncée ou illisible) | étape 3 |
| U-Boot s'arrête sur une erreur de lecture, de CRC ou de chargement du FPGA | contenu de la SD abîmé | étape 3 |
| Le noyau panique ou redémarre en boucle | à noter | garder le journal, étape 3 |
| Linux arrive au login | la carte vit : c'est le réseau | étape 4 |

## 3. Carte SD (sur un PC, carte retirée du 7010)

1. Faire d'abord une image : `sudo dd if=/dev/sdX of=7010-sd-2026-11-29.img bs=4M status=progress`.
2. Vérifier sans réparer : `sudo fsck.vfat -n /dev/sdX1`.
3. Monter en lecture seule et comparer les fichiers de démarrage au zip `firmware/tezuka-fishball-ts.zip`
   (sha256 des 16 premiers caractères) :

   | Fichier | Taille | sha256 |
   |---|---|---|
   | `BOOT.bin` | 786 272 | 9060daba406244e4 |
   | `uImage` | 4 672 445 | d5422d17e225e545 |
   | `uramdisk.image.xz` (depuis le 2026-11-30, gadget mode zéro) | 18 644 272 | 7aba035ba7d21c27 |
   | `uramdisk.image.xz` (avant, gardé en `.avant-zf`) | 18 615 088 | 82b734b1d5487bb5 |
   | `devicetree.dtb` | 24 720 | 3035ba2d66927215 |
   | `system_top.bin` (v6, sur le 7010 depuis le 2026-11-28) | 1 152 448 | 1837acefc54a36a0 |
   | `system_top.bin` (v5, celui du zip) | 1 181 088 | 6641c8a65a6aeb9f |

   `uEnv.txt` peut différer légitimement (bootargs modifiés à la main).
4. Pour départager la SD de la carte, le plus simple : démarrer sur une autre microSD préparée avec le zip
   (FAT32, contenu du zip à la racine). Si le 7010 revient, la SD d'origine est en cause. Recopier alors
   les fichiers abîmés depuis le zip (bitstream v6 : `/boot/system_top_v6.bin` d'une SD saine, ou recompilé avec
   `firmware/hdl/0003-…patch`).
   Garder les fichiers propres à cette SD : `bascule.sh`, bitstreams edgeQAM et edge PHY, fichiers `*.conf`.

## 4. Si Linux démarre mais reste injoignable

Se connecter en `root` / `analog` sur la console série, puis :

```bash
ip -br addr; ethtool eth0 | grep -e Speed -e Link      # lien et vitesse
dmesg | grep -i -e macb -e eth0 -e phy | tail -20
udhcpc -i eth0                                        # demande DHCP à la main
cat /sys/bus/iio/devices/iio:device*/in_temp0_raw 2>/dev/null; uptime
fw_printenv mode
```

Ensuite, essayer un autre câble et un autre port du switch.
