#!/usr/bin/env bash
# Build elish kernel with droidspaces-required kernel features.
# Base config: arch/arm64/configs/harbiu_1126_defconfig (the #10 baseline).
set -euo pipefail

export PATH="$HOME/zyc-clang/bin:$PATH"
export CCACHE_DIR="${CCACHE_DIR:-$HOME/.cache/ccache_droidspaces}"
export CCACHE_COMPILERCHECK=content
export CCACHE_SLOPPINESS=time_macros,include_file_mtime,include_file_ctime
# HARBIU.md build recipe: empty LOCALVERSION makes setlocalversion skip the
# '+' suffix. The annotated tag below is a second layer of protection.
export LOCALVERSION=

JOBS="${JOBS:-$(nproc)}"
KEEP_DEBUG_INFO="${KEEP_DEBUG_INFO:-0}"

MAKE_ARGS=(
  ARCH=arm64 SUBARCH=arm64 O=out CC=clang HOSTCC=clang
  CLANG_TRIPLE=aarch64-linux-gnu-
  CROSS_COMPILE=aarch64-linux-gnu-
  CROSS_COMPILE_ARM32=arm-linux-gnueabi-
  CROSS_COMPILE_COMPAT=arm-linux-gnueabi-
  LD=ld.lld AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip
)

echo "== apply droidspaces patches =="
for p in patches/droidspaces/*.patch; do
    [ -f "$p" ] || continue
    target="$(sed -n 's#^diff --git a/\([^ ]*\) b/.*#\1#p' "$p" | head -1)"
    if [ -n "$target" ] && [ ! -e "$target" ]; then
        echo "SKIP $p (target $target not present in this tree)"
        continue
    fi
    patch -p1 --forward < "$p"
done

# The CI checkout has no tags; scripts/setlocalversion appends '+' when HEAD
# is not at an annotated tag. Commit the tracked patch (not build.log/out) and
# create an annotated tag at HEAD so the release string stays exactly
# 4.19.325-cip136-st20-harbiu.1.1.0-rc.1-20261130.
if [ -d .git ]; then
    git config user.email "ci@localhost"
    git config user.name "ci"
    git add -u
    if ! git diff --cached --quiet; then
        git commit -m "ci: apply droidspaces patches for clean release string"
    fi
    git tag -a -f ci-droidspaces-build -m "ci droidspaces build" || true
fi

echo "== droidspaces defconfig =="
make "${MAKE_ARGS[@]}" elish_droidspaces_defconfig

if [ "$KEEP_DEBUG_INFO" = "1" ]; then
    scripts/config --file out/.config -e DEBUG_INFO || true
fi

# PID-namespace crash diagnostics: do not hard-panic on refcount / data
# corruption reports, so the oops trace can be captured via dmesg/mtdoops.
# Do NOT ship this configuration as the production kernel.
scripts/config --file out/.config -d PANIC_ON_REFCOUNT_ERROR -d BUG_ON_DATA_CORRUPTION || true

make "${MAKE_ARGS[@]}" olddefconfig

echo "== force embedded config regeneration from out/.config =="
# The tree's kernel/Makefile normally embeds arch/arm64/configs/elish_stock-defconfig
# for MIUI builds (that file is the old 4.19.113 vendor config). Patch 03 makes
# config_data.gz depend on $(KCONFIG_CONFIG) instead. Remove existing artifacts so
# the Image build regenerates and relinks kernel/configs.o.
rm -f kernel/config_data.gz out/kernel/config_data.gz out/kernel/config_data.h out/kernel/configs.o
echo "== pre-check .config (this is what will be embedded) =="
head -4 out/.config
if ! grep -q '^CONFIG_PID_NS=y' out/.config; then
    echo "ERROR: out/.config lacks CONFIG_PID_NS=y"
    exit 1
fi
if ! grep -q '^CONFIG_IPC_NS=y' out/.config; then
    echo "ERROR: out/.config lacks CONFIG_IPC_NS=y"
    exit 1
fi

echo "== verify required options =="
fail=0
for c in PID_NS IPC_NS SYSVIPC POSIX_MQUEUE DEVTMPFS CFS_BANDWIDTH MACVLAN IP6_NF_NAT \
         IP6_NF_TARGET_MASQUERADE CGROUP_PIDS USER_NS CGROUP_DEVICE CGROUP_NET_PRIO \
         NETFILTER_XT_MATCH_ADDRTYPE BRIDGE_NETFILTER NF_TABLES MODVERSIONS; do
    if grep -q "^CONFIG_${c}=y" out/.config; then
        echo "OK   CONFIG_${c}=y"
    else
        echo "MISS CONFIG_${c}"
        fail=1
    fi
done
if [ "$fail" -ne 0 ]; then
    echo "ERROR: required droidspaces configs are missing"
    exit 1
fi

echo "== build Image (jobs=$JOBS) =="
make "${MAKE_ARGS[@]}" -j"$JOBS" Image

echo "== final embedded config check =="
zcat out/kernel/config_data.gz > out/embedded.config
head -4 out/embedded.config
grep -q 'Linux/arm64 4.19.325' out/embedded.config
grep -q '^CONFIG_PID_NS=y' out/embedded.config
grep -q '^CONFIG_IPC_NS=y' out/embedded.config

cp -f out/.config out/config.droidspaces
ls -l out/arch/arm64/boot/Image
echo "DONE"
