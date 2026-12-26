/*
 * ac108.c  --  ac108 ALSA Soc Audio driver
 *
 * Version: 3.0
 *
 * Author: panjunwen
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 */

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/firmware.h>
#include <linux/delay.h>
#include <linux/pm.h>
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/debugfs.h>
#include <linux/slab.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/initval.h>
#include <linux/of.h>
#include <sound/tlv.h>
#include <linux/regulator/consumer.h>
#include <linux/io.h>
#include <misc/hardware.h>

#include "ac108.h"


#define AC108_DEBUG_EN			1

#if AC108_DEBUG_EN
#define AC108_DEBUG(...)		pr_debug(__VA_ARGS__)
#else
#define AC108_DEBUG(...)
#endif


//test config
#define AC108_DAPM_TEST_EN		0
#define AC108_CODEC_RW_TEST_EN	1  //0
#define AC108_ADC_PATTERN_SEL	ADC_PTN_0x5A5A5A		//0:ADC normal,  1:0x5A5A5A,  2:0x123456,  3:0x000000,  4~7:I2S_RX_DATA,  other:reserved


//AC108 config
#define AC108_CHANNELS_MAX		4  //6		//range[1, 16] 
#define AC108_SLOT_WIDTH		16		//16bit or 32bit slot width, other value will be reserved
#define AC108_ENCODING_EN		0		//TX Encoding mode enable
#define AC108_ENCODING_CH_NUMS 	4		//TX Encoding channel numbers, must be dual, range[1, 16]
#define AC108_PGA_GAIN			ADC_PGA_GAIN_28dB	//0dB~30dB and -6dB, except 1~2dB
#define AC108_LRCK_PERIOD		((AC108_SLOT_WIDTH*(AC108_ENCODING_EN ? 2 : AC108_CHANNELS_MAX))/2)	//range[1, 1024], default PCM mode, I2S/LJ/RJ mode shall divide by 2

#define AC108_SDO2_EN			0		//AC108 SDO2/TX2 Enable (SDO1 has be enabled default)
#define AC108_DMIC_EN			0		//0:ADC	 1:DMIC
#define AC108_IDLE_RESET_EN		1		//reset AC108 when in idle time
#define AC108_POWERON_RESET_EN	1		//AC108 poweron soft reset enable
#define AC108_MATCH_DTS_EN		0		//AC108 match method select: 0: i2c_detect, 1:devices tree

//#define AC108_DVCC_NAME			"ac108_dvcc_1v8"
//#define AC108_AVCC_VCCIO_NAME	"ac108_avcc_vccio_3v3"
#define AC108_REGULATOR_NAME	"voltage_enable"
#define AC108_RATES 			(SNDRV_PCM_RATE_8000_96000 | SNDRV_PCM_RATE_KNOT)
#define AC108_FORMATS			(SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S20_3LE | SNDRV_PCM_FMTBIT_S24_LE | SNDRV_PCM_FMTBIT_S32_LE)


/* The Pearl machine driver controls one four-channel array. */
static DEFINE_MUTEX(ac108_lock);
static struct i2c_client *i2c_clt[(AC108_CHANNELS_MAX+3)/4];

enum ac108_rail {
	AC108_L4,
	AC108_L11,
	AC108_L17,
	AC108_DVCC,
	AC108_AVCC,
	AC108_NUM_RAILS,
};

#define AC108_ALL_RAILS GENMASK(AC108_NUM_RAILS - 1, 0)

/* Keep the ROW power-up order. The first three rails are shared with USB. */
static const struct {
	const char *name;
	int min_uv;
	int max_uv;
} ac108_rails[] = {
	[AC108_L4]   = { "pm6150_l4",  880000,  880000 },
	[AC108_L11]  = { "pm6150_l11", 1800000, 1800000 },
	[AC108_L17]  = { "pm6150_l17", 3000000, 3200000 },
	[AC108_DVCC] = { "pm6150_l10", 1800000, 1800000 },
	[AC108_AVCC] = { "pm6150_l16", 3300000, 3300000 },
};

#define AC108_CHIP_ID	0x4a
#define AC108_RESET_CMD	0x12

/* One complete init request, including any bounded retries. */
struct ac108_result {
	const char *source;
	const char *stage;
	int error;
	int reset_error;
	u8 reg;
	u8 chip_id;
	u8 attempts;
	u8 writes;
	u8 checks;
};

/* Stop and suspend outcomes are independent of later recovery. */
struct ac108_outcome {
	unsigned int count;
	unsigned int failures;
	int error;
};

struct ac108_priv {
	struct i2c_client *i2c;
	struct snd_soc_codec *codec;
	struct regulator *supplies[AC108_NUM_RAILS];
	unsigned long enabled;
	unsigned long pending_release;
	int first_unwind_err;
	bool initialized;
	bool suspended;
	bool debug_registered;
	struct ac108_result probe;
	struct ac108_result last;
	struct ac108_outcome stop;
	struct ac108_outcome suspend;
	struct ac108_outcome unwind;
	unsigned int successes;
	unsigned int failures;
};

static const struct regmap_config ac108_regmap_config = {
	.reg_bits = 8,	//Number of bits in a register address
	.val_bits = 8,	//Number of bits in a register value
};


struct real_val_to_reg_val {
	unsigned int real_val;
	unsigned int reg_val;
};

struct pll_div {
	u32 freq_in;
	u32 freq_out;
	u32 m1;
	u32 m2;
	u32 n;
	u32 k1;
	u32 k2;
};



static const struct real_val_to_reg_val ac108_sample_rate[] = {
	{8000,  0},
	{11025, 1},
	{12000, 2},
	{16000, 3},
	{22050, 4},
	{24000, 5},
	{32000, 6},
	{44100, 7},
	{48000, 8},
	{96000, 9},
};

static const struct real_val_to_reg_val ac108_sample_resolution[] = {
	{8,  1},
	{12, 2},
	{16, 3},
	{20, 4},
	{24, 5},
	{28, 6},
	{32, 7},
};

static const struct real_val_to_reg_val ac108_bclk_div[] = {
	{0,  0},
	{1,  1},
	{2,  2},
	{4,  3},
	{6,  4},
	{8,  5},
	{12, 6},
	{16, 7},
	{24, 8},
	{32, 9},
	{48, 10},
	{64, 11},
	{96, 12},
	{128,13},
	{176,14},
	{192,15},
};

//FOUT =(FIN * N) / [(M1+1) * (M2+1)*(K1+1)*(K2+1)] ;	M1[0,31],  M2[0,1],  N[0,1023],  K1[0,31],  K2[0,1]
static const struct pll_div ac108_pll_div[] = {
	{400000,   24576000, 0,  0, 983,  7,  1},	//<out: 24.575M>
	{512000,   24576000, 0,  0, 960,  9,  1},	//24576000/48
	{768000,   24576000, 0,  0, 640,  9,  1},	//24576000/32
	{800000,   24576000, 0,  0, 768,  24, 0},
	{1024000,  24576000, 0,  0, 480,  9,  1},	//24576000/24
	{1536000,  24576000, 0,  0, 320,  9,  1},
	{1600000,  24576000, 0,  0, 384,  24, 0},
	{2048000,  24576000, 0,  0, 240,  9,  1},	//24576000/12
	{3072000,  24576000, 0,  0, 160,  9,  1},	//24576000/8
	{4096000,  24576000, 0,  0, 120,  9,  1},	//24576000/6
	{6000000,  24576000, 4,  0, 512,  24, 0},
	{12000000, 24576000, 9,  0, 512,  24, 0},
	{13000000, 24576000, 12, 0, 639,  12, 1},	//<out: 24.577M>
	{15360000, 24576000, 9,  0, 320,  9,  1},
	{16000000, 24576000, 9,  0, 384,  24, 0},
	{19200000, 24576000, 11, 0, 384,  24, 0},
	{19680000, 24576000, 15, 1, 999,  24, 0},	//<out: 24.575M>
	{24000000, 24576000, 9,  0, 256,  24, 0},
	
	{400000,   22579200, 0,  0, 1016, 8,  1},	//<out: 22.5778M>
	{512000,   22579200, 0,  0, 882,  9,  1},
	{768000,   22579200, 0,  0, 588,  9,  1},
	{800000,   22579200, 0,  0, 508,  8,  1},	//<out: 22.5778M>
	{1024000,  22579200, 0,  0, 441,  9,  1},
	{1600000,  22579200, 0,  0, 254,  8,  1},	//<out: 22.5778M>
	{2048000,  22579200, 1,  0, 441,  9,  1},
	{3072000,  22579200, 2,  0, 441,  9,  1},
	{4096000,  22579200, 3,  0, 441,  9,  1},
	{6000000,  22579200, 5,  0, 429,  18, 0},	//<out: 22.5789M>
	{12000000, 22579200, 11, 0, 429,  18, 0},	//<out: 22.5789M>
	{13000000, 22579200, 12, 0, 429,  18, 0},	//<out: 22.5789M>
	{15360000, 22579200, 14, 0, 441,  9,  1},
	{16000000, 22579200, 24, 0, 882,  24, 0},
	{19200000, 22579200, 4,  0, 147,  24, 0},
	{19680000, 22579200, 13, 1, 771,  23, 0},	//<out: 22.5793M>
	{24000000, 22579200, 24, 0, 588,  24, 0},

	{12288000, 24576000, 9,  0, 400,  9,  1},	//24576000/2
	{11289600, 22579200, 9,  0, 400,  9,  1},	//22579200/2

	{24576000/1,   24576000, 9,  0, 200, 9, 1},	//24576000
	{24576000/4,   24576000, 4,  0, 400, 9, 1},	//6144000
	{24576000/16,  24576000, 0,  0, 320, 9, 1},	//1536000
	{24576000/64,  24576000, 0,  0, 640, 4, 1},	//384000
	{24576000/96,  24576000, 0,  0, 960, 4, 1},	//256000
	{24576000/128, 24576000, 0,  0, 512, 1, 1},	//192000
	{24576000/176, 24576000, 0,  0, 880, 4, 0},	//140000
	{24576000/192, 24576000, 0,  0, 960, 4, 0},	//128000

	{22579200/1,   22579200, 9,  0, 200, 9, 1},	//22579200
	{22579200/4,   22579200, 4,  0, 400, 9, 1},	//5644800
	{22579200/16,  22579200, 0,  0, 320, 9, 1},	//1411200
	{22579200/64,  22579200, 0,  0, 640, 4, 1},	//352800
	{22579200/96,  22579200, 0,  0, 960, 4, 1},	//235200
	{22579200/128, 22579200, 0,  0, 512, 1, 1},	//176400
	{22579200/176, 22579200, 0,  0, 880, 4, 0},	//128290
	{22579200/192, 22579200, 0,  0, 960, 4, 0},	//117600

	{22579200/6,   22579200, 2,  0, 360, 9, 1},	//3763200
	{22579200/8,   22579200, 0,  0, 160, 9, 1}, //2822400
	{22579200/12,  22579200, 0,  0, 240, 9, 1},	//1881600
	{22579200/24,  22579200, 0,  0, 480, 9, 1}, //940800
	{22579200/32,  22579200, 0,  0, 640, 9, 1}, //705600
	{22579200/48,  22579200, 0,  0, 960, 9, 1}, //470400
};


static const DECLARE_TLV_DB_SCALE(adc1_pga_gain_tlv,0,100,0);
static const DECLARE_TLV_DB_SCALE(adc2_pga_gain_tlv,0,100,0);
static const DECLARE_TLV_DB_SCALE(adc3_pga_gain_tlv,0,100,0);
static const DECLARE_TLV_DB_SCALE(adc4_pga_gain_tlv,0,100,0);

static const DECLARE_TLV_DB_SCALE(ch1_digital_vol_tlv,-11925,75,0);
static const DECLARE_TLV_DB_SCALE(ch2_digital_vol_tlv,-11925,75,0);
static const DECLARE_TLV_DB_SCALE(ch3_digital_vol_tlv,-11925,75,0);
static const DECLARE_TLV_DB_SCALE(ch4_digital_vol_tlv,-11925,75,0);

static const DECLARE_TLV_DB_SCALE(channel1_ch1_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel1_ch2_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel1_ch3_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel1_ch4_dig_mix_vol_tlv,-600,600,0);

static const DECLARE_TLV_DB_SCALE(channel2_ch1_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel2_ch2_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel2_ch3_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel2_ch4_dig_mix_vol_tlv,-600,600,0);

static const DECLARE_TLV_DB_SCALE(channel3_ch1_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel3_ch2_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel3_ch3_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel3_ch4_dig_mix_vol_tlv,-600,600,0);

static const DECLARE_TLV_DB_SCALE(channel4_ch1_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel4_ch2_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel4_ch3_dig_mix_vol_tlv,-600,600,0);
static const DECLARE_TLV_DB_SCALE(channel4_ch4_dig_mix_vol_tlv,-600,600,0);

