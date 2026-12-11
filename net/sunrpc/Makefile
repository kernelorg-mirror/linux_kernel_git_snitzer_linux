# SPDX-License-Identifier: GPL-2.0
#
# Makefile for Linux kernel SUN RPC
#


obj-$(CONFIG_SUNRPC) += sunrpc.o
obj-$(CONFIG_SUNRPC_GSS) += auth_gss/
obj-$(CONFIG_SUNRPC_XPRT_RDMA) += xprtrdma/

# KUnit suites are built as standalone modules (not linked into sunrpc.o) so the
# production sunrpc module carries no dependency on kunit.
obj-$(CONFIG_SUNRPC_XDR_KUNIT_TEST) += xdr_kunit.o
obj-$(CONFIG_SUNRPC_SVCSOCK_KUNIT_TEST) += svcsock_kunit.o
obj-$(CONFIG_SUNRPC_SVC_POOL_KUNIT_TEST) += svc_pool_kunit.o
obj-$(CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST) += svc_rtc_kunit.o
obj-$(CONFIG_SUNRPC_CACHE_KUNIT_TEST) += cache_kunit.o
obj-$(CONFIG_SUNRPC_REPLY_RECYCLE_KUNIT_TEST) += svc_reply_recycle_kunit.o
obj-$(CONFIG_SUNRPC_SVCAUTH_UNIX_KUNIT_TEST) += svcauth_unix_kunit.o
obj-$(CONFIG_SUNRPC_SCHED_KUNIT_TEST) += sched_kunit.o
obj-$(CONFIG_SUNRPC_XPRT_KUNIT_TEST) += xprt_kunit.o
obj-$(CONFIG_SUNRPC_XPRT_SLOT_KUNIT_TEST) += xprt_slot_kunit.o
obj-$(CONFIG_SUNRPC_AUTH_UNIX_KUNIT_TEST) += auth_unix_kunit.o

sunrpc-y := clnt.o xprt.o socklib.o xprtsock.o sched.o \
	    auth.o auth_null.o auth_tls.o auth_unix.o \
	    svc.o svcsock.o svcauth.o svcauth_unix.o \
	    addr.o rpcb_clnt.o timer.o xdr.o \
	    sunrpc_syms.o cache.o rpc_pipe.o sysfs.o \
	    svc_xprt.o \
	    xprtmultipath.o netlink.o
sunrpc-$(CONFIG_SUNRPC_DEBUG) += debugfs.o
sunrpc-$(CONFIG_SUNRPC_BACKCHANNEL) += backchannel_rqst.o
sunrpc-$(CONFIG_PROC_FS) += stats.o
sunrpc-$(CONFIG_SYSCTL) += sysctl.o

obj-$(CONFIG_SUNRPC_KUNIT_TEST) += sunrpc_kunit.o
sunrpc_kunit-y := tests/xdr_kunit.o
