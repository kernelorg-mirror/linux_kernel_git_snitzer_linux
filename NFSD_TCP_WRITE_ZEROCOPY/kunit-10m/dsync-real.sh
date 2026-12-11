#!/bin/bash
# dsync-real.sh OUTDIR: the result of a synchronous O_DIRECT|O_DSYNC write
# on a real NFS mount.  It replaces the two fake-file cases removed from
# nfs-direct-dsync ("NFS: drop the fake-file cases of the O_DSYNC direct
# write result"): a failed sync fails the write, a good one returns the
# count, and the error is reported once.
#
# The sync step fails for a real reason.  The export's XFS is filled up, a
# buffered write on a second fd extends the file and its writeback gets
# ENOSPC, so the client's mapping records the error.  The O_DSYNC write
# then overwrites blocks that are already allocated: its WRITE succeeds,
# and only its sync (nfs_file_fsync_direct(), which reports the mapping's
# error to a file opened before it) can fail it.
#
# NFSv3 over loopback, LOCALIO off, on an XFS image of its own in /var/tmp.
# Nothing else on the host is exported or mounted by it.
set -u
O=$(realpath -m "${1:?usage: $0 OUTDIR}"); mkdir -p "$O"
L=$O/log.txt
B=/var/tmp/dsync-real
IMG=$B.img; EXP=$B/export; MNT=/mnt/dsync-real
say() { echo "$(date +%T) $*" | tee -a "$L"; }

cleanup() {
	# Free the space first, so that the buffered write's pages can be
	# written back and the unmount does not wait on them.
	rm -f "$EXP/filler"
	sync
	umount "$MNT" 2> /dev/null || umount -l "$MNT" 2> /dev/null
	exportfs -u "127.0.0.1:$EXP" 2> /dev/null
	exportfs -f	# nfsd's open files of the export go with its cache
	local i
	for i in $(seq 1 20); do
		mountpoint -q "$EXP" || break
		umount "$EXP" 2> /dev/null && break
		sleep 0.5
	done
	[ -n "${LOOP:-}" ] && { losetup -d "$LOOP" || say "loop $LOOP not detached"; }
	rm -f "$IMG"
	[ -n "${LIO:-}" ] && echo "$LIO" > /sys/module/nfs/parameters/localio_enabled
}
trap cleanup EXIT

say "kernel $(uname -r)"
mountpoint -q "$MNT" && { say "$MNT is already mounted"; exit 1; }
systemctl start nfs-server || { say "nfs-server did not start"; exit 1; }
modprobe nfs; modprobe nfsv3
LIO=$(cat /sys/module/nfs/parameters/localio_enabled 2> /dev/null)
[ -n "$LIO" ] && echo N > /sys/module/nfs/parameters/localio_enabled
say "nfsd io_cache_write $(cat /sys/kernel/debug/nfsd/io_cache_write 2> /dev/null || echo -)," \
    "nfs localio_enabled $(cat /sys/module/nfs/parameters/localio_enabled 2> /dev/null || echo -)"

rm -f "$IMG"; truncate -s 512M "$IMG"
LOOP=$(losetup -f --show "$IMG") || exit 1
mkfs.xfs -q -f "$LOOP" || exit 1
mkdir -p "$EXP" "$MNT"
mount "$LOOP" "$EXP" || exit 1
exportfs -o rw,sync,no_root_squash,insecure,fsid=7317 "127.0.0.1:$EXP" || exit 1
mount -t nfs -o vers=3,proto=tcp 127.0.0.1:"$EXP" "$MNT" || exit 1
say "mounted $(findmnt -n -o OPTIONS "$MNT")"

# A server that rejects every record leaves the hard mount retrying for
# ever: after HANG_SECS, force the mount off so the test fails and ends.
( sleep "${HANG_SECS:-120}"; say "no result after ${HANG_SECS:-120} s: umount -f";
  umount -f "$MNT" ) & WD=$!
python3 - "$MNT/f" "$EXP" > "$O/test.txt" 2>&1 <<'PY'
import errno, mmap, os, sys

path, exp = sys.argv[1], sys.argv[2]
K64 = 65536
fails = 0

def report(name, ok, what):
    global fails
    print(("PASS " if ok else "FAIL ") + name + ": " + what, flush=True)
    fails += not ok

def buf(byte):
    m = mmap.mmap(-1, K64)		# page aligned, as O_DIRECT needs
    m.write(bytes([byte]) * K64)
    return m

# 1 MiB of the file written and on the server's disk: the O_DSYNC writes
# below overwrite it and need no new blocks.
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
os.write(fd, b"\0" * (1 << 20))
os.fsync(fd)
os.close(fd)

# Fill the export's file system on the server.
st = os.statvfs(exp)
filler = os.path.join(exp, "filler")
ffd = os.open(filler, os.O_WRONLY | os.O_CREAT, 0o644)
try:
    os.posix_fallocate(ffd, 0, st.f_bavail * st.f_frsize)
except OSError:
    pass
# Down to 4 KiB, so that less than one chunk of the extension is left.
for size in (1 << 20, 64 << 10, 4 << 10):
    chunk = b"\1" * size
    while True:
        try:
            os.write(ffd, chunk)
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            break
os.fsync(ffd)
os.close(ffd)
print("server free bytes after the fill: %d" % (os.statvfs(exp).f_bavail * os.statvfs(exp).f_frsize), flush=True)

# A: the O_DSYNC direct writer, opened before any error.
a = os.open(path, os.O_WRONLY | os.O_DIRECT | os.O_DSYNC)

n = os.pwrite(a, buf(0x11), 0)
report("good sync returns the count", n == K64, "pwrite returned %d" % n)

# B: a buffered write that extends the file; its writeback needs new
# blocks and gets ENOSPC, which the client's mapping records.
b = os.open(path, os.O_WRONLY)
os.pwrite(b, b"\2" * (8 << 20), 4 << 20)
try:
    os.fsync(b)
    print("buffered extension: fsync succeeded, the server had space", flush=True)
    report("writeback error set up", False, "no error to report")
    sys.exit(1)
except OSError as e:
    print("buffered extension: fsync failed: %s" % os.strerror(e.errno), flush=True)
    werr = e.errno

try:
    n = os.pwrite(a, buf(0x22), K64)
    report("failed sync fails the write", False,
           "pwrite returned %d, the writeback error was not reported" % n)
except OSError as e:
    report("failed sync fails the write", e.errno == werr,
           "pwrite failed: %s" % os.strerror(e.errno))

try:
    n = os.pwrite(a, buf(0x33), 2 * K64)
    report("the error is reported once", n == K64, "next pwrite returned %d" % n)
except OSError as e:
    report("the error is reported once", False,
           "next pwrite failed again: %s" % os.strerror(e.errno))
os.close(a)
os.close(b)

# The write that reported the error still wrote its bytes: the server's
# copy of the file holds them.
with open(os.path.join(exp, "f"), "rb") as f:
    os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
    f.seek(K64)
    data = f.read(K64)
report("the failed write's data is on the server", data == b"\x22" * K64,
       "%d of %d bytes match" % (sum(1 for c in data if c == 0x22), K64))
print("RESULT %s" % ("PASS" if not fails else "FAIL (%d)" % fails), flush=True)
sys.exit(1 if fails else 0)
PY
rc=$?
kill $WD 2> /dev/null
cat "$O/test.txt" | tee -a "$L"
dmesg | tail -n 50 | grep -E 'WARNING|BUG|Oops' >> "$L"
say "done rc=$rc"
exit $rc
