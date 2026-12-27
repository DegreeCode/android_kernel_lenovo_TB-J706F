/*
 * netlink interface
 *
 * Copyright (c) 2017 Goodix
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/timer.h>
#include <linux/time.h>
#include <linux/types.h>
#include <net/sock.h>
#include <net/netlink.h>
#include "gf_spi.h"

#define MAX_MSGSIZE 32

static u32 peer_portid;
static struct sock *nl_sk;

void gf_netlink_reset_peer(void)
{
	WRITE_ONCE(peer_portid, 0);
}

/* The HAL can close its event socket while the sensor is still open. */
static int gf_netlink_notify(struct notifier_block *nb, unsigned long event,
			     void *ptr)
{
	const struct netlink_notify *n = ptr;

	if (event == NETLINK_URELEASE && n->protocol == NETLINK_TEST &&
	    n->net == &init_net)
		cmpxchg(&peer_portid, n->portid, 0);

	return NOTIFY_DONE;
}

static struct notifier_block gf_netlink_notifier = {
	.notifier_call = gf_netlink_notify,
};

int sendnlmsg(char *msg)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	u32 portid = READ_ONCE(peer_portid);
	int len = NLMSG_SPACE(MAX_MSGSIZE);
	int ret = 0;

	if (!msg || !nl_sk || !portid)
		return -ENODEV;

	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	nlh = nlmsg_put(skb, 0, 0, 0, MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	NETLINK_CB(skb).portid = 0;
	NETLINK_CB(skb).dst_group = 0;

	/* The HAL expects a fixed-size payload with a single event byte. */
	memset(NLMSG_DATA(nlh), 0, MAX_MSGSIZE);
	memcpy(NLMSG_DATA(nlh), msg, sizeof(char));
	pr_debug("send message: %d\n", *(char *)NLMSG_DATA(nlh));

	ret = netlink_unicast(nl_sk, skb, portid, MSG_DONTWAIT);
	if (ret > 0)
		ret = 0;

	return ret;
}

static void nl_data_ready(struct sk_buff *skb)
{
	/* Allow privileged senders and the Android system HAL. */
	if (!netlink_capable(skb, CAP_SYS_ADMIN) &&
	    !uid_lte(current_euid(), KUIDT_INIT(1000)))
		return;

	/* The handshake needs only the sender's socket, never the payload. */
	if (skb->len >= NLMSG_SPACE(0) && NETLINK_CB(skb).portid)
		WRITE_ONCE(peer_portid, NETLINK_CB(skb).portid);
}


int netlink_init(void)
{
	struct netlink_kernel_cfg netlink_cfg;
	int ret;

	ret = netlink_register_notifier(&gf_netlink_notifier);
	if (ret)
		return ret;

	memset(&netlink_cfg, 0, sizeof(struct netlink_kernel_cfg));

	netlink_cfg.groups = 0;
	netlink_cfg.flags = 0;
	netlink_cfg.input = nl_data_ready;
	netlink_cfg.cb_mutex = NULL;

	nl_sk = netlink_kernel_create(&init_net, NETLINK_TEST,
			&netlink_cfg);

	if (!nl_sk) {
		netlink_unregister_notifier(&gf_netlink_notifier);
		pr_err("create netlink socket error\n");
		return -ENOMEM;
	}

	return 0;
}

void netlink_exit(void)
{
	if (nl_sk != NULL) {
		netlink_kernel_release(nl_sk);
		nl_sk = NULL;
		netlink_unregister_notifier(&gf_netlink_notifier);
	}
	gf_netlink_reset_peer();

	pr_info("self module exited\n");
}
