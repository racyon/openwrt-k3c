# wav500 (Phicomm K3C Wi-Fi)

Driver: src/, from https://github.com/ajb3296/openwrt-bluecave (GPL-2.0-only,
commit a3cc5103b232aa85f404ba87b5ee19931f20d172), adapted to the K3C.

firmware/ is not tracked. Copy these from the K3C stock rootfs,
opt/lantiq/wave/images/ (FW_5.4.0): PSD.bin, ProgModel_gen5b_A.bin,
ProgModel_gen5b_BG_wrx5xx.bin, ap_{upper,lower}_gen5b_wrx_{500,514}.bin,
host_interface_gen5b.bin, rx_handler_gen5b.bin, tx_sender_gen5b.bin.

Set up on the router:

    uci set wav500.global.enabled=1
    uci set wav500.radio5g.key=<8+ characters>
    uci set wav500.radio2g.key=<8+ characters>
    uci commit wav500
    /etc/init.d/wav500 restart

## Known issues (under test, not being fixed for now)

- 2.4GHz latency jitter (avg 128ms, max 572ms, no loss); cause unknown
- 5GHz uplink well below downlink (188 vs 392 Mbps, single run)
- a few tx_dropped on both interfaces
- station dump has no signal or bitrate
- no DFS channels
- after a firmware fault the router has to be rebooted
- long-run stability not tested
