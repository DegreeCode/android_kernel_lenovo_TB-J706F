// SPDX-License-Identifier: GPL-2.0-only
/* Disposable ARM64 QEMU virt guest WireGuard loopback fixture. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/genetlink.h>
#include <linux/if_addr.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>
#include <linux/wireguard.h>
#include <net/if.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef __NR_getrandom
#define __NR_getrandom 278
#endif
#ifndef SO_BINDTODEVICE
#define SO_BINDTODEVICE 25
#endif

#define WG_IF_A "wgvirt0"
#define WG_IF_B "wgvirt1"
#define WG_ADDR_A 0xc0000201U /* TEST-NET-1 */
#define WG_ADDR_B 0xc0000202U
#define WG_LOOPBACK 0x7f000001U
#define WG_PAYLOAD_A 173U
#define WG_PAYLOAD_B 259U
#define WG_MAX_PAYLOAD 512U
#define WG_NL_BUF 2048U
#define WG_NL_REPLY 4096U
#define WG_TIMEOUT_MS 10000


#define FAIL_ERR() do {							\
		error = errno ? errno : EIO;				\
		goto out;						\
	} while (0)

struct nl_buf {
	_Alignas(8) unsigned char raw[WG_NL_BUF];
	size_t len;
	bool failed;
};

struct attr_iter {
	const unsigned char *pos;
	int rem;
};

struct wg_device_info {
	uint8_t public_key[WG_KEY_LEN];
	uint16_t listen_port;
	uint64_t peer_rx;
	uint64_t peer_tx;
	bool have_public;
	bool have_port;
	bool peer_seen;
	bool have_rx;
	bool have_tx;
	bool handshake;
};

static void secure_wipe(void *ptr, size_t len)
{
	volatile unsigned char *p = ptr;

	while (len--)
		*p++ = 0;
}

static void nl_begin(struct nl_buf *b, uint16_t type, uint16_t flags,
		     uint32_t seq, const void *payload, size_t len)
{
	struct nlmsghdr *nlh;

	memset(b, 0, sizeof(*b));
	b->len = (size_t)NLMSG_ALIGN(NLMSG_HDRLEN + len);
	if (b->len > sizeof(b->raw)) {
		b->failed = true;
		errno = EMSGSIZE;
		return;
	}
	nlh = (struct nlmsghdr *)(void *)b->raw;
	nlh->nlmsg_len = (uint32_t)b->len;
	nlh->nlmsg_type = type;
	nlh->nlmsg_flags = flags;
	nlh->nlmsg_seq = seq;
	if (len)
		memcpy((unsigned char *)nlh + NLMSG_HDRLEN, payload, len);
}

static void attr_put(struct nl_buf *b, uint16_t type, const void *data,
		     size_t len)
{
	struct nlattr *attr;
	size_t off, total, aligned;

	if (b->failed)
		return;
	if (len > (size_t)UINT16_MAX - (size_t)NLA_HDRLEN) {
		b->failed = true;
		errno = EINVAL;
		return;
	}
	off = (size_t)NLA_ALIGN(b->len);
	total = (size_t)NLA_HDRLEN + len;
	aligned = (size_t)NLA_ALIGN(total);
	if (off > sizeof(b->raw) || aligned > sizeof(b->raw) - off) {
		b->failed = true;
		errno = EMSGSIZE;
		return;
	}
	if (off > b->len)
		memset(b->raw + b->len, 0, off - b->len);
	attr = (struct nlattr *)(void *)(b->raw + off);
	attr->nla_len = (uint16_t)total;
	attr->nla_type = type;
	if (len)
		memcpy((unsigned char *)attr + NLA_HDRLEN, data, len);
	if (aligned > total)
		memset((unsigned char *)attr + total, 0, aligned - total);
	b->len = off + aligned;
	((struct nlmsghdr *)(void *)b->raw)->nlmsg_len = (uint32_t)b->len;
}

static void attr_put_u8(struct nl_buf *b, uint16_t type, uint8_t value)
{
	attr_put(b, type, &value, sizeof(value));
}

static void attr_put_u16(struct nl_buf *b, uint16_t type, uint16_t value)
{
	attr_put(b, type, &value, sizeof(value));
}

static void attr_put_u32(struct nl_buf *b, uint16_t type, uint32_t value)
{
	attr_put(b, type, &value, sizeof(value));
}

static void attr_put_string(struct nl_buf *b, uint16_t type, const char *str)
{
	attr_put(b, type, str, strlen(str) + 1);
}

static size_t attr_nest_start(struct nl_buf *b, uint16_t type)
{
	size_t off = (size_t)NLA_ALIGN(b->len);

	attr_put(b, (uint16_t)(type | NLA_F_NESTED), NULL, 0);
	return off;
}

static void attr_nest_end(struct nl_buf *b, size_t off)
{
	struct nlattr *attr;

	if (b->failed)
		return;
	if (off > b->len || b->len - off > (size_t)UINT16_MAX) {
		b->failed = true;
		errno = EINVAL;
		return;
	}
	attr = (struct nlattr *)(void *)(b->raw + off);
	attr->nla_len = (uint16_t)(b->len - off);
}

static int attr_iter_init(struct attr_iter *it, const void *data, size_t len)
{
	if (len > (size_t)INT_MAX) {
		errno = EMSGSIZE;
		return -1;
	}
	it->pos = (const unsigned char *)data;
	it->rem = (int)len;
	return 0;
}

