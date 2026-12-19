// SPDX-License-Identifier: GPL-2.0-only
/* PID 1 in a virtual machine with a reserved, RAM-only scanout. */
#include <asm/errno.h>
#include <linux/mman.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <linux/poll.h>
#include <linux/sync_file.h>
#include <linux/time_types.h>
#include "vm-common.h"

#define WIDTH	2560
#define HEIGHT	1600
#define STRIDE	(WIDTH * 4)
#define LENGTH	(STRIDE * HEIGHT)
#define PTR(p)	((unsigned long)(p))
#define COUNT(x) (sizeof(x) / sizeof((x)[0]))
#define KMS(cmd, p) call(ioctl, drm, DRM_IOCTL_MODE_##cmd, p, 0, 0)

static long drm;
static int acquire_fd = -1;
static __u32 connector, crtc, plane, mode_blob;
static __u32 object[3], count[3], props[32];
static __u64 values[32];
static unsigned int used;

void *memset(void *dst, int c, size_t n)
{
	unsigned char *d = dst;

	while (n--)
		*d++ = c;
	return dst;
}

static int same(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static void discover(void)
{
	struct drm_mode_modeinfo mode = {};
	struct drm_mode_card_res res = {
		.crtc_id_ptr = PTR(&crtc),
		.connector_id_ptr = PTR(&connector),
		.count_crtcs = 1,
		.count_connectors = 1,
	};
	struct drm_mode_get_plane_res planes = { .count_planes = 1, .plane_id_ptr = PTR(&plane) };
	struct drm_mode_get_connector conn = {};
	struct drm_mode_create_blob blob = { .data = PTR(&mode), .length = sizeof(mode) };
	struct drm_set_client_cap caps = { .capability = DRM_CLIENT_CAP_ATOMIC, .value = 1 };
	char name[32] = {};
	struct drm_version version = { .name = name, .name_len = sizeof(name)-1 };

	drm = open_file("/dev/dri/card0", O_RDWR);
	check("KMS version", call(ioctl, drm, DRM_IOCTL_VERSION, &version, 0, 0));
	if (!same(name, "simpledrm"))
		check("expected simpledrm", -ENODEV);
	check("atomic capability", call(ioctl, drm, DRM_IOCTL_SET_CLIENT_CAP, &caps, 0, 0));
	check("mode resources", KMS(GETRESOURCES, &res));
	if (res.count_crtcs != 1 || res.count_connectors != 1 || !crtc || !connector)
		check("one output", -ENODEV);
	conn.connector_id = connector;
	check("connector", KMS(GETCONNECTOR, &conn));
	if (conn.count_modes != 1 || conn.connection != 1)
		check("fixed panel connection", -ENODEV);
	conn.modes_ptr = PTR(&mode);
	conn.count_encoders = 0;
	conn.count_props = 0;
	check("connector mode", KMS(GETCONNECTOR, &conn));
	if (conn.count_modes != 1 || mode.hdisplay != WIDTH || mode.vdisplay != HEIGHT)
		check("2560x1600 fixed mode", -EINVAL);
	check("primary plane", KMS(GETPLANERESOURCES, &planes));
	if (planes.count_planes != 1 || !plane)
		check("one plane", -ENODEV);
	check("mode blob", KMS(CREATEPROPBLOB, &blob));
	mode_blob = blob.blob_id;
	object[0] = connector;
	object[1] = crtc;
	object[2] = plane;
}

static void prop(unsigned int target, const char *name, __u64 value)
{
	static const __u32 types[] = {
		DRM_MODE_OBJECT_CONNECTOR, DRM_MODE_OBJECT_CRTC, DRM_MODE_OBJECT_PLANE,
	};
	__u32 ids[64];
	__u64 vals[64];
	struct drm_mode_obj_get_properties p = {
		.obj_id = object[target],
		.obj_type = types[target],
		.count_props = COUNT(ids),
		.props_ptr = PTR(ids),
		.prop_values_ptr = PTR(vals),
	};
	unsigned int i;
	long ret;

	ret = KMS(OBJ_GETPROPERTIES, &p);
	if (ret || p.count_props > COUNT(ids) || used >= COUNT(props))
		check("KMS object properties", ret ?: -EOVERFLOW);
	for (i = 0; i < p.count_props; i++) {
		struct drm_mode_get_property r = { .prop_id = ids[i] };

		ret = KMS(GETPROPERTY, &r);
		if (ret)
			check("KMS property", ret);
		if (same(r.name, name)) {
			props[used] = ids[i];
			values[used++] = value;
			count[target]++;
			return;
		}
	}
	check(name, -ENODEV);
}

static long set_frame(__u32 fb, int *fence, int width, int test)
{
	struct drm_mode_atomic mode = {
		.flags = DRM_MODE_ATOMIC_ALLOW_MODESET,
		.count_objs = 3,
		.objs_ptr = PTR(object),
		.count_props_ptr = PTR(count),
		.props_ptr = PTR(props),
		.prop_values_ptr = PTR(values),
	};

	used = 0;
	memset(count, 0, sizeof(count));
	if (test)
		mode.flags |= DRM_MODE_ATOMIC_TEST_ONLY;
	prop(0, "CRTC_ID", crtc);
	prop(1, "MODE_ID", mode_blob);
	prop(1, "ACTIVE", 1);
	if (fence)
		prop(1, "OUT_FENCE_PTR", PTR(fence));
	if (acquire_fd >= 0)
		prop(2, "IN_FENCE_FD", acquire_fd);
	prop(2, "FB_ID", fb);
	prop(2, "CRTC_ID", crtc);
	prop(2, "SRC_X", 0);
	prop(2, "SRC_Y", 0);
	prop(2, "SRC_W", width << 16);
	prop(2, "SRC_H", HEIGHT << 16);
	prop(2, "CRTC_X", 0);
	prop(2, "CRTC_Y", 0);
	prop(2, "CRTC_W", WIDTH);
	prop(2, "CRTC_H", HEIGHT);
	return KMS(ATOMIC, &mode);
}

static __u32 framebuffer(unsigned int n)
{
	struct drm_mode_create_dumb buffer = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_fb_cmd2 fb = { .width = WIDTH, .height = HEIGHT,
				      .pixel_format = DRM_FORMAT_XRGB8888 };
	struct drm_mode_map_dumb map = {};
	struct dma_buf_sync access = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
	struct dma_heap_allocation_data alloc = { .len = LENGTH, .fd_flags = O_RDWR | O_CLOEXEC };
	struct drm_prime_handle prime = {};
	struct dma_buf_export_sync_file acquire = { .flags = DMA_BUF_SYNC_READ };
	long fd = drm;
	__u32 *pixels;
	unsigned int y, x;
	long addr;

	if (n == 1) {
		check("allocate buffer", KMS(CREATE_DUMB, &buffer));
		if (buffer.size < LENGTH || buffer.pitch != STRIDE)
			check("buffer layout", -EINVAL);
		map.handle = buffer.handle;
		check("map offset", KMS(MAP_DUMB, &map));
	} else {
		long heap = open_file("/dev/dma_heap/system", O_RDWR);

		check("DMA allocation", call(ioctl, heap, DMA_HEAP_IOCTL_ALLOC, &alloc, 0, 0));
		call(close, heap, 0, 0, 0, 0);
		fd = alloc.fd;
		prime.fd = fd;
		check("PRIME import", call(ioctl, drm, DRM_IOCTL_PRIME_FD_TO_HANDLE,
					   &prime, 0, 0));
		buffer.handle = prime.handle;
		buffer.pitch = STRIDE;
		buffer.size = LENGTH;
		check("DMA start", call(ioctl, fd, DMA_BUF_IOCTL_SYNC, &access, 0, 0));
	}
	addr = syscall6(__NR_mmap, 0, buffer.size, PROT_READ | PROT_WRITE, MAP_SHARED,
			fd, map.offset);
	check("map buffer", addr);
	pixels = (__u32 *)addr;
	for (y = 0; y < HEIGHT; y++) {
		for (x = 0; x < WIDTH; x++) {
			unsigned int i = x / (WIDTH / 8);
			__u32 red = (y / 8 + i * 23 + n * 17) & 255;
			__u32 green = (y + n) & 255;
			__u32 blue = (i * 37 + n * 53) & 255;

			pixels[y * WIDTH + x] = 0xff000000U | red << 16 | green << 8 | blue;
		}
	}
	check("unmap buffer", call(munmap, pixels, buffer.size, 0, 0, 0));
	if (n == 2) {
		access.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
		check("DMA finish", call(ioctl, fd, DMA_BUF_IOCTL_SYNC, &access, 0, 0));
		check("buffer acquire fence", call(ioctl, fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE,
						   &acquire, 0, 0));
		acquire_fd = acquire.fd;
		check("release shared fd", call(close, fd, 0, 0, 0, 0));
	}
	fb.handles[0] = buffer.handle;
	fb.pitches[0] = buffer.pitch;
	check("add framebuffer", KMS(ADDFB2, &fb));
	return fb.fb_id;
}

static void present(__u32 fb, int first)
{
	struct __kernel_timespec timeout = { .tv_sec = 3 };
	struct sync_file_info sync = {};
	struct pollfd pfd = { .events = POLLIN };
	char reply[8] = {};
	long ret;

	if (!first && acquire_fd < 0)
		check("missing acquire fence", -EINVAL);
	pfd.fd = -1;
	check("commit frame", set_frame(fb, &pfd.fd, WIDTH, 0));
	if (pfd.fd < 0 || call(ppoll, &pfd, 1, &timeout, 0, 0) != 1 || !(pfd.revents & POLLIN))
		check("display completion fence", -ETIMEDOUT);
	if (call(ioctl, pfd.fd, SYNC_IOC_FILE_INFO, &sync, 0, 0) ||
	    sync.status != 1 || !sync.num_fences)
		check("display fence status", -EIO);
	call(close, pfd.fd, 0, 0, 0, 0);
	if (acquire_fd >= 0) {
		check("close acquire fence", call(close, acquire_fd, 0, 0, 0, 0));
		acquire_fd = -1;
	}
	write_str(first ? "J706F FRAME 1\n" : "J706F FRAME 2\n");
	ret = call(read, 0, reply, sizeof(reply), 0, 0);
	if (ret <= 0 || reply[0] != 'y')
		check("host scanout check", -EIO);
}

void _start(void)
{
	__u32 a, b;

	mount_fs("devtmpfs", "/dev");
	mount_fs("sysfs", "/sys");
	discover();
	a = framebuffer(1);
	check("atomic layout", set_frame(a, NULL, WIDTH, 1));
	if (set_frame(a, NULL, WIDTH + 1, 1) >= 0)
		check("oversize source accepted", -EINVAL);
	present(a, 1);
	b = framebuffer(2);
	present(b, 0);
	present(a, 1);
	check("release old framebuffer", KMS(RMFB, &b));
	check("close DRM", call(close, drm, 0, 0, 0, 0));
	write_str("J706F KMS PASS PRIME import, acquire and present fences\n");
	finish();
}
