# OpenWrt for the Phicomm K3C

**English** | [한국어](README.ko.md)

Unofficial OpenWrt port for the Phicomm K3C (Intel/Lantiq GRX350, 256 MiB RAM, 128 MiB NAND, WAVE500B Wi-Fi), with routing, NAT and Wi-Fi forwarding done by the hardware.

> [!WARNING]
> - This is not an official OpenWrt image. It has been tested on **one router, a K3C A1** with vendor firmware 33.1.33.197.
> - A mistake while flashing can leave a router that only starts again with a serial cable. You do this at your own risk.
> - Installing from the vendor firmware needs a serial adapter and can brick the router: see [docs/INSTALL.md](../docs/INSTALL.md). The images are also for routers that already run this port.

## Hardware versions

| Version | State |
|---|---|
| A1 | works, tested |
| B1, B1G, B2, C1 | **not tested, do not install.** An older public project ([paldier/K3C](https://github.com/paldier/K3C)) uses the same board description for A1, B1, B2 and C1, so they may well work |
| others (A2, C2, S1) | unknown |

If you have another version, open an issue with the output of `cat /proc/mtd` (partition names and sizes) and `sha256sum /opt/lantiq/wave/images/*` (firmware checksums) from the vendor firmware. **Those two outputs carry no per-unit data** and are safe to share. Do **not** post anything unique to your unit: a dump of a partition (the `calibration` and `dev_info` partitions above all), the MAC addresses shown by `ip link` or `fw_printenv ethaddr`, or a full NAND backup.

## What works

| Feature | State |
|---|---|
| 3 LAN ports, WAN, 1 Gbit/s | works |
| Wi-Fi 5 GHz and 2.4 GHz, WPA2, WPA3, several networks per radio | works |
| Hardware NAT for cable and Wi-Fi, CPU load a few percent | works |
| Hardware forwarding for IPv6, PPPoE, VLAN on WAN, DS-Lite | works against test servers; not tried on a real provider's line |
| Hardware QoS (LuCI: Status > K3C) | works, off by default |
| IPTV (igmpproxy) | works with test streams; not tried with a real provider |
| WireGuard, OpenVPN, IPsec (strongSwan) | included |
| Wireless extension: internet over another router's Wi-Fi | works, off by default, no IPv6 |
| Ad blocking (adblock-fast), UPnP, DDNS, SQM | included |
| USB file sharing, phone tethering over USB | included, **not tested with real devices** |
| 5 GHz channels 52-144 (DFS) | not offered |
| MU-MIMO | off (slower in our tests) |

Measured on the A1 in December 2026, in Mbit/s:

| Path | Download | Upload |
|---|---|---|
| Cable, IPv4 NAT | 941 | 937 |
| Cable, PPPoE | 935 | 932 |
| Cable, DS-Lite | 914 | 911 |
| Wi-Fi 5 GHz, 80 MHz, 2x2 laptop | about 525 | about 590 |

### Enabled by default

- **Hardware NAT/flow offload** (firewall `flow_offloading` and `flow_offloading_hw`): routing and NAT run in the switch hardware, which is what holds the cable speeds above at a few percent of CPU. Turn it off in Network > Firewall only if a feature needs the CPU to see every packet.
- **zram swap, 64 MB**: a compressed swap inside RAM (LZO), so the 256 MB do not become a hard wall under many connections or a heavy package. Change it with `system.@system[0].zram_size_mb` (0 turns it off).

### Known limits

- 2.4 GHz with an iPhone that has Bluetooth on: much better than it was, but still weak at a distance, up to "no internet connection".
- SQM does not work together with the hardware QoS, and hardware forwarding bypasses it.
- The Wi-Fi channel bands and power are set for Korea (country KR). Choose the country you are in: it decides the channels and the highest power.

## Firmware of the chip maker

The firmware of the Wi-Fi cards and of the wired ports may not be passed on, so **it is not in the images**. The router takes both from its own flash: the Wi-Fi files from the vendor firmware in bank B at the first start, the one for the wired ports from the `gphyfirmware` partition at every start.

- **Keep the vendor firmware in bank B.** Without it there is no Wi-Fi (Status > K3C says why).
- The files must match vendor firmware **33.1.33.197**, the version we tested; others are refused and Wi-Fi stays off (wired still works). There is no reliable public download for that exact version (Phicomm is defunct), so you usually cannot just "update to it" first.
- **If your unit has a different stock version:** the files are still your own unit's, so they may well work. Run `touch /etc/wav500.fw_any` and `/etc/init.d/k3c-wifi restart` to use them anyway, at your own risk. A wrong version cannot loop the boot — the crash guard turns Wi-Fi off after two bad starts. Please also open an issue with your version so its checksums can be added to the tested list.

## First start

- Address `192.168.1.1`, user `root`, password `root`
- Wi-Fi `k3c-2.4g` and `k3c-5g`, password `1234567890`

**Change both right away.** They are written here for everybody to read. An upgrade that keeps the settings keeps your passwords; a factory reset brings these back.

## Install

From the vendor firmware, over a serial console: [docs/INSTALL.md](../docs/INSTALL.md). Tested on the A1 only; it can brick the router.

### Release files

- `...-squashfs-sysupgrade.bin` — written into bank A (first install) and used for upgrades
- `...-initramfs-kernel.bin` — booted in RAM over UART for the first install (the entry point, in place of a factory image)
- `SHA256SUMS` — checksums
- `k3c-packages.tar.gz` — the package repository, also served on GitHub Pages; you normally use `apk`, not this file

There is **no full "factory" image on purpose.** Both banks share one UBI container that also holds the vendor firmware (bank B), the boot core, `data_vol` and this unit's Wi-Fi calibration. A whole-container image would erase all of that and leave no way back. The install writes only bank A's kernel and rootfs volumes and keeps the vendor firmware in bank B as the fallback.

## Upgrade

Download the `sysupgrade.bin` from the [releases](../../../releases) and compare it with `SHA256SUMS`. OpenWrt has to be in bank A and the vendor firmware in bank B; anything else is refused.

1. DirectConnect (the hardware path of the Wi-Fi) has to be off while the flash is written: `touch /etc/wav500.dcskip; reboot`
2. `sysupgrade /tmp/<image>.bin`
3. The new image starts **once on trial** — the router does not keep it until you say so. If it works, commit it: `fw_setenv update_chk 0`. If it fails, or you simply do not commit, the next restart boots the vendor firmware in bank B, so a bad upgrade cannot brick the router. If settings later lock you out, OpenWrt **failsafe mode** and other recovery steps are in [docs/INSTALL.md](../docs/INSTALL.md#recovery), and so is what the [lamp and the reset button](../docs/INSTALL.md#the-lamp-and-the-reset-button) do.

**The same in LuCI:** (1) Status > K3C, *Prepare a firmware upgrade (reboot without DirectConnect)*; (2) System > Backup / Flash Firmware, *Flash image...*, keep the settings, and compare the SHA256 it shows; never use *Force upgrade*; (3) when the router is back and works, Status > K3C, *Confirm this firmware*; (4) restart once more, which turns DirectConnect on again.

## Packages

Every release has a package repository of its own on GitHub Pages, and the image already points to it: `apk update`, `apk add <name>`, or LuCI, System > Software. What is built is listed in [`k3c/packages.txt`](../k3c/packages.txt); ask for more in an issue.

- **Do not add the official `mips_24kc` addresses.** Those programs use MIPS16 code, which this processor does not have; they end with "Bus error", and replacing a system package with one can stop the router from starting.
- Kernel modules fit only the image of the same release.
- The repositories of the last four releases are kept. Packages you installed yourself have to be installed again after an upgrade.

## Build

```
git clone <this repository> && cd <folder>
K3C_PACKAGES=1 k3c/build.sh
```

About 25 GB of disk space is needed. The image is in `bin/k3c-public`. For the repository address and more see the head of [`k3c/build.sh`](../k3c/build.sh). On GitHub the same script runs from [`k3c.yml`](workflows/k3c.yml), by hand or for a tag `k3c-*`.

## Thanks

- **Grische**: the intel-mips target this port is built on, [grische/openwrt](https://github.com/grische/openwrt), and the kernel work for these chips, [grische/linux](https://github.com/grische/linux)
- **ajb3296**: [openwrt-bluecave](https://github.com/ajb3296/openwrt-bluecave), origin of the Wi-Fi driver
- **paldier**: [K3C](https://github.com/paldier/K3C)
- the OpenWrt project

Written with the help of Claude (Anthropic) and tested on the real router. The licences are those of OpenWrt and its parts, mostly GPL-2.0.
