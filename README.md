# Tezuka timestamped firmware for the HamGeek "Fishball" Pluto+ (Zynq 7010 + AD9363)

*[Version française : README.fr.md](README.fr.md)*

Tezuka firmware build for the **HamGeek Fishball** board (Pluto+ clone: Zynq XC7Z010, AD9363 over
LVDS, 1 GB RAM, gigabit Ethernet, SD boot), with:

- **RX/TX sample timestamping** in the FPGA, as needed by **srsRAN (4G LTE)** and **osmo-trx
  (2G GSM)**, streamed over **gigabit Ethernet** (no USB needed);
- an **eco mode** that cuts idle heat: web UI on demand, AD9363 put to sleep when no client is
  connected, TX oscillator off when nothing transmits.

> ⚠️ Only for the Fishball Zynq **7010** board. Do not flash it on a PlutoSDR, Pluto+, LibreSDR or a
> 7020 board.

## Contents

| Path | What |
|---|---|
| `firmware/tezuka-fishball-ts.zip` | SD card image (copy the zip contents to the root of a FAT32 card) |
| `firmware/eco/` | eco mode scripts (included in the image), [README](firmware/eco/README.md) |
| `firmware/kernel-cpufreq/` | experiment: Tezuka kernel rebuilt with cpufreq (not used, no gain), [README](firmware/kernel-cpufreq/README.md) |
| `firmware/hdl/` | FPGA fixes: 8-bit TX (`ip_cs8=1`) and second TX channel (bitstream v5), loopback tests, [README](firmware/hdl/README.md) (French) |
| `srsran/` | Docker image: srsRAN 4G + timestamped SoapyPlutoSDR (patched: hostname discovery, 8-bit `ip_cs8`), config generator |
| `firmware/sdr_ip_gadget/` | patch and measurements of the optimised `sdr_ip_gadget` (UDP GSO) |
| `gsm/` | Docker image: osmo-trx-soapy + Osmocom stack, **ready to configure, nothing configured** |
| `docs/RESEAU-sdr.md` | network setup between the board and the PC (ports, firewall, tuning) |
| `docs/2G-osmocom.md`, `docs/ECO-energie.md` | 2G notes, eco mode measurements |
| `edgephy/` | **moved to the edge-phy repository** (2026-12-03, with its history): EuroDOCSIS edge PHY image (4 × J.83-A downstream in the FPGA, daemon, HLS cores), used as extra downstreams of the Pluto 7020 CMTS: 8 DS at 343-364 Mbit/s with sdr-cmts `--ds-gap 306e6:48e6`; restart fix of the daemon, [README](edgephy/README.md) (French) |
| `docs/VERIF-SUR-PLACE-7010.md` | on-site checklist when the board is gone from the network (French) |

Docs are in French; commands and config snippets are universal.

## What's in the SD image

- Tezuka fishball v0.3.24 (F5OEO) kernel and rootfs.
- `system_top.bin`: bitstream built from F5OEO's maia-sdr (`refactor` branch) **plus Phil
  Greenland's timestamping** (64-bit sample counter, timestamped cpack/upack), Maia kept.
- `system_top_tezuka.bin`: original Tezuka bitstream (no timestamps).
- `sdr_ip_gadget` daemon (fast UDP sample path, timestamped).
- Eco mode (`/usr/sbin/eco`, `eco.conf` at the root of the card).
- `devicetree.dtb`: Tezuka devicetree with **TX attenuation at maximum (89.75 dB) at boot**
  (`adi,tx-attenuation-mdB = <89750>` instead of 10 dB), so nothing is emitted until a program sets the
  TX gain. The original is kept as `devicetree_orig.dtb`.

To go back to the stock bitstream, **replace** `system_top.bin` with `system_top_tezuka.bin` (keep a
copy). Changing `bitstream_image` in `uEnv.txt` is not enough.

## Quick start

1. Copy the contents of `tezuka-fishball-ts.zip` to the root of a FAT32 microSD card and boot the board from it.
2. The board uses **DHCP**; find its address in your router leases (MAC `00:60:88:…`). For
   troubleshooting, use the serial console on the FT2232 USB port (115200 8N1, `root` / `analog`).
3. Recommended: single channel, less heat: `ssh root@<board-ip>` then `fw_setenv mode 1r1t; reboot`.
4. Check timestamping from a wired PC:
   ```bash
   SoapySDRUtil --probe="driver=plutosdr,hostname=<board-ip>,direct=1,timestamp_every=1920"
   # expect: Timestamps: YES
   ```
   This needs Phil Greenland's SoapyPlutoSDR (`sdr_gadget_timestamping` branch), which is already
   included in the Docker images.

### 4G (srsRAN)

```bash
cd srsran && docker compose build
PLUTO_IP=<board-ip> docker compose run --rm srsran probe
PLUTO_IP=<board-ip> PRB=6 docker compose run --rm srsran all     # EPC + eNB
```
Device args generated: `driver=plutosdr,hostname=<ip>,direct=1,timestamp_every=1920|3840|5760|11520,loopback=0`
(6 / 15 / 25 / 50 PRB), plus `ip_cs8=1` (8-bit samples, the default since 2026-11-30; `IP_CS8=0` for 16-bit, only up
to 15 PRB). See [srsran/README.md](srsran/README.md).

### 2G (osmo-trx)

