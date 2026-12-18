/* SPDX-License-Identifier: GPL-2.0-only */
/* AArch32 userspace on the 64-bit kernel. Verify the Binder ABI on hwbinder. */
	.syntax unified
	.arm
	.text
	.global _start
_start:
	mov	r7, #5			/* open */
	adr	r0, node
	mov	r1, #2			/* O_RDWR */
	mov	r2, #0
	svc	#0
	cmp	r0, #0
	blt	fail
	sub	sp, sp, #8
	mov	r2, sp
	movw	r1, #0x6209		/* BINDER_VERSION = 0xc0046209 */
	movt	r1, #0xc004
	mov	r7, #54			/* ioctl */
	svc	#0
	cmp	r0, #0
	bne	fail
	ldr	r3, [sp]
	cmp	r3, #8
	bne	fail
	mov	r0, #0
	b	exit
fail:
	mov	r0, #1
exit:
	mov	r7, #1
	svc	#0
node:
	.asciz	"/binder/hwbinder"
