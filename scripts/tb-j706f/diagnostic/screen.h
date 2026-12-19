/* SPDX-License-Identifier: GPL-2.0-only */
/* Diskless PID 1: the only openable paths are in the verified CPIO. */
#include <asm/errno.h>
#include <linux/input.h>
#include <linux/mman.h>
#include <linux/poll.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>

#include "screen-ui.h"

#define PTR(p) ((unsigned long)(p))
#define KMS(cmd, p) sys(__NR_ioctl, drm, DRM_IOCTL_MODE_##cmd, PTR(p), 0)
#define MSEC 1000000L

static long drm = -1;
static struct surface frames[2];
static int virtual_display;
static __u32 crtc;
static __u32 connector;
static struct drm_mode_modeinfo selected;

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

static long now_ms(void)
{
	struct __kernel_timespec now;

	if (sys(__NR_clock_gettime, 1, PTR(&now), 0, 0))
		return 100000;
	return now.tv_sec * 1000 + now.tv_nsec / MSEC;
}

static void delay_ms(int ms)
{
	struct __kernel_timespec t = { ms / 1000, (ms % 1000) * MSEC };

	sys(__NR_nanosleep, PTR(&t), 0, 0, 0);
}

static int readable(long fd, unsigned int ms)
{
	struct pollfd f = { .fd = fd, .events = POLLIN };
	struct __kernel_timespec t = { ms / 1000, (ms % 1000) * MSEC };
	long ret = sys(__NR_ppoll, PTR(&f), 1, PTR(&t), 0);

	if (ret == 0 || ret == -EINTR)
		return 0;
	return ret == 1 && (f.revents & POLLIN) ? 1 : -1;
}

static long map_buffer(long fd, unsigned long offset, unsigned long size)
{
	register unsigned long x0 __asm__("x0") = 0;
	register unsigned long x1 __asm__("x1") = size;
	register unsigned long x2 __asm__("x2") = PROT_READ | PROT_WRITE;
	register unsigned long x3 __asm__("x3") = MAP_SHARED;
	register unsigned long x4 __asm__("x4") = fd;
	register unsigned long x5 __asm__("x5") = offset;
	register long x8 __asm__("x8") = __NR_mmap;

	__asm__ volatile("svc #0" : "+r"(x0)
			 : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
			 : "memory", "cc");
	return (long)x0;
}

/* Emit a fixed operation label and an errno. No addresses or event data. */
static int failed(const char *where, long error)
{
	char line[] = TAG "ERRNO-0000\n";
	unsigned int i;

	note(where);
	if (error < 0 && error >= -4095) {
		error = -error;
		for (i = 0; i < 4; i++) {
			line[sizeof(line)-3-i] = '0' + error % 10;
			error /= 10;
		}
		note(line);
	}
	return 0;
}

