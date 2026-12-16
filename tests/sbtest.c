// SPDX-License-Identifier: GPL-2.0
/*
 * sbtest - functional, concurrency and stress tests for the sbpipe driver.
 *
 * Usage: sbtest [-c capacity] [-s stress_seconds] [-t timeout] [TEST ...]
 *        sbtest -l              list the tests
 * With no TEST, every C test (T01..T13, T15, T16) is run.
 * Each test runs in its own child process with a timeout, so a test that
 * hangs (e.g. on a driver that deadlocks) is reported as FAIL instead of
 * blocking the whole suite. Exit status 0 means every selected test passed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define ATOMIC_MAX 64
#define BLOCK_MS 300		/* "still blocked after this long" = it sleeps */
#define WAKE_MS 3000		/* a woken task must finish within this */

static size_t cap;		/* ring capacity of the loaded module */
static int stress_secs = 60;
static int test_timeout = 30;

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static char fail_msg[512];

#define CHECK(cond, ...) do {						\
	if (!(cond)) {							\
		snprintf(fail_msg, sizeof(fail_msg), __VA_ARGS__);	\
		fprintf(stderr, "      FAIL at %s:%d: %s\n",		\
			__FILE__, __LINE__, fail_msg);			\
		return 1;						\
	}								\
} while (0)

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static int xopen(const char *path, int flags)
{
	int fd = open(path, flags);

	if (fd < 0) {
		fprintf(stderr, "      open(%s): %s\n", path, strerror(errno));
		exit(2);
	}
	return fd;
}

/* Deterministic pattern: byte number i of a test stream. */
static uint8_t pat(uint64_t i)
{
	return (uint8_t)((i * 2654435761u) >> 13) ^ (uint8_t)(i >> 8);
}

static void fill_pat(uint8_t *b, size_t n, uint64_t start)
{
	for (size_t i = 0; i < n; i++)
		b[i] = pat(start + i);
}

static int check_pat(const uint8_t *b, size_t n, uint64_t start)
{
	for (size_t i = 0; i < n; i++)
		if (b[i] != pat(start + i))
			return 0;
	return 1;
}

/* Empty a device completely (nonblocking), return bytes discarded. */
static size_t drain(const char *dev)
{
	int fd = xopen(dev, O_RDONLY | O_NONBLOCK);
	char b[4096];
	size_t tot = 0;
	ssize_t r;

	while ((r = read(fd, b, sizeof(b))) > 0)
		tot += r;
	close(fd);
	return tot;
}

/* Write exactly n pattern bytes (blocking fd, buffer must have room). */
static int put(int fd, size_t n, uint64_t *pos)
{
	uint8_t b[4096];

	while (n) {
		size_t k = n < sizeof(b) ? n : sizeof(b);
		ssize_t w;

		fill_pat(b, k, *pos);
		w = write(fd, b, k);
		if (w <= 0)
			return -1;
		*pos += w;
		n -= w;
	}
	return 0;
}

/* Read exactly n bytes and check they are the expected pattern. */
static int get(int fd, size_t n, uint64_t *pos)
{
	uint8_t b[4096];

	while (n) {
		size_t k = n < sizeof(b) ? n : sizeof(b);
		ssize_t r = read(fd, b, k);

		if (r <= 0)
			return -1;
		if (!check_pat(b, r, *pos))
			return -2;
		*pos += r;
		n -= r;
	}
	return 0;
}

/* A read() or write() executed by a helper thread. */
struct op {
	int fd;
	int is_write;
	void *buf;
	size_t len;
	ssize_t ret;
	int err;
	atomic_int done;
	pthread_t th;
};

static void *op_thread(void *arg)
{
	struct op *o = arg;

	if (o->is_write)
		o->ret = write(o->fd, o->buf, o->len);
	else
		o->ret = read(o->fd, o->buf, o->len);
	o->err = errno;
	atomic_store(&o->done, 1);
	return NULL;
}

static void op_start(struct op *o, int fd, int is_write, void *buf, size_t len)
{
	o->fd = fd;
	o->is_write = is_write;
	o->buf = buf;
	o->len = len;
	o->ret = -2;
	o->err = 0;
	atomic_store(&o->done, 0);
	if (pthread_create(&o->th, NULL, op_thread, o)) {
		perror("pthread_create");
		exit(2);
	}
}

/* Wait up to ms for the op to finish. Returns 1 if it finished. */
static int op_wait(struct op *o, int ms)
{
	double end = now_s() + ms / 1000.0;

	while (!atomic_load(&o->done) && now_s() < end)
		msleep(5);
	if (atomic_load(&o->done)) {
		pthread_join(o->th, NULL);
		return 1;
	}
	return 0;
}

static void on_sigusr1(int sig) { (void)sig; }

static void set_handler(int restart)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sigusr1;
	sa.sa_flags = restart ? SA_RESTART : 0;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);
}