```bash
cd gsm && docker compose build
PLUTO_IP=<board-ip> docker compose run --rm gsm probe
PLUTO_IP=<board-ip> docker compose run --rm gsm test-ts   # timestamped TX→RX loopback, no cable
```
osmo-trx device args: `driver=plutosdr,hostname=<ip>,direct=1,timestamp_every=2500,loopback=0`.
The BTS/BSC/MSC stack is installed with example configs but **not configured**. See [gsm/README.md](gsm/README.md).

### Network rules

Use a **wired** PC on the same LAN, use the IP address (not `pluto.local`), allow incoming UDP from
the board, and run Docker with `network_mode: host`. Details in `docs/RESEAU-sdr.md`.

## Eco mode (on by default)

| | Default |
|---|---|
| Tezuka/Maia web UI | stopped. Use `webui on` / `webui off` over SSH |
| AD9363 | sleeps after 30 s without any client and wakes up automatically on connection (+~1 s) |
| TX oscillator | off until the first TX sample |
| Orphan stream | if a client is killed without stopping its stream, `sdr_ip_gadget` is restarted after 2 minutes |
| Ethernet | always gigabit. Optional 100 Mbit/s while idle: `ETH_ECO`, off by default |

Measured: Zynq **77 °C → 65 °C** at idle (stock copper heatsink, no fan). The stock dashboard
scripts alone used ~25 % CPU; the eco daemon uses ~2.5 %. `eco etat` shows the state. All
settings and caveats: [firmware/eco/README.md](firmware/eco/README.md).

Also tried and dropped (no measurable gain): CPU frequency scaling 666↔333 MHz during sleep
(rebuilt kernel with cpufreq) and DDR3 auto power-down. Recipe and numbers:
[firmware/kernel-cpufreq/README.md](firmware/kernel-cpufreq/README.md) (French).

## Test results (2026-11-05 → 08)

- `Timestamps: YES` on RX and TX, gigabit link, 2 CPU cores.
- Timestamped loopback (`gsm test-ts`, 10,000 blocks of 1 ms): **9,999/9,999 RX blocks at exactly 1 ms**, 1R1T + eco mode.
- **srsRAN 4G up to 50 PRB (10 MHz) without overclock**: 8-bit I/Q packed by the FPGA (`IP_CS8=1`) and `sdr_ip_gadget` with UDP GSO. Busiest core: 72 % at 50 PRB (8-bit) and 25 PRB (16-bit), vs 90–91 % and ~150 late TX blocks per minute with the original gadget (real load, measured with an idle-loop meter: `top` is misleading here). Details in [srsran/README.md](srsran/README.md).
- Max timestamped RX rate: 8.3 MS/s (original) → 12.2 (GSO, 16-bit) → **17.4 MS/s** (GSO, 8-bit). See [firmware/sdr_ip_gadget/README.md](firmware/sdr_ip_gadget/README.md).
- **Bitstream v5 (2026-11-27)**: with the v3 bitstream, 8-bit transmit (`ip_cs8=1`) sent Q = 0 (real signal with a mirror image), and the second TX channel (2R2T) sent nothing at all (already the case in the original Tezuka bitstream). Both fixed and checked by AD9363 digital loopback and srsRAN 50 PRB runs; RX and 16-bit TX1 were not affected. Details in [firmware/hdl/README.md](firmware/hdl/README.md).
- FM reception identical to the stock Tezuka bitstream.

## 4G results with a phone (2026-11-30)

25 PRB, 8-bit, band 25, phone on cable: **downlink 10.8 → 18–22 Mbit/s, uplink BLER 45 % → 0–4 %** (downlink BLER
~25 % → 8–12 %).
- Cause: the board's Ethernet MAC (Zynq-7000 GEM) drops ~0.1–0.2 % of the UDP datagrams sent by the PC (receive FIFO
  overruns, worse when several blocks arrive back to back). The board daemon then dropped the whole TX block, and the
  DAC replayed its last 32 samples for 1 ms instead of going silent: the phone lost its timing, so the uplink failed.
- Fix 1, board (`sdr_ip_gadget` "zero-fill" mode, on by default in the SD image): an incomplete TX block is still sent
  on time, the missing datagrams replaced by zeros (~126 µs gap instead of 1 ms of garbage). Uplink BLER 41 → 2.6 %.
- Fix 2, PC (SoapyPlutoSDR, on by default in the Docker image): the datagrams of each block are spread over 30 % of
  its duration (2 at a time), which breaks srsenb's catch-up bursts. Fewer datagrams lost, downlink 15 → 18–22 Mbit/s.
- 16-bit at 25 PRB (~18,000 datagrams/s) stays beyond what the GEM can take: use 8-bit from 25 PRB up.
Details: [firmware/sdr_ip_gadget/README.md](firmware/sdr_ip_gadget/README.md) and [srsran/README.md](srsran/README.md).

## Known limitations

- The TX→RX loopback latency is constant within a session but changes between sessions (≈ 70–136
  samples). Not solved yet.
- Without `direct=1`, the driver goes through iiod: no timestamps (`Timestamps: NO`).
- Over-the-air tests must be done in a Faraday cage or over cable with attenuators.

## Credits

- [Tezuka firmware](https://github.com/F5OEO/tezuka_fw) and the maia-sdr fork: F5OEO.
- [Maia SDR](https://maia-sdr.org): Daniel Estévez.
- Timestamping HDL, `sdr_ip_gadget` and timestamped SoapyPlutoSDR: Phil Greenland (pgreenland).
- [osmo-trx_soapy](https://github.com/iliasam/osmo-trx_soapy): iliasam. srsRAN, Osmocom, Analog Devices HDL/Linux.

Each component keeps its own license.
