// SPDX-License-Identifier: GPL-2.0-only
/* Run in QEMU with no NIC or radio. Exercise the control sockets only. */
#include <asm/errno.h>
#include <linux/genetlink.h>
#include <linux/fs.h>
#include <linux/nl80211.h>
#include <linux/poll.h>
#include <linux/time_types.h>
#include "vm-common.h"

#define AF_NETLINK	16
#define AF_BLUETOOTH	31
#define SOCK_RAW	3
#define HCI_DEV_NONE	0xffff
#define HCI_CONTROL	3
#define MGMT_READ_VERSION	1
#define MGMT_READ_INDEX_LIST	3
#define MGMT_CMD_COMPLETE	1

static const char *const modules[] = {
#include "wireless-modules.h"
};

static void expect(const char *label, int condition)
{
	check(label, condition ? 0 : -EINVAL);
}

static long receive(long fd, void *buf, size_t len)
{
	struct __kernel_timespec timeout = { .tv_sec = 5 };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	long ret;

	ret = call(ppoll, &pfd, 1, &timeout, 0, 0);
	if (ret != 1 || !(pfd.revents & POLLIN))
		check("wireless control timeout", -ETIMEDOUT);
	ret = call(read, fd, buf, len, 0, 0);
	if (ret <= 0)
		check("wireless control read", ret ? ret : -EIO);
	return ret;
}

static void mgmt(long fd, unsigned short opcode)
{
	const unsigned short cmd[] = { opcode, HCI_DEV_NONE, 0 };
	unsigned char resp[64];
	long len;

	expect("send management query", call(write, fd, cmd, sizeof(cmd), 0, 0) == sizeof(cmd));
	len = receive(fd, resp, sizeof(resp));
	expect("Bluetooth command complete", len >= 9 && resp[0] == MGMT_CMD_COMPLETE &&
	       !resp[1] && resp[2] == 0xff && resp[3] == 0xff && resp[4] == len - 6 &&
	       !resp[5] && resp[6] == opcode && !resp[7] && !resp[8]);
	if (opcode == MGMT_READ_VERSION)
		expect("Bluetooth management v1", len == 12 && resp[9] == 1);
	else
		expect("no Bluetooth controller", len == 11 && !resp[9] && !resp[10]);
}

static void bluetooth(void)
{
	const unsigned short addr[] = { AF_BLUETOOTH, HCI_DEV_NONE, HCI_CONTROL };
	long fd;

	fd = check("HCI socket", call(socket, AF_BLUETOOTH, SOCK_RAW, 1, 0, 0));
	check("HCI control", call(bind, fd, addr, sizeof(addr), 0, 0));
	mgmt(fd, MGMT_READ_VERSION);
	mgmt(fd, MGMT_READ_INDEX_LIST);
	call(close, fd, 0, 0, 0, 0);
}

struct request {
	struct nlmsghdr header;
	struct genlmsghdr genl;
	struct nlattr attr;
	char value[8];
};

static struct nlmsghdr *exchange(long fd, const struct request *req)
{
	_Alignas(8) static unsigned char response[16384];
	struct nlmsghdr *hdr = (void *)response;
	long n;

	n = call(write, fd, req, req->header.nlmsg_len, 0, 0);
	expect("generic netlink request", n == req->header.nlmsg_len);
	n = receive(fd, response, sizeof(response));
	expect("generic netlink response", n >= (long)sizeof(*hdr) && hdr->nlmsg_len == n &&
	       hdr->nlmsg_seq == req->header.nlmsg_seq);
	return hdr;
}

static unsigned int get_family(long fd)
{
	const struct request req = {
		.header = { .nlmsg_len = sizeof(req), .nlmsg_type = GENL_ID_CTRL,
			    .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = 1 },
		.genl = { .cmd = CTRL_CMD_GETFAMILY, .version = 1 },
		.attr = { .nla_type = CTRL_ATTR_FAMILY_NAME,
			  .nla_len = sizeof(req.attr) + sizeof(req.value) },
		.value = "nl80211",
	};
	struct nlmsghdr *hdr = exchange(fd, &req);
	unsigned int pos = sizeof(*hdr) + GENL_HDRLEN, id = 0;

	expect("netlink controller", hdr->nlmsg_type == GENL_ID_CTRL);
	while (pos + NLA_HDRLEN <= hdr->nlmsg_len) {
		struct nlattr *a = (void *)((char *)hdr + pos);

		if (a->nla_len < NLA_HDRLEN || pos + a->nla_len > hdr->nlmsg_len)
			check("invalid family data", -EINVAL);
		if (a->nla_type == CTRL_ATTR_FAMILY_ID && a->nla_len == NLA_HDRLEN + 2) {
			__builtin_memcpy(&id, (char *)a + NLA_HDRLEN, 2);
			break;
		}
		pos += NLA_ALIGN(a->nla_len);
	}
	expect("nl80211 registered", id > GENL_ID_CTRL);
	return id;
}

static long reload(long fd, unsigned int family, unsigned int seq)
{
	const struct request req = {
		.header = { .nlmsg_len = offsetof(struct request, attr), .nlmsg_type = family,
			    .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = seq },
		.genl = { .cmd = NL80211_CMD_RELOAD_REGDB, .version = 1 },
	};
	struct nlmsghdr *hdr = exchange(fd, &req);
	const struct nlmsgerr *ack = (const void *)(hdr + 1);

	expect("nl80211 acknowledgment", hdr->nlmsg_type == NLMSG_ERROR &&
	       hdr->nlmsg_len >= sizeof(*hdr) + sizeof(*ack));
	return ack->error;
}

static void wifi(void)
{
	struct sockaddr_nl addr = { .nl_family = AF_NETLINK };
	const char *sig = "/lib/firmware/regulatory.db.p7s";
	const char *bad = "/bad.p7s";
	unsigned int family;
	long fd;

	fd = check("Wi-Fi socket", call(socket, AF_NETLINK, SOCK_RAW, NETLINK_GENERIC, 0, 0));
	check("bind netlink", call(bind, fd, &addr, sizeof(addr), 0, 0));
	family = get_family(fd);
	check("signed wireless database", reload(fd, family, 2));
	/* Exchange two regular files on the guest's private initramfs only. */
	check("substitute invalid signature",
	      call(renameat2, AT_FDCWD, sig, AT_FDCWD, bad, RENAME_EXCHANGE));
	expect("reject corrupted signature", reload(fd, family, 3) == -ENODATA);
	check("restore original signature",
	      call(renameat2, AT_FDCWD, sig, AT_FDCWD, bad, RENAME_EXCHANGE));
	check("accept restored database", reload(fd, family, 4));
	call(close, fd, 0, 0, 0, 0);
}

void _start(void)
{
	unsigned int i;

	mount_fs("sysfs", "/sys");
	for (i = 0; i < sizeof(modules) / sizeof(*modules); i++) {
		long fd = open_file(modules[i], O_RDONLY);

		check("load signed radio module", call(finit_module, fd, "", 0, 0, 0));
		call(close, fd, 0, 0, 0, 0);
	}
	bluetooth();
	wifi();
	check("unload HCI test", call(delete_module, "vm_btqca", O_NONBLOCK, 0, 0, 0));
	check("unload QMI test", call(delete_module, "vm_wcn3990", O_NONBLOCK, 0, 0, 0));
	write_str("J706F WIRELESS PASS\n");
	finish();
}
