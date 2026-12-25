/* SPDX-License-Identifier: MPL-2.0 */

/*
 * Verify that concurrent direct I/O operations targeting or sourcing a
 * `MAP_SHARED` mapping of the same file complete without deadlocking and
 * preserve data integrity across both single-window and multi-window transfers.
 */

#define _GNU_SOURCE

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../common/test.h"
#include "fs_test.h"

#define RACE_FILE_PATH EXT_TEST_ROOT "/aster_direct_io_mmap_race"
#define MULTI_FILE_PATH EXT_TEST_ROOT "/aster_direct_io_mmap_multi"
#define PAGE_SZ 4096
#define HALF_SZ (32 * 1024)
#define RACE_FILE_SZ (64 * 1024)
#define RACE_ROUNDS 300
#define MULTI_BLOCKS (256 + 17)
#define MULTI_SZ (MULTI_BLOCKS * PAGE_SZ)

struct race_ctx {
	int direct_fd;
	unsigned char *shared_map;
	unsigned char *aligned_buf;
	pthread_barrier_t start_barrier;
	pthread_barrier_t end_barrier;
	atomic_int failed;
};

static void *direct_read_into_shared_worker(void *arg)
{
	struct race_ctx *ctx = arg;

	for (int r = 0; r < RACE_ROUNDS; r++) {
		int rc = pthread_barrier_wait(&ctx->start_barrier);
		if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
			atomic_store(&ctx->failed, 1);

		ssize_t n = pread(ctx->direct_fd, ctx->shared_map, HALF_SZ,
				  HALF_SZ);
		if (n != HALF_SZ)
			atomic_store(&ctx->failed, 1);

		rc = pthread_barrier_wait(&ctx->end_barrier);
		if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
			atomic_store(&ctx->failed, 1);
	}

	return NULL;
}

static void *direct_read_dirty_half_worker(void *arg)
{
	struct race_ctx *ctx = arg;

	for (int r = 0; r < RACE_ROUNDS; r++) {
		int rc = pthread_barrier_wait(&ctx->start_barrier);
		if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
			atomic_store(&ctx->failed, 1);

		ssize_t n = pread(ctx->direct_fd, ctx->aligned_buf, HALF_SZ, 0);
		if (n != HALF_SZ)
			atomic_store(&ctx->failed, 1);

		rc = pthread_barrier_wait(&ctx->end_barrier);
		if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
			atomic_store(&ctx->failed, 1);
	}

	return NULL;
}

