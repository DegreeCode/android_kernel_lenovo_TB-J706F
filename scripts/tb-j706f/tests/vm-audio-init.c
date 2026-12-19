// SPDX-License-Identifier: GPL-2.0-only
/* Guest-only. No host sound device or external I2C bus is involved. */
#include <asm/errno.h>
#include <asm/ioctl.h>
#include "vm-common.h"
#include <sound/asound.h>


static const struct {
	const char *file;
	const char *name;
	const char *args;
} modules[] = {
#include <audio-modules.h>
};

#define COUNT (sizeof(modules) / sizeof(modules[0]))
_Static_assert(COUNT == 20, "incomplete guest module list");

#define PERIOD		512
#define PERIODS		32
#define FRAMES		(PERIOD * PERIODS)
#define MAX_FRAME	16

static unsigned char tx[FRAMES * MAX_FRAME], rx[FRAMES * MAX_FRAME];

void *memset(void *dst, int ch, size_t n)
{
	unsigned char *p = dst;

	while (n--)
		*p++ = ch;
	return dst;
}

static void exact(struct snd_pcm_hw_params *p, int key, unsigned int value)
{
	struct snd_interval *r = &p->intervals[key - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	r->min = value;
	r->max = value;
	r->integer = 1;
}

static void pcm_hw(long fd, int rate, int channels, snd_pcm_format_t fmt)
{
	struct snd_pcm_hw_params hw = { .rmask = ~0U };
	unsigned int i;

	hw.masks[SNDRV_PCM_HW_PARAM_ACCESS].bits[0] = 1U << SNDRV_PCM_ACCESS_RW_INTERLEAVED;
	hw.masks[SNDRV_PCM_HW_PARAM_FORMAT].bits[0] = 1U << fmt;
	hw.masks[SNDRV_PCM_HW_PARAM_SUBFORMAT].bits[0] = 1U << SNDRV_PCM_SUBFORMAT_STD;
	for (i = 0; i < sizeof(hw.intervals) / sizeof(hw.intervals[0]); i++)
		hw.intervals[i].max = ~0U;
	exact(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, channels);
	exact(&hw, SNDRV_PCM_HW_PARAM_RATE, rate);
	exact(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
	exact(&hw, SNDRV_PCM_HW_PARAM_PERIODS, PERIODS);
	exact(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, FRAMES);
	check("PCM format", call(ioctl, fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw, 0, 0));
	check("PCM prepare", call(ioctl, fd, SNDRV_PCM_IOCTL_PREPARE, 0, 0, 0));
}

static void roundtrip(unsigned int rate, unsigned int channels, snd_pcm_format_t fmt)
{
	unsigned int frame = channels * (fmt == SNDRV_PCM_FORMAT_S32_LE ? 4 : 2);
	long play = open_file("/dev/snd/pcmC0D0p", O_WRONLY);
	long rec = open_file("/dev/snd/pcmC0D1c", O_RDONLY);
	unsigned int len = frame * FRAMES, n, state = rate + channels;
	long ret;

	pcm_hw(play, rate, channels, fmt);
	pcm_hw(rec, rate, channels, fmt);
	check("link opposite PCM ends", call(ioctl, play, SNDRV_PCM_IOCTL_LINK, rec, 0, 0));
	for (n = 0; n < len; n++) {
		state = state * 1664525U + 1013904223U;
		tx[n] = (state >> 24) | 1;
		rx[n] = 0;
	}
	ret = call(write, play, tx, len, 0, 0);
	check("PCM write", ret == len ? 0 : ret < 0 ? ret : -EIO);
	ret = call(read, rec, rx, len / 4, 0, 0);
	check("PCM read", ret == len / 4 ? 0 : ret < 0 ? ret : -EIO);
	check("PCM stop", call(ioctl, play, SNDRV_PCM_IOCTL_DROP, 0, 0, 0));
	check("PCM unlink", call(ioctl, play, SNDRV_PCM_IOCTL_UNLINK, 0, 0, 0));
	check("close capture", call(close, rec, 0, 0, 0, 0));
	check("close playback", call(close, play, 0, 0, 0, 0));
	for (n = 0; n < len / 4; n++)
		if (rx[n] != tx[n])
			check("PCM data differs", -EBADMSG);
}

void _start(void)
{
	unsigned int i;

	mount_fs("sysfs", "/sys");
	mount_fs("devtmpfs", "/dev");
	for (i = 0; i < COUNT; i++) {
		long fd = open_file(modules[i].file, O_RDONLY);

		check(modules[i].name, call(finit_module, fd, modules[i].args, 0, 0, 0));
		call(close, fd, 0, 0, 0, 0);
	}
	roundtrip(16000, 1, SNDRV_PCM_FORMAT_S16_LE);
	roundtrip(48000, 2, SNDRV_PCM_FORMAT_S16_LE);
	roundtrip(48000, 4, SNDRV_PCM_FORMAT_S32_LE);
	write_str("J706F PCM PASS 12288 frames, 1/2/4 channels, 16/48 kHz\n");
	for (i = COUNT; i > 0; i--)
		check(modules[i - 1].name, call(delete_module, modules[i - 1].name,
					       O_NONBLOCK, 0, 0, 0));
	write_str("J706F MODULE AUDIO PASS\n");
	finish();
}
