// SPDX-License-Identifier: GPL-2.0-only
/* Virtual V4L2 memory-to-memory pipeline. No sensors, radio or attached disks. */
#include <asm/errno.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/mman.h>
#include <linux/videodev2.h>
#include "vm-common.h"

#define WIDTH 640
#define HEIGHT 480
#define BYTES (WIDTH * HEIGHT * 3)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static const char *const codecs[] = { "venus_core", "venus_dec", "venus_enc" };
static const char *const files[] = { "/venus-core.ko", "/venus-dec.ko", "/venus-enc.ko" };

static long video;
static int multi;

struct endpoint {
	unsigned int type;
	long fd;
	unsigned char *memory;
};

void *memset(void *dst, int value, size_t len)
{
	unsigned char *d = dst;

	while (len--)
		*d++ = value;
	return dst;
}

static void expect(const char *what, int ok)
{
	if (!ok)
		check(what, -EIO);
}

static void request(unsigned int nr, void *data)
{
	long ret = call(ioctl, video, nr, data, 0, 0);

	if (ret != 0)
		check("V4L2 ioctl", ret < 0 ? ret : -EINVAL);
}

static void open_endpoint(struct endpoint *e, unsigned int type)
{
	struct v4l2_format fmt = { .type = type };
	struct v4l2_requestbuffers req = { .type = type, .memory = V4L2_MEMORY_DMABUF, .count = 2 };
	struct dma_heap_allocation_data alloc = { .len = BYTES, .fd_flags = O_RDWR | O_CLOEXEC };
	long heap, map;

	e->type = type;
	if (multi) {
		fmt.fmt.pix_mp.width = WIDTH;
		fmt.fmt.pix_mp.height = HEIGHT;
		fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_RGB24;
		fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
		fmt.fmt.pix_mp.num_planes = 1;
	} else {
		fmt.fmt.pix.width = WIDTH;
		fmt.fmt.pix.height = HEIGHT;
		fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB24;
		fmt.fmt.pix.field = V4L2_FIELD_NONE;
	}

	check("RGB24 format", call(ioctl, video, VIDIOC_S_FMT, &fmt, 0, 0));
	if (multi)
		expect("multi-planar format", fmt.fmt.pix_mp.width == WIDTH &&
		       fmt.fmt.pix_mp.height == HEIGHT && fmt.fmt.pix_mp.num_planes == 1 &&
		       fmt.fmt.pix_mp.pixelformat == V4L2_PIX_FMT_RGB24 &&
		       fmt.fmt.pix_mp.plane_fmt[0].sizeimage == BYTES);
	else
		expect("single-planar format", fmt.fmt.pix.width == WIDTH &&
		       fmt.fmt.pix.height == HEIGHT && fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_RGB24 &&
		       fmt.fmt.pix.sizeimage == BYTES);

	check("request DMA slots", call(ioctl, video, VIDIOC_REQBUFS, &req, 0, 0));
	expect("DMA transport", req.count >= 2 && (req.capabilities & V4L2_BUF_CAP_SUPPORTS_DMABUF));
	heap = open_file("/dev/dma_heap/system", O_RDWR);
	check("allocate frame", call(ioctl, heap, DMA_HEAP_IOCTL_ALLOC, &alloc, 0, 0));
	call(close, heap, 0, 0, 0, 0);
	e->fd = alloc.fd;
	map = syscall6(__NR_mmap, 0, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, e->fd, 0);
	check("map frame", map);
	e->memory = (unsigned char *)map;
}

static void close_endpoint(struct endpoint *e)
{
	struct v4l2_requestbuffers req = { .type = e->type, .memory = V4L2_MEMORY_DMABUF };

	request(VIDIOC_STREAMOFF, &e->type);
	request(VIDIOC_REQBUFS, &req);
	check("unmap frame", call(munmap, e->memory, BYTES, 0, 0, 0));
	check("close frame", call(close, e->fd, 0, 0, 0, 0));
}

static void sync_buffer(struct endpoint *e, unsigned int flags)
{
	struct dma_buf_sync op = { .flags = flags };
	long rc = call(ioctl, e->fd, DMA_BUF_IOCTL_SYNC, &op, 0, 0);

	if (rc)
		check("DMA CPU access", rc);
}