//static const DECLARE_TLV_DB_SCALE(adc_pga_gain_tlv,0,100,0);
//static const DECLARE_TLV_DB_SCALE(digital_vol_tlv,-11925,75,0);
//static const DECLARE_TLV_DB_SCALE(digital_mix_vol_tlv,-600,600,0);


/*************************************** General(volume) controls *******************************************/
//ac108 common controls
static const struct snd_kcontrol_new ac108_controls[] = {
	SOC_SINGLE_TLV("ADC1 PGA gain", ANA_PGA1_CTRL, ADC1_ANALOG_PGA, 0x1f, 0, adc1_pga_gain_tlv),
	SOC_SINGLE_TLV("ADC2 PGA gain", ANA_PGA2_CTRL, ADC2_ANALOG_PGA, 0x1f, 0, adc2_pga_gain_tlv),
	SOC_SINGLE_TLV("ADC3 PGA gain", ANA_PGA3_CTRL, ADC3_ANALOG_PGA, 0x1f, 0, adc3_pga_gain_tlv),
	SOC_SINGLE_TLV("ADC4 PGA gain", ANA_PGA4_CTRL, ADC4_ANALOG_PGA, 0x1f, 0, adc4_pga_gain_tlv),

	SOC_SINGLE_TLV("CH1 digital volume", ADC1_DVOL_CTRL, 0, 0xff, 0, ch1_digital_vol_tlv),
	SOC_SINGLE_TLV("CH2 digital volume", ADC2_DVOL_CTRL, 0, 0xff, 0, ch2_digital_vol_tlv),
	SOC_SINGLE_TLV("CH3 digital volume", ADC3_DVOL_CTRL, 0, 0xff, 0, ch3_digital_vol_tlv),
	SOC_SINGLE_TLV("CH4 digital volume", ADC4_DVOL_CTRL, 0, 0xff, 0, ch4_digital_vol_tlv),

	SOC_SINGLE_TLV("CH1 ch1 mixer gain", ADC1_DMIX_SRC, ADC1_ADC1_DMXL_GC, 1, 0, channel1_ch1_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH1 ch2 mixer gain", ADC1_DMIX_SRC, ADC1_ADC2_DMXL_GC, 1, 0, channel1_ch2_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH1 ch3 mixer gain", ADC1_DMIX_SRC, ADC1_ADC3_DMXL_GC, 1, 0, channel1_ch3_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH1 ch4 mixer gain", ADC1_DMIX_SRC, ADC1_ADC4_DMXL_GC, 1, 0, channel1_ch4_dig_mix_vol_tlv),

	SOC_SINGLE_TLV("CH2 ch1 mixer gain", ADC2_DMIX_SRC, ADC2_ADC1_DMXL_GC, 1, 0, channel2_ch1_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH2 ch2 mixer gain", ADC2_DMIX_SRC, ADC2_ADC2_DMXL_GC, 1, 0, channel2_ch2_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH2 ch3 mixer gain", ADC2_DMIX_SRC, ADC2_ADC3_DMXL_GC, 1, 0, channel2_ch3_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH2 ch4 mixer gain", ADC2_DMIX_SRC, ADC2_ADC4_DMXL_GC, 1, 0, channel2_ch4_dig_mix_vol_tlv),

	SOC_SINGLE_TLV("CH3 ch1 mixer gain", ADC3_DMIX_SRC, ADC3_ADC1_DMXL_GC, 1, 0, channel3_ch1_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH3 ch2 mixer gain", ADC3_DMIX_SRC, ADC3_ADC2_DMXL_GC, 1, 0, channel3_ch2_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH3 ch3 mixer gain", ADC3_DMIX_SRC, ADC3_ADC3_DMXL_GC, 1, 0, channel3_ch3_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH3 ch4 mixer gain", ADC3_DMIX_SRC, ADC3_ADC4_DMXL_GC, 1, 0, channel3_ch4_dig_mix_vol_tlv),

	SOC_SINGLE_TLV("CH4 ch1 mixer gain", ADC4_DMIX_SRC, ADC4_ADC1_DMXL_GC, 1, 0, channel4_ch1_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH4 ch2 mixer gain", ADC4_DMIX_SRC, ADC4_ADC2_DMXL_GC, 1, 0, channel4_ch2_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH4 ch3 mixer gain", ADC4_DMIX_SRC, ADC4_ADC3_DMXL_GC, 1, 0, channel4_ch3_dig_mix_vol_tlv),
	SOC_SINGLE_TLV("CH4 ch4 mixer gain", ADC4_DMIX_SRC, ADC4_ADC4_DMXL_GC, 1, 0, channel4_ch4_dig_mix_vol_tlv),

	//SOC_SINGLE_TLV("CH1 mixer gain", ADC1_DMIX_SRC, ADC1_ADC1_DMXL_GC, 0x0f, 0, digital_mix_vol_tlv),
	//SOC_SINGLE_TLV("CH2 mixer gain", ADC2_DMIX_SRC, ADC2_ADC1_DMXL_GC, 0x0f, 0, digital_mix_vol_tlv),
	//SOC_SINGLE_TLV("CH3 mixer gain", ADC3_DMIX_SRC, ADC3_ADC1_DMXL_GC, 0x0f, 0, digital_mix_vol_tlv),
	//SOC_SINGLE_TLV("CH4 mixer gain", ADC4_DMIX_SRC, ADC4_ADC1_DMXL_GC, 0x0f, 0, digital_mix_vol_tlv),
};


/*************************************** DAPM controls *******************************************/
//ADC12 DMIC1 Source Select Mux
static const char *adc12_dmic1_src_mux_text[] = {
	"ADC12 switch", "DMIC1 switch"
};
static const struct soc_enum adc12_dmic1_src_mux_enum =
	SOC_ENUM_SINGLE(DMIC_EN, DMIC1_EN, 2, adc12_dmic1_src_mux_text);
static const struct snd_kcontrol_new adc12_dmic1_src_mux =
	SOC_DAPM_ENUM("ADC12 DMIC1 MUX", adc12_dmic1_src_mux_enum);

//ADC34 DMIC2 Source Select Mux
static const char *adc34_dmic2_src_mux_text[] = {
	"ADC34 switch", "DMIC2 switch"
};
static const struct soc_enum adc34_dmic2_src_mux_enum =
	SOC_ENUM_SINGLE(DMIC_EN, DMIC2_EN, 2, adc34_dmic2_src_mux_text);
static const struct snd_kcontrol_new adc34_dmic2_src_mux =
	SOC_DAPM_ENUM("ADC34 DMIC2 MUX", adc34_dmic2_src_mux_enum);

//ADC1 Digital Source Select Mux
static const char *adc1_digital_src_mux_text[] = {
	"ADC1 switch", "ADC2 switch", "ADC3 switch", "ADC4 switch"
};
static const struct soc_enum adc1_digital_src_mux_enum =
	SOC_ENUM_SINGLE(ADC_DSR, DIG_ADC1_SRS, 4, adc1_digital_src_mux_text);
static const struct snd_kcontrol_new adc1_digital_src_mux =
	SOC_DAPM_ENUM("ADC1 DIG MUX", adc1_digital_src_mux_enum);

//ADC2 Digital Source Select Mux
static const char *adc2_digital_src_mux_text[] = {
	"ADC1 switch", "ADC2 switch", "ADC3 switch", "ADC4 switch"
};
static const struct soc_enum adc2_digital_src_mux_enum =
	SOC_ENUM_SINGLE(ADC_DSR, DIG_ADC2_SRS, 4, adc2_digital_src_mux_text);
static const struct snd_kcontrol_new adc2_digital_src_mux =
	SOC_DAPM_ENUM("ADC2 DIG MUX", adc2_digital_src_mux_enum);

//ADC3 Digital Source Select Mux
static const char *adc3_digital_src_mux_text[] = {
	"ADC1 switch", "ADC2 switch", "ADC3 switch", "ADC4 switch"
};
static const struct soc_enum adc3_digital_src_mux_enum =
	SOC_ENUM_SINGLE(ADC_DSR, DIG_ADC3_SRS, 4, adc3_digital_src_mux_text);
static const struct snd_kcontrol_new adc3_digital_src_mux =
	SOC_DAPM_ENUM("ADC3 DIG MUX", adc3_digital_src_mux_enum);

//ADC4 Digital Source Select Mux
static const char *adc4_digital_src_mux_text[] = {
	"ADC1 switch", "ADC2 switch", "ADC3 switch", "ADC4 switch"
};
static const struct soc_enum adc4_digital_src_mux_enum =
	SOC_ENUM_SINGLE(ADC_DSR, DIG_ADC4_SRS, 4, adc4_digital_src_mux_text);
static const struct snd_kcontrol_new adc4_digital_src_mux =
	SOC_DAPM_ENUM("ADC4 DIG MUX", adc4_digital_src_mux_enum);

//ADC1 Digital Source Control Mixer
static const struct snd_kcontrol_new adc1_digital_src_mixer[] = {
	SOC_DAPM_SINGLE("ADC1 DAT switch", ADC1_DMIX_SRC, ADC1_ADC1_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC2 DAT switch", ADC1_DMIX_SRC, ADC1_ADC2_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC3 DAT switch", ADC1_DMIX_SRC, ADC1_ADC3_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC4 DAT switch", ADC1_DMIX_SRC, ADC1_ADC4_DMXL_SRC, 1, 0),
};

//ADC2 Digital Source Control Mixer
static const struct snd_kcontrol_new adc2_digital_src_mixer[] = {
	SOC_DAPM_SINGLE("ADC1 DAT switch", ADC2_DMIX_SRC, ADC2_ADC1_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC2 DAT switch", ADC2_DMIX_SRC, ADC2_ADC2_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC3 DAT switch", ADC2_DMIX_SRC, ADC2_ADC3_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC4 DAT switch", ADC2_DMIX_SRC, ADC2_ADC4_DMXL_SRC, 1, 0),
};

//ADC3 Digital Source Control Mixer
static const struct snd_kcontrol_new adc3_digital_src_mixer[] = {
	SOC_DAPM_SINGLE("ADC1 DAT switch", ADC3_DMIX_SRC, ADC3_ADC1_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC2 DAT switch", ADC3_DMIX_SRC, ADC3_ADC2_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC3 DAT switch", ADC3_DMIX_SRC, ADC3_ADC3_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC4 DAT switch", ADC3_DMIX_SRC, ADC3_ADC4_DMXL_SRC, 1, 0),
};

//ADC4 Digital Source Control Mixer
static const struct snd_kcontrol_new adc4_digital_src_mixer[] = {
	SOC_DAPM_SINGLE("ADC1 DAT switch", ADC4_DMIX_SRC, ADC4_ADC1_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC2 DAT switch", ADC4_DMIX_SRC, ADC4_ADC2_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC3 DAT switch", ADC4_DMIX_SRC, ADC4_ADC3_DMXL_SRC, 1, 0),
	SOC_DAPM_SINGLE("ADC4 DAT switch", ADC4_DMIX_SRC, ADC4_ADC4_DMXL_SRC, 1, 0),
};

//I2S TX1 Ch1 Mapping Mux
static const char *i2s_tx1_ch1_map_mux_text[] = {
	"ADC1 Sample switch", "ADC2 Sample switch", "ADC3 Sample switch", "ADC4 Sample switch"
};
static const struct soc_enum i2s_tx1_ch1_map_mux_enum =
	SOC_ENUM_SINGLE(I2S_TX1_CHMP_CTRL1, TX1_CH1_MAP, 4, i2s_tx1_ch1_map_mux_text);
static const struct snd_kcontrol_new i2s_tx1_ch1_map_mux =
	SOC_DAPM_ENUM("I2S TX1 CH1 MUX", i2s_tx1_ch1_map_mux_enum);

//I2S TX1 Ch2 Mapping Mux
static const char *i2s_tx1_ch2_map_mux_text[] = {
	"ADC1 Sample switch", "ADC2 Sample switch", "ADC3 Sample switch", "ADC4 Sample switch"
};
static const struct soc_enum i2s_tx1_ch2_map_mux_enum =
	SOC_ENUM_SINGLE(I2S_TX1_CHMP_CTRL1, TX1_CH2_MAP, 4, i2s_tx1_ch2_map_mux_text);
static const struct snd_kcontrol_new i2s_tx1_ch2_map_mux =
	SOC_DAPM_ENUM("I2S TX1 CH2 MUX", i2s_tx1_ch2_map_mux_enum);

//I2S TX1 Ch3 Mapping Mux
static const char *i2s_tx1_ch3_map_mux_text[] = {
	"ADC1 Sample switch", "ADC2 Sample switch", "ADC3 Sample switch", "ADC4 Sample switch"
};
static const struct soc_enum i2s_tx1_ch3_map_mux_enum =
	SOC_ENUM_SINGLE(I2S_TX1_CHMP_CTRL1, TX1_CH3_MAP, 4, i2s_tx1_ch3_map_mux_text);
static const struct snd_kcontrol_new i2s_tx1_ch3_map_mux =
	SOC_DAPM_ENUM("I2S TX1 CH3 MUX", i2s_tx1_ch3_map_mux_enum);

//I2S TX1 Ch4 Mapping Mux
static const char *i2s_tx1_ch4_map_mux_text[] = {
	"ADC1 Sample switch", "ADC2 Sample switch", "ADC3 Sample switch", "ADC4 Sample switch"
};
static const struct soc_enum i2s_tx1_ch4_map_mux_enum =
	SOC_ENUM_SINGLE(I2S_TX1_CHMP_CTRL1, TX1_CH4_MAP, 4, i2s_tx1_ch4_map_mux_text);
static const struct snd_kcontrol_new i2s_tx1_ch4_map_mux =
	SOC_DAPM_ENUM("I2S TX1 CH4 MUX", i2s_tx1_ch4_map_mux_enum);


/*************************************** DAPM widgets *******************************************/
//ac108 dapm widgets
static const struct snd_soc_dapm_widget ac108_dapm_widgets[] = {
	//input widgets
	SND_SOC_DAPM_INPUT("MIC1P"),
	SND_SOC_DAPM_INPUT("MIC1N"),
	
	SND_SOC_DAPM_INPUT("MIC2P"),
	SND_SOC_DAPM_INPUT("MIC2N"),
	
	SND_SOC_DAPM_INPUT("MIC3P"),
	SND_SOC_DAPM_INPUT("MIC3N"),
	
	SND_SOC_DAPM_INPUT("MIC4P"),
	SND_SOC_DAPM_INPUT("MIC4N"),

	SND_SOC_DAPM_INPUT("DMIC1"),
	SND_SOC_DAPM_INPUT("DMIC2"),


	//MIC PGA
	SND_SOC_DAPM_PGA("MIC1 PGA", ANA_ADC1_CTRL1, ADC1_PGA_ENABLE, 0, NULL, 0),
	SND_SOC_DAPM_PGA("MIC2 PGA", ANA_ADC2_CTRL1, ADC2_PGA_ENABLE, 0, NULL, 0),
	SND_SOC_DAPM_PGA("MIC3 PGA", ANA_ADC3_CTRL1, ADC3_PGA_ENABLE, 0, NULL, 0),
	SND_SOC_DAPM_PGA("MIC4 PGA", ANA_ADC4_CTRL1, ADC4_PGA_ENABLE, 0, NULL, 0),

	//DMIC PGA
	SND_SOC_DAPM_PGA("DMIC1L PGA", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("DMIC1R PGA", SND_SOC_NOPM, 0, 0, NULL, 0),
	
	SND_SOC_DAPM_PGA("DMIC2L PGA", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("DMIC2R PGA", SND_SOC_NOPM, 0, 0, NULL, 0),


	//ADC1 DIG MUX
	SND_SOC_DAPM_MUX("ADC1 DIG MUX", ADC_DIG_EN, ENAD1, 0, &adc1_digital_src_mux),

	//ADC2 DIG MUX
	SND_SOC_DAPM_MUX("ADC2 DIG MUX", ADC_DIG_EN, ENAD2, 0, &adc2_digital_src_mux),

	//ADC3 DIG MUX
	SND_SOC_DAPM_MUX("ADC3 DIG MUX", ADC_DIG_EN, ENAD3, 0, &adc3_digital_src_mux),

	//ADC4 DIG MUX
	SND_SOC_DAPM_MUX("ADC4 DIG MUX", ADC_DIG_EN, ENAD4, 0, &adc4_digital_src_mux),


	//ADC12 DMIC1 MUX
	SND_SOC_DAPM_MUX("ADC12 DMIC1 MUX", SND_SOC_NOPM, 0, 0, &adc12_dmic1_src_mux),

	//ADC34 DMIC2 MUX
	SND_SOC_DAPM_MUX("ADC34 DMIC2 MUX", SND_SOC_NOPM, 0, 0, &adc34_dmic2_src_mux),


	//ADC1 VIR PGA
	SND_SOC_DAPM_PGA("ADC1 VIR PGA", ANA_ADC1_CTRL1, ADC1_DSM_ENABLE, 0, NULL, 0),

	//ADC2 VIR PGA
	SND_SOC_DAPM_PGA("ADC2 VIR PGA", ANA_ADC2_CTRL1, ADC2_DSM_ENABLE, 0, NULL, 0),

	//ADC3 VIR PGA
	SND_SOC_DAPM_PGA("ADC3 VIR PGA", ANA_ADC3_CTRL1, ADC3_DSM_ENABLE, 0, NULL, 0),

	//ADC4 VIR PGA
	SND_SOC_DAPM_PGA("ADC4 VIR PGA", ANA_ADC4_CTRL1, ADC4_DSM_ENABLE, 0, NULL, 0),


	//ADC1 DIG MIXER
	SND_SOC_DAPM_MIXER("ADC1 DIG MIXER", SND_SOC_NOPM, 0, 0, adc1_digital_src_mixer, ARRAY_SIZE(adc1_digital_src_mixer)),

	//ADC2 DIG MIXER
	SND_SOC_DAPM_MIXER("ADC2 DIG MIXER", SND_SOC_NOPM, 0, 0, adc2_digital_src_mixer, ARRAY_SIZE(adc2_digital_src_mixer)),

	//ADC3 DIG MIXER
	SND_SOC_DAPM_MIXER("ADC3 DIG MIXER", SND_SOC_NOPM, 0, 0, adc3_digital_src_mixer, ARRAY_SIZE(adc3_digital_src_mixer)),

	//ADC4 DIG MIXER
	SND_SOC_DAPM_MIXER("ADC4 DIG MIXER", SND_SOC_NOPM, 0, 0, adc4_digital_src_mixer, ARRAY_SIZE(adc4_digital_src_mixer)),


	//I2S TX1 CH1 MUX
	SND_SOC_DAPM_MUX("I2S TX1 CH1 MUX", SND_SOC_NOPM, 0, 0, &i2s_tx1_ch1_map_mux),

	//I2S TX1 CH2 MUX
	SND_SOC_DAPM_MUX("I2S TX1 CH2 MUX", SND_SOC_NOPM, 0, 0, &i2s_tx1_ch2_map_mux),

	//I2S TX1 CH3 MUX
	SND_SOC_DAPM_MUX("I2S TX1 CH3 MUX", SND_SOC_NOPM, 0, 0, &i2s_tx1_ch3_map_mux),

	//I2S TX1 CH4 MUX
	SND_SOC_DAPM_MUX("I2S TX1 CH4 MUX", SND_SOC_NOPM, 0, 0, &i2s_tx1_ch4_map_mux),


	//AIF OUT -> (stream widget, stname must be same with codec dai_driver stream_name, which will be used to build dai widget)
	SND_SOC_DAPM_AIF_OUT("AIF ADC OUT", "Capture", 0, SND_SOC_NOPM, 0, 0),
};


/*************************************** DAPM routes *******************************************/
//ac108 dapm routes
static const struct snd_soc_dapm_route ac108_dapm_routes[] = {
	//MIC
	{"MIC1 PGA", NULL, "MIC1P"},
	{"MIC1 PGA", NULL, "MIC1N"},

	{"MIC2 PGA", NULL, "MIC2P"},
	{"MIC2 PGA", NULL, "MIC2N"},

	{"MIC3 PGA", NULL, "MIC3P"},
	{"MIC3 PGA", NULL, "MIC3N"},

	{"MIC4 PGA", NULL, "MIC4P"},
	{"MIC4 PGA", NULL, "MIC4N"},

	//DMIC
	{"DMIC1L PGA", NULL, "DMIC1"},
	{"DMIC1R PGA", NULL, "DMIC1"},

	{"DMIC2L PGA", NULL, "DMIC2"},
	{"DMIC2R PGA", NULL, "DMIC2"},


	//ADC1 DIG MUX
	{"ADC1 DIG MUX", "ADC1 switch", "MIC1 PGA"},
	{"ADC1 DIG MUX", "ADC2 switch", "MIC2 PGA"},
	{"ADC1 DIG MUX", "ADC3 switch", "MIC3 PGA"},
	{"ADC1 DIG MUX", "ADC4 switch", "MIC4 PGA"},

	//ADC2 DIG MUX
	{"ADC2 DIG MUX", "ADC1 switch", "MIC1 PGA"},
	{"ADC2 DIG MUX", "ADC2 switch", "MIC2 PGA"},
	{"ADC2 DIG MUX", "ADC3 switch", "MIC3 PGA"},
	{"ADC2 DIG MUX", "ADC4 switch", "MIC4 PGA"},

	//ADC3 DIG MUX
	{"ADC3 DIG MUX", "ADC1 switch", "MIC1 PGA"},
	{"ADC3 DIG MUX", "ADC2 switch", "MIC2 PGA"},
	{"ADC3 DIG MUX", "ADC3 switch", "MIC3 PGA"},
	{"ADC3 DIG MUX", "ADC4 switch", "MIC4 PGA"},

	//ADC4 DIG MUX
	{"ADC4 DIG MUX", "ADC1 switch", "MIC1 PGA"},
	{"ADC4 DIG MUX", "ADC2 switch", "MIC2 PGA"},
	{"ADC4 DIG MUX", "ADC3 switch", "MIC3 PGA"},
	{"ADC4 DIG MUX", "ADC4 switch", "MIC4 PGA"},


	//ADC12 DMIC1 MUX
	{"ADC12 DMIC1 MUX", "ADC12 switch", "ADC1 DIG MUX"},
	{"ADC12 DMIC1 MUX", "ADC12 switch", "ADC2 DIG MUX"},
	{"ADC12 DMIC1 MUX", "DMIC1 switch", "DMIC1L PGA"},
	{"ADC12 DMIC1 MUX", "DMIC1 switch", "DMIC1R PGA"},

	//ADC34 DMIC2 MUX
	{"ADC34 DMIC2 MUX", "ADC34 switch", "ADC3 DIG MUX"},
	{"ADC34 DMIC2 MUX", "ADC34 switch", "ADC4 DIG MUX"},
	{"ADC34 DMIC2 MUX", "DMIC2 switch", "DMIC2L PGA"},
	{"ADC34 DMIC2 MUX", "DMIC2 switch", "DMIC2R PGA"},


	//ADC1 VIR PGA
	{"ADC1 VIR PGA", NULL, "ADC12 DMIC1 MUX"},

	//ADC2 VIR PGA
	{"ADC2 VIR PGA", NULL, "ADC12 DMIC1 MUX"},

	//ADC3 VIR PGA
	{"ADC3 VIR PGA", NULL, "ADC34 DMIC2 MUX"},

	//ADC4 VIR PGA
	{"ADC4 VIR PGA", NULL, "ADC34 DMIC2 MUX"},


	//ADC1 DIG MIXER
	{"ADC1 DIG MIXER", "ADC1 DAT switch", "ADC1 VIR PGA"},
	{"ADC1 DIG MIXER", "ADC2 DAT switch", "ADC2 VIR PGA"},
	{"ADC1 DIG MIXER", "ADC3 DAT switch", "ADC3 VIR PGA"},
	{"ADC1 DIG MIXER", "ADC4 DAT switch", "ADC4 VIR PGA"},

	//ADC2 DIG MIXER
	{"ADC2 DIG MIXER", "ADC1 DAT switch", "ADC1 VIR PGA"},
	{"ADC2 DIG MIXER", "ADC2 DAT switch", "ADC2 VIR PGA"},
	{"ADC2 DIG MIXER", "ADC3 DAT switch", "ADC3 VIR PGA"},
	{"ADC2 DIG MIXER", "ADC4 DAT switch", "ADC4 VIR PGA"},

	//ADC3 DIG MIXER
	{"ADC3 DIG MIXER", "ADC1 DAT switch", "ADC1 VIR PGA"},
	{"ADC3 DIG MIXER", "ADC2 DAT switch", "ADC2 VIR PGA"},
	{"ADC3 DIG MIXER", "ADC3 DAT switch", "ADC3 VIR PGA"},
	{"ADC3 DIG MIXER", "ADC4 DAT switch", "ADC4 VIR PGA"},

	//ADC4 DIG MIXER
	{"ADC4 DIG MIXER", "ADC1 DAT switch", "ADC1 VIR PGA"},
	{"ADC4 DIG MIXER", "ADC2 DAT switch", "ADC2 VIR PGA"},
	{"ADC4 DIG MIXER", "ADC3 DAT switch", "ADC3 VIR PGA"},
	{"ADC4 DIG MIXER", "ADC4 DAT switch", "ADC4 VIR PGA"},


	//I2S TX1 CH1 MUX
	{"I2S TX1 CH1 MUX", "ADC1 Sample switch", "ADC1 DIG MIXER"},
	{"I2S TX1 CH1 MUX", "ADC2 Sample switch", "ADC2 DIG MIXER"},
	{"I2S TX1 CH1 MUX", "ADC3 Sample switch", "ADC3 DIG MIXER"},
	{"I2S TX1 CH1 MUX", "ADC4 Sample switch", "ADC4 DIG MIXER"},

	//I2S TX1 CH2 MUX
	{"I2S TX1 CH2 MUX", "ADC1 Sample switch", "ADC1 DIG MIXER"},
	{"I2S TX1 CH2 MUX", "ADC2 Sample switch", "ADC2 DIG MIXER"},
	{"I2S TX1 CH2 MUX", "ADC3 Sample switch", "ADC3 DIG MIXER"},
	{"I2S TX1 CH2 MUX", "ADC4 Sample switch", "ADC4 DIG MIXER"},

	//I2S TX1 CH3 MUX
	{"I2S TX1 CH3 MUX", "ADC1 Sample switch", "ADC1 DIG MIXER"},
	{"I2S TX1 CH3 MUX", "ADC2 Sample switch", "ADC2 DIG MIXER"},
	{"I2S TX1 CH3 MUX", "ADC3 Sample switch", "ADC3 DIG MIXER"},
	{"I2S TX1 CH3 MUX", "ADC4 Sample switch", "ADC4 DIG MIXER"},

	//I2S TX1 CH4 MUX
	{"I2S TX1 CH4 MUX", "ADC1 Sample switch", "ADC1 DIG MIXER"},
	{"I2S TX1 CH4 MUX", "ADC2 Sample switch", "ADC2 DIG MIXER"},
	{"I2S TX1 CH4 MUX", "ADC3 Sample switch", "ADC3 DIG MIXER"},
	{"I2S TX1 CH4 MUX", "ADC4 Sample switch", "ADC4 DIG MIXER"},


	//AIF OUT
	{"AIF ADC OUT", NULL, "I2S TX1 CH1 MUX"},
	{"AIF ADC OUT", NULL, "I2S TX1 CH2 MUX"},
	{"AIF ADC OUT", NULL, "I2S TX1 CH3 MUX"},
	{"AIF ADC OUT", NULL, "I2S TX1 CH4 MUX"},
};


static int ac108_read(u8 reg, u8 *value, struct i2c_client *client)
{
	int ret;

	ret = i2c_master_send(client, &reg, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;

	ret = i2c_master_recv(client, value, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int ac108_write(u8 reg, u8 value, struct i2c_client *client)
{
	u8 cmd[] = { reg, value };
	int ret;

	ret = i2c_master_send(client, cmd, sizeof(cmd));
	if (ret == sizeof(cmd))
		return 0;

	ret = ret < 0 ? ret : -EIO;
	/* A reset NACK is checked against the chip ID after the settle time. */
	if (reg != CHIP_AUDIO_RST || value != AC108_RESET_CMD ||
	    ret != -ENOTCONN)
		dev_err(&client->dev, "write to register 0x%02x failed: %d\n",
			reg, ret);
	return ret;
}

static int ac108_update_bits(u8 reg, u8 mask, u8 value,
			     struct i2c_client *client)
{
	u8 old, new;
	int ret;

	ret = ac108_read(reg, &old, client);
	if (ret)
		return ret;
	new = (old & ~mask) | (value & mask);
	if (new == old)
		return 0;

	return ac108_write(reg, new, client);
}
#if 0
static int ac108_multi_chips_read(u8 reg, unsigned char *rt_value)
{
	u8 i;

	for(i=0; i<(AC108_CHANNELS_MAX+3)/4; i++){
		ac108_read(reg, rt_value++, i2c_clt[i]);
	}

	return 0;
}
#endif

static int ac108_multi_chips_write(u8 reg, unsigned char value)
{
	u8 i;

	for(i=0; i<(AC108_CHANNELS_MAX+3)/4; i++){
		ac108_write(reg, value, i2c_clt[i]);
	}
	
	return 0;
}

static int ac108_multi_chips_update_bits(u8 reg, u8 mask, u8 value)
{
	u8 i;
	
	for(i=0; i<(AC108_CHANNELS_MAX+3)/4; i++){
		ac108_update_bits(reg, mask, value, i2c_clt[i]);
	}

	return 0;
}


#if 0
static void ac108_hw_init(struct i2c_client *i2c)
{
	/*** Chip reset ***/
	//ac108_write(CHIP_AUDIO_RST, 0x12, i2c);	/*0x00=0x12: reset all registers to their default state*/

#if !AC108_DMIC_EN
	/*** Analog voltage enable ***/
	ac108_write(PWR_CTRL6, 0x01, i2c);		/*0x06=0x01: Enable Analog LDO*/
	ac108_write(PWR_CTRL7, 0x9b, i2c);		/*0x07=0x9b: VREF faststart Enable, Enable VREF @ 3.4V (5V) or 3.1V (3.3V) (needed for Analog LDO and MICBIAS)*/
	ac108_write(PWR_CTRL9, 0x81, i2c);		/*0x09=0x81: VREFP faststart Enable, Enable VREFP (needed by all audio input channels)*/
	ac108_write(ANA_ADC3_CTRL7, 0x0b, i2c);	/*DSM low power mode enable, Control bias current for DSM integrator opamps*/
#endif

	/*** SYSCLK Config ***/
	ac108_update_bits(SYSCLK_CTRL, 0x1<<SYSCLK_EN, 0x1<<SYSCLK_EN, i2c);	/*SYSCLK Enable*/
	ac108_write(MOD_CLK_EN, 0x93, i2c);		/*0x21=0x93: Module clock enable<I2S, ADC digital, MIC offset Calibration, ADC analog>*/
	ac108_write(MOD_RST_CTRL, 0x93, i2c);	/*0x22=0x93: Module reset de-asserted<I2S, ADC digital, MIC offset Calibration, ADC analog>*/

	/*** I2S Common Config ***/
	ac108_update_bits(I2S_CTRL, 0x1<<SDO1_EN | 0x1<<SDO2_EN, 0x1<<SDO1_EN | !!AC108_SDO2_EN<<SDO2_EN, i2c);	/*SDO1 enable, SDO2 Enable*/
	ac108_update_bits(I2S_BCLK_CTRL, 0x1<<EDGE_TRANSFER, 0x0<<EDGE_TRANSFER, i2c);	/*SDO drive data and SDI sample data at the different BCLK edge*/
	ac108_update_bits(I2S_LRCK_CTRL1, 0x3<<LRCK_PERIODH, ((AC108_LRCK_PERIOD-1) >> 8)<<LRCK_PERIODH, i2c);
	ac108_write(I2S_LRCK_CTRL2, (u8)(AC108_LRCK_PERIOD-1), i2c);	/*config LRCK period: 16bit * 8ch = 128, 32bit * 8ch = 256, 32bit *16ch =512*/
	/*Encoding mode enable, Turn to hi-z state (TDM) when not transferring slot*/
	ac108_update_bits(I2S_FMT_CTRL1, 0x1<<ENCD_SEL | 0x1<<TX_SLOT_HIZ | 0x1<<TX_STATE, !!AC108_ENCODING_EN<<ENCD_SEL | 0x0<<TX_SLOT_HIZ | 0x1<<TX_STATE, i2c);
	ac108_update_bits(I2S_FMT_CTRL2, 0x7<<SLOT_WIDTH_SEL, (AC108_SLOT_WIDTH/4-1)<<SLOT_WIDTH_SEL, i2c);		/*8/12/16/20/24/28/32bit Slot Width*/
	/*0x36=0x70: TX MSB first, TX2 Mute, Transfer 0 after each sample in each slot(sample resolution < slot width), LRCK = 1 BCLK width (short frame), Linear PCM Data Mode*/
	ac108_write(I2S_FMT_CTRL3, AC108_SDO2_EN ? 0x60 : 0x70, i2c);
	
	ac108_write(I2S_TX1_CHMP_CTRL1, 0xe4, i2c);		/*0x3C=0xe4: TX1 CHn Map to CHn adc sample, n=[1,4]*/
	ac108_write(I2S_TX1_CHMP_CTRL2, 0xe4, i2c);		/*0x3D=0xe4: TX1 CHn Map to CH(n-4) adc sample, n=[5,8]*/
	ac108_write(I2S_TX1_CHMP_CTRL3, 0xe4, i2c);		/*0x3E=0xe4: TX1 CHn Map to CH(n-8) adc sample, n=[9,12]*/
	ac108_write(I2S_TX1_CHMP_CTRL4, 0xe4, i2c);		/*0x3F=0xe4: TX1 CHn Map to CH(n-12) adc sample, n=[13,16]*/
#if AC108_SDO2_EN
	ac108_write(I2S_TX2_CHMP_CTRL1, 0x4e, i2c); 	/*0x44=0x4e: TX2 CH1/2 Map to CH3/4 adc sample, TX2 CH3/4 Map to CH1/2 adc sample*/
	ac108_write(I2S_TX2_CHMP_CTRL2, 0xe4, i2c); 	/*0x45=0xe4: TX2 CHn Map to CH(n-4) adc sample, n=[5,8]*/
	ac108_write(I2S_TX2_CHMP_CTRL3, 0xe4, i2c); 	/*0x46=0xe4: TX2 CHn Map to CH(n-8) adc sample, n=[9,12]*/
	ac108_write(I2S_TX2_CHMP_CTRL4, 0xe4, i2c); 	/*0x47=0xe4: TX2 CHn Map to CH(n-12) adc sample, n=[13,16]*/
#endif

	/*** ADC DIG part Config***/
	//ac108_write(ADC_SPRC, 0x03, i2c);					/*0x60=0x03: ADC Sample Rate 16KHz*/
	ac108_write(ADC_DIG_EN, 0x1f, i2c);				/*0x61=0x1f: Digital part globe enable, ADCs digital part enable*/
	ac108_write(ANA_ADC4_CTRL7, 0x0f, i2c);			/*0xBB=0x0f: Gating ADCs CLK de-asserted (ADCs CLK Enable)*/
	
#if AC108_ADC_PATTERN_SEL
	ac108_write(HPF_EN, 0x00, i2c);									/*0x66=0x00: Digital ADCs channel HPF disable*/
	ac108_write(ADC_DIG_DEBUG, AC108_ADC_PATTERN_SEL & 0x7, i2c);	/*0X7F=0x00: ADC pattern select: 0:ADC normal, 1:0x5A5A5A, 2:0x123456, 3:0x00, 4~7:I2S RX data*/
#endif

#if !AC108_DMIC_EN
	/*** ADCs analog PGA gain Config***/
	ac108_write(ANA_PGA1_CTRL, AC108_PGA_GAIN<<1, i2c);				/*0x90=0x3d: ADC1 PGA gain 30.5dB*/
	ac108_write(ANA_PGA2_CTRL, AC108_PGA_GAIN<<1, i2c);				/*0x91=0x3d: ADC2 PGA gain 30.5dB*/
	ac108_write(ANA_PGA3_CTRL, AC108_PGA_GAIN<<1, i2c);				/*0x92=0x3d: ADC3 PGA gain 30.5dB*/
	ac108_write(ANA_PGA4_CTRL, AC108_PGA_GAIN<<1, i2c);				/*0x93=0x3d: ADC4 PGA gain 30.5dB*/

	/*** enable AAF/ADC/PGA  and UnMute Config ***/
	ac108_write(ANA_ADC1_CTRL1, 0x07, i2c);			/*0xA0=0x07: ADC1 AAF & ADC enable, ADC1 PGA enable, ADC1 MICBIAS enable and UnMute*/
	ac108_write(ANA_ADC2_CTRL1, 0x07, i2c);			/*0xA7=0x07: ADC2 AAF & ADC enable, ADC2 PGA enable, ADC2 MICBIAS enable and UnMute*/
	ac108_write(ANA_ADC3_CTRL1, 0x07, i2c);			/*0xAE=0x07: ADC3 AAF & ADC enable, ADC3 PGA enable, ADC3 MICBIAS enable and UnMute*/
	ac108_write(ANA_ADC4_CTRL1, 0x07, i2c);			/*0xB5=0x07: ADC4 AAF & ADC enable, ADC4 PGA enable, ADC4 MICBIAS enable and UnMute*/

	msleep(50);										/*delay 50ms to let VREF/VRP faststart powerup stable, then disable faststart*/
	ac108_update_bits(PWR_CTRL7, 0x1<<VREF_FASTSTART_ENABLE, 0x0<<VREF_FASTSTART_ENABLE, i2c);		/*VREF faststart disable*/
	ac108_update_bits(PWR_CTRL9, 0x1<<VREFP_FASTSTART_ENABLE, 0x0<<VREFP_FASTSTART_ENABLE, i2c);	/*VREFP faststart disable*/
#else
	/*** DMIC module Enable ***/
	ac108_write(DMIC_EN, 0x03, i2c);				/*DMIC1/2 Enable, while ADC DIG source select DMIC1/2*/
	ac108_write(GPIO_CFG1, 0xee, i2c);				/*GPIO1 as DMIC1_DAT, GPIO2 as DMIC_CLK*/
	ac108_write(GPIO_CFG2, 0x7e, i2c);				/*GPIO3 as DMIC2_DAT*/
#endif
}
#endif

/*
 * On Pearl the reset transfer can lose its ACK. Only tolerate that
 * specific GENI result after the device answers with its expected ID.
 * Stop and suspend also reset the part, but must not erase init history.
 */
static int ac108_reset(struct ac108_priv *ac108, struct ac108_result *result)
{
	u8 id = 0;
	int ret;

	ac108->initialized = false;
	ret = ac108_write(CHIP_AUDIO_RST, AC108_RESET_CMD, ac108->i2c);
	if (result) {
		result->stage = "reset";
		result->reg = CHIP_AUDIO_RST;
		result->reset_error = ret;
	}
	if (ret && ret != -ENOTCONN)
		return ret;
	if (!result && !ret)
		return 0;

	msleep(20);
	ret = ac108_read(CHIP_AUDIO_RST, &id, ac108->i2c);
	if (result) {
		result->stage = "id";
		result->chip_id = id;
	}
	if (ret)
		return ret;
	return id == AC108_CHIP_ID ? 0 : -ENODEV;
}

static int ac108_program(struct ac108_priv *ac108, struct ac108_result *r)
{
	static const struct {
		u8 reg;
		u8 value;
		u8 verify_mask;
	} init[] = {
		{ 0x06, 0x01 }, { 0x07, 0x9b }, { 0x09, 0x81 },
		{ 0x10, 0x4f }, { 0x12, 0x00 }, { 0x13, 0xa0 },
		{ 0x14, 0x09 }, { 0x16, 0x0f }, { 0x17, 0xd0 },
		{ 0x18, 0x01 }, { 0x20, 0x99 }, { 0x21, 0x93 },
		{ 0x22, 0x93 }, { 0x30, 0x15 }, { 0x31, 0x00 },
		{ 0x32, 0x00 }, { 0x33, 0x0f }, { 0x34, 0x1d },
		{ 0x35, 0x33, 0x77 }, { 0x36, 0x60 }, { 0x38, 0x01 },
		{ 0x39, 0x03, 0xff }, { 0x3c, 0x08 }, { 0x60, 0x08, 0x0f },
		{ 0x61, 0x1f, 0x1f }, { 0x66, 0x0f }, { 0x90, 0x00 },
		{ 0x91, 0x00 }, { 0x92, 0x00 }, { 0x93, 0x00 },
		{ 0xa0, 0x07 }, { 0xa7, 0x07 }, { 0xae, 0x07 },
		{ 0xb4, 0x07 }, { 0xb5, 0x07 }, { 0xbb, 0x0f },
	};
	int i, ret;
	u8 value;

	ret = ac108_reset(ac108, r);
	if (ret)
		return ret;

	r->stage = "write";
	for (i = 0; i < ARRAY_SIZE(init); i++) {
		r->reg = init[i].reg;
		ret = ac108_write(r->reg, init[i].value, ac108->i2c);
		if (ret)
			goto reset;
		r->writes++;
	}

	/* Verify format, TX slots, sample rate and ADC enables. */
	r->stage = "readback";
	for (i = 0; i < ARRAY_SIZE(init); i++) {
		if (!init[i].verify_mask)
			continue;
		r->reg = init[i].reg;
		ret = ac108_read(r->reg, &value, ac108->i2c);
		if (ret)
			goto reset;
		if ((value ^ init[i].value) & init[i].verify_mask) {
			ret = -EIO;
			goto reset;
		}
		r->checks++;
	}

	r->stage = "verified";
	r->reg = 0;
	ac108->initialized = true;
	return 0;

reset:
	/* A cleanup reset never replaces the original error or register. */
	ac108_reset(ac108, NULL);
	return ret;
}

static int ac108_hw_init(struct i2c_client *i2c, const char *source)
{
	struct ac108_priv *ac108 = i2c_get_clientdata(i2c);
	struct ac108_result *r = &ac108->last;
	int attempt, ret;

	for (attempt = 1; attempt <= 3; attempt++) {
		if (attempt > 1)
			msleep(20);
		*r = (struct ac108_result) {
			.source = source,
			.attempts = attempt,
		};
		ret = ac108_program(ac108, r);
		r->error = ret;
		if (!ret) {
			ac108->successes++;
			return 0;
		}
		if (ret == -ENODEV)
			break;
	}
	ac108->failures++;
	dev_err_ratelimited(&i2c->dev, "%s: %s at 0x%02x failed: %d\n",
			    source, r->stage, r->reg, ret);
	return ret;
}

/* Only drop votes this consumer successfully acquired. */
static int ac108_set_rail(struct ac108_priv *ac108, int rail, bool enable)
{
	int ret;

	if (!!(ac108->enabled & BIT(rail)) == enable)
		return 0;

	if (enable)
		ret = regulator_enable(ac108->supplies[rail]);
	else
		ret = regulator_disable(ac108->supplies[rail]);
	if (ret) {
		dev_err(&ac108->i2c->dev, "%s %s failed: %d\n",
			enable ? "enable" : "disable",
			ac108_rails[rail].name, ret);
		return ret;
	}

	if (enable)
		ac108->enabled |= BIT(rail);
	else
		ac108->enabled &= ~BIT(rail);
	return 0;
}

/*
 * On Pearl L17 also takes a parent vote on L11. Keep our direct L11
 * vote until L17 has finished its release attempts. The regulator core
 * does not report errors releasing a parent through its child. While
 * still bound, keep L11 if L17 remains active after all three attempts.
 */
static void ac108_unwind(struct ac108_priv *ac108, unsigned long keep,
			 bool unbind)
{
	struct ac108_outcome *out = &ac108->unwind;
	unsigned long pending = ac108->enabled & ~keep;
	u8 attempts[AC108_NUM_RAILS] = { 0 };
	int i, ret, first = 0;

	out->error = 0;
	do {
		int error = 0;

		out->count++;
		for (i = AC108_NUM_RAILS - 1; i >= 0; i--) {
			if (!(pending & BIT(i)))
				continue;
			if (i == AC108_L11 && (pending & BIT(AC108_L17)))
				continue;

			ret = ac108_set_rail(ac108, i, false);
			if (!ret) {
				pending &= ~BIT(i);
				continue;
			}

			if (!first)
				first = ret;
			if (!error)
				error = ret;
			attempts[i]++;
			if (attempts[i] < 3)
				continue;

			pending &= ~BIT(i);
			if (i == AC108_L17 && !unbind)
				pending &= ~BIT(AC108_L11);
			if (!out->error)
				out->error = ret;
		}
		if (error)
			out->failures++;
		if (pending)
			msleep(20);
	} while (pending);

	ac108->first_unwind_err = first;
	ac108->pending_release = ac108->enabled & ~keep;
	if (ac108->pending_release)
		dev_err(&ac108->i2c->dev,
			"Failed to release supplies %#lx: %d\n",
			ac108->pending_release, out->error);
}

static int ac108_enable_rails(struct ac108_priv *ac108, unsigned long rails)
{
	int i, ret;

	for (i = 0; i < AC108_NUM_RAILS; i++) {
		if (!(rails & BIT(i)))
			continue;
		ret = ac108_set_rail(ac108, i, true);
		if (ret)
			return ret;
	}
	return 0;
}

static int ac108_power_up(struct ac108_priv *ac108, unsigned long rails,
			  const char *source)
{
	unsigned long before = ac108->enabled;
	int ret;

	ret = ac108_enable_rails(ac108, rails);
	if (ret) {
		if (source) {
			ac108->last = (struct ac108_result) {
				.source = source,
				.stage = "power",
				.error = ret,
			};
			ac108->failures++;
		}
		goto unwind;
	}

	if (source) {
		if (before != ac108->enabled)
			msleep(20);
		ret = ac108_hw_init(ac108->i2c, source);
		if (ret)
			goto unwind;
	}
	ac108->pending_release &= ~rails;
	return 0;

unwind:
	/* A failed release is not a standing request from a working route. */
	ac108_unwind(ac108, before & ~ac108->pending_release, false);
	return ret;
}

void ac108_start(void)
{
	struct ac108_priv *ac108;

	mutex_lock(&ac108_lock);
	if (i2c_clt[0]) {
		ac108 = i2c_get_clientdata(i2c_clt[0]);
		/* A route change can require an explicit reset. */
		if (!ac108->suspended)
			ac108_power_up(ac108, AC108_ALL_RAILS, "start");
	}
	mutex_unlock(&ac108_lock);
}

/* Keep the machine driver's void API and report errors via init_status. */
void ac108_stop(void)
{
	struct ac108_priv *ac108;
	int ret;

	mutex_lock(&ac108_lock);
	if (!i2c_clt[0])
		goto out;
	ac108 = i2c_get_clientdata(i2c_clt[0]);
	if (ac108->suspended)
		goto out;
	if (ac108->pending_release)
		ac108_unwind(ac108, ac108->enabled & ~ac108->pending_release,
			     false);
	if (ac108->enabled != AC108_ALL_RAILS || ac108->pending_release)
		goto out;

	ret = ac108_reset(ac108, NULL);
	ac108->stop.count++;
	ac108->stop.error = ret;
	if (ret) {
		ac108->stop.failures++;
		dev_err_ratelimited(&ac108->i2c->dev,
				    "stop reset failed: %d\n", ret);
	}
out:
	mutex_unlock(&ac108_lock);
}
EXPORT_SYMBOL_GPL(ac108_start);
EXPORT_SYMBOL_GPL(ac108_stop);
static int ac108_set_sysclk(struct snd_soc_dai *dai, int clk_id, unsigned int freq, int dir)
{
	AC108_DEBUG("\n--->%s\n",__FUNCTION__);
	
	switch(clk_id){
		case SYSCLK_SRC_MCLK:
			AC108_DEBUG("AC108 SYSCLK source select MCLK\n\n");
			ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x1<<SYSCLK_SRC, 0x0<<SYSCLK_SRC);	//System Clock Source Select MCLK
			break;
		case SYSCLK_SRC_PLL:
			AC108_DEBUG("AC108 SYSCLK source select PLL\n\n");
			ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x1<<SYSCLK_SRC, 0x1<<SYSCLK_SRC);	//System Clock Source Select PLL
			break;
		default:
			pr_err("AC108 SYSCLK source config error:%d\n\n",clk_id);
			return -EINVAL;
	}

	//SYSCLK Enable
	ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x1<<SYSCLK_EN, 0x1<<SYSCLK_EN);
	return 0;
}

static int ac108_set_pll(struct snd_soc_dai *dai, int pll_id, int source, unsigned int freq_in, unsigned int freq_out)
{	
	u32 i;
	u32 m1;
	u32 m2;
	u32 n;
	u32 k1;
	u32 k2;

        AC108_DEBUG("\n--->%s\n",__FUNCTION__);
	if (!freq_out)	return 0;

	if (freq_in < 128000 || freq_in > 24576000) {
		pr_err("AC108 PLLCLK source input freq only support [128K,24M],while now %u\n\n",freq_in);
		return -EINVAL;
	} else if ((freq_in == 24576000 || freq_in == 22579200) && pll_id == SYSCLK_SRC_MCLK) {
		//System Clock Source Select MCLK, SYSCLK Enable
		AC108_DEBUG("AC108 don't need to use PLL\n\n");
		ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x1<<SYSCLK_SRC | 0x1<<SYSCLK_EN, 0x0<<SYSCLK_SRC | 0x1<<SYSCLK_EN);
		return 0;	//Don't need to use PLL
	}

	//PLL Clock Source Select
	switch(pll_id){
		case PLLCLK_SRC_MCLK:
			AC108_DEBUG("AC108 PLLCLK input source select MCLK\n");
			ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x3<<PLLCLK_SRC, 0x0<<PLLCLK_SRC);
			break;
		case PLLCLK_SRC_BCLK:
			AC108_DEBUG("AC108 PLLCLK input source select BCLK\n");
			ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x3<<PLLCLK_SRC, 0x1<<PLLCLK_SRC);
			break;
		case PLLCLK_SRC_GPIO2:
			AC108_DEBUG("AC108 PLLCLK input source select GPIO2\n");
			ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x3<<PLLCLK_SRC, 0x2<<PLLCLK_SRC);
			break;
		case PLLCLK_SRC_GPIO3:
			AC108_DEBUG("AC108 PLLCLK input source select GPIO3\n");
			ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x3<<PLLCLK_SRC, 0x3<<PLLCLK_SRC);
			break;
		default:
			pr_err("AC108 PLLCLK source config error:%d\n\n",pll_id);
			return -EINVAL;
	}

	//FOUT =(FIN * N) / [(M1+1) * (M2+1)*(K1+1)*(K2+1)] ;
	for(i=0; i<ARRAY_SIZE(ac108_pll_div); i++){
		if(ac108_pll_div[i].freq_in == freq_in && ac108_pll_div[i].freq_out == freq_out){
			m1 = ac108_pll_div[i].m1;
			m2 = ac108_pll_div[i].m2;
			n = ac108_pll_div[i].n;
			k1 = ac108_pll_div[i].k1;
			k2 = ac108_pll_div[i].k2;
			AC108_DEBUG("AC108 PLL freq_in match:%u, freq_out:%u\n\n",freq_in,freq_out);
			break;
		}
	}

	if(i == ARRAY_SIZE(ac108_pll_div)){
		pr_err("AC108 don't match PLLCLK freq_in and freq_out table\n\n");
		return -EINVAL;
	}

	//Config PLL DIV param M1/M2/N/K1/K2
	ac108_multi_chips_update_bits(PLL_CTRL2, 0x1f<<PLL_PREDIV1 | 0x1<<PLL_PREDIV2, m1<<PLL_PREDIV1 | m2<<PLL_PREDIV2);
	ac108_multi_chips_update_bits(PLL_CTRL3, 0x3<<PLL_LOOPDIV_MSB, (n>>8)<<PLL_LOOPDIV_MSB);
	ac108_multi_chips_update_bits(PLL_CTRL4, 0xff<<PLL_LOOPDIV_LSB, (u8)n<<PLL_LOOPDIV_LSB);
	ac108_multi_chips_update_bits(PLL_CTRL5, 0x1f<<PLL_POSTDIV1 | 0x1<<PLL_POSTDIV2, k1<<PLL_POSTDIV1 | k2<<PLL_POSTDIV2);

	//Config PLL module current
	//ac108_multi_chips_update_bits(PLL_CTRL1, 0x7<<PLL_IBIAS, 0x4<<PLL_IBIAS);
	//ac108_multi_chips_update_bits(PLL_CTRL6, 0x1f<<PLL_CP, 0xf<<PLL_CP);

	//PLL module enable
	ac108_multi_chips_update_bits(PLL_LOCK_CTRL, 0x1<<PLL_LOCK_EN, 0x1<<PLL_LOCK_EN);						//PLL CLK lock enable
	//ac108_multi_chips_update_bits(PLL_CTRL1, 0x1<<PLL_EN | 0x1<<PLL_COM_EN, 0x1<<PLL_EN | 0x1<<PLL_COM_EN);	//PLL Common voltage Enable, PLL Enable

	//PLLCLK Enable, SYSCLK Enable
	ac108_multi_chips_update_bits(SYSCLK_CTRL, 0x1<<PLLCLK_EN | 0x1<<SYSCLK_EN, 0x1<<PLLCLK_EN | 0x1<<SYSCLK_EN);	//0x1<<SYSCLK_SRC
	
	return 0;
}

static int ac108_set_clkdiv(struct snd_soc_dai *dai, int div_id, int div)
{
	u32 i;
	u32 bclk_div;
	u32 bclk_div_reg_val;

        AC108_DEBUG("\n--->%s\n",__FUNCTION__);
	if(!div_id){	//use div_id to judge Master/Slave mode,  0: Slave mode, 1: Master mode
		AC108_DEBUG("AC108 work as Slave mode, don't need to config BCLK_DIV\n\n");
		return 0;
	}

	bclk_div = div/(AC108_LRCK_PERIOD);		//default PCM mode
	//bclk_div = div/(2*AC108_LRCK_PERIOD);	//I2S/LJ/RJ mode

	for(i=0; i<ARRAY_SIZE(ac108_bclk_div); i++){
		if(ac108_bclk_div[i].real_val == bclk_div){
			bclk_div_reg_val = ac108_bclk_div[i].reg_val;
			AC108_DEBUG("AC108 set BCLK_DIV_[%u]\n\n",bclk_div);
			break;
		}
	}
	
	if(i == ARRAY_SIZE(ac108_bclk_div)){
		pr_err("AC108 don't support BCLK_DIV_[%u]\n\n",bclk_div);
		return -EINVAL;
	}

	//AC108 set BCLK DIV
	ac108_multi_chips_update_bits(I2S_BCLK_CTRL, 0xf<<BCLKDIV, bclk_div_reg_val<<BCLKDIV);
	return 0;
}

static int ac108_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	
	u8 i;
	u8 tx_offset;
	u8 i2s_mode;
	u8 lrck_polarity;
	u8 brck_polarity;
	
	struct ac108_priv *ac108 = dev_get_drvdata(dai->dev);
        AC108_DEBUG("\n--->%s\n",__FUNCTION__);
	//AC108 config Master/Slave mode
	switch (fmt & SND_SOC_DAIFMT_MASTER_MASK) {
		case SND_SOC_DAIFMT_CBM_CFM:	//AC108 Master
			AC108_DEBUG("AC108 set to work as Master\n");
			ac108_update_bits(I2S_CTRL, 0x3<<LRCK_IOEN, 0x3<<LRCK_IOEN, ac108->i2c);	//BCLK & LRCK output
			break;
		case SND_SOC_DAIFMT_CBS_CFS:	//AC108 Slave
			AC108_DEBUG("AC108 set to work as Slave\n");
			ac108_update_bits(I2S_CTRL, 0x3<<LRCK_IOEN, 0x0<<LRCK_IOEN, ac108->i2c);	//BCLK & LRCK input
			break;
		default:
			pr_err("AC108 Master/Slave mode config error:%u\n\n",(fmt & SND_SOC_DAIFMT_MASTER_MASK)>>12);
			return -EINVAL;
	}
	for(i=0; i<(AC108_CHANNELS_MAX+3)/4; i++){	//multi_chips: only one chip set as Master, and the others also need to set as Slave
		if(i2c_clt[i] == ac108->i2c) continue;
		ac108_update_bits(I2S_CTRL, 0x3<<LRCK_IOEN, 0x0<<LRCK_IOEN, i2c_clt[i]);
	}

	//AC108 config I2S/LJ/RJ/PCM format
	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
		case SND_SOC_DAIFMT_I2S:
			AC108_DEBUG("AC108 config I2S format\n");
			i2s_mode = LEFT_JUSTIFIED_FORMAT;
			tx_offset = 1;
			break;
		case SND_SOC_DAIFMT_RIGHT_J:
			AC108_DEBUG("AC108 config RIGHT-JUSTIFIED format\n");
			i2s_mode = RIGHT_JUSTIFIED_FORMAT;
			tx_offset = 0;
			break;
		case SND_SOC_DAIFMT_LEFT_J:
			AC108_DEBUG("AC108 config LEFT-JUSTIFIED format\n");
			i2s_mode = LEFT_JUSTIFIED_FORMAT;
			tx_offset = 0;
			break;
		case SND_SOC_DAIFMT_DSP_A:
			AC108_DEBUG("AC108 config PCM-A format\n");
			i2s_mode = PCM_FORMAT;
			tx_offset = 1;
			break;
		case SND_SOC_DAIFMT_DSP_B:
			AC108_DEBUG("AC108 config PCM-B format\n");
			i2s_mode = PCM_FORMAT;
			tx_offset = 0;
			break;
		default:
			pr_err("AC108 I2S format config error:%u\n\n",fmt & SND_SOC_DAIFMT_FORMAT_MASK);
			return -EINVAL;
	}
	ac108_multi_chips_update_bits(I2S_FMT_CTRL1, 0x3<<MODE_SEL | 0x1<<TX2_OFFSET | 0x1<<TX1_OFFSET,\
		i2s_mode<<MODE_SEL | tx_offset<<TX2_OFFSET | tx_offset<<TX1_OFFSET);

	//AC108 config BCLK&LRCK polarity
	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
		case SND_SOC_DAIFMT_NB_NF:
			AC108_DEBUG("AC108 config BCLK&LRCK polarity: BCLK_normal,LRCK_normal\n");
			brck_polarity = BCLK_NORMAL_DRIVE_N_SAMPLE_P;
			lrck_polarity = LRCK_LEFT_LOW_RIGHT_HIGH;
			break;
		case SND_SOC_DAIFMT_NB_IF:
			AC108_DEBUG("AC108 config BCLK&LRCK polarity: BCLK_normal,LRCK_invert\n");
			brck_polarity = BCLK_NORMAL_DRIVE_N_SAMPLE_P;
			lrck_polarity = LRCK_LEFT_HIGH_RIGHT_LOW;
			break;
		case SND_SOC_DAIFMT_IB_NF:
			AC108_DEBUG("AC108 config BCLK&LRCK polarity: BCLK_invert,LRCK_normal\n");
			brck_polarity = BCLK_INVERT_DRIVE_P_SAMPLE_N;
			lrck_polarity = LRCK_LEFT_LOW_RIGHT_HIGH;
			break;
		case SND_SOC_DAIFMT_IB_IF:
			AC108_DEBUG("AC108 config BCLK&LRCK polarity: BCLK_invert,LRCK_invert\n");
			brck_polarity = BCLK_INVERT_DRIVE_P_SAMPLE_N;
			lrck_polarity = LRCK_LEFT_HIGH_RIGHT_LOW;
			break;
		default:
			pr_err("AC108 config BCLK/LRCLK polarity error:%u\n\n",(fmt & SND_SOC_DAIFMT_INV_MASK)>>8);
			return -EINVAL;
	}
	ac108_multi_chips_update_bits(I2S_BCLK_CTRL,  0x1<<BCLK_POLARITY, brck_polarity<<BCLK_POLARITY);
	ac108_multi_chips_update_bits(I2S_LRCK_CTRL1, 0x1<<LRCK_POLARITY, lrck_polarity<<LRCK_POLARITY);
	
	return 0;
}