static int attr_iter_next(struct attr_iter *it, int *type, const void **data,
			  int *len)
{
	const struct nlattr *attr;
	int step;

	if (it->rem < (int)sizeof(struct nlattr))
		return 0;
	attr = (const struct nlattr *)(const void *)it->pos;
	if ((int)attr->nla_len < (int)sizeof(*attr) ||
	    (int)attr->nla_len > it->rem) {
		errno = EBADMSG;
		return -1;
	}
	step = (int)NLA_ALIGN((size_t)attr->nla_len);
	if (step > it->rem) {
		errno = EBADMSG;
		return -1;
	}
	*type = (int)(attr->nla_type & NLA_TYPE_MASK);
	*data = (const void *)(it->pos + NLA_HDRLEN);
	*len = (int)attr->nla_len - NLA_HDRLEN;
	it->pos += step;
	it->rem -= step;
	return 1;
}

static int nl_socket(int protocol)
{
	struct sockaddr_nl local;
	int fd;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, protocol);
	if (fd < 0)
		return -1;
	memset(&local, 0, sizeof(local));
	local.nl_family = AF_NETLINK;
	if (bind(fd, (const struct sockaddr *)(const void *)&local,
		 sizeof(local)) < 0) {
		int saved = errno;

		close(fd);
		errno = saved;
		return -1;
	}
	return fd;
}

static int nl_send(int fd, const struct nl_buf *b)
{
	struct sockaddr_nl kernel;
	ssize_t sent;

	if (b->failed)
		return -1;
	memset(&kernel, 0, sizeof(kernel));
	kernel.nl_family = AF_NETLINK;
	sent = sendto(fd, b->raw, b->len, 0,
		      (const struct sockaddr *)(const void *)&kernel,
		      sizeof(kernel));
	if (sent < 0)
		return -1;
	if ((size_t)sent != b->len) {
		errno = EIO;
		return -1;
	}
	return 0;
}

static int wait_readable(int fd)
{
	struct pollfd pfd;
	int ret;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	do {
		ret = poll(&pfd, 1, WG_TIMEOUT_MS);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0)
		return -1;
	if (!ret) {
		errno = ETIMEDOUT;
		return -1;
	}
	return 0;
}

static int nl_wait_ack(int fd, uint32_t seq)
{
	_Alignas(8) unsigned char buf[WG_NL_REPLY];
	int result = -1;
	int saved = 0;

	for (;;) {
		struct nlmsghdr *nlh;
		ssize_t n;
		int rem;

		if (wait_readable(fd) < 0) {
			saved = errno;
			break;
		}
		n = recv(fd, buf, sizeof(buf), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			saved = errno;
			break;
		}
		if (!n) {
			saved = EIO;
			break;
		}
		rem = (int)n;
		for (nlh = (struct nlmsghdr *)(void *)buf;
		     rem > 0 && NLMSG_OK(nlh, (unsigned int)rem); nlh = NLMSG_NEXT(nlh, rem)) {
			const struct nlmsgerr *err;

			if (nlh->nlmsg_seq != seq)
				continue;
			if (nlh->nlmsg_type == NLMSG_DONE) {
				saved = EIO;
				goto out;
			}
			if (nlh->nlmsg_type != NLMSG_ERROR)
				continue;
			if (nlh->nlmsg_len <
			    (uint32_t)NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
				saved = EBADMSG;
				goto out;
			}
			err = (const struct nlmsgerr *)
				(const void *)NLMSG_DATA(nlh);
			if (!err->error) {
				result = 0;
				saved = 0;
			} else {
				saved = err->error < 0 ?
					-err->error : err->error;
			}
			goto out;
		}
		secure_wipe(buf, sizeof(buf));
	}
out:
	secure_wipe(buf, sizeof(buf));
	if (saved)
		errno = saved;
	return result;
}

static int genl_resolve(int fd, uint32_t seq, uint16_t *family)
{
	struct nl_buf req;
	struct genlmsghdr gh;
	_Alignas(8) unsigned char buf[WG_NL_REPLY];
	int result = -1;
	int saved = 0;

	memset(&gh, 0, sizeof(gh));
	gh.cmd = CTRL_CMD_GETFAMILY;
	gh.version = 1;
	nl_begin(&req, GENL_ID_CTRL, NLM_F_REQUEST, seq, &gh, sizeof(gh));
	attr_put(&req, CTRL_ATTR_FAMILY_NAME, WG_GENL_NAME,
		 sizeof(WG_GENL_NAME));
	if (req.failed) {
		saved = errno;
		goto out;
	}
	if (nl_send(fd, &req) < 0) {
		saved = errno;
		goto out;
	}
	for (;;) {
		struct nlmsghdr *nlh;
		ssize_t n;
		int rem;

		if (wait_readable(fd) < 0) {
			saved = errno;
			break;
		}
		n = recv(fd, buf, sizeof(buf), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			saved = errno;
			break;
		}
		if (!n) {
			saved = EIO;
			break;
		}
		rem = (int)n;
		for (nlh = (struct nlmsghdr *)(void *)buf;
		     rem > 0 && NLMSG_OK(nlh, (unsigned int)rem); nlh = NLMSG_NEXT(nlh, rem)) {
			const struct nlmsgerr *nlerr;
			const struct genlmsghdr *rgh;
			struct attr_iter it;
			const void *payload;
			int type, plen, err;
			size_t hlen, alen;

			if (nlh->nlmsg_seq != seq)
				continue;
			if (nlh->nlmsg_type == NLMSG_ERROR) {
				if (nlh->nlmsg_len <
				    (uint32_t)NLMSG_LENGTH(
					    sizeof(struct nlmsgerr))) {
					saved = EBADMSG;
					goto out;
				}
				nlerr = (const struct nlmsgerr *)
					(const void *)NLMSG_DATA(nlh);
				saved = nlerr->error < 0 ?
					-nlerr->error :
					(nlerr->error ? nlerr->error : EBADMSG);
				goto out;
			}
			if (nlh->nlmsg_type != GENL_ID_CTRL)
				continue;
			hlen = (size_t)NLMSG_LENGTH(GENL_HDRLEN);
			if (nlh->nlmsg_len < hlen) {
				saved = EBADMSG;
				goto out;
			}
			rgh = (const struct genlmsghdr *)
				((const unsigned char *)nlh + NLMSG_HDRLEN);
			if (rgh->cmd != CTRL_CMD_NEWFAMILY)
				continue;
			alen = (size_t)nlh->nlmsg_len - hlen;
			if (attr_iter_init(&it,
					   (const unsigned char *)nlh +
					   NLMSG_HDRLEN + GENL_HDRLEN,
					   alen) < 0) {
				saved = errno;
				goto out;
			}
			while ((err = attr_iter_next(&it, &type, &payload,
						     &plen)) > 0) {
				uint16_t id;

				if (type != CTRL_ATTR_FAMILY_ID)
					continue;
				if (plen < (int)sizeof(id)) {
					saved = EBADMSG;
					goto out;
				}
				memcpy(&id, payload, sizeof(id));
				if (id < GENL_MIN_ID || id > GENL_MAX_ID) {
					saved = EPROTO;
					goto out;
				}
				*family = id;
				result = 0;
				saved = 0;
				goto out;
			}
			if (err < 0) {
				saved = errno;
				goto out;
			}
			saved = EBADMSG;
			goto out;
		}
		secure_wipe(buf, sizeof(buf));
	}
out:
	secure_wipe(&req, sizeof(req));
	secure_wipe(buf, sizeof(buf));
	if (saved)
		errno = saved;
	return result;
}

