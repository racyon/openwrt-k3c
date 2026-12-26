# wav500 (Phicomm K3C Wi-Fi)

Driver: src/, from https://github.com/ajb3296/openwrt-bluecave (GPL-2.0-only,
commit a3cc5103b232aa85f404ba87b5ee19931f20d172), adapted to the K3C.

firmware/ is not tracked. Copy these from the K3C stock rootfs,
opt/lantiq/wave/images/ (FW_5.4.0): PSD.bin, ProgModel_gen5b_A.bin,
ProgModel_gen5b_BG_wrx5xx.bin, ap_{upper,lower}_gen5b_wrx_{500,514}.bin,
host_interface_gen5b.bin, rx_handler_gen5b.bin, tx_sender_gen5b.bin, and
host_interface_gen5b_dc_mode0.bin (the DirectConnect firmware interface; the
tested file has md5 1b0c32d75097f737798183a131e5fa04).

Two builds are made of src/, both named wav500: the normal one (/lib/modules) and,
with WAV500_DC=1, DirectConnect (/usr/lib/k3c-wifi/dc). /etc/init.d/k3c-wifi
loads one of them.

Set up on the router with LuCI (Network, Wireless) or /etc/config/wireless as
on any OpenWrt device; netifd runs /usr/share/wav500/wireless.uc, which starts
hostapd. Up to four access points per radio (the first on wlan0/wlan1, the
others on wlan0-1 and so on). Settings of an older install in /etc/config/wav500
are taken over at the first boot; without any, both radios come up as k3c-2.4g
and k3c-5g with no key (board.d/02_network), country KR.

Encryption: none, psk2, sae, sae-mixed, and WPA-Enterprise with a RADIUS server
(wpa2, wpa3, wpa3-mixed; auth_server, auth_secret). No client or mesh mode.
"txpower" lowers the power limit; what is taken off for heat comes on top.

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
