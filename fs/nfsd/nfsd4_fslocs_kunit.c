// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the fs_locations attribute: an export with no refer= or
 * replicas= names this server, by its listeners' addresses or, for a
 * wildcard listener, its net's interface addresses, at a rootpath equal to
 * fs_root; an export with refer= encodes exactly as it always has.
 *
 * Each test has its own RPC service (nfsd_kunit_svc.h) and two test
 * interfaces in init_net, each on a KUnit bus device as a NIC is on its
 * bus: fslt0, up, with two IPv4 and two IPv6 addresses and one link-local
 * address of each family, and fslt1, down, with one IPv4 address.
 * Addresses are added through rtnetlink, as "ip addr add" adds them, so
 * that a modular nfsd can run this.  A request lists only its own family,
 * so each case encodes for the family it checks.  A wildcard listener also
 * lists any other interface's addresses, so those cases check membership,
 * not the count.
 *
 * The suite is named under "sunrpc" so that the sunrpc* KUnit boot runs it.
 */
#include <kunit/device.h>
#include <kunit/test.h>

#include <linux/etherdevice.h>
#include <linux/inetdevice.h>
#include <linux/namei.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/sizes.h>
#include <net/netlink.h>

#include "nfsd.h"
#include "export.h"
#include "nfsd_kunit_svc.h"
#include "xdr4.h"

#define FSLT_PROGRAM	0x2000f10c
#define FSLT_VERSION	4
/* A reply in one kvec: room for a capped self location. */
#define FSLT_REPLY	PAGE_SIZE
/* A reply in a short head kvec and pages, as nfsd's is. */
#define FSLT_HEAD	48
#define FSLT_PAGES	2
/* Room to parse more servers than the encoder's cap. */
#define FSLT_SERVERS	32
/* Room for the bytes a test builds to compare with a reply. */
#define FSLT_WANT	128

/* The export, a directory below the fsid=0 export at "/". */
#define FSLT_EXPORT	"fslocs"

/* The test interfaces: up, and down. */
#define FSLT_DEV_UP	"fslt0"
#define FSLT_DEV_DOWN	"fslt1"

/*
 * Interfaces with no bus device, standing in for a dummy, veth or tun,
 * and for a bond, VLAN, macvlan or bridge stacked through upper links.
 */
#define FSLT_DEV_VIRT	"fslt2"
#define FSLT_DEV_LOWER	"fslt3"
#define FSLT_DEV_MID	"fslt4"
#define FSLT_DEV_UPPER	"fslt5"

/* FSLT_DEV_UP's addresses, then FSLT_DEV_DOWN's. */
#define FSLT_V4_A	"192.0.2.10"
#define FSLT_V4_B	"192.0.2.11"
#define FSLT_V4_LL	"169.254.7.7"
#define FSLT_V6_A	"2001:db8::10"
#define FSLT_V6_B	"2001:db8::11"
#define FSLT_V6_LL	"fe80::10"
#define FSLT_V4_DOWN	"198.51.100.1"
/* The address of an up interface with no bus device below it. */
#define FSLT_V4_VIRT	"203.0.113.1"
/* The address of an up interface stacked over one with a bus device. */
#define FSLT_V4_UPPER	"203.0.113.2"
/* Added without nodad, so still tentative when the test encodes. */
#define FSLT_V6_DAD	"2001:db8::12"
/* The cap case's extra addresses: eight non-zero groups, numbered from 1. */
#define FSLT_V6_MORE	"2001:db8:1111:2222:3333:4444:5555:f%03x"

#define FSLT_V4_LO	"127.0.0.1"
#define FSLT_V6_LO	"::1"
#define FSLT_V4_ANY	"0.0.0.0"
#define FSLT_V6_ANY	"::"

/* A refer= location: a bracketed IPv6 host, a name, and a path. */
#define FSLT_REFER_NAME	"198.51.100"
#define FSLT_REFER_DIR1	"a"
#define FSLT_REFER_DIR2	"b"

/* Any v4.1+ minor version lists the self location; v4.0 does not. */
#define FSLT_MINOR_V40	0
#define FSLT_MINOR_V41	1

static const struct svc_version fslt_version = {
	.vs_vers	= FSLT_VERSION,
	.vs_xdrsize	= NFS4_SVC_XDRSIZE,
	.vs_hidden	= true,
};

static const struct svc_version *fslt_versions[] = {
	[FSLT_VERSION] = &fslt_version,
};