static int choose_output(void)
{
	__u32 crtcs[16] = {}, connectors[16] = {}, encoders[16] = {};
	struct drm_mode_card_res res = {
		.crtc_id_ptr = PTR(crtcs), .count_crtcs = ARRAY_LEN(crtcs),
		.connector_id_ptr = PTR(connectors), .count_connectors = ARRAY_LEN(connectors),
	};
	struct drm_mode_modeinfo modes[16];
	unsigned int i, j, k;
	long ret = KMS(GETRESOURCES, &res);

	if (ret || res.count_crtcs > ARRAY_LEN(crtcs) ||
	    res.count_connectors > ARRAY_LEN(connectors))
		return 0;
	for (i = 0; i < res.count_connectors; i++) {
		struct drm_mode_get_connector conn = {
			.connector_id = connectors[i],
			.encoders_ptr = PTR(encoders), .count_encoders = ARRAY_LEN(encoders),
		};
		struct drm_mode_get_encoder e = {};

		if (KMS(GETCONNECTOR, &conn) || conn.connection != 1 ||
		    (!virtual_display && conn.connector_type != DRM_MODE_CONNECTOR_DSI) ||
		    !conn.count_modes || conn.count_modes > ARRAY_LEN(modes) ||
		    !conn.count_encoders || conn.count_encoders > ARRAY_LEN(encoders))
			continue;
		conn.modes_ptr = PTR(modes);
		conn.count_props = 0;
		conn.count_modes = ARRAY_LEN(modes);
		conn.count_encoders = ARRAY_LEN(encoders);
		if (KMS(GETCONNECTOR, &conn) || conn.count_modes > ARRAY_LEN(modes) ||
		    conn.count_encoders > ARRAY_LEN(encoders))
			continue;
		for (j = 0; j < conn.count_modes; j++) {
			struct drm_mode_modeinfo *m = &modes[j];

			if (m->hdisplay != WIDTH || m->vdisplay != HEIGHT)
				continue;
			if (!virtual_display && (m->htotal != 2724 || m->vtotal != 1632 ||
						 m->clock != 266734 || m->vrefresh != 60))
				continue;
			selected = *m;
			break;
		}
		if (j == conn.count_modes)
			continue;

		for (j = 0; j < conn.count_encoders; j++) {
			e.encoder_id = encoders[j];
			if (KMS(GETENCODER, &e))
				continue;
			for (k = 0; k < res.count_crtcs; k++) {
				if (!(e.possible_crtcs & (1U << k)))
					continue;
				connector = conn.connector_id;
				crtc = crtcs[k];
				return 1;
			}
		}
	}
	return 0;
}

static int find_display(void)
{
	static const char * const paths[] = { "/dev/dri/card0", "/dev/dri/card1" };
	unsigned int i;

	for (i = 0; i < ARRAY_LEN(paths); i++) {
		char name[24] = {};
		struct drm_version version = { .name = name, .name_len = sizeof(name)-1 };

		drm = sys(__NR_openat, AT_FDCWD, PTR(paths[i]), O_RDWR, 0);
		if (drm < 0)
			continue;
		if (!sys(__NR_ioctl, drm, DRM_IOCTL_VERSION, PTR(&version), 0)) {
			virtual_display = equal(name, "simpledrm");
			if ((virtual_display || equal(name, "msm") || equal(name, "msm-kms")) &&
			    choose_output())
				return 1;
		}
		sys(__NR_close, drm, 0, 0, 0);
		drm = -1;
	}
	return 0;
}

static int allocate(struct surface *f)
{
	struct drm_mode_create_dumb dumb = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_fb_cmd2 fb = {
		.width = WIDTH, .height = HEIGHT, .pixel_format = DRM_FORMAT_XRGB8888,
	};
	struct drm_mode_map_dumb map = {};
	long ret;

	ret = KMS(CREATE_DUMB, &dumb);
	if (ret || dumb.pitch < WIDTH*4 || dumb.pitch > WIDTH*8 || dumb.pitch % 4 ||
	    dumb.size < (unsigned long)dumb.pitch * HEIGHT || dumb.size > 32U * 1024 * 1024)
		return failed(TAG "CANVAS-FAIL\n", ret);
	map.handle = fb.handles[0] = dumb.handle;
	fb.pitches[0] = dumb.pitch;
	ret = KMS(ADDFB2, &fb);
	if (ret)
		return failed(TAG "ADDFB-FAIL\n", ret);
	ret = KMS(MAP_DUMB, &map);
	if (ret)
		return failed(TAG "MAP-FAIL\n", ret);
	ret = map_buffer(drm, map.offset, dumb.size);
	if (ret <= 0)
		return failed(TAG "MMAP-FAIL\n", ret);
	f->pixels = (unsigned int *)ret;
	f->pitch = dumb.pitch / 4;
	f->fb = fb.fb_id;
	return 1;
}

