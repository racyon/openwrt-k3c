#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Look through all built packages before they are published.

  k3c/check.py [folder with .apk files, default bin]

Fails on programs with MIPS16 code (the K3C has none: "Bus error") and on
firmware of the chip maker, which may not be passed on.
"""
import hashlib, os, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

top = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
apk = os.path.join(top, "staging_dir/host/bin/apk")
apk = os.environ.get("APK", apk)
EF_MIPS_ARCH_ASE_M16 = 0x04000000

sums, names = set(), {"xrx500-phy-fw.bin"}
with open(os.path.join(top, "package/kernel/wav500/files/firmware.sha256")) as f:
    for line in f:
        if line.strip():
            s, n = line.split()
            sums.add(s)
            names.add(n)


def check(path):
    bad = []
    with tempfile.TemporaryDirectory() as tmp:
        r = subprocess.run([apk, "extract", "--allow-untrusted", "--no-chown",
                            "--destination", tmp, path],
                           capture_output=True, text=True)
        if r.returncode:
            return 0, [f"{path}: cannot be unpacked: {r.stderr.strip()}"]
        elfs = 0
        for d, _, files in os.walk(tmp):
            for name in files:
                p = os.path.join(d, name)
                if os.path.islink(p) or not os.path.isfile(p):
                    continue
                with open(p, "rb") as f:
                    data = f.read()
                where = f"{os.path.basename(path)}: {os.path.relpath(p, tmp)}"
                if name in names or hashlib.sha256(data).hexdigest() in sums:
                    bad.append(f"{where}: firmware of the chip maker")
                # 32 bit, big endian, e_machine MIPS
                if data[:6] == b"\x7fELF\x01\x02" and data[18:20] == b"\0\x08":
                    elfs += 1
                    if int.from_bytes(data[36:40], "big") & EF_MIPS_ARCH_ASE_M16:
                        bad.append(f"{where}: MIPS16 code")
        return elfs, bad


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(top, "bin")
    apks = sorted(os.path.join(d, n) for d, _, fs in os.walk(root)
                  for n in fs if n.endswith(".apk"))
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        results = list(pool.map(check, apks))
    elfs = sum(r[0] for r in results)
    bad = [b for r in results for b in r[1]]
    print("\n".join(bad + [f"{len(apks)} packages, {elfs} programs, {len(bad)} problems"]))
    # no programs at all means the check itself did not work
    sys.exit(1 if bad or not elfs else 0)


main()