FN_TEST(concurrent_direct_pread_into_shared_mapping)
{
	unsigned char init_buf[RACE_FILE_SZ];
	memset(init_buf, 0x33, sizeof(init_buf));

	int buf_fd = TEST_SUCC(
		open(RACE_FILE_PATH, O_RDWR | O_CREAT | O_TRUNC, 0600));
	TEST_RES(pwrite(buf_fd, init_buf, sizeof(init_buf), 0),
		 _ret == (ssize_t)sizeof(init_buf));
	TEST_SUCC(fsync(buf_fd));

	int direct_fd = TEST_SUCC(open(RACE_FILE_PATH, O_RDWR | O_DIRECT));
	void *aligned = NULL;
	TEST_RES(posix_memalign(&aligned, PAGE_SZ, HALF_SZ), _ret == 0);
	unsigned char *shared_map = mmap(NULL, RACE_FILE_SZ,
					 PROT_READ | PROT_WRITE, MAP_SHARED,
					 buf_fd, 0);
	TEST_RES(shared_map != MAP_FAILED, _ret == 1);

	struct race_ctx ctx = {
		.direct_fd = direct_fd,
		.shared_map = shared_map,
		.aligned_buf = aligned,
		.failed = 0,
	};
	TEST_RES(pthread_barrier_init(&ctx.start_barrier, NULL, 3), _ret == 0);
	TEST_RES(pthread_barrier_init(&ctx.end_barrier, NULL, 3), _ret == 0);

	pthread_t t_a;
	pthread_t t_b;
	TEST_RES(pthread_create(&t_a, NULL, direct_read_into_shared_worker,
				&ctx),
		 _ret == 0);
	TEST_RES(pthread_create(&t_b, NULL, direct_read_dirty_half_worker,
				&ctx),
		 _ret == 0);

	int mismatch = 0;
	for (int r = 0; r < RACE_ROUNDS; r++) {
		/* Dirty the first half while leaving the second half clean. */
		for (size_t off = 0; off < HALF_SZ; off += PAGE_SZ)
			shared_map[off] = (unsigned char)((r & 0x7f) + 1);

		int rc = pthread_barrier_wait(&ctx.start_barrier);
		if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
			atomic_store(&ctx.failed, 1);

		rc = pthread_barrier_wait(&ctx.end_barrier);
		if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
			atomic_store(&ctx.failed, 1);

		if (!buffer_is_filled((const char *)shared_map, HALF_SZ, 0x33))
			mismatch++;
	}

	TEST_RES(pthread_join(t_a, NULL), _ret == 0);
	TEST_RES(pthread_join(t_b, NULL), _ret == 0);
	TEST_RES(atomic_load(&ctx.failed), _ret == 0);
	TEST_RES(mismatch, _ret == 0);

	TEST_RES(pthread_barrier_destroy(&ctx.start_barrier), _ret == 0);
	TEST_RES(pthread_barrier_destroy(&ctx.end_barrier), _ret == 0);
	TEST_SUCC(munmap(shared_map, RACE_FILE_SZ));
	free(aligned);
	TEST_SUCC(close(direct_fd));
	TEST_SUCC(close(buf_fd));
	TEST_SUCC(unlink(RACE_FILE_PATH));
}
END_TEST()

FN_TEST(direct_pwrite_from_shared_mapping_multi_window)
{
	int buf_fd = TEST_SUCC(
		open(MULTI_FILE_PATH, O_RDWR | O_CREAT | O_TRUNC, 0600));
	TEST_SUCC(ftruncate(buf_fd, MULTI_SZ));

	unsigned char *shared_map = mmap(NULL, MULTI_SZ, PROT_READ | PROT_WRITE,
					 MAP_SHARED, buf_fd, 0);
	TEST_RES(shared_map != MAP_FAILED, _ret == 1);

	for (size_t blk = 0; blk < MULTI_BLOCKS; blk++)
		memset(shared_map + blk * PAGE_SZ, (int)((blk % 251) + 1),
		       PAGE_SZ);
	TEST_SUCC(msync(shared_map, MULTI_SZ, MS_SYNC));

	int direct_fd = TEST_SUCC(open(MULTI_FILE_PATH, O_RDWR | O_DIRECT));
	/* Write directly from a freshly mapped `MAP_SHARED` source across windows. */
	unsigned char *cold_src =
		mmap(NULL, MULTI_SZ, PROT_READ, MAP_SHARED, buf_fd, 0);
	TEST_RES(cold_src != MAP_FAILED, _ret == 1);

	TEST_RES(pwrite(direct_fd, cold_src, MULTI_SZ, MULTI_SZ),
		 _ret == (ssize_t)MULTI_SZ);

	void *verify_buf = NULL;
	TEST_RES(posix_memalign(&verify_buf, PAGE_SZ, MULTI_SZ), _ret == 0);
	memset(verify_buf, 0, MULTI_SZ);
	TEST_RES(pread(direct_fd, verify_buf, MULTI_SZ, MULTI_SZ),
		 _ret == (ssize_t)MULTI_SZ);
	TEST_RES(memcmp(verify_buf, shared_map, MULTI_SZ), _ret == 0);

	free(verify_buf);
	TEST_SUCC(munmap(cold_src, MULTI_SZ));
	TEST_SUCC(munmap(shared_map, MULTI_SZ));
	TEST_SUCC(close(direct_fd));
	TEST_SUCC(close(buf_fd));
	TEST_SUCC(unlink(MULTI_FILE_PATH));
}
END_TEST()