static int present(const struct surface *f, int first)
{
	struct drm_mode_crtc c = {
		.crtc_id = crtc, .fb_id = f->fb, .mode_valid = 1,
		.set_connectors_ptr = PTR(&connector), .count_connectors = 1, .mode = selected,
	};
	struct drm_mode_crtc_page_flip flip = {
		.crtc_id = crtc, .fb_id = f->fb, .flags = DRM_MODE_PAGE_FLIP_EVENT,
	};
	struct drm_event_vblank event = {};
	long ret;

	__asm__ volatile("dsb st" ::: "memory");
	if (first) {
		ret = KMS(SETCRTC, &c);
		if (ret)
			return failed(TAG "MODESET-FAIL\n", ret);
		return 1;
	}
	ret = KMS(PAGE_FLIP, &flip);
	if (ret)
		return failed(TAG "FLIP-FAIL\n", ret);
	if (readable(drm, 1500) != 1)
		return failed(TAG "VBLANK-FAIL\n", -ETIMEDOUT);
	ret = sys(__NR_read, drm, PTR(&event), sizeof(event), 0);
	if (ret != sizeof(event) || event.base.type != DRM_EVENT_FLIP_COMPLETE)
		return failed(TAG "EVENT-FAIL\n", ret);
	return 1;
}

static long find_touch(void)
{
	static const char * const paths[] = {
		"/dev/input/event0", "/dev/input/event1", "/dev/input/event2", "/dev/input/event3",
	};
	unsigned int i;

	for (i = 0; i < ARRAY_LEN(paths); i++) {
		char name[40] = {};
		struct input_id id = {};
		struct input_absinfo ax = {}, ay = {}, slot = {};
		long fd = sys(__NR_openat, AT_FDCWD, PTR(paths[i]), O_RDONLY | O_NONBLOCK, 0);

		if (fd < 0)
			continue;
		if (sys(__NR_ioctl, fd, EVIOCGNAME(sizeof(name)-1), PTR(name), 0) > 0 &&
		    equal(name, "Goodix GT7386") &&
		    !sys(__NR_ioctl, fd, EVIOCGID, PTR(&id), 0) && id.bustype == BUS_I2C &&
		    !sys(__NR_ioctl, fd, EVIOCGABS(ABS_MT_POSITION_X), PTR(&ax), 0) &&
		    !sys(__NR_ioctl, fd, EVIOCGABS(ABS_MT_POSITION_Y), PTR(&ay), 0) &&
		    !sys(__NR_ioctl, fd, EVIOCGABS(ABS_MT_SLOT), PTR(&slot), 0) &&
		    !ax.minimum && !ay.minimum && ax.maximum == WIDTH && ay.maximum == HEIGHT &&
		    !slot.minimum && slot.maximum == CONTACTS - 1)
			return fd;
		sys(__NR_close, fd, 0, 0, 0);
	}
	return -1;
}

static void touch_event(struct survey *s, const struct input_event *event)
{
	struct point *point;
	unsigned int i;

	if (event->type == EV_SYN && event->code == SYN_DROPPED) {
		s->dropped = 1;
		for (i = 0; i < CONTACTS; i++)
			s->points[i].active = 0;
		s->slot = CONTACTS;
		return;
	}
	if (event->type == EV_SYN && event->code == SYN_REPORT) {
		if (!s->dropped)
			evaluate(s);
		s->dropped = 0;
		return;
	}
	if (s->dropped || event->type != EV_ABS)
		return;
	if (event->code == ABS_MT_SLOT) {
		s->slot = event->value;
		return;
	}
	if (s->slot >= CONTACTS)
		return;
	point = &s->points[s->slot];
	switch (event->code) {
	case ABS_MT_TRACKING_ID:
		point->active = event->value >= 0;
		break;
	case ABS_MT_POSITION_X:
		point->x = clamp_axis(event->value, WIDTH);
		break;
	case ABS_MT_POSITION_Y:
		point->y = clamp_axis(event->value, HEIGHT);
		break;
	}
}

static int collect(long fd, struct survey *s)
{
	struct input_event events[64];
	long n, i;

	n = sys(__NR_read, fd, PTR(events), sizeof(events), 0);
	if (n == -EAGAIN || n == -EINTR)
		return 0;
	if (n < 1 || n % sizeof(*events))
		return -1;
	for (i = 0; i < n / (long)sizeof(*events); i++)
		touch_event(s, &events[i]);
	return 1;
}

