/* SPDX-License-Identifier: GPL-2.0-only */
/* One fixed mode and one persistent XRGB8888 dumb buffer. */
#include <linux/mman.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>

#define PTR(x) ((unsigned long)(x))
#define WIDTH 2560
#define HEIGHT 1600
#define MODE(op, ptr) sys(__NR_ioctl, fd, DRM_IOCTL_MODE_##op, PTR(ptr), 0)
#define STATUS DRM_IOR(DRM_COMMAND_BASE, __u32)
#define ADVANCE DRM_IOW(DRM_COMMAND_BASE + 1, __u32)
#define CLOCK_MONOTONIC 1
#define TIMER_ABSTIME 1

#include "pixels.h"

void *memset(void *dst, int c, unsigned long size)
{
	unsigned char *p = dst;

	while (size--)
		*p++ = c;
	return dst;
}

void *memcpy(void *dst, const void *src, unsigned long size)
{
	unsigned char *p = dst;
	const unsigned char *s = src;

	while (size--)
		*p++ = *s++;
	return dst;
}

static long map_test(long fd, unsigned long offset, unsigned long len)
{
	register unsigned long x0 __asm__("x0") = 0;
	register unsigned long x1 __asm__("x1") = len;
	register unsigned long x2 __asm__("x2") = PROT_READ | PROT_WRITE;
	register unsigned long x3 __asm__("x3") = MAP_SHARED;
	register unsigned long x4 __asm__("x4") = fd;
	register unsigned long x5 __asm__("x5") = offset;
	register long x8 __asm__("x8") = __NR_mmap;

	__asm__ volatile("svc #0" : "+r"(x0)
			 : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
			 : "memory", "cc");
	return x0;
}

/* SETCRTC has already sent frame 0. Each synchronous ADVANCE finishes
 * reading GEM before the next draw. Include drawing and transmission in
 * the 250 ms interval and avoid catch-up bursts after any slow frame.
 */
static int show_frames(long fd, __u32 *pixels)
{
	struct __kernel_timespec next;
	__u32 frame;

	for (frame = 0; frame < 32; frame++) {
		if (sys(__NR_clock_gettime, CLOCK_MONOTONIC, PTR(&next), 0, 0))
			return 0;
		if (frame && sys(__NR_ioctl, fd, ADVANCE, PTR(&frame), 0))
			return 0;
		if (frame < 31) {
			draw_frame(pixels, frame + 1);
			__asm__ volatile("dsb st" ::: "memory");
		}
		next.tv_nsec += 250000000;
		if (next.tv_nsec >= 1000000000) {
			next.tv_nsec -= 1000000000;
			next.tv_sec++;
		}
		if (sys(__NR_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, PTR(&next), 0))
			return 0;
	}
	note(TAG "KMS FRAMES-OK\n");
	return 1;
}

static int test_frame(void)
{
	struct drm_mode_modeinfo mode = {};
	__u32 crtc = 0, connector = 0, result = 0;
	struct drm_mode_card_res res = {
		.crtc_id_ptr = PTR(&crtc), .count_crtcs = 1,
		.connector_id_ptr = PTR(&connector), .count_connectors = 1,
	};
	struct drm_mode_get_connector conn = {};
	struct drm_mode_create_dumb dumb = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_fb_cmd2 fb = {
		.width = WIDTH, .height = HEIGHT, .pixel_format = DRM_FORMAT_XRGB8888,
	};
	struct drm_mode_map_dumb map = {};
	struct drm_mode_crtc set = {}, off = {};
	long addr, fd;
	int ok = 0;

	note(TAG "KMS OPEN\n");
	fd = sys(__NR_openat, AT_FDCWD, PTR("/dev/dri/card0"), O_RDWR, 0);
	if (fd < 0)
		goto done;
	if (MODE(GETRESOURCES, &res) || res.count_crtcs != 1 || res.count_connectors != 1 ||
	    !crtc || !connector)
		goto out;
	conn.connector_id = connector;
	if (MODE(GETCONNECTOR, &conn) || conn.connection != 1 || conn.count_modes != 1 ||
	    conn.connector_type != DRM_MODE_CONNECTOR_DSI)
		goto out;
	conn.modes_ptr = PTR(&mode);
	conn.count_modes = 1;
	conn.count_props = 0;
	conn.count_encoders = 0;
	if (MODE(GETCONNECTOR, &conn) || mode.hdisplay != WIDTH || mode.vdisplay != HEIGHT ||
	    mode.htotal != 2724 || mode.vtotal != 1632 || mode.clock != 266734)
		goto out;
	note(TAG "KMS MODE-OK\n");
	if (MODE(CREATE_DUMB, &dumb) || dumb.pitch != WIDTH * 4 ||
	    dumb.size != WIDTH * HEIGHT * 4)
		goto out;
	map.handle = fb.handles[0] = dumb.handle;
	fb.pitches[0] = dumb.pitch;
	if (MODE(ADDFB2, &fb) || MODE(MAP_DUMB, &map))
		goto out;
	addr = map_test(fd, map.offset, dumb.size);
	if (addr <= 0)
		goto out;
	draw_frame((__u32 *)addr, 0);
	__asm__ volatile("dsb st" ::: "memory");
	note(TAG "KMS BUFFER-OK\n");
	set.crtc_id = off.crtc_id = crtc;
	set.fb_id = fb.fb_id;
	set.mode_valid = 1;
	set.set_connectors_ptr = PTR(&connector);
	set.count_connectors = 1;
	set.mode = mode;
	/* The atomic enable callback reports hardware success via STATUS. */
	if (!MODE(SETCRTC, &set) &&
	    !sys(__NR_ioctl, fd, STATUS, PTR(&result), 0) && result == 1) {
		note(TAG "KMS SHOW\n");
		ok = show_frames(fd, (__u32 *)addr);
	}
	/* Attempt disable even after a failed enable, status check or update. */
	if (MODE(SETCRTC, &off) || sys(__NR_ioctl, fd, STATUS, PTR(&result), 0) ||
	    result != 2)
		ok = 0;
	else
		note(TAG "KMS RESTORE-OK\n");
	if (sys(__NR_munmap, addr, dumb.size, 0, 0))
		ok = 0;
out:
	sys(__NR_close, fd, 0, 0, 0);
done:
	note(ok ? TAG "KMS USER-PASS\n" : TAG "KMS USER-FAIL\n");
	return ok;
}