static struct svc_program fslt_program = {
	.pg_prog	= FSLT_PROGRAM,
	.pg_lovers	= FSLT_VERSION,
	.pg_hivers	= FSLT_VERSION,
	.pg_nvers	= ARRAY_SIZE(fslt_versions),
	.pg_vers	= fslt_versions,
	.pg_name	= "nfsd4-fslocs-kunit",
	.pg_rpcbind_set	= svc_generic_rpcbind_set,
};

struct fslt {
	struct path	root;		/* the fsid=0 export */
	struct path	path;		/* the export: root/fslocs */
};

/* Bytes a test expects, built from the fixtures above. */
struct fslt_want {
	u8		b[FSLT_WANT];
	unsigned int	len;
};

/* What a test reads back: one fs_locations4. */
struct fslt_reply {
	const u8	*fs_root;
	unsigned int	fs_root_len;
	u32		nlocations;
	u32		nservers;
	const char	*server[FSLT_SERVERS];
	u32		server_len[FSLT_SERVERS];
	const u8	*rootpath;
	unsigned int	rootpath_len;
};

static netdev_tx_t fslt_xmit(struct sk_buff *skb, struct net_device *dev)
{
	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops fslt_netdev_ops = {
	.ndo_start_xmit	= fslt_xmit,
};

static void fslt_dev_free(void *data)
{
	struct net_device *dev = data;

	unregister_netdev(dev);
	free_netdev(dev);
}

/*
 * A test interface; with @parent, on a KUnit bus device, which is
 * registered first so that it is unregistered after the interface.
 */
static struct net_device *fslt_dev(struct kunit *test, const char *name,
				   bool up, bool parent)
{
	struct device *bus = NULL;
	struct net_device *dev;

	if (parent) {
		bus = kunit_device_register(test, name);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, bus);
	}
	dev = alloc_netdev(0, name, NET_NAME_USER, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	dev->netdev_ops = &fslt_netdev_ops;
	eth_hw_addr_random(dev);
	SET_NETDEV_DEV(dev, bus);
	if (register_netdev(dev)) {
		free_netdev(dev);
		KUNIT_FAIL_AND_ABORT(test, "register_netdev(%s)", name);
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, fslt_dev_free,
							dev), 0);
	if (up) {
		rtnl_lock();
		KUNIT_EXPECT_EQ(test, dev_change_flags(dev, dev->flags | IFF_UP,
						       NULL), 0);
		rtnl_unlock();
	}
	return dev;
}

static void fslt_unlink(void *data)
{
	struct net_device **link = data;

	rtnl_lock();
	netdev_upper_dev_unlink(link[0], link[1]);
	rtnl_unlock();
}

/*
 * Stack @upper on @lower, as a VLAN or bond driver links them.  Called
 * after both are registered, so that the unlink runs before either
 * unregisters.
 */
static void fslt_link(struct kunit *test, struct net_device *lower,
		      struct net_device *upper)
{
	struct net_device **link = kunit_kcalloc(test, 2, sizeof(*link),
						 GFP_KERNEL);
	int err;

	KUNIT_ASSERT_NOT_NULL(test, link);
	link[0] = lower;
	link[1] = upper;
	rtnl_lock();
	err = netdev_upper_dev_link(lower, upper, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, fslt_unlink,
							link), 0);
}

/*
 * Add @a, /24 or /64, with @ifa_flags to interface @ifindex as "ip addr
 * add" would: an RTM_NEWADDR from a kernel socket, addressed to the kernel
 * so that it is checked against this thread's capabilities.  IFA_LOCAL
 * alone names the address for either family.
 */
