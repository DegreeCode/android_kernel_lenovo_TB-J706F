/* SPDX-License-Identifier: GPL-2.0-only */
/* Fixed-mode DRM state only. Never map or fill the RAM framebuffer. */
#include <drm/drm.h>
#include <drm/drm_fourcc.h>

#define PTR(x) ((unsigned long)(x))
#define WIDTH 2560
#define HEIGHT 1600
#define MODE(op, ptr) sys(__NR_ioctl, fd, DRM_IOCTL_MODE_##op, PTR(ptr), 0)
#define STATUS DRM_IOR(DRM_COMMAND_BASE, __u32)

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

static int check_autorefresh(void)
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
	struct drm_mode_crtc set = {}, off = {};
	long fd;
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
	fb.handles[0] = dumb.handle;
	fb.pitches[0] = dumb.pitch;
	if (MODE(ADDFB2, &fb))
		goto out;
	note(TAG "KMS BUFFER-OK\n");
	set.crtc_id = off.crtc_id = crtc;
	set.fb_id = fb.fb_id;
	set.mode_valid = 1;
	set.set_connectors_ptr = PTR(&connector);
	set.count_connectors = 1;
	set.mode = mode;
	if (MODE(SETCRTC, &set))
		goto out;
	/* Status 1 requires both links to halt and firmware settings to be restored. */
	ok = !sys(__NR_ioctl, fd, STATUS, PTR(&result), 0) && result == 1;
	if (ok)
		note(TAG "KMS RESTORE-OK\n");
	/* Always release the DRM state, even after a rejected transition. */
	if (MODE(SETCRTC, &off) || sys(__NR_ioctl, fd, STATUS, PTR(&result), 0) ||
	    result != 2)
		ok = 0;
out:
	sys(__NR_close, fd, 0, 0, 0);
done:
	note(ok ? TAG "KMS USER-PASS\n" : TAG "KMS USER-FAIL\n");
	return ok;
}
