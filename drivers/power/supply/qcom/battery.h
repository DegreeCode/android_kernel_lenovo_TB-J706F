/* Copyright (c) 2017, 2019 The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#ifndef __BATTERY_H
#define __BATTERY_H

struct charger_param {
	u32 fcc_step_delay_ms;
	u32 fcc_step_size_ua;
	u32 smb_version;
	u32 hvdcp3_max_icl_ua;
	u32 forced_main_fcc;
	u32 qc4_max_icl_ua;
};

struct votable;
int get_unforced_result(struct votable *votable);
int qcom_batt_init(struct charger_param *param);
void qcom_batt_deinit(void);
#if IS_BUILTIN(CONFIG_SMB1390_CHARGE_PUMP_PSY) && !defined(MODULE)
void smb1390_set_charger_online(bool online);
#else
static inline void smb1390_set_charger_online(bool online) {}
#endif
#endif /* __BATTERY_H */
