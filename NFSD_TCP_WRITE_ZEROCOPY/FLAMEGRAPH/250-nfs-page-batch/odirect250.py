#!/usr/bin/python3
# odirect250.py <dir>: FLAMEGRAPH round 250, O_DIRECT READs of a file
# on NFS checked byte for byte against its content: offsets and lengths
# that are not page multiples, buffers that do not start on a page (the
# first page's offset), READs larger than rsize, and READs across EOF
# (short).  The file is written through the page cache, fsync'd, and the
# cache dropped for it with POSIX_FADV_DONTNEED; its content is kept in
# memory to compare with.  Exits 0 if every READ matched.
import mmap, os, random, sys

d = sys.argv[1]
path = os.path.join(d, "odirect250.dat")
size = 3 * 1024 * 1024 + 12345
data = random.Random(250).randbytes(size)
with open(path, "wb") as f:
	f.write(data)
	f.flush()
	os.fsync(f.fileno())
fd = os.open(path, os.O_RDONLY)
os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
os.close(fd)
fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
buf = mmap.mmap(-1, 4 * 1024 * 1024 + 2 * 4096)
rng = random.Random(1250)
cases = [(0, 1 << 20, 0), (0, size + 4096, 0), (size - 5000, 1 << 20, 0),
	 (4096, 256 * 1024, 100), (777, 300000, 4095), (size - 1, 4096, 1),
	 (size, 4096, 0), (size + 10000, 4096, 0), (12288, 1 << 21, 512)]
for _ in range(400):
	off = rng.randrange(0, size + 8192)
	n = rng.choice([1, 511, 4096, 4097, 65536, 262144, 262145, 1 << 20, 3 << 20])
	cases.append((off, n, rng.choice([0, 0, 1, 8, 2048, 4095])))
bad = 0
for off, n, misalign in cases:
	mv = memoryview(buf)[misalign:misalign + n]
	got = os.preadv(fd, [mv], off)
	want = data[off:off + n]
	if got != len(want) or bytes(mv[:got]) != want:
		bad += 1
		if bad <= 5:
			print("MISMATCH off %d len %d misalign %d: got %d want %d" % (off, n, misalign, got, len(want)))
os.close(fd)
os.unlink(path)
print("odirect250: %d READs, %d mismatched" % (len(cases), bad))
sys.exit(1 if bad else 0)
