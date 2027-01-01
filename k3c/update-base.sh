#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Take a newer base under the K3C work by merging, without a rebase:
#   k3c/update-base.sh           the newest state of Grische's xRX500 branch
#   k3c/update-base.sh openwrt   the official OpenWrt directly, should that
#                                branch stand still
# Run it on a branch of its own, then k3c/check-patches.sh, then build and try
# the image on a router before it goes to main.
#
# Grische's branch is rewritten and force-pushed, so a plain merge meets every
# commit of it twice and conflicts. This makes a "snapshot" commit first: the
# files of the new state, with the snapshot taken last time as its first parent.
# Git then merges only what changed between the two. The branch itself is the
# second parent, which keeps its commits and authors in the history.
#
# After a conflict: edit the files, git add, git commit (or git merge --abort).
# The new base is already written down in .github/upstream-base by then.
set -e
cd "$(dirname "$0")/.."
pin=.github/upstream-base
. "./$pin"

[ -z "$(git status --porcelain --untracked-files=no)" ] || { echo "there are uncommitted changes"; exit 1; }
if git rev-parse -q --verify MERGE_HEAD >/dev/null; then echo "a merge is already under way"; exit 1; fi
[ "$(git branch --show-current)" != main ] || { echo "not on main: git switch -c <name> first"; exit 1; }
# the same conflict is solved only once
git config rerere.enabled true

case "${1:-grische}" in
openwrt)
	git fetch --no-tags https://github.com/openwrt/openwrt.git main
	exec git merge --no-ff -m "Merge OpenWrt main $(git log -1 --format='%h (%cs)' FETCH_HEAD)" FETCH_HEAD
	;;
grische) ;;
*) echo "usage: $0 [grische|openwrt]"; exit 1 ;;
esac

git fetch --no-tags https://github.com/grische/openwrt.git "$grische_branch"
new=$(git rev-parse FETCH_HEAD)
[ "$new" != "$grische_base" ] || { echo "already on $new"; exit 0; }
last=${grische_snapshot:-$grische_base}
git merge-base --is-ancestor "$last" HEAD || { echo "$last of $pin is not in this branch"; exit 1; }
name=$(git log -1 --format='%h (%cs)' "$new")
snap=$(git commit-tree "$new^{tree}" -p "$last" -p "$new" -m "Snapshot of grische/openwrt $grische_branch $name")

rc=0
git merge --no-ff --no-commit -m "Merge grische/openwrt $grische_branch $name" "$snap" || rc=$?
git rev-parse -q --verify MERGE_HEAD >/dev/null || { echo "the merge did not start"; exit 1; }
sed -i "/^grische_snapshot=/d
s/^grische_base=.*/grische_base=$new/
s/^grische_base_date=.*/grische_base_date=$(git log -1 --format=%cs "$new")/" "$pin"
echo "grische_snapshot=$snap" >> "$pin"
git add "$pin"
[ $rc = 0 ] || { echo "conflicts: solve them, git add, git commit"; exit $rc; }
git commit --no-edit