static int parse_peer(const void *data, int len, struct wg_device_info *info)
{
	struct attr_iter it;
	const void *payload;
	int type, plen, ret;

	if (attr_iter_init(&it, data, (size_t)len) < 0)
		return -1;
	while ((ret = attr_iter_next(&it, &type, &payload, &plen)) > 0) {
		if (type == WGPEER_A_LAST_HANDSHAKE_TIME) {
			int64_t ts[2];

			if (plen != (int)sizeof(ts)) {
				errno = EBADMSG;
				return -1;
			}
			memcpy(ts, payload, sizeof(ts));
			if (ts[0] || ts[1])
				info->handshake = true;
		} else if (type == WGPEER_A_RX_BYTES) {
			uint64_t value;

			if (plen != (int)sizeof(value)) {
				errno = EBADMSG;
				return -1;
			}
			memcpy(&value, payload, sizeof(value));
			info->peer_rx = value;
			info->have_rx = true;
		} else if (type == WGPEER_A_TX_BYTES) {
			uint64_t value;

			if (plen != (int)sizeof(value)) {
				errno = EBADMSG;
				return -1;
			}
			memcpy(&value, payload, sizeof(value));
			info->peer_tx = value;
			info->have_tx = true;
		}
	}
	return ret < 0 ? -1 : 0;
}

static int parse_device(const struct nlmsghdr *nlh,
			struct wg_device_info *info)
{
	const unsigned char *base;
	const struct genlmsghdr *gh;
	struct attr_iter it;
	const void *payload;
	int type, plen, ret;
	size_t hlen, alen;

	hlen = (size_t)NLMSG_LENGTH(GENL_HDRLEN);
	if ((size_t)nlh->nlmsg_len < hlen) {
		errno = EBADMSG;
		return -1;
	}
	base = (const unsigned char *)nlh + NLMSG_HDRLEN;
	gh = (const struct genlmsghdr *)(const void *)base;
	if (gh->cmd != WG_CMD_GET_DEVICE) {
		errno = EBADMSG;
		return -1;
	}
	alen = (size_t)nlh->nlmsg_len - hlen;
	if (attr_iter_init(&it, base + GENL_HDRLEN, alen) < 0)
		return -1;
	while ((ret = attr_iter_next(&it, &type, &payload, &plen)) > 0) {
		if (type == WGDEVICE_A_PUBLIC_KEY) {
			if (plen != WG_KEY_LEN) {
				errno = EBADMSG;
				return -1;
			}
			memcpy(info->public_key, payload, WG_KEY_LEN);
			info->have_public = true;
		} else if (type == WGDEVICE_A_LISTEN_PORT) {
			uint16_t port;

			if (plen != (int)sizeof(port)) {
				errno = EBADMSG;
				return -1;
			}
			memcpy(&port, payload, sizeof(port));
			info->listen_port = port;
			info->have_port = true;
		} else if (type == WGDEVICE_A_PRIVATE_KEY) {
			/* Ignore secret material; the reply buffer is wiped. */
		} else if (type == WGDEVICE_A_PEERS) {
			struct attr_iter peers;
			const void *peer_data;
			int peer_type, peer_len, peer_ret;

			if (attr_iter_init(&peers, payload, (size_t)plen) < 0)
				return -1;
			while ((peer_ret = attr_iter_next(&peers, &peer_type,
							  &peer_data,
							  &peer_len)) > 0) {
				info->peer_seen = true;
				if (parse_peer(peer_data, peer_len, info) < 0)
					return -1;
				(void)peer_type;
			}
			if (peer_ret < 0)
				return -1;
		}
	}
	return ret < 0 ? -1 : 0;
}