static void fslt_addr(struct kunit *test, int ifindex, const char *a,
		      u32 ifa_flags)
{
	struct {
		struct nlmsghdr		nh;
		struct ifaddrmsg	ifa;
		struct nlattr		flags_nla;
		u32			flags;
		struct nlattr		local_nla;
		union {
			struct in_addr	v4;
			struct in6_addr	v6;
		} local;
	} req = {
		.nh.nlmsg_type		= RTM_NEWADDR,
		.nh.nlmsg_flags		= NLM_F_REQUEST | NLM_F_ACK |
					  NLM_F_CREATE | NLM_F_EXCL,
		.ifa.ifa_index		= ifindex,
		.flags_nla.nla_type	= IFA_FLAGS,
		.flags_nla.nla_len	= NLA_HDRLEN + sizeof(req.flags),
		.flags			= ifa_flags,
		.local_nla.nla_type	= IFA_LOCAL,
	};
	struct {
		struct nlmsghdr		nh;
		struct nlmsgerr		err;
	} ack = {};
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	struct msghdr msg = {
		.msg_name	= &kernel,
		.msg_namelen	= sizeof(kernel),
	};
	struct kvec iov;
	struct socket *sock;
	unsigned int alen;
	int ret;

	/* The members are the message's netlink framing, without padding. */
	BUILD_BUG_ON(offsetof(typeof(req), flags_nla) !=
		     NLMSG_LENGTH(sizeof(req.ifa)));
	BUILD_BUG_ON(offsetof(typeof(req), local_nla) !=
		     offsetof(typeof(req), flags_nla) +
		     NLA_ALIGN(NLA_HDRLEN + sizeof(req.flags)));
	BUILD_BUG_ON(offsetof(typeof(req), local) !=
		     offsetof(typeof(req), local_nla) + NLA_HDRLEN);

	if (strchr(a, ':')) {
		KUNIT_ASSERT_EQ(test, in6_pton(a, -1, req.local.v6.s6_addr, -1,
					       NULL), 1);
		req.ifa.ifa_family = AF_INET6;
		req.ifa.ifa_prefixlen = 64;
		alen = sizeof(req.local.v6);
	} else {
		KUNIT_ASSERT_EQ(test, in4_pton(a, -1, (u8 *)&req.local.v4, -1,
					       NULL), 1);
		req.ifa.ifa_family = AF_INET;
		req.ifa.ifa_prefixlen = 24;
		alen = sizeof(req.local.v4);
	}
	req.local_nla.nla_len = NLA_HDRLEN + alen;
	req.nh.nlmsg_len = offsetof(typeof(req), local) + alen;

	ret = sock_create_kern(&init_net, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE,
			       &sock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	iov.iov_base = &req;
	iov.iov_len = req.nh.nlmsg_len;
	ret = kernel_sendmsg(sock, &msg, &iov, 1, iov.iov_len);
	if (ret == iov.iov_len) {
		/* rtnetlink answered within the send. */
		memset(&msg, 0, sizeof(msg));
		iov.iov_base = &ack;
		iov.iov_len = sizeof(ack);
		ret = kernel_recvmsg(sock, &msg, &iov, 1, sizeof(ack),
				     MSG_DONTWAIT);
	}
	sock_release(sock);
	KUNIT_ASSERT_EQ_MSG(test, ret, (int)sizeof(ack), "RTM_NEWADDR %s", a);
	KUNIT_ASSERT_EQ(test, ack.nh.nlmsg_type, NLMSG_ERROR);
	KUNIT_ASSERT_EQ_MSG(test, ack.err.error, 0, "%s refused", a);
}

static void fslt_lo_down(void *data)
{
	rtnl_lock();
	dev_close(data);
	rtnl_unlock();
}

/* A built-in KUnit run starts before anything brings up lo. */
static void fslt_lo_up(struct kunit *test)
{
	struct net_device *lo = init_net.loopback_dev;
	int err;

	if (netif_running(lo))
		return;
	rtnl_lock();
	err = dev_open(lo, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, err, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, fslt_lo_down, lo),
			0);
}

/* A TCP listener on @a, port chosen by the kernel. */
static void fslt_listen(struct kunit *test, const char *a)
{
	struct nfsd_kunit_env *env = test->priv;
	struct sockaddr_storage ss = {};
	int port;

	if (strchr(a, ':')) {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&ss;

		sin6->sin6_family = AF_INET6;
		KUNIT_ASSERT_EQ(test, in6_pton(a, -1, sin6->sin6_addr.s6_addr,
					       -1, NULL), 1);
	} else {
		struct sockaddr_in *sin = (struct sockaddr_in *)&ss;

		sin->sin_family = AF_INET;
		KUNIT_ASSERT_EQ(test, in4_pton(a, -1, (u8 *)&sin->sin_addr,
					       -1, NULL), 1);
	}
	port = svc_xprt_create_from_sa(env->serv, "tcp", &init_net,
				       (struct sockaddr *)&ss,
				       SVC_SOCK_ANONYMOUS, current_cred());
	KUNIT_ASSERT_GT_MSG(test, port, 0, "listen on %s", a);
}

static void fslt_put_path(void *data)
{
	path_put(data);
}

/* The fsid=0 export at "/", and the export below it. */
static struct fslt *fslt_paths(struct kunit *test)
{
	struct fslt *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_EQ(test, kern_path("/", 0, &t->root), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, fslt_put_path,
							&t->root), 0);
	t->path.dentry = d_alloc_name(t->root.dentry, FSLT_EXPORT);
	KUNIT_ASSERT_NOT_NULL(test, t->path.dentry);
	t->path.mnt = mntget(t->root.mnt);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, fslt_put_path,
							&t->path), 0);
	return t;
}

