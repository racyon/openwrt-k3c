# Phicomm K3C용 OpenWrt

[English](README.md) | **한국어**

Phicomm K3C(Intel/Lantiq GRX350, RAM 256 MiB, NAND 128 MiB, WAVE500B Wi-Fi)용 비공식 OpenWrt입니다. 라우팅, NAT, Wi-Fi 전달을 CPU 대신 하드웨어가 처리합니다.

> [!WARNING]
> - 공식 OpenWrt 이미지가 아닙니다. 순정 33.1.33.197이 들어 있던 **K3C A1 한 대**에서만 시험했습니다.
> - 플래시가 잘못되면 시리얼 케이블이 있어야 다시 켤 수 있습니다. 사용에 따른 책임은 본인에게 있습니다.
> - 순정 펌웨어에서 설치하려면 시리얼 어댑터가 필요하고 공유기가 벽돌이 될 수 있습니다: [docs/INSTALL.ko.md](../docs/INSTALL.ko.md) 참고. 이미 이 펌웨어를 쓰는 공유기에도 씁니다.

## 하드웨어 버전

| 버전 | 상태 |
|---|---|
| A1 | 동작, 시험함 |
| B1, B1G, B2, C1 | **미시험, 설치하지 마세요.** 예전 공개 프로젝트([paldier/K3C](https://github.com/paldier/K3C))가 A1, B1, B2, C1에 같은 하드웨어 설정을 쓰므로 동작할 가능성은 있습니다 |
| 그 외 (A2, C2, S1) | 모름 |

다른 버전을 갖고 계시면 순정 펌웨어에서 `cat /proc/mtd`(파티션 이름·크기)와 `sha256sum /opt/lantiq/wave/images/*`(펌웨어 해시)의 출력을 이슈로 알려주세요. **이 두 출력에는 기기 고유 정보가 없어** 공유해도 됩니다. 기기마다 다른 것은 올리지 **마세요**: 파티션을 통째로 뜬 덤프(특히 `calibration`, `dev_info` 파티션), `ip link`나 `fw_printenv ethaddr`에 나오는 MAC 주소, 전체 NAND 백업.

## 지원 현황

| 기능 | 상태 |
|---|---|
| LAN 3포트, WAN, 1 Gbit/s | 동작 |
| Wi-Fi 5 GHz, 2.4 GHz, WPA2, WPA3, 라디오마다 이름 여러 개 | 동작 |
| 유선과 Wi-Fi의 하드웨어 NAT, CPU 사용량 몇 % | 동작 |
| IPv6, PPPoE, WAN VLAN, DS-Lite 하드웨어 전달 | 시험 서버로 동작 확인, 실제 통신사 회선으로는 미시험 |
| 하드웨어 QoS (LuCI: 상태 > K3C) | 동작, 기본 꺼짐 |
| IPTV (igmpproxy) | 시험 방송으로 동작 확인, 실제 통신사 방송으로는 미시험 |
| WireGuard, OpenVPN, IPsec(strongSwan) | 포함 |
| 무선 확장: 다른 공유기의 Wi-Fi로 인터넷 받기 | 동작, 기본 꺼짐, IPv6 안 됨 |
| 광고 차단(adblock-fast), UPnP, DDNS, SQM | 포함 |
| USB 파일 공유, 휴대폰 USB 테더링 | 포함, **실제 기기로는 미시험** |
| 5 GHz 52~144번 채널 (DFS) | 제공하지 않음 |
| MU-MIMO | 꺼짐 (시험에서 더 느렸음) |

2026년 12월 A1에서 측정한 속도입니다. 단위는 Mbit/s입니다.

| 경로 | 다운로드 | 업로드 |
|---|---|---|
| 유선, IPv4 NAT | 941 | 937 |
| 유선, PPPoE | 935 | 932 |
| 유선, DS-Lite | 914 | 911 |
| Wi-Fi 5 GHz, 80 MHz, 2x2 노트북 | 약 525 | 약 590 |

### 기본으로 켜진 것

- **하드웨어 NAT/플로우 오프로드**(방화벽 `flow_offloading`, `flow_offloading_hw`): 라우팅과 NAT를 스위치 하드웨어에서 처리합니다. 위 유선 속도를 CPU 몇 %로 유지하는 핵심입니다. 모든 패킷을 CPU가 봐야 하는 기능이 필요할 때만 네트워크 > 방화벽에서 끄세요.
- **zram 스왑 64 MB**: RAM 안에 만드는 압축 스왑(LZO)입니다. 연결이 많거나 무거운 패키지를 써도 256 MB가 딱딱한 벽이 되지 않습니다. 크기는 `system.@system[0].zram_size_mb`로 바꿉니다(0이면 끔).

### 알려진 제한

- 블루투스를 켠 아이폰의 2.4 GHz: 많이 나아졌지만 거리가 멀면 아직 약하고 "인터넷 연결 없음"이 뜨기도 합니다.
- SQM은 하드웨어 QoS와 함께 쓸 수 없고, 하드웨어가 전달하는 트래픽에는 걸리지 않습니다.
- Wi-Fi 채널과 출력은 한국(KR) 기준입니다. 다른 나라에서는 실제로 쓰는 나라로 국가 설정을 바꾸세요. 쓸 수 있는 채널과 최대 출력이 그 나라 기준으로 정해집니다.

## 제조사 펌웨어

Wi-Fi 카드와 유선 포트의 펌웨어는 재배포할 수 없어 **이미지에 넣지 않았습니다.** 공유기가 자기 플래시에서 꺼내 씁니다. Wi-Fi용은 첫 부팅 때 B 뱅크의 순정 펌웨어에서, 유선 포트용은 부팅할 때마다 `gphyfirmware` 파티션에서 가져옵니다.

- **B 뱅크의 순정 펌웨어를 지우지 마세요.** 없으면 Wi-Fi가 켜지지 않습니다(이유는 상태 > K3C에 나옵니다).
- 우리가 시험한 순정 **33.1.33.197**의 파일만 받아들입니다. 다른 버전은 거절되고 Wi-Fi가 안 뜹니다(유선은 됩니다). 이 버전을 공개적으로 받을 만한 신뢰할 곳이 없어(Phicomm 폐업) "먼저 그 버전으로 업데이트"하기도 어렵습니다.
- **기기의 순정 버전이 다르면:** 그 파일도 당신 기기 자신의 것이라 동작할 가능성이 있습니다. `touch /etc/wav500.fw_any` 후 `/etc/init.d/k3c-wifi restart`를 하면 그 파일로 시도합니다(자기 책임). 잘못된 버전이어도 부팅루프는 안 됩니다 — 두 번 실패하면 Wi-Fi를 끕니다. 그 버전을 이슈로 알려주시면 시험 후 체크섬 목록에 추가하겠습니다.

## 첫 부팅

- 주소 `192.168.1.1`, 사용자 `root`, 비밀번호 `root`
- Wi-Fi `k3c-2.4g`, `k3c-5g`, 암호 `1234567890`

**접속하면 둘 다 바로 바꾸세요.** 누구나 볼 수 있게 공개된 값입니다. 설정을 유지하는 업그레이드에서는 바꾼 비밀번호가 그대로 남고, 공장 초기화를 하면 위의 값으로 돌아갑니다.

## 설치

순정 펌웨어에서 시리얼 콘솔로: [docs/INSTALL.ko.md](../docs/INSTALL.ko.md). A1에서만 시험했고, 공유기가 벽돌이 될 수 있습니다.

### 릴리스 파일

- `...-squashfs-sysupgrade.bin` — A뱅크에 설치(첫 설치)하거나 업그레이드할 때
- `...-initramfs-kernel.bin` — UART로 RAM에서 띄우는 첫 설치 진입점(factory 이미지 대신)
- `SHA256SUMS` — 체크섬
- `k3c-packages.tar.gz` — 패키지 저장소. GitHub Pages로도 제공되며, 보통 이 파일 대신 `apk`를 씁니다

**풀(factory) 이미지는 일부러 만들지 않습니다.** 두 뱅크가 하나의 UBI 컨테이너를 공유하고, 그 안에 순정 펌웨어(B뱅크), 부트코어, `data_vol`, 그리고 이 기기의 Wi-Fi 보정값(calibration)이 함께 들어 있습니다. 컨테이너를 통째로 덮는 이미지는 이것들을 모두 지워 되돌릴 길이 없어집니다. 설치는 A뱅크의 커널·rootfs 볼륨만 쓰고, 순정 펌웨어는 B뱅크에 그대로 남겨 둡니다.

## 업그레이드

[Releases](../../../releases)에서 `sysupgrade.bin`을 받아 `SHA256SUMS`와 비교합니다. OpenWrt가 A 뱅크, 순정이 B 뱅크에 있어야 하며, 다른 배치에서는 거절합니다.

1. 플래시에 쓰는 동안 다이렉트 커넥트(Wi-Fi 하드웨어 경로)가 꺼져 있어야 합니다: `touch /etc/wav500.dcskip; reboot`
2. `sysupgrade /tmp/<이미지>.bin`
3. 새 이미지는 **시험으로 한 번만** 부팅합니다 — 확정하기 전에는 공유기가 새 이미지를 유지하지 않습니다. 정상이면 `fw_setenv update_chk 0`으로 확정하세요. 실패하거나 그냥 확정하지 않으면 다음 재부팅은 B뱅크의 순정으로 가므로, 잘못된 업그레이드가 공유기를 벽돌로 만들지 못합니다. 나중에 설정 때문에 접속이 막히면 OpenWrt **안전모드(failsafe)** 등 복구법이 [docs/INSTALL.ko.md](../docs/INSTALL.ko.md#복구)에 있습니다. [LED와 리셋 버튼](../docs/INSTALL.ko.md#led와-리셋-버튼)의 뜻도 거기 있습니다.

**LuCI로 하려면:** (1) 상태 > K3C에서 *펌웨어 업그레이드 준비 (DirectConnect 없이 재부팅)*, (2) 시스템 > 백업 및 펌웨어 관리에서 *펌웨어 설치...*로 파일을 올리고, 화면의 SHA256을 비교한 뒤 설정을 유지한 채 계속합니다. 강제 설치는 쓰지 마세요. (3) 다시 켜져서 잘 되면 상태 > K3C에서 *이 펌웨어로 확정*, (4) 한 번 더 재부팅하면 다이렉트 커넥트가 다시 켜집니다.

## 패키지 설치

릴리스마다 전용 패키지 저장소가 GitHub Pages에 있고, 이미지에 주소가 들어 있습니다. `apk update`, `apk add <이름>` 또는 LuCI의 시스템 > 소프트웨어에서 설치합니다. 만들어 두는 패키지는 [`k3c/packages.txt`](../k3c/packages.txt)에 있으며, 더 필요하면 이슈로 알려주세요.

- **공식 `mips_24kc` 주소를 추가하지 마세요.** 이 프로세서에 없는 MIPS16 코드를 써서 "Bus error"로 죽습니다. 시스템 패키지가 바뀌면 공유기가 부팅되지 않을 수도 있습니다.
- 커널 모듈은 같은 릴리스의 이미지에만 맞습니다.
- 최근 릴리스 4개의 저장소만 유지합니다. 직접 설치한 패키지는 업그레이드한 뒤 다시 설치해야 합니다.

## 빌드

```
git clone <이 저장소> && cd <폴더>
K3C_PACKAGES=1 k3c/build.sh
```

디스크 공간이 약 25 GB 필요합니다. 이미지는 `bin/k3c-public`에 나옵니다. 패키지 저장소 주소 등은 [`k3c/build.sh`](../k3c/build.sh) 첫머리에 적혀 있습니다. GitHub에서는 [`k3c.yml`](workflows/k3c.yml)이 같은 스크립트를 실행합니다(직접 실행하거나 `k3c-*` 태그를 올릴 때).

## 감사

- **Grische**: 이 포트의 바탕인 intel-mips 타깃 [grische/openwrt](https://github.com/grische/openwrt)와 이 칩용 커널 작업 [grische/linux](https://github.com/grische/linux)
- **ajb3296**: Wi-Fi 드라이버의 출처인 [openwrt-bluecave](https://github.com/ajb3296/openwrt-bluecave)
- **paldier**: [K3C](https://github.com/paldier/K3C)
- OpenWrt 프로젝트

Claude(Anthropic)의 도움을 받아 작성했고 실제 공유기에서 시험했습니다. 라이선스는 OpenWrt와 각 구성 요소의 것을 따르며 대부분 GPL-2.0입니다.
