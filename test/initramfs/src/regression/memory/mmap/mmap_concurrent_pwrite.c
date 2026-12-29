// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../common/test.h"

#define PAGE_SIZE 4096UL
#define WRITE_CHUNK (4UL * PAGE_SIZE)
#define UNFAULTED_PAGES 4096UL
#define REPLACE_PAGES 256UL
#define MAX_FIXED_MMAP_ITERS 200
#define MAX_PLAIN_MMAP_ITERS 4000
#define TRIAL_TIMEOUT_MS 10000ULL
#define TRIAL_COUNT 3

enum map_kind {
	MAP_FIXED_SHARED,
	MAP_PLAIN_SHARED_READ,
	MAP_PLAIN_PRIVATE_READ,
};

struct shared_state {
	_Atomic int ready;
	_Atomic int stop;
	_Atomic unsigned long pwrite_iters;
	_Atomic unsigned long mmap_iters;
	_Atomic int err_code;
};

struct worker_args {
	int write_fd;
	int mmap_fd;
	size_t chunk_len;
	enum map_kind kind;
	char *unfaulted_pool;
	void *fixed_region;
	struct shared_state *st;
};

static uint64_t now_ms(void)
{
	struct timespec ts;

	CHECK(clock_gettime(CLOCK_MONOTONIC, &ts));
	return (uint64_t)ts.tv_sec * 1000ULL +
	       (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void sleep_ms(uint64_t ms)
{
	struct timespec ts = {
		.tv_sec = (time_t)(ms / 1000ULL),
		.tv_nsec = (long)((ms % 1000ULL) * 1000000ULL),
	};

	nanosleep(&ts, NULL);
}

static void *pwrite_worker(void *arg)
{
	struct worker_args *a = arg;
	size_t max_iters = (UNFAULTED_PAGES * PAGE_SIZE) / a->chunk_len;

	atomic_fetch_add(&a->st->ready, 1);
	while (atomic_load(&a->st->ready) < 2 && !atomic_load(&a->st->stop)) {
	}

	for (size_t i = 0; i < max_iters; i++) {
		if (atomic_load(&a->st->stop))
			break;

		const char *buf = a->unfaulted_pool + i * a->chunk_len;
		ssize_t n = pwrite(a->write_fd, buf, a->chunk_len, 0);
		if (n != (ssize_t)a->chunk_len) {
			atomic_store(&a->st->err_code, errno ? errno : EIO);
			break;
		}
		atomic_fetch_add(&a->st->pwrite_iters, 1);
	}

	atomic_store(&a->st->stop, 1);
	return NULL;
}

static void *mmap_worker(void *arg)
{
	struct worker_args *a = arg;
	const size_t replace_len = REPLACE_PAGES * PAGE_SIZE;

	atomic_fetch_add(&a->st->ready, 1);
	while (atomic_load(&a->st->ready) < 2 && !atomic_load(&a->st->stop)) {
	}

	if (a->kind == MAP_FIXED_SHARED) {
		for (int i = 0; i < MAX_FIXED_MMAP_ITERS; i++) {
			if (atomic_load(&a->st->stop))
				break;

			void *p = mmap(a->fixed_region, replace_len,
				       PROT_READ | PROT_WRITE,
				       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
				       -1, 0);
			if (p == MAP_FAILED) {
				atomic_store(&a->st->err_code,
					     errno ? errno : ENOMEM);
				break;
			}
			for (size_t off = 0; off < replace_len;
			     off += PAGE_SIZE) {
				((volatile char *)p)[off] = (char)(i & 0xff);
			}

			void *m = mmap(a->fixed_region, replace_len,
				       PROT_READ | PROT_WRITE,
				       MAP_SHARED | MAP_FIXED, a->mmap_fd, 0);
			if (m == MAP_FAILED) {
				atomic_store(&a->st->err_code,
					     errno ? errno : ENOMEM);
				break;
			}
			atomic_fetch_add(&a->st->mmap_iters, 1);
		}
	} else {
		int flags = (a->kind == MAP_PLAIN_SHARED_READ) ? MAP_SHARED :
								 MAP_PRIVATE;

		for (int i = 0; i < MAX_PLAIN_MMAP_ITERS; i++) {
			if (atomic_load(&a->st->stop))
				break;

			void *m = mmap(NULL, PAGE_SIZE, PROT_READ, flags,
				       a->mmap_fd, 0);
			if (m == MAP_FAILED) {
				atomic_store(&a->st->err_code,
					     errno ? errno : ENOMEM);
				break;
			}
			if (munmap(m, PAGE_SIZE) != 0) {
				atomic_store(&a->st->err_code,
					     errno ? errno : EINVAL);
				break;
			}
			atomic_fetch_add(&a->st->mmap_iters, 1);
		}
	}

	atomic_store(&a->st->stop, 1);
	return NULL;
}

static int run_trial(int write_fd, int mmap_fd, size_t chunk_len,
		     enum map_kind kind)
{
	struct shared_state *st =
		CHECK_WITH(mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
				MAP_SHARED | MAP_ANONYMOUS, -1, 0),
			   _ret != MAP_FAILED);
	memset(st, 0, sizeof(*st));

	pid_t child = CHECK(fork());
	if (child == 0) {
		char *pool = mmap(NULL, UNFAULTED_PAGES * PAGE_SIZE,
				  PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (pool == MAP_FAILED)
			_exit(10);

		void *fixed = NULL;
		if (kind == MAP_FIXED_SHARED) {
			fixed = mmap(NULL, REPLACE_PAGES * PAGE_SIZE,
				     PROT_READ | PROT_WRITE,
				     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (fixed == MAP_FAILED) {
				munmap(pool, UNFAULTED_PAGES * PAGE_SIZE);
				_exit(11);
			}
		}

		struct worker_args args = {
			.write_fd = write_fd,
			.mmap_fd = mmap_fd,
			.chunk_len = chunk_len,
			.kind = kind,
			.unfaulted_pool = pool,
			.fixed_region = fixed,
			.st = st,
		};

		pthread_t t_pwrite, t_mmap;
		if (pthread_create(&t_pwrite, NULL, pwrite_worker, &args) != 0)
			_exit(12);
		if (pthread_create(&t_mmap, NULL, mmap_worker, &args) != 0) {
			atomic_store(&st->stop, 1);
			pthread_join(t_pwrite, NULL);
			_exit(13);
		}

		pthread_join(t_mmap, NULL);
		atomic_store(&st->stop, 1);
		pthread_join(t_pwrite, NULL);

		if (fixed != NULL)
			munmap(fixed, REPLACE_PAGES * PAGE_SIZE);
		munmap(pool, UNFAULTED_PAGES * PAGE_SIZE);
		_exit(atomic_load(&st->err_code) ? 14 : 0);
	}

	uint64_t deadline = now_ms() + TRIAL_TIMEOUT_MS;
	int status = 0;
	int finished = 0;

	while (now_ms() < deadline) {
		pid_t r = waitpid(child, &status, WNOHANG);
		if (r == child) {
			finished = 1;
			break;
		}
		if (r < 0)
			break;
		sleep_ms(20);
	}

	int ok = 0;
	int fail_errno = 0;
	if (finished) {
		int err = atomic_load(&st->err_code);

		ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && err == 0;
		if (!ok) {
			fail_errno = err ? err : ECHILD;
			fprintf(stderr,
				"child failed: status=0x%x err=%d pwrite_iters=%lu mmap_iters=%lu\n",
				status, err, atomic_load(&st->pwrite_iters),
				atomic_load(&st->mmap_iters));
		}
	} else {
		fail_errno = ETIMEDOUT;
		fprintf(stderr,
			"concurrent mmap/pwrite timed out: pwrite_iters=%lu mmap_iters=%lu\n",
			atomic_load(&st->pwrite_iters),
			atomic_load(&st->mmap_iters));
		kill(child, SIGKILL);
		sleep_ms(200);
		(void)waitpid(child, &status, WNOHANG);
	}

	CHECK(munmap(st, PAGE_SIZE));
	if (!ok) {
		errno = fail_errno;
		return -1;
	}
	errno = 0;
	return 0;
}

static void init_file(int fd, size_t len)
{
	char *buf = CHECK_WITH(malloc(len), _ret != NULL);

	memset(buf, 0x5a, len);
	CHECK_WITH(pwrite(fd, buf, len, 0), _ret == (ssize_t)len);
	free(buf);
}

/*
 * Concurrent `mmap` and `pwrite` reading from untouched anonymous pages on the
 * same file must make forward progress without deadlocking across memfd, tmpfs,
 * and ext2 (including `O_DIRECT` writes).
 */
FN_TEST(memfd_concurrent_mmap_pwrite)
{
	int fd = TEST_SUCC(memfd_create("concurrent_mmap_pwrite", 0));

	init_file(fd, PAGE_SIZE);
	for (int i = 0; i < TRIAL_COUNT; i++) {
		TEST_RES(run_trial(fd, fd, PAGE_SIZE, MAP_FIXED_SHARED),
			 _ret == 0);
		TEST_RES(run_trial(fd, fd, PAGE_SIZE, MAP_PLAIN_SHARED_READ),
			 _ret == 0);
	}
	TEST_SUCC(close(fd));
}
END_TEST()

FN_TEST(tmpfs_concurrent_mmap_pwrite)
{
	char path[] = "/tmp/mmap_pwrite_XXXXXX";
	int fd = TEST_SUCC(mkstemp(path));

	init_file(fd, PAGE_SIZE);
	for (int i = 0; i < TRIAL_COUNT; i++) {
		TEST_RES(run_trial(fd, fd, PAGE_SIZE, MAP_FIXED_SHARED),
			 _ret == 0);
	}
	TEST_SUCC(close(fd));
	TEST_SUCC(unlink(path));
}
END_TEST()

FN_TEST(ext2_concurrent_mmap_pwrite)
{
	char path[] = "/ext2/mmap_pwrite_XXXXXX";
	int fd = TEST_SUCC(mkstemp(path));

	init_file(fd, WRITE_CHUNK);
	for (int i = 0; i < TRIAL_COUNT; i++) {
		TEST_RES(run_trial(fd, fd, PAGE_SIZE, MAP_FIXED_SHARED),
			 _ret == 0);
	}

	int direct_fd = TEST_SUCC(open(path, O_RDWR | O_DIRECT));

	for (int i = 0; i < TRIAL_COUNT; i++) {
		TEST_RES(run_trial(direct_fd, fd, WRITE_CHUNK,
				   MAP_PLAIN_PRIVATE_READ),
			 _ret == 0);
	}
	TEST_SUCC(close(direct_fd));
	TEST_SUCC(close(fd));
	TEST_SUCC(unlink(path));
}
END_TEST()