static int ac108_hw_params(struct snd_pcm_substream *substream, struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	
	u8 i;
	u16 channels;
	u16 channels_en;
	u16 sample_resolution;
	int ret = 0;

	mutex_lock(&ac108_lock);
	for (i = 0; i < ARRAY_SIZE(i2c_clt); i++) {
		if (!i2c_clt[i]) {
			ret = -ENODEV;
			break;
		}
		ret = ac108_hw_init(i2c_clt[i], "params");
		if (ret)
			break;
	}
	mutex_unlock(&ac108_lock);
	if (ret)
		return ret;

	//AC108 set sample rate
	for(i=0; i<ARRAY_SIZE(ac108_sample_rate); i++){
		if(ac108_sample_rate[i].real_val == params_rate(params) / (AC108_ENCODING_EN ? AC108_ENCODING_CH_NUMS/2 : 1)){
			ac108_multi_chips_update_bits(ADC_SPRC, 0xf<<ADC_FS_I2S1, ac108_sample_rate[i].reg_val<<ADC_FS_I2S1);
			ac108_set_sysclk(dai,1, 1,1);
			ac108_set_pll(dai, 1, 0, 1536000, 24576000);
			ac108_set_fmt(dai, SND_SOC_DAIFMT_I2S|SND_SOC_DAIFMT_CBS_CFS|SND_SOC_DAIFMT_NB_NF);
			break;
		}
	}

	//AC108 set channels
#if !AC108_SDO2_EN
	channels = params_channels(params) * (AC108_ENCODING_EN ? AC108_ENCODING_CH_NUMS/2 : 1);
	for(i=0; i<(channels+3)/4; i++){
		channels_en = (channels >= 4*(i+1)) ? 0x000f<<(4*i) : ((1<<(channels%4))-1)<<(4*i);
		ac108_write(I2S_TX1_CTRL1, channels-1, i2c_clt[i]);
		ac108_write(I2S_TX1_CTRL2, (u8)channels_en, i2c_clt[i]);
		ac108_write(I2S_TX1_CTRL3, channels_en>>8, i2c_clt[i]);
	}
	for(; i<(AC108_CHANNELS_MAX+3)/4; i++){
		ac108_write(I2S_TX1_CTRL1, 0, i2c_clt[i]);
		ac108_write(I2S_TX1_CTRL2, 0, i2c_clt[i]);
		ac108_write(I2S_TX1_CTRL3, 0, i2c_clt[i]);
	}
	
#else
	
	channels = params_channels(params);
	for(i=0; i<(channels+3)/4; i++){
		channels_en = 0x03;//(2 >= 4*(i+1)) ? 0x000f<<(4*i) : ((1<<(2%4))-1)<<(4*i);
		ac108_write(I2S_TX1_CTRL1, 2-1, i2c_clt[i]);
		ac108_write(I2S_TX1_CTRL2, (u8)channels_en, i2c_clt[i]);
		ac108_write(I2S_TX1_CTRL3, channels_en>>8, i2c_clt[i]);
	}
	for(; i<(AC108_CHANNELS_MAX+3)/4; i++){
		ac108_write(I2S_TX1_CTRL1, 0, i2c_clt[i]);
		ac108_write(I2S_TX1_CTRL2, 0, i2c_clt[i]);
		ac108_write(I2S_TX1_CTRL3, 0, i2c_clt[i]);
	}

	for(i=0; i<(channels+3)/4; i++){
		channels_en = 0x03;//(2 >= 4*(i+1)) ? 0x000f<<(4*i) : ((1<<(2%4))-1)<<(4*i);
		ac108_write(I2S_TX2_CTRL1, 2-1, i2c_clt[i]);
		ac108_write(I2S_TX2_CTRL2, (u8)channels_en, i2c_clt[i]);
		ac108_write(I2S_TX2_CTRL3, channels_en>>8, i2c_clt[i]);
	}
	for(; i<(AC108_CHANNELS_MAX+3)/4; i++){
		ac108_write(I2S_TX2_CTRL1, 0, i2c_clt[i]);
		ac108_write(I2S_TX2_CTRL2, 0, i2c_clt[i]);
		ac108_write(I2S_TX2_CTRL3, 0, i2c_clt[i]);
	}
#endif

	//AC108 set sample resorution
	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S8:
		sample_resolution = 8;
		break;
	case SNDRV_PCM_FORMAT_S16_LE:
		sample_resolution = 16;
		break;
	case SNDRV_PCM_FORMAT_S20_3LE:
		sample_resolution = 20;
		break;
	case SNDRV_PCM_FORMAT_S24_LE:
		sample_resolution = 24;
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
		sample_resolution = 32;
		break;
	default:
		dev_err(dai->dev, "AC108 don't supported the sample resolution: %u\n", params_format(params));
		return -EINVAL;
	}
	
  #if 0//AC108_ENCODING_EN
	if(sample_resolution <= 24 && sample_resolution != 16)	sample_resolution += 4;		//TX Encoding mode, SR add 4bits to mark channel number
  #endif
	for(i=0; i<ARRAY_SIZE(ac108_sample_resolution); i++){
		if(ac108_sample_resolution[i].real_val == sample_resolution){
			ac108_multi_chips_update_bits(I2S_FMT_CTRL2, 0x7<<SAMPLE_RESOLUTION, ac108_sample_resolution[i].reg_val<<SAMPLE_RESOLUTION);
			break;
		}
	}

	ac108_read(SYSCLK_CTRL, &i, i2c_clt[0]);
	if(i&0x80){			//PLLCLK Enable
		//PLL Common voltage Enable, PLL Enable
		ac108_multi_chips_update_bits(PLL_CTRL1, 0x1<<PLL_EN | 0x1<<PLL_COM_EN, 0x1<<PLL_EN | 0x1<<PLL_COM_EN);
		if(!(i&0x08)){	//SYSCLK select MCLK
			//GPIO4 output Clock 24MHz from DPLL
			ac108_multi_chips_update_bits(GPIO_CFG2, 0xf<<GPIO4_SELECT, 0x9<<GPIO4_SELECT);
		}
	}

	//AC108 TX enable, Globle enable 
	ac108_multi_chips_update_bits(I2S_CTRL, 0x1<<TXEN | 0x1<<GEN, 0x1<<TXEN | 0x1<<GEN);

	return 0;
}

