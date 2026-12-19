// SPDX-License-Identifier: GPL-2.0-only
/* A self-contained FunctionFS bulk loop in a QEMU guest with a single dummy HCD. */
#include <asm/errno.h>
#include <linux/signal.h>
#include <linux/time_types.h>
#include <linux/usb/cdc.h>
#include <linux/usb/functionfs.h>
#include <linux/usbdevice_fs.h>
#include "vm-common.h"

#define GADGET "/config/usb_gadget/test"
#define CFG GADGET "/configs/c.1"
#define FN GADGET "/functions/"
#define TEST_BYTES 16384
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#ifdef TEST_SS
#define BUS "002"
#define SPEED "super"
#define FLAGS "is_super_speed=1"
#define EXPECT_SPEED USB_SPEED_SUPER
#define PACKET_SIZE 1024
#else
#define BUS "001"
#define SPEED "high"
#define FLAGS "is_super_speed=0"
#define EXPECT_SPEED USB_SPEED_HIGH
#define PACKET_SIZE 512
#endif

static void require(const char *label, long rc, long want)
{
	if (rc != want)
		check(label, rc < 0 ? rc : -EIO);
}

static void close_fd(long fd)
{
	require("close", call(close, fd, 0, 0, 0, 0), 0);
}

static void pause_ms(void)
{
	const struct __kernel_timespec tick = { .tv_nsec = 10000000 };

	call(nanosleep, &tick, 0, 0, 0, 0);
}

static void folder(const char *path)
{
	check(path, call(mkdirat, AT_FDCWD, path, 0700, 0, 0));
}

static void attr(const char *path, const char *data)
{
	long n = 0;
	long fd = open_file(path, O_WRONLY);

	while (data[n])
		n++;
	require(path, call(write, fd, data, n, 0, 0), n);
	close_fd(fd);
}

static void descriptors(long fd, int imaging)
{
	struct {
		__u32 magic, length, flags, counts[3];
		__u8 data[160];
	} blob = {
		.magic = FUNCTIONFS_DESCRIPTORS_MAGIC_V2,
		.flags = FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
			 FUNCTIONFS_HAS_SS_DESC,
	};
	const __u8 strings[] = {
		FUNCTIONFS_STRINGS_MAGIC, 0, 0, 0, 26, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0,
		9, 4, 'F', 'i', 'x', 't', 'u', 'r', 'e', 0,
	};
	__u8 *p = blob.data;
	int n = imaging ? 3 : 2;

	for (int speed = 0; speed < 3; speed++) {
		int packet = speed == 0 ? 64 : speed == 1 ? 512 : 1024;
		struct usb_interface_descriptor iface = {
			.bLength = USB_DT_INTERFACE_SIZE,
			.bDescriptorType = USB_DT_INTERFACE,
			.bNumEndpoints = n,
			.bInterfaceClass = imaging ? 6 : 0xff,
			.bInterfaceSubClass = imaging ? 1 : 0x42,
			.bInterfaceProtocol = 1,
			.iInterface = 1,
		};

		blob.counts[speed] = 1 + n * (speed == 2 ? 2 : 1);
		__builtin_memcpy(p, &iface, sizeof(iface));
		p += sizeof(iface);
		for (int ep = 0; ep < n; ep++) {
			struct usb_endpoint_descriptor_no_audio desc = {
				.bLength = USB_DT_ENDPOINT_SIZE,
				.bDescriptorType = USB_DT_ENDPOINT,
				.bEndpointAddress = (ep ? USB_DIR_IN : 0) | (ep + 1),
				.bmAttributes = ep < 2 ? USB_ENDPOINT_XFER_BULK :
							USB_ENDPOINT_XFER_INT,
				.wMaxPacketSize = ep < 2 ? packet : 16,
				.bInterval = ep < 2 ? 0 : 6,
			};
			const struct usb_ss_ep_comp_descriptor extra = {
				.bLength = USB_DT_SS_EP_COMP_SIZE,
				.bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
				.wBytesPerInterval = ep < 2 ? 0 : 16,
			};

			__builtin_memcpy(p, &desc, sizeof(desc));
			p += sizeof(desc);
			if (speed == 2) {
				__builtin_memcpy(p, &extra, sizeof(extra));
				p += sizeof(extra);
			}
		}
	}
	blob.length = (size_t)(p - (__u8 *)&blob);
	require("descriptors", call(write, fd, &blob, blob.length, 0, 0), blob.length);
	require("strings", call(write, fd, &strings, sizeof(strings), 0, 0), sizeof(strings));
}

static void wait_for_enable(long fd)
{
	struct usb_functionfs_event events[8];

	for (int i = 0; i < 500; i++) {
		long n = call(read, fd, events, sizeof(events), 0, 0);

		if (n < 0 && n != -EAGAIN)
			check("ep0", n);
		for (int j = 0; j < n / (long)sizeof(events[0]); j++)
			if (events[j].type == FUNCTIONFS_ENABLE)
				return;
		pause_ms();
	}
	check("wait for USB configuration", -ETIMEDOUT);
}