static void queue(struct endpoint *e, int output, unsigned int n, int submit)
{
	struct v4l2_buffer b = { .type = e->type, .memory = V4L2_MEMORY_DMABUF };
	struct v4l2_plane plane = {};

	if (multi) {
		b.m.planes = &plane;
		b.length = 1;
		plane.length = BYTES;
		plane.m.fd = e->fd;
		if (output)
			plane.bytesused = BYTES;
	} else {
		b.length = BYTES;
		b.m.fd = e->fd;
		if (output)
			b.bytesused = BYTES;
	}
	if (submit) {
		b.field = V4L2_FIELD_NONE;
		b.index = n & 1;
		if (output) {
			b.timestamp.tv_sec = 41;
			b.timestamp.tv_usec = n * 5000;
		}
		request(VIDIOC_QBUF, &b);
	} else {
		request(VIDIOC_DQBUF, &b);
		expect("frame order", b.index == (n & 1) && b.sequence == n &&
		       !(b.flags & V4L2_BUF_FLAG_ERROR));
		expect("frame length", (multi ? plane.bytesused : b.bytesused) == BYTES);
		expect("timestamp", b.timestamp.tv_sec == 41 && b.timestamp.tv_usec == n * 5000);
	}
}

static unsigned char channel(unsigned int x, unsigned int y, unsigned int n, unsigned int z)
{
	return (x * (5 + z) + y * (11 - z) + n * 37 + z * 17) & 255;
}

static void frame(struct endpoint *src, struct endpoint *dst, unsigned int n)
{
	struct v4l2_control h = { .id = V4L2_CID_HFLIP, .value = !!(n & 1) };
	struct v4l2_control v = { .id = V4L2_CID_VFLIP, .value = !!(n & 2) };
	unsigned int x, y, z, addr = 0;

	request(VIDIOC_S_CTRL, &h);
	request(VIDIOC_S_CTRL, &v);
	sync_buffer(src, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
	for (y = 0; y < HEIGHT; y++)
		for (x = 0; x < WIDTH; x++)
			for (z = 0; z < 3; z++)
				src->memory[addr++] = channel(x, y, n, z);
	sync_buffer(src, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
	queue(dst, 0, n, 1);
	queue(src, 1, n, 1);
	if (!n) {
		check("start capture", call(ioctl, video, VIDIOC_STREAMON, &dst->type, 0, 0));
		check("start output", call(ioctl, video, VIDIOC_STREAMON, &src->type, 0, 0));
	}
	queue(dst, 0, n, 0);
	queue(src, 1, n, 0);

	sync_buffer(dst, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
	addr = 0;
	for (y = 0; y < HEIGHT; y++)
		for (x = 0; x < WIDTH; x++)
			for (z = 0; z < 3; z++)
				if (dst->memory[addr++] !=
				    channel(h.value ? WIDTH - x - 1 : x,
					    v.value ? HEIGHT - y - 1 : y, n, z))
					check("frame mismatch", -EBADMSG);
	sync_buffer(dst, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
}

static void load_module(const char *path, const char *options)
{
	long fd = open_file(path, O_RDONLY);

	check("load signed video module", call(finit_module, fd, options, 0, 0, 0));
	call(close, fd, 0, 0, 0, 0);
}

static void run(void)
{
	struct v4l2_capability cap = {};
	struct endpoint src, dst;
	unsigned int i, type;

	load_module("/vim2m.ko", multi ? "multiplanar=2 default_transtime=2" :
				      "multiplanar=1 default_transtime=2");
	video = open_file("/dev/video0", O_RDWR);
	check("query V4L2", call(ioctl, video, VIDIOC_QUERYCAP, &cap, 0, 0));
	type = multi ? V4L2_CAP_VIDEO_M2M_MPLANE : V4L2_CAP_VIDEO_M2M;
	expect("virtual mem2mem only", cap.driver[0] == 'v' && cap.driver[1] == 'i' &&
	       cap.driver[2] == 'm' && cap.driver[3] == '2' && cap.driver[4] == 'm' &&
	       (cap.device_caps & (type | V4L2_CAP_STREAMING)) == (type | V4L2_CAP_STREAMING));
	open_endpoint(&src, multi ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE : V4L2_BUF_TYPE_VIDEO_OUTPUT);
	open_endpoint(&dst, multi ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE);
	for (i = 0; i < 8; i++)
		frame(&src, &dst, i);
	close_endpoint(&src);
	close_endpoint(&dst);
	check("release video", call(close, video, 0, 0, 0, 0));
	check("unload vim2m", call(delete_module, "vim2m", O_NONBLOCK, 0, 0, 0));
}

void _start(void)
{
	int i;
	long rc;

	mount_fs("devtmpfs", "/dev");
	mount_fs("sysfs", "/sys");
	for (i = 0; i < COUNT(files); i++)
		load_module(files[i], "");
	rc = call(openat, AT_FDCWD, "/dev/video0", O_RDWR, 0, 0);
	expect("no physical VPU", rc == -ENOENT);
	for (multi = 0; multi < 2; multi++)
		run();
	for (i = COUNT(codecs); i; i--)
		check(codecs[i - 1], call(delete_module, codecs[i - 1], O_NONBLOCK, 0, 0, 0));
	write_str("J706F VIDEO PASS 16 RGB24 DMA frames, both queue APIs and 4 orientations\n");
	finish();
}
