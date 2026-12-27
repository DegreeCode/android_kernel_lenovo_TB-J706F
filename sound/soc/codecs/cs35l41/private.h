/* SPDX-License-Identifier: GPL-2.0-only */
/* CS35L41 private state. Copyright (c) 2018 Cirrus Logic Inc. */
#ifndef PEARL_CS35L41_PRIVATE_H
#define PEARL_CS35L41_PRIVATE_H
#include <sound/cs35l41.h>
struct cs35l41_private {
	struct wm_adsp dsp; /* needs to be first member */
	struct snd_soc_codec *codec;
	struct cs35l41_platform_data pdata;
	struct device *dev;
	struct regmap *regmap;
	struct regulator_bulk_data supplies[2];
	int num_supplies;
	int irq;
	int clksrc;
	int extclk_freq;
	int extclk_cfg;
	int sclk;
	unsigned int speaker;
	bool dspa_mode;
	bool i2s_mode;
	bool swire_mode;
	bool halo_booted;
	bool bus_spi;
	bool runtime_switch;
	bool enabled;
	bool stream_ready;
	bool route_ready;
	unsigned int stage;
	unsigned int fault_stage;
	bool fault;
	bool quiesce_pending;
	bool stopping;
	bool fast_enabled;
	unsigned int poll_budget;
	struct cs35l41_delta *fast_data;
	unsigned int fast_index;
	const char *fast_files[4];
	struct soc_enum fast_enum;
	struct mutex amp_lock;
	struct delayed_work monitor;
	unsigned long status;
	unsigned int starts;
	unsigned int signals;
	unsigned int last_slot;
	unsigned int last_width;
	/* GPIO for /RST */
	struct gpio_desc *reset_gpio;
	struct mutex rate_lock;
};

void cs35l41_stop(struct cs35l41_private *amp);
int cs35l41_probe(struct cs35l41_private *cs35l41,
				struct cs35l41_platform_data *pdata);

#endif