static int wg_get_device(int fd, uint16_t family, const char *ifname,
			 uint32_t seq, struct wg_device_info *info)
{
	struct nl_buf req;
	struct genlmsghdr gh;
	_Alignas(8) unsigned char buf[WG_NL_REPLY];
	int result = -1;
	int saved = 0;
	bool done = false;

	memset(info, 0, sizeof(*info));
	memset(&gh, 0, sizeof(gh));
	gh.cmd = WG_CMD_GET_DEVICE;
	gh.version = WG_GENL_VERSION;
	nl_begin(&req, family, NLM_F_REQUEST | NLM_F_DUMP, seq, &gh,
		 sizeof(gh));
	attr_put_string(&req, WGDEVICE_A_IFNAME, ifname);
	if (req.failed) {
		saved = errno;
		goto out;
	}
	if (nl_send(fd, &req) < 0) {
		saved = errno;
		goto out;
	}
	while (!done) {
		struct nlmsghdr *nlh;
		ssize_t n;
		int rem;

		if (wait_readable(fd) < 0) {
			saved = errno;
			break;
		}
		n = recv(fd, buf, sizeof(buf), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			saved = errno;
			break;
		}
		if (!n) {
			saved = EIO;
			break;
		}
		rem = (int)n;
		for (nlh = (struct nlmsghdr *)(void *)buf;
		     rem > 0 && NLMSG_OK(nlh, (unsigned int)rem); nlh = NLMSG_NEXT(nlh, rem)) {
			const struct nlmsgerr *err;

			if (nlh->nlmsg_seq != seq)
				continue;
			if (nlh->nlmsg_type == NLMSG_ERROR) {
				if (nlh->nlmsg_len <
				    (uint32_t)NLMSG_LENGTH(
					    sizeof(struct nlmsgerr))) {
					saved = EBADMSG;
					goto out;
				}
				err = (const struct nlmsgerr *)
					(const void *)NLMSG_DATA(nlh);
				saved = err->error < 0 ? -err->error :
					(err->error ? err->error : EBADMSG);
				goto out;
			}
			if (nlh->nlmsg_type == NLMSG_DONE) {
				int errcode = 0;

				if (nlh->nlmsg_len >=
				    (uint32_t)NLMSG_LENGTH(sizeof(errcode)))
					memcpy(&errcode,
					       NLMSG_DATA(nlh),
					       sizeof(errcode));
				if (errcode) {
					saved = errcode < 0 ?
						-errcode : errcode;
					goto out;
				}
				done = true;
				result = 0;
				break;
			}
			if (nlh->nlmsg_type == family &&
			    parse_device(nlh, info) < 0) {
				saved = errno ? errno : EBADMSG;
				goto out;
			}
		}
		secure_wipe(buf, sizeof(buf));
	}
out:
	secure_wipe(&req, sizeof(req));
	secure_wipe(buf, sizeof(buf));
	if (saved)
		errno = saved;
	return result;
}

static int wg_set_initial(int fd, uint16_t family, const char *ifname,
			  const uint8_t private_key[WG_KEY_LEN], uint32_t seq)
{
	struct nl_buf req;
	struct genlmsghdr gh;
	int result = -1;
	int saved = 0;

	memset(&gh, 0, sizeof(gh));
	gh.cmd = WG_CMD_SET_DEVICE;
	gh.version = WG_GENL_VERSION;
	nl_begin(&req, family, NLM_F_REQUEST | NLM_F_ACK, seq, &gh,
		 sizeof(gh));
	attr_put_string(&req, WGDEVICE_A_IFNAME, ifname);
	attr_put(&req, WGDEVICE_A_PRIVATE_KEY, private_key, WG_KEY_LEN);
	attr_put_u16(&req, WGDEVICE_A_LISTEN_PORT, 0);
	if (req.failed || nl_send(fd, &req) < 0 ||
	    nl_wait_ack(fd, seq) < 0) {
		saved = errno;
		goto out;
	}
	result = 0;
	saved = 0;
out:
	secure_wipe(&req, sizeof(req));
	if (saved)
		errno = saved;
	return result;
}

static int wg_set_peer(int fd, uint16_t family, const char *ifname,
		       const uint8_t peer_key[WG_KEY_LEN], uint16_t port,
		       uint32_t allowed_host, uint32_t seq)
{
	struct nl_buf req;
	struct genlmsghdr gh;
	struct sockaddr_in endpoint;
	struct in_addr allowed;
	size_t peers, peer, allowedips, allowedip;
	int result = -1;
	int saved = 0;

	memset(&gh, 0, sizeof(gh));
	gh.cmd = WG_CMD_SET_DEVICE;
	gh.version = WG_GENL_VERSION;
	memset(&endpoint, 0, sizeof(endpoint));
	endpoint.sin_family = AF_INET;
	endpoint.sin_port = htons(port);
	endpoint.sin_addr.s_addr = htonl(WG_LOOPBACK);
	allowed.s_addr = htonl(allowed_host);

	nl_begin(&req, family, NLM_F_REQUEST | NLM_F_ACK, seq, &gh,
		 sizeof(gh));
	attr_put_string(&req, WGDEVICE_A_IFNAME, ifname);
	peers = attr_nest_start(&req, WGDEVICE_A_PEERS);
	peer = attr_nest_start(&req, 0);
	attr_put(&req, WGPEER_A_PUBLIC_KEY, peer_key, WG_KEY_LEN);
	attr_put(&req, WGPEER_A_ENDPOINT, &endpoint, sizeof(endpoint));
	allowedips = attr_nest_start(&req, WGPEER_A_ALLOWEDIPS);
	allowedip = attr_nest_start(&req, 0);
	attr_put_u16(&req, WGALLOWEDIP_A_FAMILY, AF_INET);
	attr_put(&req, WGALLOWEDIP_A_IPADDR, &allowed, sizeof(allowed));
	attr_put_u8(&req, WGALLOWEDIP_A_CIDR_MASK, 32);
	attr_nest_end(&req, allowedip);
	attr_nest_end(&req, allowedips);
	attr_nest_end(&req, peer);
	attr_nest_end(&req, peers);
	if (req.failed || nl_send(fd, &req) < 0 ||
	    nl_wait_ack(fd, seq) < 0) {
		saved = errno;
		goto out;
	}
	result = 0;
	saved = 0;
out:
	secure_wipe(&req, sizeof(req));
	if (saved)
		errno = saved;
	return result;
}

