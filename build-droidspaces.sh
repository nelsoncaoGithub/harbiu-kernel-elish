#!/usr/bin/env bash
# Build elish kernel with droidspaces-required kernel features.
# Base config: arch/arm64/configs/harbiu_1126_defconfig (the #10 baseline).
set -euo pipefail

export PATH="$HOME/zyc-clang/bin:$PATH"
export CCACHE_DIR="${CCACHE_DIR:-$HOME/.cache/ccache_droidspaces}"
export CCACHE_COMPILERCHECK=content
export CCACHE_SLOPPINESS=time_macros,include_file_mtime,include_file_ctime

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

echo "== baseline defconfig =="
make "${MAKE_ARGS[@]}" harbiu_1126_defconfig

echo "== enable droidspaces kernel options =="
scripts/config --file out/.config \
    -e SYSVIPC -e POSIX_MQUEUE -e NAMESPACES \
    -e PID_NS -e IPC_NS -e UTS_NS -e NET_NS -e USER_NS \
    -e DEVTMPFS -e MACVLAN -e VETH -e BRIDGE -e TUN \
    -e NETFILTER -e NF_NAT -e IP6_NF_IPTABLES -e IP6_NF_NAT -e IP6_NF_TARGET_MASQUERADE \
    -e CGROUPS -e CGROUP_PIDS -e CGROUP_DEVICE -e CGROUP_FREEZER -e CGROUP_SCHED -e CGROUP_CPUACCT \
    -e OVERLAY_FS -e SECCOMP -e SECCOMP_FILTER || true

if [ "$KEEP_DEBUG_INFO" != "1" ]; then
    scripts/config --file out/.config -d DEBUG_INFO -d DEBUG_INFO_DWARF4 || true
fi

make "${MAKE_ARGS[@]}" olddefconfig

echo "== verify required options =="
fail=0
for c in PID_NS IPC_NS SYSVIPC DEVTMPFS MACVLAN IP6_NF_NAT IP6_NF_TARGET_MASQUERADE CGROUP_PIDS USER_NS; do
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

cp -f out/.config out/config.droidspaces
ls -l out/arch/arm64/boot/Image
echo "DONE"
