/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __VENUS_SM7150_H__
#define __VENUS_SM7150_H__

/* Non-secure context and protected non-pixel range from the Lenovo VIDC tree. */
#define SM7150_VIDEO_START		0x25800000U
#define SM7150_VIDEO_END		0xe0000000U
#define SM7150_VIDEO_NONPIXEL		0x01000000U
#define SM7150_VIDEO_HZ			200000000UL
#define SM7150_VIDEO_LOAD		1281600U
#define SM7150_VIDEO_MAX_KBPS		6533000U

static inline bool sm7150_video_range(u64 addr, u64 length)
{
	return addr >= SM7150_VIDEO_START && addr < SM7150_VIDEO_END &&
	       length && length <= SM7150_VIDEO_END - addr;
}

#endif