static int rt_new_wireguard(int fd, const char *ifname, uint32_t seq)
{
	struct nl_buf req;
	struct ifinfomsg ifi;
	size_t linkinfo;
	int result = -1;
	int saved = 0;

	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	nl_begin(&req, RTM_NEWLINK,
		 NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
		 seq, &ifi, sizeof(ifi));
	attr_put_string(&req, IFLA_IFNAME, ifname);
	linkinfo = attr_nest_start(&req, IFLA_LINKINFO);
	attr_put(&req, IFLA_INFO_KIND, "wireguard", sizeof("wireguard"));
	attr_nest_end(&req, linkinfo);
	if (req.failed || nl_send(fd, &req) < 0 ||
	    nl_wait_ack(fd, seq) < 0) {
		saved = errno;
		goto out;
	}
	result = 0;
	saved = 0;
out:
	secure_wipe(&req, sizeof(req));
	if (saved)
		errno = saved;
	return result;
}

static int rt_del_link(int fd, uint32_t ifindex, const char *ifname,
		       uint32_t seq)
{
	struct nl_buf req;
	struct ifinfomsg ifi;
	int result = -1;
	int saved = 0;

	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = (int)ifindex;
	nl_begin(&req, RTM_DELLINK, NLM_F_REQUEST | NLM_F_ACK, seq, &ifi,
		 sizeof(ifi));
	attr_put_string(&req, IFLA_IFNAME, ifname);
	if (req.failed || nl_send(fd, &req) < 0 ||
	    nl_wait_ack(fd, seq) < 0) {
		saved = errno;
		goto out;
	}
	result = 0;
	saved = 0;
out:
	secure_wipe(&req, sizeof(req));
	if (saved)
		errno = saved;
	return result;
}

static int rt_set_link_up(int fd, uint32_t ifindex, uint32_t seq)
{
	struct nl_buf req;
	struct ifinfomsg ifi;
	int result = -1;
	int saved = 0;

	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = (int)ifindex;
	ifi.ifi_flags = IFF_UP;
	ifi.ifi_change = IFF_UP;
	nl_begin(&req, RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, seq, &ifi,
		 sizeof(ifi));
	if (req.failed || nl_send(fd, &req) < 0 ||
	    nl_wait_ack(fd, seq) < 0) {
		saved = errno;
		goto out;
	}
	result = 0;
	saved = 0;
out:
	secure_wipe(&req, sizeof(req));
	if (saved)
		errno = saved;
	return result;
}

static int rt_add_addr(int fd, uint32_t ifindex, uint32_t host_addr,
		       uint32_t seq)
{
	struct nl_buf req;
	struct ifaddrmsg ifa;
	struct in_addr addr;
	int result = -1;
	int saved = 0;

	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET;
	ifa.ifa_prefixlen = 32;
	ifa.ifa_scope = RT_SCOPE_UNIVERSE;
	ifa.ifa_index = ifindex;
	addr.s_addr = htonl(host_addr);
	nl_begin(&req, RTM_NEWADDR,
		 NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
		 seq, &ifa, sizeof(ifa));
	attr_put(&req, IFA_LOCAL, &addr, sizeof(addr));
	attr_put(&req, IFA_ADDRESS, &addr, sizeof(addr));
	if (req.failed || nl_send(fd, &req) < 0 ||
	    nl_wait_ack(fd, seq) < 0) {
		saved = errno;
		goto out;
	}
	result = 0;
	saved = 0;
out:
	secure_wipe(&req, sizeof(req));
	if (saved)
		errno = saved;
	return result;
}

static int rt_add_route(int fd, uint32_t ifindex, uint32_t dst_host,
			uint32_t src_host, uint32_t seq)
{
	struct nl_buf req;
	struct rtmsg rtm;
	struct in_addr dst, src;
	uint32_t oif = ifindex;
	int result = -1;
	int saved = 0;

	memset(&rtm, 0, sizeof(rtm));
	rtm.rtm_family = AF_INET;
	rtm.rtm_dst_len = 32;
	rtm.rtm_table = RT_TABLE_MAIN;
	rtm.rtm_protocol = RTPROT_STATIC;
	rtm.rtm_scope = RT_SCOPE_LINK;
	rtm.rtm_type = RTN_UNICAST;
	dst.s_addr = htonl(dst_host);
	src.s_addr = htonl(src_host);
	nl_begin(&req, RTM_NEWROUTE,
		 NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
		 seq, &rtm, sizeof(rtm));
	attr_put(&req, RTA_DST, &dst, sizeof(dst));
	attr_put_u32(&req, RTA_OIF, oif);
	attr_put(&req, RTA_PREFSRC, &src, sizeof(src));
	if (req.failed || nl_send(fd, &req) < 0 ||
	    nl_wait_ack(fd, seq) < 0) {
		saved = errno;
		goto out;
	}
	result = 0;
	saved = 0;
out:
	secure_wipe(&req, sizeof(req));
	if (saved)
		errno = saved;
	return result;
}

