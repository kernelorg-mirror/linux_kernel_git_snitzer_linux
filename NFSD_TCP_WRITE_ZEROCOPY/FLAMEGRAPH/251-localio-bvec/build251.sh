#!/bin/bash
# build251.sh <commit> <outdir>: FLAMEGRAPH round 251, fs/nfs (nfs.ko,
# nfsv3.ko and the rest) from <commit> for tardis2's running kernel, as
# external modules against its -devel package, the commit's NFS headers
# laid over the kernel's (build-sunrpc.sh's way).  They load against the
# running sunrpc, lockd, nfs_localio and nfs_dio: <commit>'s fs/nfs is
# 558's own with round 250's and 251's commits, which change no export
# those modules use.  It only builds.
set -eu
C=${1:?build251.sh <commit> <outdir>} O=${2:?build251.sh <commit> <outdir>}
TREE=/home/serviceadmin/snitm/kernel/linux
KB=/lib/modules/$(uname -r)/build
rm -rf $O; mkdir -p $O
git -C $TREE archive $C fs/nfs include/linux/nfs_page.h include/linux/nfs_fs.h include/linux/nfs_xdr.h include/linux/nfs_fs_sb.h include/linux/nfslocalio.h | tar -x -C $O
mkdir -p $O/inc/linux; mv $O/include/linux/* $O/inc/linux/
if [ ! -e $KB/vmlinux ] && [ -e /sys/kernel/btf/vmlinux ]; then
	ln -s /sys/kernel/btf/vmlinux $KB/vmlinux
	trap 'rm -f $KB/vmlinux' EXIT
fi
make -C $KB M=$O/fs/nfs NOSTDINC_FLAGS="-nostdinc -I$O/inc" -j$(nproc) modules > $O/build.log 2>&1 ||
	{ echo "build failed:"; grep -i -m5 error $O/build.log; exit 1; }
echo "$C $(git -C $TREE log -1 --format=%s $C)" > $O/COMMIT
find $O/fs/nfs -name '*.o' -o -name '.*.cmd' | xargs rm -f
echo "built $O: nfs $(modinfo -F srcversion $O/fs/nfs/nfs.ko), $(grep -c -i 'warning:' $O/build.log) warnings; $(modinfo -F vermagic $O/fs/nfs/nfs.ko)"
