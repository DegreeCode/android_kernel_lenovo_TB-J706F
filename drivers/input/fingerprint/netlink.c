/*
 * netlink interface
 *
 * Copyright (c) 2017 Goodix
 */
#include <linux/filter.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <net/sock.h>
#include <net/netlink.h>
#include "gf_spi.h"

#define MAX_MSGSIZE 32

static struct sock *nl_sk;
static DEFINE_MUTEX(session_lock);
static struct file *session_file;
static struct pid *session_tgid;
static struct sock *peer;

/*
 * The HAL calls GF_IOC_INIT on the restricted device node, then registers
 * from another thread in the same process. It can reuse that socket across
 * disable/enable cycles, so bind its lifetime to the open file.
 */
int gf_session_start(struct file *file)
{
	int ret = 0;

	if (!(file->f_mode & FMODE_WRITE) ||
	    !inode_owner_or_capable(file_inode(file)))
		return -EACCES;

	mutex_lock(&session_lock);
	if (!session_file) {
		session_file = file;
		session_tgid = get_pid(task_tgid(current));
	} else if (session_file != file || session_tgid != task_tgid(current)) {
		ret = -EBUSY;
	}
	mutex_unlock(&session_lock);
	return ret;
}

bool gf_session_owner(struct file *file)
{
	bool owner;

	mutex_lock(&session_lock);
	owner = session_file == file && session_tgid == task_tgid(current);
	mutex_unlock(&session_lock);
	return owner;
}

void gf_session_end(struct file *file)
{
	mutex_lock(&session_lock);
	if (session_file == file) {
		if (peer)
			sock_put(peer);
		peer = NULL;
		put_pid(session_tgid);
		session_tgid = NULL;
		session_file = NULL;
	}
	mutex_unlock(&session_lock);
}

int sendnlmsg(char *msg)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	long timeout = 0;
	int ret = -ENODEV;

	mutex_lock(&session_lock);
	if (!msg || !nl_sk || !peer || sock_flag(peer, SOCK_DEAD))
		goto out;

	skb = nlmsg_new(MAX_MSGSIZE, GFP_ATOMIC);
	if (!skb) {
		ret = -ENOMEM;
		goto out;
	}

	nlh = nlmsg_put(skb, 0, 0, 0, MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		ret = -EMSGSIZE;
		goto out;
	}

	memset(nlmsg_data(nlh), 0, MAX_MSGSIZE);
	*(char *)nlmsg_data(nlh) = *msg;

	/* Deliver only to the authenticated socket, even after port reuse. */
	ret = sk_filter(peer, skb);
	if (ret) {
		kfree_skb(skb);
		goto out;
	}
	/* Attach drops this ref on error and send drops it on success. */
	sock_hold(peer);
	ret = netlink_attachskb(peer, skb, &timeout, nl_sk);
	if (!ret)
		netlink_sendskb(peer, skb);
out:
	mutex_unlock(&session_lock);
	return ret;
}

static void nl_data_ready(struct sk_buff *skb)
{
	struct sock *sender = NETLINK_CB(skb).sk;

	/* The Netlink core owns skb. Registration needs no payload. */
	if (!sender || !NETLINK_CB(skb).portid ||
	    !pskb_may_pull(skb, NLMSG_HDRLEN) ||
	    !nlmsg_ok(nlmsg_hdr(skb), skb->len))
		return;

	mutex_lock(&session_lock);
	if (session_file && session_tgid == task_tgid(current)) {
		sock_hold(sender);
		if (peer)
			sock_put(peer);
		peer = sender;
	}
	mutex_unlock(&session_lock);
}

int netlink_init(void)
{
	struct netlink_kernel_cfg cfg = { .input = nl_data_ready };

	mutex_lock(&session_lock);
	nl_sk = netlink_kernel_create(&init_net, NETLINK_TEST, &cfg);
	mutex_unlock(&session_lock);
	if (!nl_sk) {
		pr_err("create netlink socket error\n");
		return 1;
	}

	return 0;
}

void netlink_exit(void)
{
	struct sock *sk;

	mutex_lock(&session_lock);
	sk = nl_sk;
	nl_sk = NULL;
	mutex_unlock(&session_lock);
	if (sk)
		netlink_kernel_release(sk);
}
