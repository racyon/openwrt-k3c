# UART(시리얼 콘솔)로 설치하기

[English](INSTALL.md)

순정 펌웨어가 들어 있는 K3C에 USB-시리얼 어댑터로 OpenWrt를 올리는 방법입니다. 시리얼 어댑터가 필요 없는 방법은 아직 없습니다. 우리가 시도한 방법(순정의 UDP 백도어로 연 셸에서 부팅 명령을 바꾸는 것)은 부팅 환경변수 순서를 망가뜨려 공유기를 벽돌로 만들었고, 시리얼 콘솔로만 되살릴 수 있었습니다. 그래서 시리얼 어댑터는 복구 수단이기도 합니다. 시작하기 전에 준비하세요.

> [!WARNING]
> - 공유기의 플래시에 씁니다. 잘못되면 시리얼로 복구하기 전까지 먹통이 됩니다. **잃어도 괜찮은 K3C에서만 하세요.**
> - **K3C A1**에서만 시험했습니다. 다른 하드웨어 버전에는 설치하지 마세요.
> - 우리가 확인한 것: UART로 RAM 부팅, 그리고 플래시 뱅크 A에서 OpenWrt가 도는 것까지입니다. 마지막 단계(뱅크 A에 쓰기)는 시리얼 콘솔이 아니라 셸에서 했습니다 — 명령은 같지만, 전 과정을 시리얼로만 한 번에 해본 것은 아닙니다.

## 준비물

- USB-시리얼 어댑터, **3.3 V**, 115200 8N1. 5 V 어댑터는 보드를 망가뜨릴 수 있습니다.
- 보드의 시리얼 헤더는 **J3**(패드 4개)입니다. **3.3 V 패드는 연결하지 마세요.** GND, TX, RX만 연결합니다(TX↔RX 교차). 핀 순서는 여기 적지 않았으니, 연결 전에 테스터로 GND와 데이터 패드 두 개를 찾으세요.
- 유선 이더넷 포트와 TFTP 서버가 있는 PC
- 릴리스 파일: `...-initramfs-kernel.bin`(RAM에서 실행)과 `...-squashfs-sysupgrade.bin`(플래시에 설치). `SHA256SUMS`와 대조하세요.

가능하면 전체 NAND 백업을 떠 두세요. B 뱅크의 순정 펌웨어가 없으면 Wi-Fi가 안 되고 복구도 어렵습니다.

## 1. PC에 TFTP 서버

RAM 이미지를 TFTP 서버가 내보내는 위치에 `k3c.bin`으로 두고, 유선 포트에 고정 주소를 줍니다.

```
# 주소와 명령은 OS마다 다릅니다. 리눅스 예:
sudo ip addr add 192.168.2.100/24 dev eth0
# k3c.bin이 있는 폴더를 아무 tftpd로 내보냅니다
```

시험하는 동안 PC 방화벽은 끕니다.

## 2. 케이스 열고 시리얼 콘솔 연결

바닥의 고무 패드를 헤어드라이어로 살짝 데워 떼어내면 그 아래에 나사가 있습니다. 나사를 풀고 케이스를 양옆에서 밀어 엽니다. 나사가 몇 개이고 정확히 어디인지는 여기 적지 않았으니 조심해서 여세요.

시리얼 헤더는 **J3**, 패드 4개가 한 줄입니다. 보드에 한쪽 끝부터 **TX, RX, GND, VCC** 실크가 찍혀 있습니다. **3.3 V, 115200 8N1**입니다(우리 A1에서 확인, 115200 8N1은 Tenable 보드 사진에도 나옴 — 참고 항목). VCC는 비워 둡니다.

1. 공유기 **전원을 뽑은 상태**에서 교차로 연결합니다. GND는 GND끼리, 어댑터의 **TX를 보드의 RX 패드에**, 어댑터의 **RX를 보드의 TX 패드에** 연결합니다(실크 라벨은 보드 기준이라 데이터 선이 교차합니다). VCC는 연결하지 않습니다. 실크가 잘 안 보이면 두 데이터 선을 바꿔 꽂아도 망가지지 않으니, 아무것도 안 나오면 반대로 연결해 봅니다.
2. PC 이더넷을 K3C의 LAN 잭에 연결합니다.
3. 로그를 남기며 콘솔을 엽니다:
   ```
   screen -L /dev/ttyUSB0 115200
   ```
4. 전원을 넣고 `Hit any key to stop autoboot`가 나오는 몇 초 안에 아무 키나 누릅니다. 놓치면 순정이 부팅됩니다(Wi-Fi가 켜집니다 — 2.4 GHz가 켜진 채 시리얼을 물리면 칩이 상할 수 있다는 커뮤니티 경고가 있으니 카운트다운을 잡으세요).

## 3. RAM에서 이미지 부팅

U-Boot 프롬프트에서:

```
setenv ipaddr 192.168.2.1
setenv serverip 192.168.2.100
ping 192.168.2.100
tftpboot 0x84000000 k3c.bin
bootm 0x84000000
```

