# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2015-2019 Jason A. Donenfeld. All Rights Reserved.
#
# https://git.zx2c4.com/wireguard-linux-compat/ v1.0.20220627
# 18fbcd68a35a892527345dc5679d0b2d860ee004
# Integrate the generic and ARM64 backends with this tree's 4.14 APIs.

obj-$(CONFIG_WIREGUARD) += wireguard.o
wireguard-y := main.o noise.o device.o peer.o timers.o queueing.o send.o \
	receive.o socket.o peerlookup.o allowedips.o ratelimiter.o cookie.o netlink.o

ccflags-y += -D'pr_fmt(fmt)=KBUILD_MODNAME ": " fmt'
ccflags-y += -I$(src)/crypto/include
ccflags-y += -I$(src)/compat/simd/include
ifeq ($(wildcard $(srctree)/arch/$(SRCARCH)/include/asm/simd.h),)
ccflags-y += -I$(src)/compat/simd-asm/include
endif
ccflags-$(CONFIG_WIREGUARD_DEBUG) += -DDEBUG -DCONFIG_ZINC_SELFTEST

# lib/crypto already provides the 4.14 stable BLAKE2s interface.
# Keep the private Zinc implementation in its own symbol namespace.
ccflags-y += -Dblake2s_init=zinc_blake2s_init \
	-Dblake2s_init_key=zinc_blake2s_init_key \
	-Dblake2s_update=zinc_blake2s_update -Dblake2s_final=zinc_blake2s_final
wireguard-y += crypto/zinc/chacha20/chacha20.o crypto/zinc/poly1305/poly1305.o \
	crypto/zinc/chacha20poly1305.o crypto/zinc/blake2s/blake2s.o \
	crypto/zinc/curve25519/curve25519.o

ifeq ($(CONFIG_ARM64),y)
ccflags-y += -DCONFIG_ZINC_ARCH_ARM64
wireguard-y += crypto/zinc/chacha20/chacha20-arm64.o \
	crypto/zinc/poly1305/poly1305-arm64.o

quiet_cmd_wg_perlasm = PERLASM $@
      cmd_wg_perlasm = $(PERL) $< void $@
targets += crypto/zinc/chacha20/chacha20-arm64.S \
	crypto/zinc/poly1305/poly1305-arm64.S

$(obj)/crypto/zinc/%.S: $(src)/crypto/zinc/%.pl FORCE
	$(call if_changed,wg_perlasm)
endif
