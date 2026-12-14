# Out-of-tree kbuild for xr_fbt.ko (4.19.325 harbiu, arm64)
#
# The running kernel is built with ZyC clang 16.0.6 (CONFIG_CC_IS_CLANG=y,
# CONFIG_CLANG_VERSION=160006). Build the module with that same clang.
# Do NOT load a gcc-built xr_fbt.ko on the device: running a CC_IS_CLANG
# .config through gcc makes syncconfig rewrite the config, so the generated
# headers no longer match the running kernel.
#
# The 4.19 top Makefile only passes --target=<triple> to clang when
# CROSS_COMPILE is set (Makefile:761-764); LLVM=1 alone does not set it and
# clang would compile for the host. So CROSS_COMPILE/CLANG_TRIPLE are required.
#
# CI example (kernel already built in <kernel build dir>, same commit/config
# as the running kernel, Module.symvers from that same build):
#   make -C <kernel build dir> M=$(pwd) ARCH=arm64 LLVM=1 \
#        CROSS_COMPILE=aarch64-linux-gnu- CLANG_TRIPLE=aarch64-linux-gnu- \
#        LOCALVERSION= modules
# or, via this Makefile:
#   make KDIR=<kernel build dir> ARCH=arm64 LLVM=1 \
#        CROSS_COMPILE=aarch64-linux-gnu- CLANG_TRIPLE=aarch64-linux-gnu- \
#        LOCALVERSION=
# (clang from the ZyC 16.0.6 toolchain must be first in PATH.)
#
# Then check:
#   modinfo -F vermagic xr_fbt.ko
#   == 4.19.325-cip136-st20-harbiu.1.1.0-rc.1-20261130 SMP preempt mod_unload modversions aarch64
#
# Do NOT build against a tree whose .config / Module.symvers / generated
# headers differ from the running kernel (see README "Build").

obj-m += xr_fbt.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