static int ac108_hw_free(struct snd_pcm_substream *substream, struct snd_soc_dai *dai)
{
	AC108_DEBUG("\n--->%s\n",__FUNCTION__);

	//AC108 I2S Globle disable
	ac108_multi_chips_update_bits(I2S_CTRL, 0x1<<GEN, 0x0<<GEN);

#if !AC108_IDLE_RESET_EN
	//repair PLL version no sync problem && Encoding no DAT
	ac108_multi_chips_update_bits(PLL_CTRL1, 0x1<<PLL_EN | 0x1<<PLL_COM_EN, 0x0<<PLL_EN | 0x0<<PLL_COM_EN);
	ac108_multi_chips_update_bits(MOD_CLK_EN, 0x1<<I2S | 0x1<<ADC_DIGITAL, 0x0<<I2S | 0x0<<ADC_DIGITAL);
	ac108_multi_chips_update_bits(MOD_RST_CTRL, 0x1<<I2S | 0x1<<ADC_DIGITAL, 0x0<<I2S | 0x0<<ADC_DIGITAL);

#else

	AC108_DEBUG("AC108 reset all register to their default value\n\n");
	ac108_multi_chips_write(CHIP_AUDIO_RST, 0x12);
#endif

	return 0;
}


/*** define  ac108  dai_ops  struct ***/
static const struct snd_soc_dai_ops ac108_dai_ops = {
	/*DAI clocking configuration*/
	.set_sysclk = ac108_set_sysclk,
	.set_pll = ac108_set_pll,
	.set_clkdiv = ac108_set_clkdiv,

	/*ALSA PCM audio operations*/
	.hw_params = ac108_hw_params,
	.hw_free = ac108_hw_free,

	/*DAI format configuration*/
	.set_fmt = ac108_set_fmt,
};