static int require_qemu_virt(void)
{
	char compat[64] = {0};
	int fd, saved;
	ssize_t n;

	fd = open("/sys/firmware/devicetree/base/compatible",
		  O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, compat, sizeof(compat) - 1);
	saved = errno;
	close(fd);
	if (n <= 0) {
		errno = n < 0 ? saved : EPROTO;
		return -1;
	}
	if (strcmp(compat, "linux,dummy-virt")) {
		errno = ENODEV;
		return -1;
	}
	return 0;
}

/* Both tunnel addresses share one netns, so allow their local source IPs. */
static int enable_accept_local(const char *ifname)
{
	static const char prefix[] = "/proc/sys/net/ipv4/conf/";
	static const char suffix[] = "/accept_local";
	char path[96];
	size_t name_len, prefix_len;
	ssize_t ret;
	int fd, saved;

	name_len = strlen(ifname);
	prefix_len = sizeof(prefix) - 1;
	if (name_len > sizeof(path) - prefix_len - sizeof(suffix)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(path, prefix, prefix_len);
	memcpy(path + prefix_len, ifname, name_len);
	memcpy(path + prefix_len + name_len, suffix, sizeof(suffix));
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ret = write(fd, "1\n", 2);
	saved = errno;
	close(fd);
	if (ret != 2) {
		errno = ret < 0 ? saved : EIO;
		return -1;
	}
	return 0;
}

static int lo_prepare(int *fd_out, bool *restore_out)
{
	struct ifreq ifr;
	int fd, saved;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&ifr, 0, sizeof(ifr));
	memcpy(ifr.ifr_name, "lo", 3);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	if (ifr.ifr_flags & IFF_UP) {
		*restore_out = false;
	} else {
		ifr.ifr_flags |= IFF_UP;
		if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0) {
			saved = errno;
			close(fd);
			errno = saved;
			return -1;
		}
		*restore_out = true;
	}
	*fd_out = fd;
	return 0;
}

static int lo_restore(int fd)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	memcpy(ifr.ifr_name, "lo", 3);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0)
		return -1;
	ifr.ifr_flags &= ~IFF_UP;
	if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0)
		return -1;
	return 0;
}

static bool key_nonzero(const uint8_t key[WG_KEY_LEN])
{
	unsigned int acc = 0;
	size_t i;

	for (i = 0; i < WG_KEY_LEN; ++i)
		acc |= key[i];
	return acc != 0;
}

static int random_bytes(uint8_t *out, size_t len)
{
	size_t done = 0;

	while (done < len) {
		long ret = syscall(__NR_getrandom, out + done, len - done,
				   0);

		if (ret < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!ret) {
			errno = EIO;
			return -1;
		}
		done += (size_t)ret;
	}
	return 0;
}

static int make_private_key(uint8_t key[WG_KEY_LEN])
{
	do {
		if (random_bytes(key, WG_KEY_LEN) < 0)
			return -1;
	} while (!key_nonzero(key));
	return 0;
}

static int make_udp_socket(const char *ifname, uint32_t host_addr,
			   uint16_t *port_out)
{
	struct sockaddr_in addr;
	socklen_t addrlen;
	int fd, saved;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifname,
		       (socklen_t)(strlen(ifname) + 1)) < 0)
		goto fail;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(host_addr);
	if (bind(fd, (const struct sockaddr *)(const void *)&addr,
		 sizeof(addr)) < 0)
		goto fail;
	addrlen = sizeof(addr);
	if (getsockname(fd, (struct sockaddr *)(void *)&addr, &addrlen) < 0)
		goto fail;
	if (addr.sin_family != AF_INET || !addr.sin_port) {
		errno = EPROTO;
		goto fail;
	}
	*port_out = ntohs(addr.sin_port);
	return fd;
fail:
	saved = errno;
	close(fd);
	errno = saved;
	return -1;
}

static void fill_payload(uint8_t *buf, size_t len, unsigned seed)
{
	size_t i;

	for (i = 0; i < len; ++i) {
		uint32_t mix = (uint32_t)seed + 37U * (uint32_t)i +
			       ((uint32_t)i >> 2);

		buf[i] = (uint8_t)(mix & 0xffU);
	}
}

static int send_udp(int fd, uint32_t dst_host, uint16_t dst_port,
		    size_t len, unsigned seed)
{
	uint8_t buf[WG_MAX_PAYLOAD];
	struct sockaddr_in dst;
	ssize_t ret;

	if (len > sizeof(buf)) {
		errno = EINVAL;
		return -1;
	}
	fill_payload(buf, len, seed);
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(dst_port);
	dst.sin_addr.s_addr = htonl(dst_host);
	ret = sendto(fd, buf, len, 0,
		     (const struct sockaddr *)(const void *)&dst,
		     sizeof(dst));
	if (ret < 0)
		return -1;
	if ((size_t)ret != len) {
		errno = EIO;
		return -1;
	}
	return 0;
}

