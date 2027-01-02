# Installing over UART (serial console)

[한국어](INSTALL.ko.md)

This is how to put OpenWrt on a K3C that still runs the vendor firmware, with a
USB-to-serial adapter. There is no way yet that needs no serial adapter: the one
we tried (changing the boot command from a root shell opened through the
vendor's UDP backdoor) reorders the boot environment and bricks the router, and
only a serial console brings it back. So a serial adapter is also your safety
net — have it before you start.

> [!WARNING]
> - You write the router's flash. A mistake can leave it dead until you recover
>   it over serial. **Do this only on a K3C you can afford to lose.**
> - Tested on a **K3C A1** only. Do not install on another hardware version.
> - What we verified: the RAM boot over UART, and OpenWrt running from flash
>   bank A. The last step (writing bank A) we did from a shell, not the serial
>   console — the commands are the same, but the whole path end to end over
>   serial was not walked in one go.

## What you need

- A USB-to-serial adapter, **3.3 V**, 115200 8N1. A 5 V adapter can damage the board.
- The serial header on the board is **J3** (4 pads). **Do not connect the 3.3 V pad**, only GND, TX and RX (TX to RX, crossed). The pad order is not documented here; find GND and the two data pads with a meter before connecting.
- A PC with a wired Ethernet port and a TFTP server.
- The release files: `...-initramfs-kernel.bin` (runs in RAM) and `...-squashfs-sysupgrade.bin` (goes into flash). Check them against `SHA256SUMS`.

Keep a full NAND backup if you can make one; without the vendor firmware in bank B there is no Wi-Fi, and recovery is harder.

## 1. TFTP server on the PC

Put the RAM image where the TFTP server serves it, as `k3c.bin`, and give the wired port a fixed address:

```
# the address and commands depend on your OS; on Linux roughly:
sudo ip addr add 192.168.2.100/24 dev eth0
# serve the folder that holds k3c.bin with any tftpd
```

Turn the PC firewall off for the test.

## 2. Open the case and connect the serial console

Warm the rubber pads on the underside with a hair dryer and peel them off; the
screws are under them. Undo the screws, then slide the case apart from both
sides. Work gently — how many screws there are and exactly where is not
documented here.

The serial header is **J3**, 4 pads in a row. The board labels them in silk
from one end: **TX, RX, GND, VCC**. **3.3 V, 115200 8N1** (measured on our A1;
115200 8N1 also shown in Tenable's board photo, see References). Leave VCC open.

1. With the router **unplugged**, wire it crossed: GND to GND, the adapter's
   **TX to the board's RX pad**, and the adapter's **RX to the board's TX pad**
   (the silk labels are named from the board's side, so the data lines cross).
   Leave VCC unconnected. If the silk is hard to read, swapping the two data
   lines does no harm — try the other way if nothing shows.
2. Connect the PC's Ethernet to a LAN jack of the K3C.
3. Open the console, logging to a file:
   ```
   screen -L /dev/ttyUSB0 115200
   ```
4. Power on and press a key within the few seconds of `Hit any key to stop autoboot`. If you miss it the vendor firmware boots (and turns the Wi-Fi on — a community warning says serial while the 2.4 GHz radio is live may harm the chip, so catch the countdown).

## 3. Boot the image in RAM

At the U-Boot prompt:

```
setenv ipaddr 192.168.2.1
setenv serverip 192.168.2.100
ping 192.168.2.100
tftpboot 0x84000000 k3c.bin
bootm 0x84000000
```

**Do not run** `saveenv`, `run ubi_init`, `run net_flash`, `nand erase/write`, `ubi write/remove` here — they write or erase the flash. RAM boot writes nothing; a power cycle returns to the vendor firmware.

OpenWrt comes up on `192.168.1.1`. Set the PC's wired port to DHCP (or a `192.168.1.x` address) and `ssh root@192.168.1.1` (password `root`). If SSH does not answer, move the cable to another LAN jack (not WAN).

## 3b. Back up the stock firmware first

Do this from the RAM shell, before you write anything. The install only
rewrites bank A and leaves the vendor firmware in bank B, but a full backup is
your way back if a bank gets damaged, and it holds the only copy of this
unit's Wi-Fi calibration. We verified that the RAM shell can read the stock
partitions; dumping the whole NAND over this path was not walked end to end.

> The backup contains this unit's MAC addresses and RF calibration. **Keep it
> private, do not share it.**

From the PC (OpenWrt is at `192.168.1.1`):

```
# list the partitions and their numbers
ssh root@192.168.1.1 cat /proc/mtd

# each partition, with its spare (OOB) area, streamed to the PC
ssh root@192.168.1.1 nanddump -o /dev/mtd0 > mtd0.oob.bin   # the boot loader
ssh root@192.168.1.1 nanddump -o /dev/mtd1 > mtd1.oob.bin   # ubootconfigA (environment)
ssh root@192.168.1.1 nanddump -o /dev/mtd2 > mtd2.oob.bin   # ubootconfigB
ssh root@192.168.1.1 nanddump -o /dev/mtd8 > mtd8.oob.bin   # system_sw: both banks
# ...repeat for every line of /proc/mtd
```

- The partition numbers above are examples; use the numbers from `cat /proc/mtd`.
- `nanddump -o` keeps the spare area, which matters for a faithful restore. A
  plain `ssh root@192.168.1.1 cat /dev/mtd8 > mtd8.bin` works too but drops it.
- To restore later: the `uboot` partition is raw (`nandwrite`), the others are
  UBI (`ubiformat` / `ubiupdatevol`). Restore only if a bank is damaged.

## 4. Install into the inactive bank

The vendor firmware lives in bank B; OpenWrt goes into the empty bank A, and bank B stays as the fallback. In the RAM shell, first look:

```
cat /proc/cmdline                    # note active_bank (B) and update_chk (2)
cat /sys/class/mtd/mtd8/subpagesize  # must be 2048
ubinfo -a                            # volumes kernelA/B, rootfsA/B, bootcoreA/B, data_vol
```

Copy the sysupgrade image to `/tmp` (scp from the PC), unpack it and write bank A:

```
cd /tmp && tar xf *-squashfs-sysupgrade.bin
D=/tmp/sysupgrade-phicomm_k3c-a1
# recreate bank A volumes (never touch kernelB/rootfsB/bootcore*/data_vol)
ubirmvol /dev/ubi0 --name=rootfsA 2>/dev/null
ubirmvol /dev/ubi0 --name=kernelA 2>/dev/null
ubimkvol /dev/ubi0 --name=kernelA --size=$(wc -c < "$D/kernel")
ubimkvol /dev/ubi0 --name=rootfs  --size=$(wc -c < "$D/root")   # the root volume MUST be "rootfs"
ubimkvol /dev/ubi0 --name=rootfs_data --type=dynamic --maxavail
# write, by volume id from ubinfo -a
ubiupdatevol /dev/ubi0_<kernelA id> "$D/kernel"
ubiupdatevol /dev/ubi0_<rootfs id>  "$D/root"
sync
```

## 5. One-shot trial boot, then commit

Arm a trial of bank A. If it fails to come up, the next boot returns to the vendor firmware on its own:

```
fw_setenv loadaddr 0x84000000
fw_setenv update_chk 3        # boot A once; the loader saves "next boot B" before trying it
fw_printenv update_chk        # must read 3
reboot
```

Bank A boots OpenWrt. From a device on its Wi-Fi or LAN ports, LuCI is at `http://k3c.local` (or `http://192.168.1.1`). The name follows the host name: a router set up with an earlier image keeps its old one until you change it under System > System. When it works, make it permanent:

```
fw_setenv update_chk 0
```

If it does not come up, power-cycle: the router returns to the vendor firmware.

**Why this is safe.** This one-shot trial is how every install *and upgrade*
works. Until you run `fw_setenv update_chk 0`, the new image is only on trial:
a reboot, a power cut, or an image that never reaches the network each send the
next boot back to the vendor firmware in bank B. Nothing sticks until you commit.

## The lamp and the reset button

| Front lamp | Meaning |
|---|---|
| steady red, right after power-on | the boot loader runs, OpenWrt has not started yet |
| blinking blue | starting, or writing firmware: wait |
| steady blue | running |
| blinking red | failsafe mode, or the reset button has been held for 5 seconds |

| Reset button, while the router runs | |
|---|---|
| shorter than 1 second | restart |
| 1 to 4 seconds | nothing |
| 5 seconds or longer | factory reset: hold it until the lamp blinks red, then let go |

**Do not hold the button while the lamp is steady red.** After more than 4 seconds the vendor boot loader starts a firmware update page of its own instead of OpenWrt. We do not know where it writes: **do not upload anything there.** A power cycle leaves it.

## Recovery

- **Back to the vendor firmware:** at the U-Boot prompt `run switchbankB`, or from OpenWrt `fw_setenv update_chk 2; reboot`. Bank B is untouched.
- **Nothing boots (e.g. the boot environment got reordered):** at the U-Boot prompt `run flash_flash` boots the vendor firmware once; then `saveenv` twice writes both environment copies back in order. This is why the serial adapter is the safety net.
- **Settings lock you out (no LuCI or SSH):** start OpenWrt's **failsafe mode**. Turn the power off and on and keep tapping the reset button, about once a second, short taps, until the lamp blinks red quickly. Connect a PC to the jack LAN1, give it the address 192.168.1.2 and log in with `ssh root@192.168.1.1`, no password (entering the mode by the button is tested on the K3C, this login is the standard OpenWrt way and not tried here). Then `mount_root` and repair the settings in `/etc/config`, or `firstboot -y && reboot` to erase them all. There is no Wi-Fi in this mode. Without the button: press `f` and Enter on the serial console when it asks early in the boot.
- **Start over (factory reset):** hold the reset button for 5 seconds as above, or run `firstboot -y && reboot`. It erases the settings and the packages you added, and brings back the default passwords. The firmware in both banks stays.
- **Wi-Fi stays off after several power cuts:** after two starts in a row that lasted less than 2 minutes the router leaves the Wi-Fi off, in case it was the cause. Over the cable: `rm /etc/wav500.tries; reboot`.
- **Both banks damaged:** restore the NAND backup. The `uboot` partition is never written, so U-Boot itself stays alive.

## References

- OpenWrt forum thread: <https://forum.openwrt.org/t/phicomm-k3c-router/9864>
- Hardware data: <https://deviwiki.com/wiki/Phicomm_K3C>
- UART header J3 (board photo, pad order and 115200 8N1): Tenable TRA-2022-01, <https://www.tenable.com/security/research/tra-2022-01>
