# wav500 (Phicomm K3C Wi-Fi)

Driver: src/, from https://github.com/ajb3296/openwrt-bluecave (GPL-2.0-only,
commit a3cc5103b232aa85f404ba87b5ee19931f20d172), adapted to the K3C.

The firmware of the cards (11 files, FW_5.4.0, listed in files/firmware.sha256) is
Intel's and must not be passed on, so firmware/ is not tracked. There are two ways:

- firmware/ holds all 11 files when the image is built: they go into the image.
  Copy them from the K3C stock rootfs, opt/lantiq/wave/images/. A missing file or
  another version stops the build. Do not publish such an image.
- firmware/ is empty or not there: the image has none, and the router copies them
  from its own vendor firmware in bank B when it starts and has none. If it cannot,
  Wi-Fi stays off, the cabled ports work, and Status > K3C says why. Then copy the
  files to /lib/firmware/wav500 and restart. Another vendor version than
  33.1.33.197 may have other files; they are refused, as nobody has tested them.

The firmware of the wired ports follows the same rule: k3c/build.sh puts the package
xrx500-phy11g-firmware in if firmware/ holds the files, else the switch driver takes the
copy in the flash partition "gphyfirmware" (kernel patch 984).

Two builds are made of src/, both named wav500: the normal one (/lib/modules) and,
with WAV500_DC=1, DirectConnect (/usr/lib/k3c-wifi/dc). /etc/init.d/k3c-wifi
loads one of them.

Set up on the router with LuCI (Network, Wireless) or /etc/config/wireless as
on any OpenWrt device; netifd runs /usr/share/wav500/wireless.uc, which starts
hostapd. Up to four access points per radio (the first on wlan0/wlan1, the
others on wlan0-1 and so on). Settings of an older install in /etc/config/wav500
are taken over at the first boot; without any, both radios come up as k3c-2.4g
and k3c-5g with the key 1234567890 (board.d/02_network), country KR.

Encryption: none, psk2, sae, sae-mixed, and WPA-Enterprise with a RADIUS server
(wpa2, wpa3, wpa3-mixed; auth_server, auth_secret). No client or mesh mode.
Where the country does not allow the 5 GHz channel that is set (149 in Japan),
36 is used. The power limit is that of the country for the channel, up to 30 dBm.
"txpower" lowers it; what is taken off for heat comes on top.

DirectConnect forwards in hardware only while br-lan is one plain bridge: a
VLAN, a Wi-Fi network or cable port outside br-lan (a guest network) leaves all
forwarding to the processor.

    uci set wireless.default_radio0.ssid=<name>
    uci set wireless.default_radio0.encryption=psk2      # or sae, sae-mixed
    uci set wireless.default_radio0.key=<8+ characters>
    uci delete wireless.default_radio0.disabled
    uci commit wireless
    wifi reload

/etc/config/k3c, option directconnect (0: normal driver only, after a reboot).
It is not loaded while the boot is unconfirmed (update_chk not 0).

## Known issues (under test, not being fixed for now)

- 2.4GHz latency jitter (avg 128ms, max 572ms, no loss); cause unknown
- 5GHz uplink well below downlink (188 vs 392 Mbps, single run)
- a few tx_dropped on both interfaces
- station dump has no signal or bitrate
- DFS channels 52-144 are not offered (module parameter dfs_channels=1, untested)
- after a firmware fault the router has to be rebooted
- long-run stability not tested