static int fslt_init(struct kunit *test)
{
	int up, down;

	/* Before the service binds 127.0.0.1; closed after it is gone. */
	fslt_lo_up(test);
	nfsd_kunit_env_init(test, &fslt_program);

	up = fslt_dev(test, FSLT_DEV_UP, true, true)->ifindex;
	fslt_addr(test, up, FSLT_V4_A, IFA_F_NODAD);
	fslt_addr(test, up, FSLT_V4_B, IFA_F_NODAD);
	fslt_addr(test, up, FSLT_V4_LL, IFA_F_NODAD);
	fslt_addr(test, up, FSLT_V6_A, IFA_F_NODAD);
	fslt_addr(test, up, FSLT_V6_B, IFA_F_NODAD);
	fslt_addr(test, up, FSLT_V6_LL, IFA_F_NODAD);
	down = fslt_dev(test, FSLT_DEV_DOWN, false, true)->ifindex;
	fslt_addr(test, down, FSLT_V4_DOWN, IFA_F_NODAD);
	return 0;
}

/*
 * FSLT_DEV_UP's ifindex, looked up without taking a reference: fslt_init()
 * registered the device and its deferred unregister runs after the test.
 */
static int fslt_up_ifindex(struct kunit *test)
{
	struct net_device *dev;
	int ifindex = 0;

	rtnl_lock();
	dev = __dev_get_by_name(&init_net, FSLT_DEV_UP);
	if (dev)
		ifindex = dev->ifindex;
	rtnl_unlock();
	KUNIT_ASSERT_GT(test, ifindex, 0);
	return ifindex;
}

static void fslt_want_u32(struct kunit *test, struct fslt_want *w, u32 v)
{
	__be32 x = cpu_to_be32(v);

	KUNIT_ASSERT_LE(test, w->len + XDR_UNIT, sizeof(w->b));
	memcpy(w->b + w->len, &x, XDR_UNIT);
	w->len += XDR_UNIT;
}

/* An opaque<> or utf8str: length, bytes, zero padding. */
static void fslt_want_str(struct kunit *test, struct fslt_want *w,
			  const char *s)
{
	u32 n = strlen(s);

	fslt_want_u32(test, w, n);
	KUNIT_ASSERT_LE(test, w->len + xdr_align_size(n), sizeof(w->b));
	memcpy(w->b + w->len, s, n);
	w->len += xdr_align_size(n);
}

/* fs_root, and the rootpath of a self location: the export's pathname4. */
static void fslt_want_export(struct kunit *test, struct fslt_want *w)
{
	fslt_want_u32(test, w, 1);
	fslt_want_str(test, w, FSLT_EXPORT);
}

static u32 fslt_u32(struct kunit *test, const u8 *buf, unsigned int len,
		    unsigned int *off)
{
	__be32 v;

	KUNIT_ASSERT_LE(test, *off + XDR_UNIT, len);
	memcpy(&v, buf + *off, XDR_UNIT);
	*off += XDR_UNIT;
	return be32_to_cpu(v);
}

/* Skip a component4<>; return where it began. */
static const u8 *fslt_pathname(struct kunit *test, const u8 *buf,
			       unsigned int len, unsigned int *off,
			       unsigned int *plen)
{
	unsigned int start = *off;
	u32 n = fslt_u32(test, buf, len, off);

	while (n--) {
		*off += xdr_align_size(fslt_u32(test, buf, len, off));
		KUNIT_ASSERT_LE(test, *off, len);
	}
	*plen = *off - start;
	return buf + start;
}

/* An encoded fs_locations4, in one piece. */
struct fslt_raw {
	const u8	*p;
	unsigned int	len;
};

static void fslt_free_page(void *page)
{
	__free_page(page);
}

/*
 * Encode @t's export with @fslocs for a request of @minorversion from a client
 * of @family, as nfsd4_encode_fs_locations4() does.  With @split, the reply is
 * a filled head kvec and FSLT_PAGES pages, as svcxdr_init_encode() sets one up,
 * and the encoding starts @split bytes before the end of page 0; without, it is
 * one kvec.
 */