/*** define  ac108  dai_driver struct ***/
static const struct snd_soc_dai_driver ac108_dai0 = {
	.name = "ac108-pcm0",
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = AC108_CHANNELS_MAX,
		.rates = AC108_RATES,
		.formats = AC108_FORMATS,
	},
	.ops = &ac108_dai_ops,
};

static const struct snd_soc_dai_driver ac108_dai1 = {
	.name = "ac108-pcm1",
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = AC108_CHANNELS_MAX,
		.rates = AC108_RATES,
		.formats = AC108_FORMATS,
	},
	.ops = &ac108_dai_ops,
};

static const struct snd_soc_dai_driver ac108_dai2 = {
	.name = "ac108-pcm2",
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = AC108_CHANNELS_MAX,
		.rates = AC108_RATES,
		.formats = AC108_FORMATS,
	},
	.ops = &ac108_dai_ops,
};

static const struct snd_soc_dai_driver ac108_dai3 = {
	.name = "ac108-pcm3",
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = AC108_CHANNELS_MAX,
		.rates = AC108_RATES,
		.formats = AC108_FORMATS,
	},
	.ops = &ac108_dai_ops,
};
#if 0
static const struct snd_soc_dai_driver *ac108_dai[] = {
#if AC108_CHANNELS_MAX > 0
	&ac108_dai0,
#endif

#if AC108_CHANNELS_MAX > 4
	&ac108_dai1,
#endif
	
#if AC108_CHANNELS_MAX > 8
	&ac108_dai2,
#endif

#if AC108_CHANNELS_MAX > 12
	&ac108_dai3,
#endif
};
#endif
static int ac108_probe(struct snd_soc_codec *codec)
{
	struct ac108_priv *ac108 = dev_get_drvdata(codec->dev);
	int ret = 0;
	
#if !AC108_CODEC_RW_TEST_EN
	ret = snd_soc_codec_set_cache_io(codec, ac108_regmap_config.reg_bits, ac108_regmap_config.val_bits, CONFIG_REGMAP_I2C);//8,8
#else
	codec->control_data = devm_regmap_init_i2c(ac108->i2c, &ac108_regmap_config);
	ret = PTR_RET(codec->control_data);
#endif
	if (ret < 0) {
		dev_err(codec->dev, "Failed to set cache I/O: %d\n", ret);
		return ret;
	}

	ac108->codec = codec;

	return 0;
}