static int run_pattern(void)
{
	struct survey survey = {};
	long touch = -1, stop, last = 0, finish = 0;
	int current = 0, dirty = 1, shown = -1, flipped = 0;
	unsigned int i;
	int ok = 1;

	if (!allocate(&frames[0]) || !allocate(&frames[1]))
		return 0;
	if (!virtual_display)
		touch = find_touch();
	paint(&frames[0], &survey, touch >= 0, 50);
	if (!present(&frames[0], 1))
		goto fail;
	note(TAG "MODESET-PASS\n");
	/* Only a simpledrm device in the isolated virtual tree can take this path. */
	if (virtual_display) {
		for (i = 1; i <= 2; i++) {
			paint(&frames[i % 2], &survey, 0, 50-i);
			if (!present(&frames[i % 2], 0))
				goto fail;
		}
		note(TAG "VIRTUAL-KMS-PASS\n");
		return 1;
	}

	/* Bound the session even if the panel or input probe was slow. */
	stop = now_ms() + 50000;
	if (stop > 74000)
		stop = 74000;
	if (touch >= 0)
		note(TAG "GOODIX-READY\n");
	while (now_ms() < stop) {
		long now = now_ms();
		int remaining = (stop - now + 999) / 1000;
		int ret;

		if (finish && now >= finish)
			break;
		if (touch == -1 && now - last > 450) {
			touch = find_touch();
			if (touch >= 0) {
				note(TAG "GOODIX-READY\n");
				dirty = 1;
			}
		}
		if (remaining != shown || (dirty && now - last >= 80)) {
			current ^= 1;
			paint(&frames[current], &survey, touch >= 0, remaining);
			if (!present(&frames[current], 0))
				goto fail;
			if (!flipped) {
				note(TAG "PAGE-FLIP-PASS\n");
				flipped = 1;
			}
			if (!finish && survey.hits == ALL_TARGETS && survey.multi)
				finish = now + 3000;
			shown = remaining;
			last = now;
			dirty = 0;
		}
		if (touch < 0 || finish) {
			delay_ms(90);
			continue;
		}
		ret = readable(touch, 85);
		if (ret > 0)
			ret = collect(touch, &survey);
		if (ret < 0) {
			note(TAG "INPUT-READ-FAIL\n");
			goto fail;
		}
		dirty |= ret;
	}
	if (touch < 0)
		note(TAG "GOODIX-MISSING\n");
	if (survey.seen)
		note(TAG "CONTACT-PASS\n");
	if (survey.multi)
		note(TAG "MULTI-PASS\n");
	if (survey.hits == ALL_TARGETS)
		note(TAG "TARGETS-5-PASS\n");
	else {
		char summary[] = TAG "TARGETS-0\n";

		for (i = 0; i < 5; i++)
			summary[sizeof(summary)-3] += (survey.hits >> i) & 1;
		note(summary);
	}
	ok = flipped && survey.hits == ALL_TARGETS && survey.multi && touch >= 0;
	goto close;
fail:
	ok = 0;
close:
	if (touch >= 0)
		sys(__NR_close, touch, 0, 0, 0);
	return ok;
}

static int screen_test(void)
{
	struct drm_mode_crtc blank = {};
	long until = now_ms() + 12000;
	int ok;

	note(TAG "WAIT-KMS\n");
	while (!find_display()) {
		if (now_ms() >= until || now_ms() >= 25000) {
			note(TAG "NO-KMS\n");
			return 0;
		}
		delay_ms(250);
	}
	note(virtual_display ? TAG "VIRTUAL-OUTPUT\n" : TAG "DSI-READY\n");
	ok = run_pattern();
	blank.crtc_id = crtc;
	if (KMS(SETCRTC, &blank))
		ok = failed(TAG "BLANK-FAIL\n", 0);
	else
		note(TAG "BLANK-PASS\n");
	sys(__NR_close, drm, 0, 0, 0);
	return ok;
}
