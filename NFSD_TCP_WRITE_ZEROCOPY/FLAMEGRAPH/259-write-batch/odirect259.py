#!/usr/bin/python3
# odirect259.py <dir>: FLAMEGRAPH round 259, O_DIRECT WRITEs to a file on
# NFS checked byte for byte: offsets and lengths that are not page
# multiples, buffers that do not start on a page (the first page's
# offset), WRITEs of one page, WRITEs larger than wsize, overlapping
# WRITEs, and WRITEs past EOF.  Each WRITE is applied to a copy kept in
# memory.  The file is then read back with O_DIRECT and, after its page
# cache is dropped, through the page cache, and each is compared with the
# copy.  Exits 0 if both match.
import mmap, os, random, sys

d = sys.argv[1]
path = os.path.join(d, "odirect259.dat")
rng = random.Random(259)
size = 6 * 1024 * 1024 + 4321
model = bytearray(rng.randbytes(size))
with open(path, "wb") as f:
	f.write(model)
	f.flush()
	os.fsync(f.fileno())
P = 4096
cases = [(0, 1 << 20, 0), (12345, 3 * (1 << 20) + 777, 100), (3 * P, P, 0),
	 ((1 << 20) - 1, 2, P - 1), (size - 5000, 600 * 1024, 512),
	 (size + 600 * 1024 + 10000, 300 * 1024, 7), (5 * P, 8 * (1 << 20), 0),
	 (777, 256 * 1024, 1), (256 * 1024, 256 * 1024, 0)]
for _ in range(200):
	cases.append((rng.randrange(0, 10 << 20), rng.randrange(1, 3 << 20),
		      rng.choice([0, 0, 0, 1, 7, 512, P - 1, rng.randrange(P)])))
buf = mmap.mmap(-1, 12 * (1 << 20) + 2 * P)
fd = os.open(path, os.O_WRONLY | os.O_DIRECT)
bad = 0
for off, length, bo in cases:
	data = rng.randbytes(length)
	buf[bo:bo + length] = data
	n = os.pwritev(fd, [memoryview(buf)[bo:bo + length]], off)
	if n != length:
		print("short write at %d: %d of %d" % (off, n, length)); bad += 1
		continue
	end = off + length
	if end > len(model):
		model.extend(bytes(end - len(model)))
	model[off:end] = data
os.close(fd)
out = []
for mode in ("odirect", "cached"):
	fl = os.O_RDONLY | (os.O_DIRECT if mode == "odirect" else 0)
	fd = os.open(path, fl)
	if mode == "cached":
		os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
	st = os.fstat(fd).st_size
	got = bytearray()
	rb = mmap.mmap(-1, 4 << 20)
	while True:
		n = os.preadv(fd, [rb], len(got))
		if n <= 0:
			break
		got += rb[:n]
	os.close(fd)
	ok = st == len(model) and bytes(got) == bytes(model)
	if not ok:
		bad += 1
		first = next((i for i in range(min(len(got), len(model))) if got[i] != model[i]), None)
		out.append("%s: size %d against %d, first difference at %s" % (mode, st, len(model), first))
	else:
		out.append("%s matched" % mode)
os.unlink(path)
print("odirect259: %d WRITEs, %s; %d bad" % (len(cases), "; ".join(out), bad))
sys.exit(1 if bad else 0)
