#!/bin/sh
# Apply the FZ-M1 patches to an Android 14 tree synced with android14/manifest.xml.
# Usage: android14/apply.sh /path/to/src
# Each folder under patches/ is a project path in the tree; its patches are applied in order with git am.
set -e
SRC=${1:?usage: $0 /path/to/android/src}
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE/patches"
find . -name '*.patch' | sed 's|^\./||; s|/[^/]*$||' | sort -u | while read -r proj; do
    [ -d "$SRC/$proj/.git" ] || [ -f "$SRC/$proj/.git" ] || { echo "missing project: $proj"; exit 1; }
    echo "== $proj"
    git -C "$SRC/$proj" checkout -q -B fzm1
    git -C "$SRC/$proj" am -q --3way "$HERE/patches/$proj"/*.patch
done
# KernelSU (kernel submodule, moved to v3.3.1 by a patch) needs its full history: its version number
# is computed from the commit count and must match the manager app.
K="$SRC/kernel/x86/zenith"
if [ -f "$K/.gitmodules" ] && grep -q KernelSU "$K/.gitmodules"; then
    echo "== KernelSU"
    git -C "$K" submodule update --init KernelSU
    [ "$(git -C "$K/KernelSU" rev-parse --is-shallow-repository)" = true ] && git -C "$K/KernelSU" fetch -q --unshallow --tags
    git -C "$K" submodule update KernelSU
fi
echo "All FZ-M1 patches applied."