static struct fslt_raw fslt_encode_raw(struct kunit *test, struct fslt *t,
				       u32 minorversion, int family,
				       struct nfsd4_fs_locations *fslocs,
				       unsigned int split)
{
	struct svc_rqst *rqstp = nfsd_kunit_rqst(test);
	unsigned int size = split ? FSLT_HEAD : FSLT_REPLY;
	struct xdr_stream xdr;
	struct fslt_raw raw;
	struct xdr_buf *buf;
	unsigned int start;
	u8 *p, *flat;
	u32 i;

	buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	p = kunit_kzalloc(test, size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, p);
	xdr_buf_init(buf, p, size);
	buf->head[0].iov_len = 0;
	xdr_init_encode(&xdr, buf, NULL, NULL);
	if (split) {
		struct page **pages;

		KUNIT_ASSERT_LE(test, split, PAGE_SIZE);
		pages = kunit_kcalloc(test, FSLT_PAGES, sizeof(*pages),
				      GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, pages);
		for (i = 0; i < FSLT_PAGES; i++) {
			pages[i] = alloc_page(GFP_KERNEL);
			KUNIT_ASSERT_NOT_NULL(test, pages[i]);
			KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
					fslt_free_page, pages[i]), 0);
		}
		buf->pages = pages;
		buf->buflen += FSLT_PAGES * PAGE_SIZE;
		xdr.page_ptr = buf->pages - 1;
		KUNIT_ASSERT_NOT_NULL(test, xdr_reserve_space(&xdr, size));
		KUNIT_ASSERT_NOT_NULL(test, xdr_reserve_space(&xdr,
							      PAGE_SIZE - split));
	}
	start = buf->len;
	KUNIT_ASSERT_EQ(test, be32_to_cpu(nfsd4_encode_fs_locations_at(&xdr,
				rqstp->rq_server, minorversion, family,
				&t->root, &t->path, fslocs)), 0);
	/* As the compound encoder does once the attribute is done. */
	xdr_commit_encode(&xdr);
	raw.len = buf->len - start;
	if (!split) {
		raw.p = p;
		return raw;
	}
	flat = kunit_kmalloc(test, raw.len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, flat);
	KUNIT_ASSERT_EQ(test, read_bytes_from_xdr_buf(buf, start, flat,
						      raw.len), 0);
	raw.p = flat;
	return raw;
}

static void fslt_expect_bytes(struct kunit *test, struct fslt_raw raw,
			      const struct fslt_want *w)
{
	KUNIT_ASSERT_EQ(test, raw.len, w->len);
	KUNIT_EXPECT_MEMEQ(test, raw.p, w->b, w->len);
}

/*
 * A v4.1+ encoding of @t's export with @fslocs for a client of @family,
 * split as for fslt_encode_raw(), parsed: one fs_location4.
 */
static struct fslt_reply *fslt_encode(struct kunit *test, struct fslt *t,
				      int family,
				      struct nfsd4_fs_locations *fslocs,
				      unsigned int split)
{
	struct fslt_reply *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	struct fslt_raw raw;
	unsigned int off = 0;
	u32 i;

	KUNIT_ASSERT_NOT_NULL(test, r);
	raw = fslt_encode_raw(test, t, FSLT_MINOR_V41, family, fslocs, split);

	r->fs_root = fslt_pathname(test, raw.p, raw.len, &off, &r->fs_root_len);
	r->nlocations = fslt_u32(test, raw.p, raw.len, &off);
	KUNIT_ASSERT_EQ(test, r->nlocations, 1);
	r->nservers = fslt_u32(test, raw.p, raw.len, &off);
	KUNIT_ASSERT_LE(test, r->nservers, ARRAY_SIZE(r->server));
	for (i = 0; i < r->nservers; i++) {
		r->server_len[i] = fslt_u32(test, raw.p, raw.len, &off);
		r->server[i] = (const char *)raw.p + off;
		off += xdr_align_size(r->server_len[i]);
		KUNIT_ASSERT_LE(test, off, raw.len);
	}
	r->rootpath = fslt_pathname(test, raw.p, raw.len, &off,
				    &r->rootpath_len);
	KUNIT_EXPECT_EQ(test, off, raw.len);
	return r;
}

static bool fslt_is(const struct fslt_reply *r, u32 i, const char *name)
{
	return r->server_len[i] == strlen(name) &&
	       !memcmp(r->server[i], name, r->server_len[i]);
}

/*
 * server<> lists each of @names, all of @family, no address of the other
 * family, no address twice, and none of the suite's loopback, link-local,
 * down-interface or virtual-interface addresses.  A wildcard listener also
 * lists whatever else init_net has, so only @exact pins the count.
 */