static int ac108_remove(struct snd_soc_codec *codec)
{
	return 0;
}


static unsigned int ac108_codec_read(struct snd_soc_codec *codec, unsigned int reg)
{
	//AC108_DEBUG("\n--->%s\n",__FUNCTION__);
	u8 val_r;
	struct ac108_priv *ac108 = dev_get_drvdata(codec->dev);

	ac108_read(reg, &val_r, ac108->i2c);
	return val_r;
}

static int ac108_codec_write(struct snd_soc_codec *codec, unsigned int reg, unsigned int value)
{
	//AC108_DEBUG("\n--->%s\n",__FUNCTION__);
	ac108_multi_chips_write(reg, value);
	return 0;
}


/*** define  ac108  codec_driver struct ***/
static const struct snd_soc_codec_driver ac108_soc_codec_driver = {
	.probe = ac108_probe,
	.remove = ac108_remove,

#if AC108_CODEC_RW_TEST_EN
	.read = ac108_codec_read,
	.write = ac108_codec_write,
#endif
	
#if AC108_DAPM_TEST_EN
	.controls = ac108_controls,
	.num_controls = ARRAY_SIZE(ac108_controls),
	.dapm_widgets = ac108_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(ac108_dapm_widgets),
	.dapm_routes = ac108_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(ac108_dapm_routes),
#endif
};