여기서 `saveenv`, `run ubi_init`, `run net_flash`, `nand erase/write`, `ubi write/remove`는 **실행하지 마세요** — 플래시를 쓰거나 지웁니다. RAM 부팅은 아무것도 쓰지 않으며, 전원을 껐다 켜면 순정으로 돌아갑니다.

OpenWrt가 `192.168.1.1`에 뜹니다. PC 유선 포트를 DHCP(또는 `192.168.1.x`)로 바꾸고 `ssh root@192.168.1.1`(비밀번호 `root`). 접속이 안 되면 케이블을 다른 LAN 잭으로 옮깁니다(WAN 아님).

## 3b. 먼저 순정 펌웨어 백업

RAM 셸에서, 아무것도 쓰기 전에 합니다. 설치는 A 뱅크만 다시 쓰고 순정은 B 뱅크에 그대로 두지만, 뱅크가 손상됐을 때 돌아갈 길이 전체 백업이고, 이 기기의 Wi-Fi 보정값(calibration)은 여기에만 있습니다. RAM 셸이 순정 파티션을 읽는 것은 확인했지만, 이 경로로 전체 NAND를 끝까지 떠본 것은 아닙니다.

> 백업에는 이 기기의 MAC 주소와 RF 보정값이 들어 있습니다. **비공개로 보관하고 공유하지 마세요.**

PC에서 실행합니다(OpenWrt는 `192.168.1.1`):

```
# 파티션과 번호 확인
ssh root@192.168.1.1 cat /proc/mtd

# 각 파티션을 여분(OOB) 영역까지 PC로 스트리밍
ssh root@192.168.1.1 nanddump -o /dev/mtd0 > mtd0.oob.bin   # 부트로더
ssh root@192.168.1.1 nanddump -o /dev/mtd1 > mtd1.oob.bin   # ubootconfigA (환경변수)
ssh root@192.168.1.1 nanddump -o /dev/mtd2 > mtd2.oob.bin   # ubootconfigB
ssh root@192.168.1.1 nanddump -o /dev/mtd8 > mtd8.oob.bin   # system_sw: 두 뱅크 모두
# .../proc/mtd 의 모든 줄에 대해 반복
```

- 위 파티션 번호는 예시입니다. `cat /proc/mtd`에 나온 번호를 쓰세요.
- `nanddump -o`는 여분 영역까지 떠서 정확한 복원에 유리합니다. `ssh root@192.168.1.1 cat /dev/mtd8 > mtd8.bin`으로도 되지만 여분 영역은 빠집니다.
- 나중에 복원할 때: `uboot` 파티션은 raw(`nandwrite`), 나머지는 UBI(`ubiformat`/`ubiupdatevol`)입니다. 뱅크가 손상됐을 때만 복원하세요.

## 4. 비활성 뱅크에 설치

순정은 B 뱅크에 있습니다. OpenWrt는 비어 있는 A 뱅크에 넣고, B 뱅크는 되돌림용으로 남깁니다. RAM 셸에서 먼저 확인합니다:

```
cat /proc/cmdline                    # active_bank(B), update_chk(2) 확인
cat /sys/class/mtd/mtd8/subpagesize  # 2048이어야 함
ubinfo -a                            # 볼륨 kernelA/B, rootfsA/B, bootcoreA/B, data_vol
```

sysupgrade 이미지를 `/tmp`로 복사(PC에서 scp)하고, 풀어서 A 뱅크에 씁니다:

```
cd /tmp && tar xf *-squashfs-sysupgrade.bin
D=/tmp/sysupgrade-phicomm_k3c-a1
# A 뱅크 볼륨만 다시 만듭니다 (kernelB/rootfsB/bootcore*/data_vol는 절대 건드리지 않음)
ubirmvol /dev/ubi0 --name=rootfsA 2>/dev/null
ubirmvol /dev/ubi0 --name=kernelA 2>/dev/null
ubimkvol /dev/ubi0 --name=kernelA --size=$(wc -c < "$D/kernel")
ubimkvol /dev/ubi0 --name=rootfs  --size=$(wc -c < "$D/root")   # 루트 볼륨 이름은 반드시 "rootfs"
ubimkvol /dev/ubi0 --name=rootfs_data --type=dynamic --maxavail
# ubinfo -a 로 본 볼륨 번호로 씁니다
ubiupdatevol /dev/ubi0_<kernelA 번호> "$D/kernel"
ubiupdatevol /dev/ubi0_<rootfs 번호>  "$D/root"
sync
```

## 5. 1회용 시험 부팅 후 확정

A 뱅크를 시험 부팅으로 겁니다. 안 뜨면 다음 부팅은 저절로 순정으로 돌아갑니다:

```
fw_setenv loadaddr 0x84000000
fw_setenv update_chk 3        # 이번만 A 부팅. 부트로더가 "다음 부팅은 B"를 먼저 저장함
fw_printenv update_chk        # 3이 나와야 함
reboot
```

