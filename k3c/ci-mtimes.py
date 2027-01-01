#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Keep the cached tools and toolchain of a GitHub build in use.

    k3c/ci-mtimes.py save      after a build, before the cache is saved
    k3c/ci-mtimes.py restore   after the cache is restored, before the build

OpenWrt tells by the dates of the source files whether a tool has to be built
again, and a fresh checkout has new dates on all of them. So the cache also holds
the date and the git hash of each file in tools/ and toolchain/, and the files
with the same content get their old date back. A changed file keeps the new date
and is built again, as in a tree that stays on disk.

Only for these two: the build directories of the packages are not in the cache,
but stamps of them are, and with old dates on package/ they would be skipped.
"""
import json
import os
import subprocess
import sys

LIST = "staging_dir/.k3c-mtimes.json"
DIRS = ("tools", "toolchain")
# what all of them are built with: after a change here nothing gets an old date
BASE = ("include", "rules.mk", "config", "target/linux/generic/kernel-6.18",
        "k3c/build.sh")


def hashes(paths):
    out = subprocess.run(["git", "ls-files", "-s", "-z", "--", *paths],
                         check=True, stdout=subprocess.PIPE, text=True).stdout
    found = {}
    for line in filter(None, out.split("\0")):
        meta, path = line.split("\t", 1)
        mode, blob, _ = meta.split()
        found[path] = mode + " " + blob
    return found


def save():
    files = {p: [h, os.lstat(p).st_mtime_ns] for p, h in hashes(DIRS).items()}
    with open(LIST, "w") as f:
        json.dump({"base": hashes(BASE), "files": files}, f)
    print(f"dates of {len(files)} files saved")


def restore():
    try:
        with open(LIST) as f:
            old = json.load(f)
    except FileNotFoundError:
        print("no dates in the cache: tools and toolchain are built")
        return
    if old["base"] != hashes(BASE):
        print("the build system has changed: tools and toolchain are built")
        return
    now = hashes(DIRS)
    same = 0
    for path, blob in now.items():
        was = old["files"].get(path)
        if was and was[0] == blob:
            os.utime(path, ns=(was[1], was[1]), follow_symlinks=False)
            same += 1
        else:
            print("changed:", path)
    # a file that is gone has no date: give the Makefile next to it a new one
    for path in old["files"].keys() - now.keys():
        print("gone:", path)
        d = os.path.dirname(path)
        while d and not os.path.exists(os.path.join(d, "Makefile")):
            d = os.path.dirname(d)
        if d:
            os.utime(os.path.join(d, "Makefile"))
    print(f"{same} of {len(now)} files have their old date")


os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
{"save": save, "restore": restore}[sys.argv[1]]()
