/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _IPV6_STUBS_H
#define _IPV6_STUBS_H

/* The existing 4.14 IPv6 indirection table lives in addrconf.h. */
#include <net/addrconf.h>

struct udp_table;

struct ipv6_bpf_stub {
	int (*inet6_bind)(struct sock *sk, struct sockaddr *uaddr, int addr_len,
			  u32 flags);
	struct sock *(*udp6_lib_lookup)(struct net *net,
				       const struct in6_addr *src, __be16 sport,
				       const struct in6_addr *dst, __be16 dport,
				       int dif, int sdif, struct udp_table *ut,
				       struct sk_buff *skb);
};
extern const struct ipv6_bpf_stub *ipv6_bpf_stub __read_mostly;

#endif