static int recv_udp_verify(int fd, uint32_t src_host, uint16_t src_port,
			   size_t len, unsigned seed)
{
	uint8_t buf[WG_MAX_PAYLOAD];
	uint8_t expected[WG_MAX_PAYLOAD];
	struct sockaddr_in from;
	socklen_t from_len;
	ssize_t ret;
	int result = -1;
	int saved = 0;

	if (len > sizeof(buf)) {
		errno = EINVAL;
		return -1;
	}
	fill_payload(expected, len, seed);
	for (;;) {
		if (wait_readable(fd) < 0) {
			saved = errno;
			goto out;
		}
		memset(&from, 0, sizeof(from));
		from_len = sizeof(from);
		ret = recvfrom(fd, buf, sizeof(buf), 0,
			       (struct sockaddr *)(void *)&from, &from_len);
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			saved = errno;
			goto out;
		}
		break;
	}
	if ((size_t)ret != len) {
		saved = EMSGSIZE;
		goto out;
	}
	if (from_len < sizeof(from) || from.sin_family != AF_INET ||
	    from.sin_addr.s_addr != htonl(src_host) ||
	    from.sin_port != htons(src_port)) {
		saved = EPROTO;
		goto out;
	}
	if (memcmp(buf, expected, len)) {
		saved = EBADMSG;
		goto out;
	}
	result = 0;
	saved = 0;
out:
	secure_wipe(buf, sizeof(buf));
	secure_wipe(expected, sizeof(expected));
	if (saved)
		errno = saved;
	return result;
}

