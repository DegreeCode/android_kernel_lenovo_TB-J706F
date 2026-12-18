/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * VM-only PID 1. Delay forever without issuing a restart. The kernel
 * timer must restart the VM even though PID 1 never confirms success.
 */
	.text
	.global _start
_start:
	adr	x0, delay
	mov	x1, xzr
	mov	x8, #101	/* arm64 nanosleep */
	svc	#0
	b	_start

	.balign	8
delay:
	.quad	60, 0