/* ------------------------------------------------------------------ */
/* T01  S1-S3: two auto-created devices, dynamic major, capacity      */
/* ------------------------------------------------------------------ */
static int t01(void)
{
	struct stat s0, s1;

	CHECK(stat(DEV0, &s0) == 0, "%s missing", DEV0);
	CHECK(stat(DEV1, &s1) == 0, "%s missing", DEV1);
	CHECK(S_ISCHR(s0.st_mode) && S_ISCHR(s1.st_mode), "not char devices");
	CHECK(major(s0.st_rdev) == major(s1.st_rdev), "different majors");
	CHECK(minor(s0.st_rdev) == 0 && minor(s1.st_rdev) == 1,
	      "minors are %u,%u (expected 0,1)", minor(s0.st_rdev), minor(s1.st_rdev));
	CHECK(access("/sys/class/sbpipe/sbpipe0", F_OK) == 0, "no /sys/class/sbpipe/sbpipe0");
	CHECK(access("/sys/class/sbpipe/sbpipe1", F_OK) == 0, "no /sys/class/sbpipe/sbpipe1");
	printf("      major=%u capacity=%zu\n", major(s0.st_rdev), cap);

	/* The ring holds exactly `capacity` bytes: fill it, then it is full. */
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	uint64_t wp = 0;
	char c = 'x';

	CHECK(put(w, cap, &wp) == 0, "could not store capacity=%zu bytes", cap);
	CHECK(write(w, &c, 1) == -1 && errno == EAGAIN,
	      "buffer accepted more than capacity bytes");
	close(w);
	CHECK(drain(DEV0) == cap, "drained size != capacity");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T02  S3: devices do not share state                                */
/* ------------------------------------------------------------------ */
static int t02(void)
{
	drain(DEV0);
	drain(DEV1);
	int w0 = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int w1 = xopen(DEV1, O_WRONLY | O_NONBLOCK);
	int r0 = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	int r1 = xopen(DEV1, O_RDONLY | O_NONBLOCK);
	char b[16];
	uint64_t p0 = 0, p1 = 1000;

	CHECK(write(w0, "dev0-data", 9) == 9, "write dev0");
	CHECK(read(r1, b, sizeof(b)) == -1 && errno == EAGAIN,
	      "dev1 sees data written to dev0");
	struct pollfd pf = { .fd = r1, .events = POLLIN };
	CHECK(poll(&pf, 1, 0) == 0, "dev1 polls readable after dev0 write");

	/* Fill dev1 completely: dev0 must stay writable and keep its data. */
	CHECK(put(w1, cap, &p1) == 0, "fill dev1");
	CHECK(write(w0, "X", 1) == 1, "dev0 full because dev1 is full");
	CHECK(read(r0, b, 10) == 10 && memcmp(b, "dev0-dataX", 10) == 0,
	      "dev0 data damaged");
	p1 = 1000;
	CHECK(get(r1, cap, &p1) == 0, "dev1 data damaged");
	(void)p0;
	close(w0); close(w1); close(r0); close(r1);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T03  S4: stream device, lseek() -> ESPIPE                          */
/* ------------------------------------------------------------------ */
static int t03(void)
{
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	char b[4];

	errno = 0;
	CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE, "SEEK_SET: errno=%d", errno);
	errno = 0;
	CHECK(lseek(fd, 10, SEEK_CUR) == -1 && errno == ESPIPE, "SEEK_CUR: errno=%d", errno);
	errno = 0;
	CHECK(lseek(fd, 0, SEEK_END) == -1 && errno == ESPIPE, "SEEK_END: errno=%d", errno);
	errno = 0;
	CHECK(pread(fd, b, 1, 0) == -1 && errno == ESPIPE, "pread: errno=%d", errno);
	errno = 0;
	CHECK(pwrite(fd, b, 1, 0) == -1 && errno == ESPIPE, "pwrite: errno=%d", errno);
	close(fd);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T04  B1: read returns <= requested bytes, oldest first, removes them */
/* ------------------------------------------------------------------ */
static int t04(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	char b[128];

	CHECK(write(w, "0123456789", 10) == 10, "write");
	CHECK(read(r, b, 4) == 4 && memcmp(b, "0123", 4) == 0, "first read not oldest 4 bytes");
	ssize_t n = read(r, b, sizeof(b));
	CHECK(n == 6 && memcmp(b, "456789", 6) == 0,
	      "second read returned %zd (expected the 6 remaining bytes)", n);
	CHECK(read(r, b, 1) == -1 && errno == EAGAIN, "bytes not removed after read");

	/* Many write/read cycles with odd sizes wrap the ring many times. */
	uint64_t wp = 0, rp = 0;
	size_t wsz = cap / 3 + 7, rsz = cap / 5 + 3;

	for (int i = 0; i < 200; i++) {
		CHECK(put(w, wsz, &wp) == 0, "put");
		while (rp + rsz <= wp)
			CHECK(get(r, rsz, &rp) == 0, "wrong byte order after wrap (cycle %d)", i);
		if (wp - rp > cap / 2)
			CHECK(get(r, wp - rp, &rp) == 0, "wrong order (drain)");
	}
	CHECK(get(r, wp - rp, &rp) == 0, "final drain wrong");
	close(w); close(r);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T05  B2: read on empty buffer sleeps while a writer is open          */
/* ------------------------------------------------------------------ */
static int t05(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY);
	char b[32] = {0};
	struct op o;

	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "read returned %zd instead of sleeping", o.ret);
	CHECK(write(w, "wake", 4) == 4, "write");
	CHECK(op_wait(&o, WAKE_MS), "reader not woken by write");
	CHECK(o.ret == 4 && memcmp(b, "wake", 4) == 0, "reader got %zd bytes", o.ret);
	close(w); close(r);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T06  B3: empty and no writer -> read returns 0 (EOF)                 */
/* ------------------------------------------------------------------ */
static int t06(void)
{
	drain(DEV0);
	int r = xopen(DEV0, O_RDONLY);
	char b[8];
	struct op o;

	CHECK(read(r, b, sizeof(b)) == 0, "read with no writer did not return 0");

	/* Data written before the writer closed is still delivered first. */
	int w = xopen(DEV0, O_WRONLY);
	CHECK(write(w, "abc", 3) == 3, "write");
	close(w);
	CHECK(read(r, b, sizeof(b)) == 3, "data lost when writer closed");
	CHECK(read(r, b, sizeof(b)) == 0, "no EOF after data consumed");

	/* EOF only after the LAST writer closes; a sleeping reader wakes up. */
	int w1 = xopen(DEV0, O_WRONLY);
	int w2 = xopen(DEV0, O_RDWR);	/* O_RDWR also counts as a writer */
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "reader did not sleep");
	close(w1);
	CHECK(!op_wait(&o, BLOCK_MS), "reader got EOF while a writer is still open");
	close(w2);
	CHECK(op_wait(&o, WAKE_MS), "sleeping reader not woken when last writer closed");
	CHECK(o.ret == 0, "expected EOF (0), got %zd", o.ret);
	close(r);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T07  B4: write stores as much as fits and returns that count         */
/* ------------------------------------------------------------------ */
static int t07(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	uint64_t wp = 0, rp = 0;
	uint8_t big[200];

	CHECK(put(w, cap - 10, &wp) == 0, "fill");
	fill_pat(big, sizeof(big), wp);
	ssize_t n = write(w, big, sizeof(big));	/* blocking fd, 10 bytes free */
	CHECK(n == 10, "write of 200 with 10 free returned %zd (expected 10)", n);
	wp += n;
	CHECK(get(r, cap, &rp) == 0, "stored data wrong");
	CHECK(read(r, big, 1) == -1 && errno == EAGAIN, "more data than expected");

	/* Plenty of room: a whole large (> 64 byte) write is stored at once. */
	size_t n2 = cap < sizeof(big) ? cap : sizeof(big);
	fill_pat(big, n2, wp);
	CHECK(write(w, big, n2) == (ssize_t)n2, "write of %zu with room returned less", n2);
	close(w); close(r);
	drain(DEV0);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T08  B5: write on full buffer sleeps until a reader frees space      */
/* ------------------------------------------------------------------ */
static int t08(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY);
	uint64_t wp = 0, rp = 0;
	uint8_t big[300], tmp[100];
	struct op o;

	CHECK(put(w, cap, &wp) == 0, "fill");
	fill_pat(big, sizeof(big), wp);
	op_start(&o, w, 1, big, sizeof(big));	/* > 64 bytes */
	CHECK(!op_wait(&o, BLOCK_MS), "write on full buffer returned %zd", o.ret);
	CHECK(read(r, tmp, 100) == 100 && check_pat(tmp, 100, rp), "read");
	rp += 100;
	CHECK(op_wait(&o, WAKE_MS), "writer not woken after reader freed space");
	CHECK(o.ret == 100, "writer stored %zd bytes (expected the 100 freed)", o.ret);
	wp += o.ret;
	CHECK(get(r, wp - rp, &rp) == 0, "data wrong after wake-up");

	/* Same with a small write (1 byte). */
	CHECK(put(w, cap, &wp) == 0, "fill 2");
	fill_pat(big, 1, wp);
	op_start(&o, w, 1, big, 1);
	CHECK(!op_wait(&o, BLOCK_MS), "1-byte write on full buffer did not sleep");
	CHECK(get(r, 1, &rp) == 0, "read 1");
	CHECK(op_wait(&o, WAKE_MS) && o.ret == 1, "1-byte writer not woken");
	wp += 1;
	CHECK(get(r, wp - rp, &rp) == 0, "data wrong");
	close(w); close(r);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T09  B6: writes of <= 64 bytes are stored whole, never interleaved  */
/* ------------------------------------------------------------------ */
#define T09_WRITERS 4
#define T09_RECS 30000
static int t09_fd;
static atomic_int t09_err;

/* record: [len][writer][seq lo][seq hi][payload...], len in 5..64 */
static uint8_t rec_byte(int wid, int seq, int i)
{
	return (uint8_t)(wid * 67 + seq * 13 + i * 7 + 1);
}

static void *t09_writer(void *arg)
{
	int wid = (int)(intptr_t)arg;
	uint8_t rec[64];
	unsigned int rs = 12345 + wid;

	for (int seq = 0; seq < T09_RECS; seq++) {
		int len = 5 + rand_r(&rs) % 60;		/* 5..64 */

		rec[0] = len;
		rec[1] = wid;
		rec[2] = seq & 0xff;
		rec[3] = (seq >> 8) & 0xff;
		for (int i = 4; i < len; i++)
			rec[i] = rec_byte(wid, seq, i);
		if (write(t09_fd, rec, len) != len)
			atomic_fetch_add(&t09_err, 1);
	}
	return NULL;
}

static int t09(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY);
	int wn = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int r = xopen(DEV0, O_RDONLY);
	uint64_t wp = 0, rp = 0;
	uint8_t b[64];
	struct op o;

	/* (a) 64-byte write with only 30 bytes free: sleeps, no partial write. */
	CHECK(put(w, cap - 30, &wp) == 0, "fill");
	fill_pat(b, 64, wp);
	CHECK(write(wn, b, 64) == -1 && errno == EAGAIN,
	      "nonblocking 64-byte write with 30 free did not fail with EAGAIN");
	op_start(&o, w, 1, b, 64);
	CHECK(!op_wait(&o, BLOCK_MS), "64-byte write returned %zd with only 30 free", o.ret);
	CHECK(get(r, 40, &rp) == 0, "read 40");		/* now 70 free */
	CHECK(op_wait(&o, WAKE_MS), "atomic writer not woken");
	CHECK(o.ret == 64, "64-byte write stored %zd bytes (must be all 64)", o.ret);
	wp += 64;
	CHECK(get(r, wp - rp, &rp) == 0, "data wrong: the 64 bytes were split");
	close(wn);

	/* (b) 4 concurrent writers of 5..64-byte records, one reader parses. */
	t09_fd = w;
	atomic_store(&t09_err, 0);
	pthread_t th[T09_WRITERS];
	int next[T09_WRITERS] = {0};
	long recs = 0, bad = 0;
	uint8_t rbuf[8192], pend[128];
	size_t plen = 0;

	for (int i = 0; i < T09_WRITERS; i++)
		pthread_create(&th[i], NULL, t09_writer, (void *)(intptr_t)i);

	while (recs < (long)T09_WRITERS * T09_RECS && bad == 0) {
		ssize_t n = read(r, rbuf, 1 + rand() % sizeof(rbuf));

		if (n <= 0)
			break;
		for (ssize_t k = 0; k < n; k++) {
			pend[plen++] = rbuf[k];
			if (plen < 4 || plen < pend[0])
				continue;
			int len = pend[0], wid = pend[1], seq = pend[2] | pend[3] << 8;

			if (len < 5 || len > 64 || wid >= T09_WRITERS ||
			    seq != next[wid]) {
				bad++;
				break;
			}
			for (int i = 4; i < len; i++)
				if (pend[i] != rec_byte(wid, seq, i)) {
					bad++;
					break;
				}
			next[wid]++;
			recs++;
			plen = 0;
		}
	}
	close(w);	/* reader can get EOF after writers are done */
	for (int i = 0; i < T09_WRITERS; i++)
		pthread_join(th[i], NULL);
	close(r);
	drain(DEV0);
	CHECK(atomic_load(&t09_err) == 0, "%d short/failed writes of <= 64 bytes",
	      atomic_load(&t09_err));
	CHECK(bad == 0, "interleaved/corrupted record after %ld good records", recs);
	CHECK(recs == (long)T09_WRITERS * T09_RECS, "only %ld records parsed", recs);
	printf("      %ld records of 5..64 bytes from %d writers, none interleaved\n",
	       recs, T09_WRITERS);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T10  B7: O_NONBLOCK -> EAGAIN instead of sleeping                   */
/* ------------------------------------------------------------------ */
static int t10(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	uint64_t wp = 0, rp = 0;
	uint8_t b[200];
	double t;

	t = now_s();
	CHECK(read(r, b, 10) == -1 && errno == EAGAIN, "read on empty: errno=%d", errno);
	CHECK(now_s() - t < 0.1, "nonblocking read slept");
	CHECK(put(w, cap, &wp) == 0, "fill");
	t = now_s();
	CHECK(write(w, b, 1) == -1 && errno == EAGAIN, "1-byte write on full: errno=%d", errno);
	CHECK(write(w, b, 64) == -1 && errno == EAGAIN, "64-byte write on full");
	CHECK(write(w, b, 200) == -1 && errno == EAGAIN, "200-byte write on full");
	CHECK(now_s() - t < 0.1, "nonblocking write slept");
	CHECK(get(r, cap, &rp) == 0, "data changed by failed writes");
	/* O_NONBLOCK can also be switched on with fcntl() */
	int rb = xopen(DEV0, O_RDONLY);
	fcntl(rb, F_SETFL, O_NONBLOCK);
	CHECK(read(rb, b, 1) == -1 && errno == EAGAIN, "fcntl O_NONBLOCK not honoured");
	close(rb); close(w); close(r);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T11  B8: signal while sleeping -> -ERESTARTSYS                       */
/* ------------------------------------------------------------------ */
static int t11(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY);
	uint64_t wp = 0, rp = 0;
	uint8_t b[64];
	struct op o;

	/* Without SA_RESTART, -ERESTARTSYS reaches user space as EINTR. */
	set_handler(0);
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "reader did not sleep");
	pthread_kill(o.th, SIGUSR1);
	CHECK(op_wait(&o, WAKE_MS), "sleeping reader not interrupted by signal");
	CHECK(o.ret == -1 && o.err == EINTR, "read: ret=%zd errno=%d (expected EINTR)", o.ret, o.err);

	CHECK(put(w, cap, &wp) == 0, "fill");
	fill_pat(b, 10, wp);
	op_start(&o, w, 1, b, 10);
	CHECK(!op_wait(&o, BLOCK_MS), "writer did not sleep");
	pthread_kill(o.th, SIGUSR1);
	CHECK(op_wait(&o, WAKE_MS), "sleeping writer not interrupted by signal");
	CHECK(o.ret == -1 && o.err == EINTR, "write: ret=%zd errno=%d", o.ret, o.err);
	CHECK(get(r, cap, &rp) == 0, "interrupted write changed the buffer");

	/*
	 * With SA_RESTART the kernel restarts the call. This only happens for
	 * -ERESTARTSYS (a plain -EINTR would still fail), so it proves the
	 * driver returns -ERESTARTSYS.
	 */
	set_handler(1);
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "reader did not sleep (restart case)");
	pthread_kill(o.th, SIGUSR1);
	CHECK(!op_wait(&o, BLOCK_MS), "read was not restarted after signal (ret=%zd errno=%d)",
	      o.ret, o.err);
	CHECK(write(w, "ok", 2) == 2, "write");
	CHECK(op_wait(&o, WAKE_MS) && o.ret == 2, "restarted read did not complete");
	set_handler(0);
	close(w); close(r);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T12  B9: invalid user pointer -> EFAULT, buffer unchanged           */
/* ------------------------------------------------------------------ */
/* volatile so the compiler cannot see (and warn about) the bad address */
static void *volatile bad_ptr = (void *)8;

static int t12(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	long pg = sysconf(_SC_PAGESIZE);
	char b[64];

	/* A buffer whose second half is unmapped. */
	char *m = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(m != MAP_FAILED, "mmap");
	munmap(m + pg, pg);
	char *edge = m + pg - 10;	/* 10 valid bytes, then a hole */
	memset(edge, 'Z', 10);

	CHECK(write(w, "hello", 5) == 5, "write");
	CHECK(read(r, bad_ptr, 5) == -1 && errno == EFAULT, "read to address 8: errno=%d", errno);
	CHECK(read(r, b, sizeof(b)) == 5 && memcmp(b, "hello", 5) == 0,
	      "buffer changed by a failed (EFAULT) read");

	CHECK(write(w, "0123456789ABCDEFGHIJ", 20) == 20, "write 20");
	CHECK(read(r, edge, 20) == -1 && errno == EFAULT, "read spanning hole: errno=%d", errno);
	CHECK(read(r, b, sizeof(b)) == 20 && memcmp(b, "0123456789ABCDEFGHIJ", 20) == 0,
	      "buffer changed by a failed (EFAULT) read");

	CHECK(write(w, "abc", 3) == 3, "write abc");
	CHECK(write(w, bad_ptr, 10) == -1 && errno == EFAULT, "write from address 8: errno=%d", errno);
	CHECK(write(w, edge, 20) == -1 && errno == EFAULT, "small write spanning hole: errno=%d", errno);
	CHECK(write(w, bad_ptr, 1000) == -1 && errno == EFAULT, "large write from bad ptr");
	CHECK(read(r, b, sizeof(b)) == 3 && memcmp(b, "abc", 3) == 0,
	      "buffer changed by a failed (EFAULT) write");
	CHECK(read(r, b, 1) == -1 && errno == EAGAIN, "garbage stored by failed write");
	munmap(m, pg);
	close(w); close(r);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T13  B10: poll() readable iff data, writable iff free space         */
/* ------------------------------------------------------------------ */
struct delayed { int fd; int is_write; int ms; size_t n; };

static void *delayed_op(void *arg)
{
	struct delayed *d = arg;
	uint8_t b[64] = {0};

	msleep(d->ms);
	if (d->is_write)
		(void)!write(d->fd, b, d->n);
	else
		(void)!read(d->fd, b, d->n);
	return NULL;
}

static short pollev(int fd, short ev, int ms)
{
	struct pollfd pf = { .fd = fd, .events = ev };
	int n = poll(&pf, 1, ms);

	return n > 0 ? pf.revents : 0;
}

static int t13(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	uint64_t wp = 0, rp = 0;
	short ev;

	ev = pollev(r, POLLIN | POLLOUT, 0);
	CHECK(!(ev & POLLIN), "empty buffer reported readable");
	CHECK(pollev(w, POLLOUT, 0) & POLLOUT, "empty buffer not writable");
	CHECK(write(w, "x", 1) == 1, "write");
	CHECK(pollev(r, POLLIN, 0) & POLLIN, "1 byte stored but not readable");
	CHECK(pollev(w, POLLOUT, 0) & POLLOUT, "space left but not writable");
	CHECK(put(w, cap - 1, &wp) == 0, "fill");
	CHECK(pollev(r, POLLIN, 0) & POLLIN, "full buffer not readable");
	CHECK(!(pollev(w, POLLOUT, 0) & POLLOUT), "full buffer reported writable");
	char c;
	CHECK(read(r, &c, 1) == 1, "read 1");
	CHECK(pollev(w, POLLOUT, 0) & POLLOUT, "1 byte free but not writable");
	CHECK(get(r, cap - 1, &rp) == 0, "drain");
	CHECK(!(pollev(r, POLLIN, 0) & POLLIN), "drained buffer still readable");

	/* Blocking poll must be woken by the other side. */
	pthread_t th;
	struct delayed d = { w, 1, 200, 5 };
	double t = now_s();

	pthread_create(&th, NULL, delayed_op, &d);
	ev = pollev(r, POLLIN, 5000);
	pthread_join(th, NULL);
	CHECK((ev & POLLIN) && now_s() - t < 2.0, "poll(POLLIN) not woken by a write");
	drain(DEV0);

	wp = 0;
	CHECK(put(w, cap, &wp) == 0, "fill 2");
	struct delayed d2 = { r, 0, 200, 10 };
	t = now_s();
	pthread_create(&th, NULL, delayed_op, &d2);
	ev = pollev(w, POLLOUT, 5000);
	pthread_join(th, NULL);
	CHECK((ev & POLLOUT) && now_s() - t < 2.0, "poll(POLLOUT) not woken by a read");
	close(w); close(r);
	drain(DEV0);
	return 0;
}

/* ------------------------------------------------------------------ */
/* T15  C1: stress, 4 writers + 4 readers, self-checking records      */
/* ------------------------------------------------------------------ */
#define ST_W 4
#define ST_R 4
#define REC 64
#define ST_MAXSEQ (1u << 26)		/* per writer, 64M records */
#define ST_MAGIC 0x53425031u		/* "SBP1" */

struct rec {
	uint32_t magic;
	uint32_t wid;
	uint32_t seq;
	uint32_t sum;
	uint8_t payload[REC - 16];
};
_Static_assert(sizeof(struct rec) == REC, "record size");

static atomic_int st_stop;
static atomic_ulong *st_seen[ST_W];	/* bitmap: record seen? */
static uint32_t st_sent[ST_W];
static atomic_long st_written, st_read, st_dup, st_corrupt, st_order, st_torn, st_werr;

static uint32_t rec_sum(const struct rec *r)
{
	uint32_t h = 2166136261u ^ r->magic ^ (r->wid << 8) ^ r->seq;

	for (int i = 0; i < REC - 16; i++)
		h = (h ^ r->payload[i]) * 16777619u;
	return h;
}

static void *st_writer(void *arg)
{
	int wid = (int)(intptr_t)arg;
	int fd = xopen(DEV0, O_WRONLY);
	struct rec r;
	uint32_t seq;

	for (seq = 0; !atomic_load(&st_stop) && seq < ST_MAXSEQ; seq++) {
		r.magic = ST_MAGIC;
		r.wid = wid;
		r.seq = seq;
		for (int i = 0; i < REC - 16; i++)
			r.payload[i] = (uint8_t)(seq * 31 + wid * 7 + i);
		r.sum = rec_sum(&r);
		ssize_t n = write(fd, &r, REC);
		if (n != REC) {
			atomic_fetch_add(&st_werr, 1);
			if (n > 0)
				atomic_fetch_add(&st_written, n);
			break;
		}
		atomic_fetch_add(&st_written, REC);
	}
	st_sent[wid] = seq;
	close(fd);
	return NULL;
}

static void *st_reader(void *arg)
{
	unsigned int rs = 777 + (unsigned int)(intptr_t)arg;
	int fd = xopen(DEV0, O_RDONLY);
	struct rec buf[8];
	int64_t last[ST_W];

	for (int i = 0; i < ST_W; i++)
		last[i] = -1;
	for (;;) {
		size_t want = REC * (1 + rand_r(&rs) % 8);
		ssize_t n = read(fd, buf, want);

		if (n == 0)
			break;			/* EOF: all writers closed */
		if (n < 0) {
			atomic_fetch_add(&st_corrupt, 1);
			break;
		}
		atomic_fetch_add(&st_read, n);
		if (n % REC) {			/* all writes are 64 B, so reads must be too */
			atomic_fetch_add(&st_torn, 1);
			continue;
		}
		for (int k = 0; k < n / REC; k++) {
			struct rec *r = &buf[k];

			if (r->magic != ST_MAGIC || r->wid >= ST_W ||
			    r->seq >= ST_MAXSEQ || r->sum != rec_sum(r)) {
				atomic_fetch_add(&st_corrupt, 1);
				continue;
			}
			unsigned long bit = 1UL << (r->seq % 64);
			unsigned long old = atomic_fetch_or(&st_seen[r->wid][r->seq / 64], bit);

			if (old & bit)
				atomic_fetch_add(&st_dup, 1);
			if ((int64_t)r->seq <= last[r->wid])
				atomic_fetch_add(&st_order, 1);
			last[r->wid] = r->seq;
		}
	}
	close(fd);
	return NULL;
}

static int t15(void)
{
	pthread_t wt[ST_W], rt[ST_R];
	int hung = 0;

	drain(DEV0);
	for (int i = 0; i < ST_W; i++) {
		st_seen[i] = calloc(ST_MAXSEQ / 64, sizeof(atomic_ulong));
		CHECK(st_seen[i], "out of memory");
	}
	printf("      %d writers + %d readers on %s for %d s, %d-byte records\n",
	       ST_W, ST_R, DEV0, stress_secs, REC);
	fflush(stdout);
	/* readers first so that no reader sees EOF before writers open */
	int hold = xopen(DEV0, O_WRONLY);
	for (int i = 0; i < ST_R; i++)
		pthread_create(&rt[i], NULL, st_reader, (void *)(intptr_t)i);
	for (int i = 0; i < ST_W; i++)
		pthread_create(&wt[i], NULL, st_writer, (void *)(intptr_t)i);
	close(hold);

	double t0 = now_s();
	long lastw = 0;
	for (int s = 1; s <= stress_secs; s++) {
		msleep(1000);
		if (s % 10 == 0 || s == stress_secs) {
			long wr = atomic_load(&st_written);
			printf("      t=%3ds written=%ld MB read=%ld MB dup=%ld corrupt=%ld torn=%ld%s\n",
			       s, wr >> 20, atomic_load(&st_read) >> 20,
			       atomic_load(&st_dup), atomic_load(&st_corrupt),
			       atomic_load(&st_torn), wr == lastw ? "  (NO PROGRESS)" : "");
			fflush(stdout);
			lastw = wr;
		}
	}
	atomic_store(&st_stop, 1);

	/* Writers finish their current write, close; readers then see EOF. */
	struct timespec dl;
	clock_gettime(CLOCK_REALTIME, &dl);
	dl.tv_sec += 20;
	for (int i = 0; i < ST_W; i++)
		if (pthread_timedjoin_np(wt[i], NULL, &dl))
			hung++;
	for (int i = 0; i < ST_R; i++)
		if (pthread_timedjoin_np(rt[i], NULL, &dl))
			hung++;

	long missing = 0, total = 0;
	if (!hung) {
		for (int w = 0; w < ST_W; w++) {
			total += st_sent[w];
			for (uint32_t s = 0; s < st_sent[w]; s++)
				if (!(atomic_load(&st_seen[w][s / 64]) & (1UL << (s % 64))))
					missing++;
		}
	}
	printf("      duration=%.1fs records=%ld written=%ld B read=%ld B\n"
	       "      lost=%ld duplicated=%ld corrupted/mixed=%ld torn_reads=%ld "
	       "out_of_order=%ld write_errors=%ld hung_threads=%d\n",
	       now_s() - t0, total, atomic_load(&st_written), atomic_load(&st_read),
	       missing, atomic_load(&st_dup), atomic_load(&st_corrupt),
	       atomic_load(&st_torn), atomic_load(&st_order), atomic_load(&st_werr), hung);
	CHECK(hung == 0, "%d threads hung (lost wake-up or deadlock)", hung);
	CHECK(atomic_load(&st_werr) == 0, "short 64-byte writes");
	CHECK(atomic_load(&st_written) == atomic_load(&st_read),
	      "bytes written != bytes read");
	CHECK(missing == 0, "%ld records lost", missing);
	CHECK(atomic_load(&st_dup) == 0, "%ld records read twice", atomic_load(&st_dup));
	CHECK(atomic_load(&st_corrupt) == 0, "%ld records corrupted/mixed",
	      atomic_load(&st_corrupt));
	CHECK(atomic_load(&st_torn) == 0, "%ld torn reads", atomic_load(&st_torn));
	CHECK(atomic_load(&st_order) == 0, "%ld out-of-order records", atomic_load(&st_order));
	CHECK(total > 0, "nothing transferred");
	return 0;
}

/* ------------------------------------------------------------------ */
/* T16  C2: no sleeping while holding the lock the waker needs         */
/* ------------------------------------------------------------------ */
static int t16(void)
{
	drain(DEV0);
	int w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY);
	int rn = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	uint64_t wp = 0, rp = 0;
	uint8_t b[16];
	struct op o, o2;
	double t;

	/* A reader sleeps; a writer AND poll() on the same device must not block. */
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "reader did not sleep");
	t = now_s();
	CHECK(pollev(rn, POLLOUT, 2000) & POLLOUT, "poll() blocked while a reader sleeps");
	op_start(&o2, w, 1, "hi", 2);
	CHECK(op_wait(&o2, WAKE_MS), "write blocked while a reader sleeps (lock held while sleeping?)");
	CHECK(o2.ret == 2, "write returned %zd", o2.ret);
	CHECK(op_wait(&o, WAKE_MS) && o.ret == 2, "reader not woken");
	CHECK(now_s() - t < 2 * WAKE_MS / 1000.0, "too slow");

	/* A writer sleeps on a full buffer; a reader must not block. */
	CHECK(put(w, cap, &wp) == 0, "fill");
	fill_pat(b, 8, wp);
	op_start(&o, w, 1, b, 8);
	CHECK(!op_wait(&o, BLOCK_MS), "writer did not sleep");
	uint8_t big[64];
	op_start(&o2, rn, 0, big, 64);
	CHECK(op_wait(&o2, WAKE_MS), "read blocked while a writer sleeps (lock held while sleeping?)");
	CHECK(o2.ret == 64 && check_pat(big, 64, rp), "read wrong");
	rp += 64;
	CHECK(op_wait(&o, WAKE_MS) && o.ret == 8, "writer not woken");
	wp += 8;
	CHECK(get(rn, wp - rp, &rp) == 0, "data wrong");

	/* Other device must be usable while a task sleeps on dev0. */
	op_start(&o, r, 0, b, sizeof(b));
	CHECK(!op_wait(&o, BLOCK_MS), "reader did not sleep (2)");
	drain(DEV1);
	int w1 = xopen(DEV1, O_WRONLY | O_NONBLOCK);
	CHECK(write(w1, "x", 1) == 1, "dev1 blocked while a reader sleeps on dev0");
	close(w1);
	drain(DEV1);
	CHECK(write(w, "z", 1) == 1, "write");
	CHECK(op_wait(&o, WAKE_MS), "reader not woken (2)");
	close(w); close(r); close(rn);
	return 0;
}

/* ------------------------------------------------------------------ */

struct test {
	const char *id;
	const char *req;
	const char *name;
	int (*fn)(void);
	int long_test;
};

static const struct test tests[] = {
	{ "T01", "S1-S3", "two devices auto-created, dynamic major, ring of `capacity` bytes", t01, 0 },
	{ "T02", "S3",    "devices do not share buffer/state", t02, 0 },
	{ "T03", "S4",    "stream device: lseek/pread/pwrite -> ESPIPE", t03, 0 },
	{ "T04", "B1",    "read returns <= requested, oldest bytes first, removes them (with wrap-around)", t04, 0 },
	{ "T05", "B2",    "read sleeps on empty buffer while a writer is open", t05, 0 },
	{ "T06", "B3",    "read returns 0 when empty and no writer is open", t06, 0 },
	{ "T07", "B4",    "write stores as many bytes as fit and returns that count", t07, 0 },
	{ "T08", "B5",    "write sleeps on full buffer until a reader frees space", t08, 0 },
	{ "T09", "B6",    "writes <= 64 bytes are atomic and never interleaved", t09, 0 },
	{ "T10", "B7",    "O_NONBLOCK read/write return EAGAIN instead of sleeping", t10, 0 },
	{ "T11", "B8",    "signal during sleep -> -ERESTARTSYS (EINTR / SA_RESTART)", t11, 0 },
	{ "T12", "B9",    "invalid user pointer -> EFAULT, buffer unchanged", t12, 0 },
	{ "T13", "B10",   "poll: readable iff data, writable iff free space, wakes up", t13, 0 },
	{ "T15", "C1",    "stress 4 writers + 4 readers, every byte read exactly once", t15, 1 },
	{ "T16", "C2",    "no sleeping while holding the lock the waker needs", t16, 0 },
};
#define NTESTS (int)(sizeof(tests) / sizeof(tests[0]))

static int run_one(const struct test *t)
{
	int timeout = t->long_test ? stress_secs + 60 : test_timeout;
	double t0 = now_s();
	int status, rc;

	printf("[ RUN] %s (%s) %s\n", t->id, t->req, t->name);
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {
		alarm(0);
		_exit(t->fn() ? 1 : 0);
	}
	for (;;) {
		pid_t p = waitpid(pid, &status, WNOHANG);
		if (p == pid)
			break;
		if (now_s() - t0 > timeout) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			printf("      FAIL: timed out after %d s (task hung: deadlock or lost wake-up)\n",
			       timeout);
			status = -1;
			break;
		}
		msleep(20);
	}
	rc = (status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
	if (status != -1 && WIFSIGNALED(status))
		printf("      FAIL: test process killed by signal %d\n", WTERMSIG(status));
	printf("[%s] %s (%s) %s  (%.2fs)\n", rc ? "FAIL" : "PASS", t->id, t->req,
	       t->name, now_s() - t0);
	fflush(stdout);
	return rc;
}

static size_t read_capacity(void)
{
	glob_t g;
	size_t c = 0;

	if (glob("/sys/module/sbpipe*/parameters/capacity", 0, NULL, &g) == 0) {
		FILE *f = fopen(g.gl_pathv[0], "r");

		if (f) {
			if (fscanf(f, "%zu", &c) != 1)
				c = 0;
			fclose(f);
		}
		globfree(&g);
	}
	return c;
}

int main(int argc, char **argv)
{
	int opt, failed = 0, ran = 0;

	while ((opt = getopt(argc, argv, "c:s:t:l")) != -1) {
		switch (opt) {
		case 'c': cap = strtoul(optarg, NULL, 0); break;
		case 's': stress_secs = atoi(optarg); break;
		case 't': test_timeout = atoi(optarg); break;
		case 'l':
			for (int i = 0; i < NTESTS; i++)
				printf("%s  %-6s %s\n", tests[i].id, tests[i].req, tests[i].name);
			return 0;
		default:
			fprintf(stderr, "usage: %s [-c cap] [-s secs] [-t timeout] [-l] [TEST...]\n",
				argv[0]);
			return 2;
		}
	}
	if (!cap)
		cap = read_capacity();
	if (cap < ATOMIC_MAX) {
		fprintf(stderr, "sbpipe module not loaded (no capacity parameter)\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);

	for (int i = 0; i < NTESTS; i++) {
		int want = optind == argc;

		for (int a = optind; a < argc; a++)
			if (!strcasecmp(argv[a], tests[i].id))
				want = 1;
		if (!want)
			continue;
		ran++;
		failed += run_one(&tests[i]);
	}
	printf("sbtest: %d run, %d passed, %d failed\n", ran, ran - failed, failed);
	return failed ? 1 : 0;
}