static ssize_t ac108_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct ac108_priv *ac108 = dev_get_drvdata(dev);
	unsigned int val;
	u8 reg, flag, num, value;
	int i, ret;

	ret = kstrtouint(buf, 16, &val);
	if (ret)
		return ret;

	reg = val >> 8;
	flag = val >> 16;
	num = flag ? flag : (val & 0xff);

	mutex_lock(&ac108_lock);
	if (ac108->suspended ||
	    ac108->enabled != AC108_ALL_RAILS) {
		ret = -EHOSTDOWN;
		goto out;
	}

	if (flag)
		ac108->initialized = false;
	for (i = 0; i < max_t(int, num, 1); i++, reg++) {
		if (flag)
			ret = ac108_write(reg, val & 0xff, ac108->i2c);
		else
			ret = ac108_read(reg, &value, ac108->i2c);
		if (ret)
			break;
		if (!flag)
			dev_info(dev, "REG[0x%02x]: 0x%02x\n", reg, value);
	}
out:
	mutex_unlock(&ac108_lock);
	if (ret)
		return ret;
	return count;
}

static ssize_t ac108_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	dev_info(dev, "AC108 V3.0, read: 0610, write: 4903c\n");
	return 0;
}

static DEVICE_ATTR(ac108, 0644, ac108_show, ac108_store);

static struct attribute *ac108_debug_attrs[] = {
	&dev_attr_ac108.attr,
	NULL,
};

static struct attribute_group ac108_debug_attr_group = {
	.name   = "ac108_debug",
	.attrs  = ac108_debug_attrs,
};


/* Keep failed I2C diagnostics even if probe has to release the client. */
static struct ac108_result ac108_failed_probe;
static struct ac108_outcome ac108_failed_unwind;
static int ac108_first_unwind_err;
static unsigned long ac108_failed_rails;

static int ac108_early_failure(const char *stage, int error)
{
	mutex_lock(&ac108_lock);
	if (!i2c_clt[0]) {
		ac108_failed_probe = (struct ac108_result) {
			.stage = stage,
			.error = error,
		};
		ac108_failed_unwind = (struct ac108_outcome) { 0 };
		ac108_first_unwind_err = 0;
		ac108_failed_rails = 0;
	}
	mutex_unlock(&ac108_lock);
	return error;
}

/* Save both the first error and the final outcome across devres release. */
static void ac108_release_client(struct ac108_priv *ac108)
{
	ac108_first_unwind_err = 0;
	if (ac108->enabled) {
		ac108_unwind(ac108, 0, true);
		ac108_first_unwind_err = ac108->first_unwind_err;
	}
	ac108_failed_rails = ac108->enabled;
	ac108_failed_unwind = ac108->unwind;
	ac108_failed_probe = ac108->probe;
}