int wgtunnel(void)
{
	uint8_t priv_a[WG_KEY_LEN], priv_b[WG_KEY_LEN];
	uint8_t pub_a[WG_KEY_LEN], pub_b[WG_KEY_LEN];
	struct wg_device_info info_a, info_b;
	uint32_t ifindex_a = 0, ifindex_b = 0;
	uint32_t seq = 1;
	uint16_t family = 0, port_a = 0, port_b = 0;
	uint16_t payport_a = 0, payport_b = 0;
	unsigned int sent = 0, received = 0;
	unsigned int a2b = 0, b2a = 0, handshakes = 0;
	size_t bytes_sent = 0, bytes_received = 0;
	uint64_t peer_tx = 0, peer_rx = 0;
	int rtnl_fd = -1, genl_fd = -1, lo_fd = -1;
	int udp_a = -1, udp_b = -1;
	bool created_a = false, created_b = false, restore_lo = false;
	int error = 0;
	const char *step = "qemu_guard";

	memset(priv_a, 0, sizeof(priv_a));
	memset(priv_b, 0, sizeof(priv_b));
	memset(pub_a, 0, sizeof(pub_a));
	memset(pub_b, 0, sizeof(pub_b));
	memset(&info_a, 0, sizeof(info_a));
	memset(&info_b, 0, sizeof(info_b));

	if (require_qemu_virt() < 0)
		FAIL_ERR();
	step = "lo";
	if (lo_prepare(&lo_fd, &restore_lo) < 0)
		FAIL_ERR();
	step = "netlink";
	rtnl_fd = nl_socket(NETLINK_ROUTE);
	if (rtnl_fd < 0)
		FAIL_ERR();
	genl_fd = nl_socket(NETLINK_GENERIC);
	if (genl_fd < 0)
		FAIL_ERR();
	step = "resolve_family";
	if (genl_resolve(genl_fd, seq++, &family) < 0)
		FAIL_ERR();
	step = "create_a";
	if (rt_new_wireguard(rtnl_fd, WG_IF_A, seq++) < 0)
		FAIL_ERR();
	created_a = true;
	ifindex_a = (uint32_t)if_nametoindex(WG_IF_A);
	if (!ifindex_a) {
		error = errno ? errno : ENODEV;
		goto out;
	}
	step = "create_b";
	if (rt_new_wireguard(rtnl_fd, WG_IF_B, seq++) < 0)
		FAIL_ERR();
	created_b = true;
	ifindex_b = (uint32_t)if_nametoindex(WG_IF_B);
	if (!ifindex_b) {
		error = errno ? errno : ENODEV;
		goto out;
	}
	step = "accept_a";
	if (enable_accept_local(WG_IF_A) < 0)
		FAIL_ERR();
	step = "accept_b";
	if (enable_accept_local(WG_IF_B) < 0)
		FAIL_ERR();
	step = "key_a";
	if (make_private_key(priv_a) < 0)
		FAIL_ERR();
	if (wg_set_initial(genl_fd, family, WG_IF_A, priv_a, seq++) < 0)
		FAIL_ERR();
	secure_wipe(priv_a, sizeof(priv_a));
	step = "key_b";
	if (make_private_key(priv_b) < 0)
		FAIL_ERR();
	if (wg_set_initial(genl_fd, family, WG_IF_B, priv_b, seq++) < 0)
		FAIL_ERR();
	secure_wipe(priv_b, sizeof(priv_b));
	step = "up_a";
	if (rt_set_link_up(rtnl_fd, ifindex_a, seq++) < 0)
		FAIL_ERR();
	step = "up_b";
	if (rt_set_link_up(rtnl_fd, ifindex_b, seq++) < 0)
		FAIL_ERR();
	step = "addr_a";
	if (rt_add_addr(rtnl_fd, ifindex_a, WG_ADDR_A, seq++) < 0)
		FAIL_ERR();
	step = "addr_b";
	if (rt_add_addr(rtnl_fd, ifindex_b, WG_ADDR_B, seq++) < 0)
		FAIL_ERR();
	step = "route_a";
	if (rt_add_route(rtnl_fd, ifindex_a, WG_ADDR_B, WG_ADDR_A,
			 seq++) < 0)
		FAIL_ERR();
	step = "route_b";
	if (rt_add_route(rtnl_fd, ifindex_b, WG_ADDR_A, WG_ADDR_B,
			 seq++) < 0)
		FAIL_ERR();
	step = "get_a";
	if (wg_get_device(genl_fd, family, WG_IF_A, seq++, &info_a) < 0)
		FAIL_ERR();
	if (!info_a.have_public || !info_a.have_port || !info_a.listen_port ||
	    !key_nonzero(info_a.public_key)) {
		error = EPROTO;
		goto out;
	}
	memcpy(pub_a, info_a.public_key, WG_KEY_LEN);
	port_a = info_a.listen_port;
	step = "get_b";
	if (wg_get_device(genl_fd, family, WG_IF_B, seq++, &info_b) < 0)
		FAIL_ERR();
	if (!info_b.have_public || !info_b.have_port || !info_b.listen_port ||
	    !key_nonzero(info_b.public_key)) {
		error = EPROTO;
		goto out;
	}
	memcpy(pub_b, info_b.public_key, WG_KEY_LEN);
	port_b = info_b.listen_port;
	step = "peer_a";
	if (wg_set_peer(genl_fd, family, WG_IF_A, pub_b, port_b,
			WG_ADDR_B, seq++) < 0)
		FAIL_ERR();
	step = "peer_b";
	if (wg_set_peer(genl_fd, family, WG_IF_B, pub_a, port_a,
			WG_ADDR_A, seq++) < 0)
		FAIL_ERR();
	step = "udp_a";
	udp_a = make_udp_socket(WG_IF_A, WG_ADDR_A, &payport_a);
	if (udp_a < 0)
		FAIL_ERR();
	step = "udp_b";
	udp_b = make_udp_socket(WG_IF_B, WG_ADDR_B, &payport_b);
	if (udp_b < 0)
		FAIL_ERR();
	step = "send_a2b";
	if (send_udp(udp_a, WG_ADDR_B, payport_b, WG_PAYLOAD_A,
		     0x31U) < 0)
		FAIL_ERR();
	++sent;
	bytes_sent += WG_PAYLOAD_A;
	step = "recv_a2b";
	if (recv_udp_verify(udp_b, WG_ADDR_A, payport_a, WG_PAYLOAD_A,
			    0x31U) < 0)
		FAIL_ERR();
	++received;
	bytes_received += WG_PAYLOAD_A;
	a2b = 1;
	step = "send_b2a";
	if (send_udp(udp_b, WG_ADDR_A, payport_a, WG_PAYLOAD_B,
		     0x72U) < 0)
		FAIL_ERR();
	++sent;
	bytes_sent += WG_PAYLOAD_B;
	step = "recv_b2a";
	if (recv_udp_verify(udp_a, WG_ADDR_B, payport_b, WG_PAYLOAD_B,
			    0x72U) < 0)
		FAIL_ERR();
	++received;
	bytes_received += WG_PAYLOAD_B;
	b2a = 1;
	step = "stats_a";
	{
		bool stats_ok = false;
		unsigned int attempt;

		for (attempt = 0; attempt < 50; ++attempt) {
			if (wg_get_device(genl_fd, family, WG_IF_A, seq++,
					  &info_a) < 0)
				FAIL_ERR();
			step = "stats_b";
			if (wg_get_device(genl_fd, family, WG_IF_B, seq++,
					  &info_b) < 0)
				FAIL_ERR();
			step = "stats_a";
			if (info_a.peer_seen && info_b.peer_seen &&
			    info_a.have_rx && info_a.have_tx &&
			    info_b.have_rx && info_b.have_tx &&
			    info_a.peer_tx && info_a.peer_rx &&
			    info_b.peer_tx && info_b.peer_rx &&
			    info_a.handshake && info_b.handshake) {
				stats_ok = true;
				break;
			}
			usleep(20000);
		}
		peer_tx = info_a.peer_tx + info_b.peer_tx;
		peer_rx = info_a.peer_rx + info_b.peer_rx;
		handshakes = (unsigned int)info_a.handshake +
			     (unsigned int)info_b.handshake;
		if (!stats_ok) {
			error = EPROTO;
			step = "stats";
			goto out;
		}
	}
	step = "ok";
out:
	if (udp_a >= 0)
		close(udp_a);
	if (udp_b >= 0)
		close(udp_b);
	if (genl_fd >= 0)
		close(genl_fd);
	if (created_b && rt_del_link(rtnl_fd, ifindex_b, WG_IF_B,
				     seq++) < 0 && !error) {
		error = errno ? errno : EIO;
		step = "delete_b";
	}
	if (created_a && rt_del_link(rtnl_fd, ifindex_a, WG_IF_A,
				     seq++) < 0 && !error) {
		error = errno ? errno : EIO;
		step = "delete_a";
	}
	if (restore_lo && lo_fd >= 0 && lo_restore(lo_fd) < 0 && !error) {
		error = errno ? errno : EIO;
		step = "restore_lo";
	}
	if (lo_fd >= 0)
		close(lo_fd);
	if (rtnl_fd >= 0)
		close(rtnl_fd);
	secure_wipe(priv_a, sizeof(priv_a));
	secure_wipe(priv_b, sizeof(priv_b));
	secure_wipe(pub_a, sizeof(pub_a));
	secure_wipe(pub_b, sizeof(pub_b));
	secure_wipe(&info_a, sizeof(info_a));
	secure_wipe(&info_b, sizeof(info_b));
	printf("VIRT WGTUNNEL tx=%u rx=%u bytes_tx=%zu bytes_rx=%zu "
	       "a2b=%u b2a=%u handshakes=%u peer_tx=%llu peer_rx=%llu "
	       "step=%s errno=%d\n",
	       sent, received, bytes_sent, bytes_received, a2b, b2a,
	       handshakes, (unsigned long long)peer_tx,
	       (unsigned long long)peer_rx, step, error);
	(void)fflush(stdout);
	return error ? 1 : 0;
}
