/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_DIAG_H
#define J706F_DIAG_H

#ifdef CONFIG_TB_J706F_RAM_DIAG
extern const u8 __dtb_j706f_diag_begin[];
extern const u8 __dtb_j706f_virt_begin[];
void __init j706f_diag_handoff(void *dt, int size);
#else
static inline void j706f_diag_handoff(void *dt, int size) { }
#endif

#endif
