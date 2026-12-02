# Firmware Tezuka horodaté pour le Pluto+ « Fishball » de HamGeek (Zynq 7010 + AD9363)

*[English version: README.md](README.md)*

Firmware Tezuka pour la carte **HamGeek Fishball** (clone Pluto+ : Zynq XC7Z010, AD9363 en LVDS,
1 Go de RAM, Ethernet gigabit, démarrage sur SD), avec :

- l'**horodatage des échantillons RX/TX** dans le FPGA, nécessaire à **srsRAN (4G LTE)** et
  **osmo-trx (2G GSM)**, transmis par **Ethernet gigabit** (pas besoin d'USB) ;
- un **mode éco** qui réduit la chauffe au repos : interface web à la demande, AD9363 en sommeil
  quand aucun logiciel n'est connecté, oscillateur TX coupé quand rien n'émet.

> ⚠️ Uniquement pour la carte Fishball Zynq **7010**. Ne pas l'installer sur un PlutoSDR, un Pluto+,
> une LibreSDR ou une carte 7020.

## Contenu

| Chemin | Rôle |
|---|---|
| `firmware/tezuka-fishball-ts.zip` | image de carte SD (copier le contenu du zip à la racine d'une carte FAT32) |
| `firmware/eco/` | scripts du mode éco (inclus dans l'image), [README](firmware/eco/README.md) |
| `firmware/kernel-cpufreq/` | essai : noyau Tezuka recompilé avec cpufreq (non retenu, pas de gain), [README](firmware/kernel-cpufreq/README.md) |
| `firmware/hdl/` | correctifs FPGA : émission 8 bits (`ip_cs8=1`) et 2e voie TX (bitstream v5), tests de rebouclage, [README](firmware/hdl/README.md) |
| `srsran/` | image Docker : srsRAN 4G + SoapyPlutoSDR horodaté (patché : découverte par hostname, 8 bits `ip_cs8`), génération de la config |
| `firmware/sdr_ip_gadget/` | patch et mesures du `sdr_ip_gadget` optimisé (GSO UDP) |
| `gsm/` | image Docker : osmo-trx-soapy + pile Osmocom, **prête à configurer, rien n'est configuré** |
| `docs/RESEAU-sdr.md` | réseau entre la carte et le PC (ports, pare-feu, réglages) |
| `docs/2G-osmocom.md`, `docs/ECO-energie.md` | notes 2G, mesures du mode éco |
| `edgephy/` | **déplacé dans le dépôt edge-phy** (2026-12-03, avec l'historique) : image edge PHY EuroDOCSIS (4 × J.83-A descendants dans le FPGA, démon, cœurs HLS), utilisée en descendants supplémentaires du CMTS du Pluto 7020 : 8 DS à 343-364 Mbit/s avec sdr-cmts `--ds-gap 306e6:48e6` ; correctif de relance du démon, [README](edgephy/README.md) |
| `docs/VERIF-SUR-PLACE-7010.md` | vérifications sur place quand la carte a disparu du réseau |

## Contenu de l'image SD

- Noyau et rootfs Tezuka fishball v0.3.24 (F5OEO).
- `system_top.bin` : bitstream construit à partir du maia-sdr de F5OEO (branche `refactor`) **avec
  l'horodatage de Phil Greenland** (compteur 64 bits, cpack/upack horodatés), Maia conservé.
- `system_top_tezuka.bin` : bitstream Tezuka d'origine (sans horodatage).
- Démon `sdr_ip_gadget` (chemin UDP rapide et horodaté), avec GSO UDP (voir `firmware/sdr_ip_gadget/`).
- Mode éco (`/usr/sbin/eco`, `eco.conf` à la racine de la carte).
- `devicetree.dtb` : devicetree Tezuka avec l'**atténuation TX au maximum (89,75 dB) au démarrage**
  (`adi,tx-attenuation-mdB = <89750>` au lieu de 10 dB) : rien n'est émis tant qu'un logiciel ne règle
  pas le gain TX. L'original est gardé sous `devicetree_orig.dtb`.

Pour revenir au bitstream d'origine, **remplacer** `system_top.bin` par `system_top_tezuka.bin` (en
gardant une copie). Changer `bitstream_image` dans `uEnv.txt` ne suffit pas.

## Démarrage rapide

1. Copier le contenu de `tezuka-fishball-ts.zip` à la racine d'une microSD FAT32, puis démarrer la carte dessus.
2. La carte est en **DHCP** : trouver son adresse dans les baux du routeur (MAC `00:60:88:…`). En cas
   de souci, utiliser la console série sur le port USB du FT2232 (115200 8N1, `root` / `analog`).
3. Conseillé (une seule voie, moins de chauffe) : `ssh root@<ip-carte>` puis `fw_setenv mode 1r1t; reboot`.
4. Vérifier l'horodatage depuis un PC en filaire :
   ```bash
   SoapySDRUtil --probe="driver=plutosdr,hostname=<ip-carte>,direct=1,timestamp_every=1920"
   # attendu : Timestamps: YES
   ```
   Il faut le SoapyPlutoSDR de Phil Greenland (branche `sdr_gadget_timestamping`), déjà inclus
   dans les images Docker.

### 4G (srsRAN)

```bash
cd srsran && docker compose build
PLUTO_IP=<ip-carte> docker compose run --rm srsran probe
PLUTO_IP=<ip-carte> PRB=6 docker compose run --rm srsran all     # EPC + eNB
```
Arguments générés : `driver=plutosdr,hostname=<ip>,direct=1,timestamp_every=1920|3840|5760|11520,loopback=0`
(6 / 15 / 25 / 50 PRB), plus `ip_cs8=1` (échantillons 8 bits, par défaut depuis le 2026-11-30 ; `IP_CS8=0` pour le
16 bits, seulement jusqu'à 15 PRB). Voir [srsran/README.md](srsran/README.md).

### 2G (osmo-trx)

```bash
cd gsm && docker compose build
PLUTO_IP=<ip-carte> docker compose run --rm gsm probe
PLUTO_IP=<ip-carte> docker compose run --rm gsm test-ts   # bouclage TX→RX horodaté, sans câble
```
Arguments osmo-trx : `driver=plutosdr,hostname=<ip>,direct=1,timestamp_every=2500,loopback=0`.
La pile BTS/BSC/MSC est installée avec des configs d'exemple mais **n'est pas configurée**. Voir
[gsm/README.md](gsm/README.md).

### Règles réseau

PC **en filaire** sur le même réseau local, utiliser l'adresse IP (pas `pluto.local`), autoriser
l'UDP entrant venant de la carte, Docker en `network_mode: host`. Détails dans `docs/RESEAU-sdr.md`.

## Mode éco (actif par défaut)

| | Par défaut |
|---|---|
| Interface web Tezuka/Maia | arrêtée. En SSH : `webui on` / `webui off` |
| AD9363 | en sommeil après 30 s sans client, réveil automatique à la connexion (+~1 s) |
| Oscillateur TX | coupé jusqu'au premier échantillon émis |
| Flux orphelin | si un logiciel est tué sans arrêter son flux, `sdr_ip_gadget` est relancé au bout de 2 minutes |
| Ethernet | toujours en gigabit. Option 100 Mbit/s au repos : `ETH_ECO`, désactivée |

Mesuré : Zynq **77 °C → 65 °C** au repos (dissipateur cuivre d'origine, sans ventilateur). Les
scripts du tableau de bord d'origine prenaient à eux seuls ~25 % du CPU ; le démon éco en prend
~2,5 %. `eco etat` affiche l'état. Réglages et limites : [firmware/eco/README.md](firmware/eco/README.md).

Essayé puis écarté (aucun gain mesurable) : fréquence CPU 666↔333 MHz pendant le sommeil (noyau
recompilé avec cpufreq) et power-down automatique de la DDR3. Recette et chiffres :
[firmware/kernel-cpufreq/README.md](firmware/kernel-cpufreq/README.md).

## Résultats des tests (2026-11-05 → 08)

- `Timestamps: YES` en RX et en TX, lien gigabit, 2 cœurs CPU.
- Bouclage horodaté (`gsm test-ts`, 10 000 blocs de 1 ms) : **9 999/9 999 blocs RX à 1 ms exactement**, en 1R1T + mode éco.
- **srsRAN 4G jusqu'à 50 PRB (10 MHz) sans overclock** : I/Q 8 bits rangés par le FPGA (`IP_CS8=1`) et `sdr_ip_gadget` avec GSO UDP. Cœur le plus chargé : 72 % à 50 PRB (8 bits) comme à 25 PRB (16 bits), contre 90–91 % et ~150 blocs TX en retard par minute avec le gadget d'origine (charge réelle, mesurée par un compteur d'inactivité : `top` est trompeur ici). Détails dans [srsran/README.md](srsran/README.md).
- Débit RX horodaté maximal : 8,3 Méch/s (origine) → 12,2 (GSO, 16 bits) → **17,4 Méch/s** (GSO, 8 bits). Voir [firmware/sdr_ip_gadget/README.md](firmware/sdr_ip_gadget/README.md).
- **Bitstream v5 (2026-11-27)** : avec le bitstream v3, l'émission 8 bits (`ip_cs8=1`) envoyait Q = 0 (signal réel avec image miroir), et la 2e voie TX (2R2T) n'émettait rien du tout (déjà le cas dans le bitstream Tezuka d'origine). Les deux sont corrigés, vérifiés par rebouclage numérique AD9363 et des essais srsRAN 50 PRB ; réception et TX1 16 bits non touchés. Détails dans [firmware/hdl/README.md](firmware/hdl/README.md).
- Réception FM identique à celle du bitstream Tezuka d'origine.

## Résultats 4G avec un téléphone (2026-11-30)

25 PRB, 8 bits, bande 25, téléphone en câble : **voie descendante 10,8 → 18-22 Mbit/s, BLER montante 45 % → 0-4 %**
(BLER descendante ~25 % → 8-12 %).
- Cause : la carte réseau de la carte (GEM du Zynq-7000) perd ~0,1-0,2 % des datagrammes UDP envoyés par le PC
  (débordements de son FIFO de réception, pires quand plusieurs blocs arrivent d'affilée). Le démon de la carte jetait
  alors tout le bloc TX, et le CNA rejouait ses 32 derniers échantillons pendant 1 ms au lieu de se taire : le téléphone
  perdait sa synchronisation, d'où les erreurs montantes.
- Correctif 1, carte (`sdr_ip_gadget` en « mode zéro », actif par défaut dans l'image SD) : un bloc TX incomplet part
  quand même, à l'heure, les datagrammes manquants remplacés par des zéros (trou de ~126 µs au lieu d'1 ms de boucle).
  BLER montante 41 → 2,6 %.
- Correctif 2, PC (SoapyPlutoSDR, actif par défaut dans l'image Docker) : les datagrammes de chaque bloc sont étalés
  sur 30 % de sa durée (2 par 2), ce qui casse les rafales de rattrapage de srsenb. Moins de pertes, voie descendante
  15 → 18-22 Mbit/s.
- En 16 bits à 25 PRB (~18 000 datagrammes/s), le GEM ne suit pas : utiliser le 8 bits dès 25 PRB.
Détails : [firmware/sdr_ip_gadget/README.md](firmware/sdr_ip_gadget/README.md) et [srsran/README.md](srsran/README.md).

## Limites connues

- La latence de bouclage TX→RX est constante pendant une session mais change d'une session à
  l'autre (≈ 70 à 136 échantillons). Non résolu.
- Sans `direct=1`, le pilote passe par iiod : pas d'horodatage (`Timestamps: NO`).
- Les tests en émission réelle se font en cage de Faraday ou en liaison câblée avec atténuateurs.

## Remerciements

- [Firmware Tezuka](https://github.com/F5OEO/tezuka_fw) et fork maia-sdr : F5OEO.
- [Maia SDR](https://maia-sdr.org) : Daniel Estévez.
- HDL d'horodatage, `sdr_ip_gadget` et SoapyPlutoSDR horodaté : Phil Greenland (pgreenland).
- [osmo-trx_soapy](https://github.com/iliasam/osmo-trx_soapy) : iliasam. srsRAN, Osmocom, HDL et Linux d'Analog Devices.

Chaque composant garde sa propre licence.