A 뱅크에서 OpenWrt가 뜹니다. 공유기의 Wi-Fi나 LAN 포트에 연결된 기기에서는 `http://k3c.local`(또는 `http://192.168.1.1`)로 관리 화면을 엽니다. 이 이름은 호스트 이름을 따릅니다. 이전 이미지로 설정한 공유기는 시스템 > 시스템에서 호스트 이름을 `k3c`로 바꿔야 합니다. 정상이면 영구 확정합니다:

```
fw_setenv update_chk 0
```

안 뜨면 전원을 껐다 켜면 순정으로 돌아갑니다.

**왜 안전한가.** 이 1회용 시험부팅은 설치와 업그레이드 모두에 똑같이 적용됩니다. `fw_setenv update_chk 0`으로 확정하기 전까지 새 이미지는 시험 상태일 뿐입니다. 재부팅하거나, 전원을 빼거나, 이미지가 네트워크까지 못 올라오면 다음 부팅은 B뱅크의 순정으로 돌아갑니다. 확정하기 전에는 아무것도 영구화되지 않습니다.

## LED와 리셋 버튼

| 앞면 LED | 뜻 |
|---|---|
| 전원을 켠 직후 빨간색 켜짐 | 부트로더가 도는 중. OpenWrt는 아직 시작 전 |
| 파란색 깜빡임 | 켜지는 중이거나 펌웨어를 쓰는 중. 기다리세요 |
| 파란색 켜짐 | 정상 작동 |
| 빨간색 깜빡임 | 안전모드(failsafe)이거나, 리셋 버튼을 5초 누른 상태 |

| 켜져 있을 때 리셋 버튼 | |
|---|---|
| 1초 미만 | 재부팅 |
| 1~4초 | 아무 일도 없음 |
| 5초 이상 | 공장 초기화. LED가 빨간색으로 깜빡일 때까지 누르고 있다가 뗍니다 |

**LED가 빨간색으로 켜져 있을 때는 버튼을 꾹 누르지 마세요.** 4초 넘게 누르면 OpenWrt 대신 제조사 부트로더의 펌웨어 업데이트 화면이 뜹니다. 어디에 쓰는지 확인되지 않았으니 **그 화면에서는 아무 파일도 올리지 마세요.** 전원을 껐다 켜면 빠져나옵니다.

## 복구

- **순정으로 되돌리기:** U-Boot 프롬프트에서 `run switchbankB`, 또는 OpenWrt에서 `fw_setenv update_chk 2; reboot`. B 뱅크는 그대로입니다.
- **아무것도 안 뜰 때(예: 부팅 환경변수 순서가 깨짐):** U-Boot 프롬프트에서 `run flash_flash`로 순정을 한 번 부팅한 뒤, `saveenv`를 두 번 실행해 두 벌의 환경변수를 순서대로 다시 씁니다. 시리얼 어댑터가 복구 수단인 이유입니다.
- **설정을 잘못 건드려 접속이 안 될 때(LuCI·SSH 안 됨):** OpenWrt **안전모드(failsafe)**로 켭니다. 전원을 껐다 켠 뒤, LED가 빨간색으로 빠르게 깜빡일 때까지 리셋 버튼을 1초에 한 번쯤 짧게 계속 누릅니다. PC를 LAN1 포트에 꽂고 주소를 192.168.1.2로 정한 다음 `ssh root@192.168.1.1`로 들어갑니다(비밀번호 없음. 버튼으로 이 모드에 들어가는 것은 K3C에서 시험했고, 이 접속은 OpenWrt 표준 방식이며 따로 시험하지 않았습니다). `mount_root`를 실행하고 `/etc/config`의 설정을 고치거나, `firstboot -y && reboot`으로 모두 지웁니다. 이 모드에서는 Wi-Fi가 나오지 않습니다. 버튼 대신 시리얼 콘솔을 쓸 때는 부팅 초기에 안내가 나오면 `f`와 Enter를 누릅니다.
- **처음부터 다시(공장 초기화):** 위처럼 리셋 버튼을 5초 누르거나 `firstboot -y && reboot`을 실행합니다. 설정과 직접 설치한 패키지가 지워지고 비밀번호가 기본값으로 돌아갑니다. 두 뱅크의 펌웨어는 그대로입니다.
- **전원이 여러 번 끊긴 뒤 Wi-Fi가 꺼져 있을 때:** 켜진 지 2분이 안 돼 꺼지는 일이 두 번 이어지면, Wi-Fi가 원인일 수 있어 꺼 둔 채로 켜집니다. 유선으로 접속해 `rm /etc/wav500.tries; reboot`을 실행하세요.
- **두 뱅크 모두 손상:** NAND 백업을 복원합니다. `uboot` 파티션은 절대 쓰지 않으므로 U-Boot 자체는 살아 있습니다.

## 참고

- OpenWrt 포럼 스레드: <https://forum.openwrt.org/t/phicomm-k3c-router/9864>
- 하드웨어 정보: <https://deviwiki.com/wiki/Phicomm_K3C>
- UART 헤더 J3 (보드 사진, 핀 순서·115200 8N1): Tenable TRA-2022-01, <https://www.tenable.com/security/research/tra-2022-01>