static long open_host(void)
{
	char path[] = "/dev/bus/usb/" BUS "/002";

	/* devtmpfs has no real devices in this VM. Device 1 is the root hub. */
	for (int attempt = 0; attempt < 100; attempt++) {
		for (int id = 2; id <= 9; id++) {
			long fd;

			path[sizeof(path) - 2] = '0' + id;
			fd = call(openat, AT_FDCWD, path, O_RDWR, 0, 0);
			if (fd >= 0) {
				unsigned int index = 0;

				require("negotiated link speed", call(ioctl, fd, USBDEVFS_GET_SPEED,
								     0, 0, 0), EXPECT_SPEED);
				check("claim virtual interface",
				      call(ioctl, fd, USBDEVFS_CLAIMINTERFACE, &index, 0, 0));
				return fd;
			}
			if (fd != -ENOENT && fd != -ENODEV)
				check("usbfs open", fd);
		}
		pause_ms();
	}
	check("no loopback device", -ENODEV);
	return -1;
}

static int address(long fd, int direction)
{
	struct usb_endpoint_descriptor desc = {};
	long rc = call(ioctl, fd, FUNCTIONFS_ENDPOINT_DESC, &desc, 0, 0);

	check("endpoint descriptor", rc);
	require("endpoint direction", desc.bEndpointAddress & USB_DIR_IN, direction);
	require("bulk packet size", desc.wMaxPacketSize, PACKET_SIZE);
	return desc.bEndpointAddress;
}

static void roundtrip(long host, long out, long in, int id)
{
	static const unsigned int lengths[] = {1, 63, 512, 1024, 4093, TEST_BYTES};
	static unsigned char buf[TEST_BYTES];
	int ep_out = address(out, 0), ep_in = address(in, USB_DIR_IN);
	long pid = check("start device echo", call(clone, SIGCHLD, 0, 0, 0, 0));
	int status = -1;

	for (unsigned int i = 0; i < ARRAY_SIZE(lengths); i++) {
		unsigned int n = lengths[i];
		struct usbdevfs_bulktransfer xfer = {
			.ep = ep_out, .len = n, .timeout = 5000, .data = buf,
		};

		if (!pid) {
			require("gadget read", call(read, out, buf, n, 0, 0), n);
			require("gadget write", call(write, in, buf, n, 0, 0), n);
			continue;
		}
		for (unsigned int j = 0; j < n; j++)
			buf[j] = (j * 73 + i + 37 * id) & 0xff;
		require("bulk OUT", call(ioctl, host, USBDEVFS_BULK, &xfer, 0, 0), n);
		for (unsigned int j = 0; j < n; j++)
			buf[j] ^= 0xff;
		xfer.ep = ep_in;
		require("bulk IN", call(ioctl, host, USBDEVFS_BULK, &xfer, 0, 0), n);
		for (unsigned int j = 0; j < n; j++)
			if (buf[j] != ((j * 73 + i + 37 * id) & 0xff))
				check("echo mismatch", -EIO);
	}
	if (!pid) {
		call(exit, 0, 0, 0, 0, 0);
		for (;;)
			__asm__ volatile("wfe");
	}
	require("wait for echo", call(wait4, pid, &status, 0, 0, 0), pid);
	require("device echo", status, 0);
}

static long control(long host, int direction, int request, void *buf, int size)
{
	struct usbdevfs_ctrltransfer transfer = {
		.bRequestType = direction | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
		.bRequest = request,
		.wLength = size,
		.timeout = 5000,
		.data = buf,
	};

	return call(ioctl, host, USBDEVFS_CONTROL, &transfer, 0, 0);
}

/* RNDIS initialization and MTU query. Never enable a packet filter or send network data. */
static void rndis(long host)
{
	__u32 init[6] = { 2, sizeof(init), 1, 1, 0, 16384 };
	__u32 query[7] = { 4, sizeof(query), 2, 0x00010106, 0, 0, 0 };
	__u32 halt[3] = { 3, sizeof(halt), 3 };
	__u32 reply[256];

	require("RNDIS init", control(host, USB_DIR_OUT, USB_CDC_SEND_ENCAPSULATED_COMMAND,
				       init, sizeof(init)), sizeof(init));
	require("RNDIS complete", control(host, USB_DIR_IN, USB_CDC_GET_ENCAPSULATED_RESPONSE,
					   reply, sizeof(reply)), 52);
	if (reply[0] != 0x80000002 || reply[1] != 52 || reply[2] != 1 || reply[3] ||
	    reply[4] != 1 || reply[9] < 1500)
		check("invalid RNDIS completion", -EBADMSG);
	require("RNDIS query", control(host, USB_DIR_OUT, USB_CDC_SEND_ENCAPSULATED_COMMAND,
					query, sizeof(query)), sizeof(query));
	require("RNDIS reply", control(host, USB_DIR_IN, USB_CDC_GET_ENCAPSULATED_RESPONSE,
					reply, sizeof(reply)), 28);
	if (reply[0] != 0x80000004 || reply[1] != 28 || reply[2] != 2 || reply[3] ||
	    reply[4] != 4 || reply[5] != 16 || reply[6] != 1500)
		check("incorrect RNDIS frame size", -EBADMSG);
	require("RNDIS halt", control(host, USB_DIR_OUT, USB_CDC_SEND_ENCAPSULATED_COMMAND,
				       halt, sizeof(halt)), sizeof(halt));
	write_str("J706F USB RNDIS init, frame size and halt\n");
}