static void fslt_expect_servers(struct kunit *test, const struct fslt_reply *r,
				int family, const char * const *names, u32 n,
				bool exact)
{
	static const char * const never[] = {
		FSLT_V4_LO, FSLT_V4_LL, FSLT_V4_DOWN, FSLT_V4_VIRT, FSLT_V6_LO,
		FSLT_V6_LL, FSLT_V6_DAD,
	};
	u32 i, j;

	if (exact)
		KUNIT_EXPECT_EQ(test, r->nservers, n);
	for (i = 0; i < r->nservers; i++) {
		bool v6 = memchr(r->server[i], ':', r->server_len[i]);

		KUNIT_EXPECT_EQ_MSG(test, v6, family == AF_INET6,
				    "%.*s is not of the request's family",
				    r->server_len[i], r->server[i]);
		for (j = 0; j < i; j++)
			KUNIT_EXPECT_FALSE_MSG(test, r->server_len[j] ==
					r->server_len[i] && !memcmp(r->server[j],
					r->server[i], r->server_len[i]),
					"%.*s listed twice", r->server_len[i],
					r->server[i]);
		for (j = 0; j < ARRAY_SIZE(never); j++)
			KUNIT_EXPECT_FALSE_MSG(test, fslt_is(r, i, never[j]),
					       "%s listed", never[j]);
	}
	for (i = 0; i < n; i++) {
		bool found = false;

		for (j = 0; j < r->nservers; j++)
			found |= fslt_is(r, j, names[i]);
		KUNIT_EXPECT_TRUE_MSG(test, found, "server<> lacks %s",
				      names[i]);
	}
}

static void fslt_expect_self(struct kunit *test, const struct fslt_reply *r)
{
	struct fslt_want w = {};

	fslt_want_export(test, &w);
	KUNIT_ASSERT_EQ(test, r->fs_root_len, w.len);
	KUNIT_EXPECT_MEMEQ(test, r->fs_root, w.b, w.len);
	/* The client trunks only to a location whose rootpath is fs_root. */
	KUNIT_ASSERT_EQ(test, r->rootpath_len, r->fs_root_len);
	KUNIT_EXPECT_MEMEQ(test, r->rootpath, r->fs_root, r->fs_root_len);
}

/*
 * Wildcard listeners: every address of the request's family on every up,
 * non-loopback interface with a bus device, without 169.254/16,
 * fe80::/10, a tentative IPv6 address, or the down fslt1's address.
 */
static void fslt_wildcard_test(struct kunit *test)
{
	static const char * const want4[] = { FSLT_V4_A, FSLT_V4_B };
	static const char * const want6[] = { FSLT_V6_A, FSLT_V6_B };
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct fslt_reply *r;

	fslt_listen(test, FSLT_V4_ANY);
	fslt_listen(test, FSLT_V6_ANY);
	/* DAD takes at least a retransmit interval, so this is tentative. */
	fslt_addr(test, fslt_up_ifindex(test), FSLT_V6_DAD, 0);
	r = fslt_encode(test, t, AF_INET, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET, want4, ARRAY_SIZE(want4), false);
	r = fslt_encode(test, t, AF_INET6, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET6, want6, ARRAY_SIZE(want6), false);
}

/*
 * Specific binds list their own address, once however many listeners
 * share it, and only to a request of its family; the suite's own
 * 127.0.0.1 listener is not listed.
 */
static void fslt_specific_test(struct kunit *test)
{
	static const char * const want4[] = { FSLT_V4_B };
	static const char * const want6[] = { FSLT_V6_A };
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct fslt_reply *r;

	fslt_listen(test, FSLT_V4_B);
	fslt_listen(test, FSLT_V4_B);
	fslt_listen(test, FSLT_V6_A);
	r = fslt_encode(test, t, AF_INET, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET, want4, ARRAY_SIZE(want4), true);
	r = fslt_encode(test, t, AF_INET6, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET6, want6, ARRAY_SIZE(want6), true);
}

/*
 * A wildcard and specific binds together: each address once.  The IPv6
 * request has only the specific IPv6 bind, so its list is exactly that.
 */
static void fslt_mixed_test(struct kunit *test)
{
	static const char * const want4[] = { FSLT_V4_A, FSLT_V4_B };
	static const char * const want6[] = { FSLT_V6_A };
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct fslt_reply *r;

	fslt_listen(test, FSLT_V4_B);
	fslt_listen(test, FSLT_V4_ANY);
	fslt_listen(test, FSLT_V6_A);
	r = fslt_encode(test, t, AF_INET, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET, want4, ARRAY_SIZE(want4), false);
	r = fslt_encode(test, t, AF_INET6, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET6, want6, ARRAY_SIZE(want6), true);
}

