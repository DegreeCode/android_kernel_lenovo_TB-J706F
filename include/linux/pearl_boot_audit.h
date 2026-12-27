/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_PEARL_BOOT_AUDIT_H
#define _LINUX_PEARL_BOOT_AUDIT_H

#include <linux/init.h>

#if defined(CONFIG_TB_J706F_RAM_AUDIT) && !defined(MODULE)
void pearl_boot_stage(const char *stage);
void __init pearl_boot_slot(unsigned int slot);
void pearl_boot_fault(const char *kind);
#else
static inline void pearl_boot_stage(const char *stage) {}
static inline void pearl_boot_slot(unsigned int slot) {}
static inline void pearl_boot_fault(const char *kind) {}
#endif

#endif