static void ncm(long host)
{
	struct usb_cdc_ncm_ntb_parameters p;

	require("NCM parameters", control(host, USB_DIR_IN, USB_CDC_GET_NTB_PARAMETERS, &p,
					  sizeof(p)), sizeof(p));
	if (p.wLength != sizeof(p) || !(p.bmNtbFormatsSupported & 1) ||
	    p.dwNtbInMaxSize < 2048 || p.dwNtbOutMaxSize < 2048)
		check("invalid NCM parameters", -EBADMSG);
	write_str("J706F USB NCM transfer parameters\n");
}

static void transfer(const char *name, const char *function, int id)
{
	long ep0, out, in, host, other = -1;

	folder(FN "ffs.adb");
	check("adb FunctionFS", call(mount, "adb", "/ffs", "functionfs", 0, 0));
	ep0 = open_file("/ffs/ep0", O_RDWR | O_NONBLOCK);
	descriptors(ep0, 0);
	out = open_file("/ffs/ep1", O_RDONLY);
	in = open_file("/ffs/ep2", O_WRONLY);
	if (id) {
		folder(function);
		if (id <= 2) {
			check("image FunctionFS",
			      call(mount, name, "/imaging", "functionfs", 0, 0));
			other = open_file("/imaging/ep0", O_RDWR | O_NONBLOCK);
			descriptors(other, 1);
		}
		check("link first function", call(symlinkat, function, AT_FDCWD, CFG "/f", 0, 0));
	}
	check("link adb", call(symlinkat, FN "ffs.adb", AT_FDCWD, CFG "/a", 0, 0));
	attr(GADGET "/UDC", "dummy_udc.0");
	wait_for_enable(ep0);
	if (other >= 0)
		wait_for_enable(other);
	host = open_host();
	if (id) {
		unsigned int index = id <= 2 ? 1 : 2;

		check("claim adb", call(ioctl, host, USBDEVFS_CLAIMINTERFACE, &index, 0, 0));
	}
	if (other >= 0) {
		long image_out = open_file("/imaging/ep1", O_RDONLY);
		long image_in = open_file("/imaging/ep2", O_WRONLY);

		roundtrip(host, image_out, image_in, id);
		close_fd(image_in);
		close_fd(image_out);
		write_str(id == 1 ? "J706F USB mtp bulk echo x6\n" :
				    "J706F USB ptp bulk echo x6\n");
	} else if (id == 3) {
		rndis(host);
	} else if (id == 4) {
		ncm(host);
	}
	roundtrip(host, out, in, id + 5);
	close_fd(host);
	attr(GADGET "/UDC", "\n");
	close_fd(in);
	close_fd(out);
	close_fd(ep0);
	check("unlink adb", call(unlinkat, AT_FDCWD, CFG "/a", 0, 0, 0));
	check("unmount adb", call(umount2, "/ffs", 0, 0, 0, 0));
	check("drop adb", call(unlinkat, AT_FDCWD, FN "ffs.adb", AT_REMOVEDIR, 0, 0));
	if (id) {
		check("unlink function", call(unlinkat, AT_FDCWD, CFG "/f", 0, 0, 0));
		if (other >= 0) {
			close_fd(other);
			check("unmount image", call(umount2, "/imaging", 0, 0, 0, 0));
		}
		check("drop function", call(unlinkat, AT_FDCWD, function, AT_REMOVEDIR, 0, 0));
	}
	pause_ms();
	write_str("J706F USB adb bulk echo x6\n");
}

void _start(void)
{
	long fd;

	mount_fs("sysfs", "/sys");
	mount_fs("devtmpfs", "/dev");
	mount_fs("configfs", "/config");
	fd = open_file("/test.ko", O_RDONLY);
	check("virtual controller", call(finit_module, fd, FLAGS, 0, 0, 0));
	close_fd(fd);
	folder(GADGET);
	attr(GADGET "/idVendor", "0x1d6b");
	attr(GADGET "/idProduct", "0x0105");
	attr(GADGET "/max_speed", SPEED "-speed");
	folder(CFG);
	transfer("adb", FN "ffs.adb", 0);
	transfer("mtp", FN "ffs.mtp", 1);
	transfer("ptp", FN "ffs.ptp", 2);
	transfer("rndis", FN "rndis.usb0", 3);
	transfer("ncm", FN "ncm.usb0", 4);
	check("drop configuration", call(unlinkat, AT_FDCWD, CFG, AT_REMOVEDIR, 0, 0));
	check("drop gadget", call(unlinkat, AT_FDCWD, GADGET, AT_REMOVEDIR, 0, 0));
	check("unload dummy HCD", call(delete_module, "dummy_hcd", O_NONBLOCK, 0, 0, 0));
	write_str("J706F USB PASS " SPEED "\n");
	finish();
}