/*
 * A refer= export encodes as it always has, whatever the listeners; its
 * bracketed IPv6 host goes on the wire unbracketed, as this server's own
 * IPv6 addresses do.
 */
static void fslt_refer_test(struct kunit *test)
{
	static const char * const self6[] = { FSLT_V6_A };
	char hosts[] = "[" FSLT_V6_A "]:" FSLT_REFER_NAME;
	char path[] = "/" FSLT_REFER_DIR1 "/" FSLT_REFER_DIR2;
	struct nfsd4_fs_location loc = { .hosts = hosts, .path = path };
	struct nfsd4_fs_locations refer = {
		.locations = &loc,
		.locations_count = 1,
	};
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct fslt_reply *self;
	struct fslt_want w = {};

	fslt_want_export(test, &w);
	fslt_want_u32(test, &w, 1);			/* locations */
	fslt_want_u32(test, &w, 2);			/* server<> */
	fslt_want_str(test, &w, FSLT_V6_A);
	fslt_want_str(test, &w, FSLT_REFER_NAME);
	fslt_want_u32(test, &w, 2);			/* rootpath */
	fslt_want_str(test, &w, FSLT_REFER_DIR1);
	fslt_want_str(test, &w, FSLT_REFER_DIR2);

	fslt_listen(test, FSLT_V4_ANY);
	fslt_listen(test, FSLT_V6_A);
	fslt_expect_bytes(test, fslt_encode_raw(test, t, FSLT_MINOR_V41,
						AF_INET6, &refer, 0), &w);

	/* The same IPv6 host, as the self location spells it. */
	self = fslt_encode(test, t, AF_INET6, &none, 0);
	fslt_expect_servers(test, self, AF_INET6, self6, ARRAY_SIZE(self6),
			    true);
}

/*
 * fs_root, then no location: what an export with no refer= or replicas=
 * answered before, and still answers when there is no address to name.
 */
static void fslt_want_none(struct kunit *test, struct fslt_want *w)
{
	fslt_want_export(test, w);
	fslt_want_u32(test, w, 0);
}

/* A v4.0 client does not trunk, so its reply is unchanged. */
static void fslt_v40_test(struct kunit *test)
{
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct fslt_want w = {};

	fslt_want_none(test, &w);
	fslt_listen(test, FSLT_V4_ANY);
	fslt_listen(test, FSLT_V6_ANY);
	fslt_expect_bytes(test, fslt_encode_raw(test, t, FSLT_MINOR_V40,
						AF_INET, &none, 0), &w);
}

/*
 * The suite's own 127.0.0.1 listener names no address, so there is no
 * location, not one with an empty server<>.
 */
static void fslt_no_address_test(struct kunit *test)
{
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct fslt_want w = {};

	fslt_want_none(test, &w);
	fslt_expect_bytes(test, fslt_encode_raw(test, t, FSLT_MINOR_V41,
						AF_INET, &none, 0), &w);
}

/*
 * A reply in a head kvec and pages, as nfsd's is.  With no address, the
 * two rolled-back words sit on either side of the page boundary; with
 * specific binds, the boundary falls one word into server<>'s first name.
 */
static void fslt_pages_test(struct kunit *test)
{
	static const char * const want4[] = { FSLT_V4_B };
	static const char * const want6[] = { FSLT_V6_A };
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct fslt_want w = {};
	struct fslt_reply *r;

	/* fs_root and the location count end page 0. */
	fslt_want_none(test, &w);
	fslt_expect_bytes(test, fslt_encode_raw(test, t, FSLT_MINOR_V41,
						AF_INET, &none, w.len), &w);

	/* Twice, so that the duplicate is read back across the boundary. */
	fslt_listen(test, FSLT_V4_B);
	fslt_listen(test, FSLT_V4_B);
	fslt_listen(test, FSLT_V6_A);
	/* So do server<>'s count, the first name's length and first word. */
	r = fslt_encode(test, t, AF_INET, &none, w.len + 3 * XDR_UNIT);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET, want4, ARRAY_SIZE(want4), true);
	r = fslt_encode(test, t, AF_INET6, &none, w.len + 3 * XDR_UNIT);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET6, want6, ARRAY_SIZE(want6), true);
}

/*
 * More qualifying addresses than the cap, full length: exactly the cap
 * are listed, each once, and server<> fits a 4K client's page (SZ_4K)
 * beside the two pathnames.
 */