/* Snapshot only. Reading status must never start or wake the ADC. */
ssize_t ac108_get_init_status(char *buf, size_t size)
{
	const struct ac108_result *p = &ac108_failed_probe;
	const struct ac108_priv *ac108 = NULL;
	const struct ac108_result *r;
	ssize_t len = 0;

	mutex_lock(&ac108_lock);
	if (i2c_clt[0]) {
		ac108 = i2c_get_clientdata(i2c_clt[0]);
		p = &ac108->probe;
	}
	if (!p->stage)
		goto out;

	len = scnprintf(buf, size,
			"ac108: probe=%s probe_err=%d probe_reg=0x%02x",
			p->stage, p->error, p->reg);
	len += scnprintf(buf + len, size - len,
			 " probe_reset=%d probe_id=0x%02x probe_writes=%u",
			 p->reset_error, p->chip_id, p->writes);
	len += scnprintf(buf + len, size - len,
			 " probe_checks=%u probe_attempts=%u",
			 p->checks, p->attempts);
	if (!ac108) {
		len += scnprintf(buf + len, size - len,
				 " bound=0 unwind_err=%d unwinds=%u",
				 ac108_failed_unwind.error,
				 ac108_failed_unwind.count);
		len += scnprintf(buf + len, size - len,
				 " unwind_failures=%u unwind_first_err=%d",
				 ac108_failed_unwind.failures,
				 ac108_first_unwind_err);
		len += scnprintf(buf + len, size - len,
				 " pending_rails=0x%lx\n", ac108_failed_rails);
		goto out;
	}

	r = &ac108->last;
	len += scnprintf(buf + len, size - len,
			 " last=%s stage=%s err=%d reg=0x%02x reset=%d",
			 r->source, r->stage, r->error, r->reg, r->reset_error);
	len += scnprintf(buf + len, size - len,
			 " id=0x%02x writes=%u checks=%u attempts=%u",
			 r->chip_id, r->writes, r->checks, r->attempts);
	len += scnprintf(buf + len, size - len,
			 " successes=%u failures=%u ready=%u suspended=%u",
			 ac108->successes, ac108->failures,
			 ac108->initialized, ac108->suspended);
	len += scnprintf(buf + len, size - len,
			 " stops=%u stop_failures=%u stop_err=%d",
			 ac108->stop.count, ac108->stop.failures,
			 ac108->stop.error);
	len += scnprintf(buf + len, size - len,
			 " suspends=%u suspend_failures=%u suspend_err=%d",
			 ac108->suspend.count, ac108->suspend.failures,
			 ac108->suspend.error);
	len += scnprintf(buf + len, size - len,
			 " unwinds=%u unwind_failures=%u unwind_err=%d",
			 ac108->unwind.count, ac108->unwind.failures,
			 ac108->unwind.error);
	if (ac108->unwind.count)
		len += scnprintf(buf + len, size - len,
				 " unwind_first_err=%d pending_rails=0x%lx",
				 ac108->first_unwind_err,
				 ac108->pending_release);
	len += scnprintf(buf + len, size - len, "\n");
out:
	mutex_unlock(&ac108_lock);
	return len;
}

static ssize_t init_status_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return ac108_get_init_status(buf, PAGE_SIZE);
}
static DEVICE_ATTR_RO(init_status);

static struct attribute *ac108_status_attrs[] = {
	&dev_attr_init_status.attr,
	NULL,
};

static const struct attribute_group ac108_status_group = {
	.attrs = ac108_status_attrs,
};

static int ac108_i2c_probe(struct i2c_client *i2c,
			   const struct i2c_device_id *i2c_id)
{
	struct ac108_priv *ac108;
	struct device *dev = &i2c->dev;
	int i, ret;

	ac108 = devm_kzalloc(dev, sizeof(*ac108), GFP_KERNEL);
	if (!ac108)
		return ac108_early_failure("alloc", -ENOMEM);

	ac108->i2c = i2c;
	i2c_set_clientdata(i2c, ac108);
	ret = devm_device_add_group(dev, &ac108_status_group);
	if (ret)
		return ac108_early_failure("status", ret);

	mutex_lock(&ac108_lock);
	if (i2c_clt[0]) {
		ret = -EBUSY;
		goto out;
	}

	for (i = 0; i < AC108_NUM_RAILS; i++) {
		struct regulator *supply;

		/* Require a real provider for each of the ROW rail names. */
		supply = devm_regulator_get_optional(dev, ac108_rails[i].name);
		if (IS_ERR(supply)) {
			ret = PTR_ERR(supply);
			if (ret == -ENODEV)
				ret = -EPROBE_DEFER;
			goto out;
		}
		ac108->supplies[i] = supply;
		ret = regulator_set_voltage(supply, ac108_rails[i].min_uv,
					    ac108_rails[i].max_uv);
		if (ret) {
			dev_err(dev, "set voltage for %s failed: %d\n",
				ac108_rails[i].name, ret);
			goto out;
		}
	}

	ret = ac108_enable_rails(ac108, AC108_ALL_RAILS);
	if (ret)
		goto out;

	/*
	 * The machine module can start the array after the audio bus and
	 * clocks become available. Keep its client on a cold-start NACK.
	 * Only expose the register interface after a successful probe init.
	 */
	msleep(20);
	ret = ac108_hw_init(i2c, "probe");
	ac108->probe = ac108->last;

	/*
	 * A timed-out bus can recover after probe. Drop our votes while
	 * waiting for the next explicit start or resume. Both paths still
	 * require a valid ID and masked readback before reporting readiness.
	 */
	if (ret == -ETIMEDOUT)
		ac108_unwind(ac108, 0, false);
	if (ret == -ENOTCONN || ret == -ENXIO || ret == -EREMOTEIO ||
	    ret == -ETIMEDOUT) {
		dev_warn(dev, "ADC not ready (%d), retry on start\n", ret);
		i2c_clt[0] = i2c;
		ret = 0;
		goto out;
	}
	if (ret)
		goto out;

	ret = sysfs_create_group(&dev->kobj, &ac108_debug_attr_group);
	if (ret) {
		ac108_reset(ac108, NULL);
		goto out;
	}
	ac108->debug_registered = true;
	i2c_clt[0] = i2c;
out:
	if (i2c_clt[0]) {
		ac108_failed_probe.stage = NULL;
	} else {
		ac108_release_client(ac108);
		if (!ac108_failed_probe.stage)
			ac108_failed_probe.stage = "power";
		else if (!ac108_failed_probe.error)
			ac108_failed_probe.stage = "sysfs";
		ac108_failed_probe.error = ret;
	}
	mutex_unlock(&ac108_lock);
	return ret;
}

static int ac108_i2c_remove(struct i2c_client *i2c)
{
	struct ac108_priv *ac108 = i2c_get_clientdata(i2c);

	if (ac108->debug_registered)
		sysfs_remove_group(&i2c->dev.kobj, &ac108_debug_attr_group);
	mutex_lock(&ac108_lock);
	i2c_clt[0] = NULL;
	ac108_release_client(ac108);
	if (!ac108_first_unwind_err)
		ac108_failed_probe.stage = NULL;
	mutex_unlock(&ac108_lock);
	return 0;
}

//I2C devices register method_3: i2c_detect
static int ac108_i2c_detect(struct i2c_client *client, struct i2c_board_info *info)
{
	u8 ac108_chip_id;
	struct i2c_adapter *adapter = client->adapter;

	if (ac108_read(CHIP_AUDIO_RST, &ac108_chip_id, client))
		return -ENODEV;
	AC108_DEBUG("\nAC108_Chip_ID on I2C-%d:0x%02X\n", adapter->nr, ac108_chip_id);

	if (ac108_chip_id == AC108_CHIP_ID) {
		if(client->addr == 0x35) {
			strlcpy(info->type, "MicArray_0", I2C_NAME_SIZE);
			return 0;
		} else if (client->addr == 0x3b) {
			strlcpy(info->type, "MicArray_1", I2C_NAME_SIZE);
			return 0;
		} else if (client->addr == 0x3c) {
			strlcpy(info->type, "MicArray_2", I2C_NAME_SIZE);
			return 0;
		} else if (client->addr == 0x36) {
			strlcpy(info->type, "MicArray_3", I2C_NAME_SIZE);
			return 0;
		}
	}

	return -ENODEV;
}

//I2C devices address used in register method_3
static const unsigned short ac108_i2c_addr[] = {
#if AC108_CHANNELS_MAX > 0
	0x35,  
#endif

#if AC108_CHANNELS_MAX > 4
	0x3b,
#endif

#if AC108_CHANNELS_MAX > 8
	0x3c,
#endif

#if AC108_CHANNELS_MAX > 12
	0x36,
#endif

	I2C_CLIENT_END,
};

//I2C devices register method_1: i2c_board_info (i2c_register_board_info)
//I2C devices register method_2: device tree source (in .dts file)
#if 0
static struct i2c_board_info ac108_i2c_board_info[] = {
#if AC108_CHANNELS_MAX > 0
	{I2C_BOARD_INFO("MicArray_0", 0x3b),},//ac108_0
#endif

#if AC108_CHANNELS_MAX > 4
	{I2C_BOARD_INFO("MicArray_1", 0x35),},//ac108_1
#endif

#if AC108_CHANNELS_MAX > 8
	{I2C_BOARD_INFO("MicArray_2", 0x3c),},//ac108_2
#endif

#if AC108_CHANNELS_MAX > 12
	{I2C_BOARD_INFO("MicArray_3", 0x36),},//ac108_3
#endif
};
#endif
//I2C driver and devices match method_1: i2c_device_id
static const struct i2c_device_id ac108_i2c_id[] = {
#if AC108_CHANNELS_MAX > 0
	{ "MicArray_0", 0 },//ac108_0
#endif

#if AC108_CHANNELS_MAX > 4
	{ "MicArray_1", 1 },//ac108_1
#endif

#if AC108_CHANNELS_MAX > 8
	{ "MicArray_2", 2 },//ac108_2
#endif

#if AC108_CHANNELS_MAX > 12
	{ "MicArray_3", 3 },//ac108_3
#endif
	{ }
};
MODULE_DEVICE_TABLE(i2c, ac108_i2c_id);

//I2C driver and devices match method_2: of_device_id (devices tree)
static const struct of_device_id ac108_dt_ids[] = {
#if AC108_CHANNELS_MAX > 0
	{ .compatible = "MicArray_0", },//ac108_0
#endif

#if AC108_CHANNELS_MAX > 4
	{ .compatible = "MicArray_1", },//ac108_1
#endif

#if AC108_CHANNELS_MAX > 8
	{ .compatible = "MicArray_2", },//ac108_2
#endif

#if AC108_CHANNELS_MAX > 12
	{ .compatible = "MicArray_3", },//ac108_3
#endif
};
MODULE_DEVICE_TABLE(of, ac108_dt_ids);

static int ac108_i2c_suspend(struct device *dev)
{
	static const enum ac108_rail order[] = {
		AC108_L17, AC108_L11, AC108_L4, AC108_AVCC, AC108_DVCC,
	};
	struct ac108_priv *ac108 = dev_get_drvdata(dev);
	unsigned long before;
	bool initialized;
	int i, ret = 0;

	mutex_lock(&ac108_lock);
	if (ac108->suspended)
		goto out;

	if (ac108->pending_release) {
		ac108_unwind(ac108, ac108->enabled & ~ac108->pending_release,
			     false);
		ret = ac108->unwind.error;
		if (ret) {
			ac108->suspend.failures++;
			goto record;
		}
	}
	before = ac108->enabled;
	initialized = ac108->initialized;
	if (before == AC108_ALL_RAILS && initialized) {
		ret = ac108_reset(ac108, NULL);
		if (ret)
			goto restore;
	}
	for (i = 0; i < ARRAY_SIZE(order); i++) {
		ret = ac108_set_rail(ac108, order[i], false);
		if (ret)
			goto restore;
	}
	ac108->suspended = true;
	goto record;

restore:
	/* PM aborts on failure and won't resume this device for us. */
	if (ac108_power_up(ac108, before, initialized ? "restore" : NULL))
		dev_err(dev, "failed to restore power after suspend error\n");
	ac108->suspend.failures++;
record:
	ac108->suspend.count++;
	ac108->suspend.error = ret;
out:
	mutex_unlock(&ac108_lock);
	return ret;
}

static int ac108_i2c_resume(struct device *dev)
{
	struct ac108_priv *ac108 = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&ac108_lock);
	if (ac108->suspended || !ac108->initialized) {
		ac108->suspended = false;
		ret = ac108_power_up(ac108, AC108_ALL_RAILS, "resume");
	}
	mutex_unlock(&ac108_lock);
	return ret;
}

const struct dev_pm_ops ac108_pm_ops = {
	.resume=ac108_i2c_resume,
	.suspend=ac108_i2c_suspend,
};
static struct i2c_driver ac108_i2c_driver = {
	.class = I2C_CLASS_HWMON,
	.driver = {
		.name = "ac108",
		.owner = THIS_MODULE,
		.pm=&ac108_pm_ops,
#if AC108_MATCH_DTS_EN
		.of_match_table = ac108_dt_ids,
#endif
	},
	.probe = ac108_i2c_probe,
	.remove = ac108_i2c_remove,
	.id_table = ac108_i2c_id,
#if !AC108_MATCH_DTS_EN
	.address_list = ac108_i2c_addr,
	.detect = ac108_i2c_detect,
#endif
};

static int __init ac108_init(void)
{
	int ret ;
	ret = i2c_add_driver(&ac108_i2c_driver);
	if (ret != 0)
		pr_err("Failed to register ac108 i2c driver : %d \n", ret);
	
	return ret;
}
module_init(ac108_init);

static void __exit ac108_exit(void)
{
	i2c_del_driver(&ac108_i2c_driver);
}
module_exit(ac108_exit);

MODULE_DESCRIPTION("ASoC ac108 codec driver");
MODULE_AUTHOR("panjunwen");
MODULE_LICENSE("GPL");