static void fslt_cap_test(struct kunit *test)
{
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	int up = fslt_up_ifindex(test);
	char a[INET6_ADDRSTRLEN];
	unsigned int len = XDR_UNIT;	/* server<>'s count */
	struct fslt_reply *r;
	u32 i;

	for (i = 1; i <= nfsd4_fs_locations_self_max; i++) {
		snprintf(a, sizeof(a), FSLT_V6_MORE, i);
		fslt_addr(test, up, a, IFA_F_NODAD);
	}
	fslt_listen(test, FSLT_V6_ANY);
	r = fslt_encode(test, t, AF_INET6, &none, 0);
	fslt_expect_self(test, r);
	KUNIT_EXPECT_EQ(test, r->nservers, nfsd4_fs_locations_self_max);
	fslt_expect_servers(test, r, AF_INET6, NULL, 0, false);
	for (i = 0; i < r->nservers; i++)
		len += XDR_UNIT + xdr_align_size(r->server_len[i]);
	KUNIT_EXPECT_LE(test, len,
			SZ_4K - r->fs_root_len - r->rootpath_len);
}

/*
 * An up interface with no bus device, as a dummy, veth or tun has, is
 * not listed; fslt0 still is.
 */
static void fslt_virtual_test(struct kunit *test)
{
	static const char * const want[] = { FSLT_V4_A, FSLT_V4_B };
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct net_device *virt;
	struct fslt_reply *r;

	virt = fslt_dev(test, FSLT_DEV_VIRT, true, false);
	fslt_addr(test, virt->ifindex, FSLT_V4_VIRT, IFA_F_NODAD);
	fslt_listen(test, FSLT_V4_ANY);
	r = fslt_encode(test, t, AF_INET, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET, want, ARRAY_SIZE(want), false);
}

/*
 * An interface stacked two deep over one with a bus device, as a VLAN on
 * a bond of NICs is, is listed although neither it nor the middle
 * interface has a bus device.
 */
static void fslt_stacked_test(struct kunit *test)
{
	static const char * const want[] = {
		FSLT_V4_A, FSLT_V4_B, FSLT_V4_UPPER,
	};
	struct net_device *lower, *mid, *upper;
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct fslt_reply *r;

	lower = fslt_dev(test, FSLT_DEV_LOWER, false, true);
	mid = fslt_dev(test, FSLT_DEV_MID, false, false);
	upper = fslt_dev(test, FSLT_DEV_UPPER, true, false);
	fslt_link(test, lower, mid);
	fslt_link(test, mid, upper);
	fslt_addr(test, upper->ifindex, FSLT_V4_UPPER, IFA_F_NODAD);
	fslt_listen(test, FSLT_V4_ANY);
	r = fslt_encode(test, t, AF_INET, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET, want, ARRAY_SIZE(want), false);
}

/*
 * An interface stacked over one with no bus device, as a bridge whose
 * only port is a veth is, is not listed.
 */
static void fslt_stacked_virtual_test(struct kunit *test)
{
	static const char * const want[] = { FSLT_V4_A, FSLT_V4_B };
	struct nfsd4_fs_locations none = {};
	struct fslt *t = fslt_paths(test);
	struct net_device *lower, *upper;
	struct fslt_reply *r;

	lower = fslt_dev(test, FSLT_DEV_LOWER, true, false);
	upper = fslt_dev(test, FSLT_DEV_UPPER, true, false);
	fslt_link(test, lower, upper);
	fslt_addr(test, upper->ifindex, FSLT_V4_VIRT, IFA_F_NODAD);
	fslt_listen(test, FSLT_V4_ANY);
	r = fslt_encode(test, t, AF_INET, &none, 0);
	fslt_expect_self(test, r);
	fslt_expect_servers(test, r, AF_INET, want, ARRAY_SIZE(want), false);
}

static struct kunit_case fslt_cases[] = {
	KUNIT_CASE(fslt_wildcard_test),
	KUNIT_CASE(fslt_specific_test),
	KUNIT_CASE(fslt_mixed_test),
	KUNIT_CASE(fslt_refer_test),
	KUNIT_CASE(fslt_v40_test),
	KUNIT_CASE(fslt_no_address_test),
	KUNIT_CASE(fslt_pages_test),
	KUNIT_CASE(fslt_cap_test),
	KUNIT_CASE(fslt_virtual_test),
	KUNIT_CASE(fslt_stacked_test),
	KUNIT_CASE(fslt_stacked_virtual_test),
	{}
};

static struct kunit_suite fslt_suite = {
	.name		= "sunrpc-nfsd4-fs-locations",
	.init		= fslt_init,
	.test_cases	= fslt_cases,
};

kunit_test_suite(fslt_suite);
