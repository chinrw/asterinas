// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include <fcntl.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>

#include "../common/test.h"

#define TEST_FILE "/ext2/page_cache_reclaim"
#define READ_SIZE (1024 * 1024)
#define MAX_RECLAIM_WAITS 1000

static const char zeros[READ_SIZE];
static pthread_barrier_t ready;
static size_t total_bytes, file_bytes, ballast_bytes, page_size;
static char *ballast;
static int fd, num_workers;

struct worker {
	pthread_t thread;
	int index;
};

static void *read_file(void *arg)
{
	int index = ((struct worker *)arg)->index;
	char *buffer = CHECK_WITH(malloc(READ_SIZE), _ret != NULL);
	memset(buffer, 0, READ_SIZE);

	/* Anonymous pages create pressure without filling the reclaim queue. */
	size_t start =
		ballast_bytes / page_size * index / num_workers * page_size;
	size_t end = ballast_bytes / page_size * (index + 1) / num_workers *
		     page_size;
	for (size_t offset = start; offset < end; offset += page_size)
		ballast[offset] = 1;

	CHECK_WITH(pthread_barrier_wait(&ready),
		   _ret == 0 || _ret == PTHREAD_BARRIER_SERIAL_THREAD);

	int reclaim_waits = 0;
	for (size_t offset = index * READ_SIZE; offset < file_bytes;
	     offset += num_workers * READ_SIZE) {
		CHECK_WITH(pread(fd, buffer, READ_SIZE, offset),
			   _ret == READ_SIZE &&
				   memcmp(buffer, zeros, READ_SIZE) == 0);

		/*
		 * Give background reclaim time to catch up. Bound the total
		 * wait to ten seconds so kernels without reclaim eventually
		 * reach an allocation failure instead of hanging here.
		 */
		struct sysinfo info;
		CHECK(sysinfo(&info));
		while ((size_t)info.freeram * info.mem_unit <
			       total_bytes / 16 &&
		       reclaim_waits < MAX_RECLAIM_WAITS) {
			struct timespec pause = { .tv_nsec = 10000000 };
			CHECK(nanosleep(&pause, NULL));
			reclaim_waits++;
			CHECK(sysinfo(&info));
		}
	}

	free(buffer);
	return NULL;
}

/*
 * Sparse ext2 holes create clean cache pages without data-block I/O.
 * Keep the inode and anonymous pages alive until all reads finish:
 * completing the reads then requires reclaiming earlier cache pages.
 */
FN_TEST(read_file_under_memory_pressure)
{
	struct sysinfo info;
	TEST_SUCC(sysinfo(&info));
	total_bytes = (size_t)info.totalram * info.mem_unit;
	size_t free_bytes = (size_t)info.freeram * info.mem_unit;
	page_size = TEST_RES(sysconf(_SC_PAGESIZE), _ret > 0);

	/* Prefer one reader per CPU to consume CPU-local free memory. */
	cpu_set_t allowed_cpus;
	TEST_SUCC(sched_getaffinity(0, sizeof(allowed_cpus), &allowed_cpus));
	size_t cpu_count = CPU_COUNT(&allowed_cpus);

	/*
	 * Reserve one buffer's worth of space per reader for thread overhead.
	 * Limit readers to half of free RAM. They check memory pressure only
	 * after the first read, so that batch must fit in half the cache budget.
	 */
	const size_t worker_bytes = 2 * READ_SIZE;
	size_t cache_bytes = total_bytes / 8;
	size_t worker_budget = MIN(cache_bytes, free_bytes / 2);
	num_workers = MIN(cpu_count, worker_budget / worker_bytes);
	SKIP_TEST_IF(num_workers == 0);

	/* Leave an eighth of RAM for file cache, then read a fifth of RAM. */
	size_t reserve = cache_bytes + num_workers * worker_bytes;
	ballast_bytes = free_bytes > reserve ? free_bytes - reserve : 0;
	ballast_bytes = ballast_bytes / page_size * page_size;

	fd = TEST_SUCC(open(TEST_FILE, O_CREAT | O_EXCL | O_RDWR, 0600));
	TEST_SUCC(unlink(TEST_FILE));
	file_bytes = (total_bytes / 5 / READ_SIZE + 1) * READ_SIZE;
	TEST_SUCC(ftruncate(fd, file_bytes));

	if (ballast_bytes != 0)
		ballast = TEST_RES(mmap(NULL, ballast_bytes,
					PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
				   _ret != MAP_FAILED);

	struct worker *workers =
		TEST_RES(calloc(num_workers, sizeof(*workers)), _ret != NULL);
	TEST_SUCC(pthread_barrier_init(&ready, NULL, num_workers));

	int index = 0;
	for (int cpu = 0; cpu < CPU_SETSIZE && index < num_workers; cpu++) {
		if (!CPU_ISSET(cpu, &allowed_cpus))
			continue;

		cpu_set_t affinity;
		CPU_ZERO(&affinity);
		CPU_SET(cpu, &affinity);

		/* New threads inherit affinity; existing threads need not migrate. */
		TEST_SUCC(sched_setaffinity(0, sizeof(affinity), &affinity));
		workers[index].index = index;
		TEST_SUCC(pthread_create(&workers[index].thread, NULL,
					 read_file, &workers[index]));
		index++;
	}
	TEST_SUCC(sched_setaffinity(0, sizeof(allowed_cpus), &allowed_cpus));

	for (int i = 0; i < num_workers; i++)
		TEST_SUCC(pthread_join(workers[i].thread, NULL));

	if (ballast_bytes != 0)
		TEST_SUCC(munmap(ballast, ballast_bytes));
	TEST_SUCC(close(fd));
	TEST_SUCC(pthread_barrier_destroy(&ready));
	free(workers);
}
END_TEST()

/*
 * Repeated page-aligned writes with an invalid user buffer must fail with
 * EFAULT without pinning unreclaimable cache pages across the written range.
 */
FN_TEST(efault_aligned_writes_do_not_leak_cache_memory)
{
	const size_t chunk = 128 * 1024;
	const size_t total = 64 * 1024 * 1024;
	const char *path = "/ext2/page_cache_efault_leak";

	int test_fd = TEST_SUCC(open(path, O_CREAT | O_TRUNC | O_RDWR, 0600));
	TEST_SUCC(ftruncate(test_fd, (off_t)total));

	void *bad_buf = TEST_RES(mmap(NULL, chunk, PROT_NONE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
				 _ret != MAP_FAILED);

	struct sysinfo before;
	TEST_SUCC(sysinfo(&before));
	size_t free_before = (size_t)before.freeram * before.mem_unit;

	int bad_faults = 0;
	for (size_t off = 0; off < total; off += chunk) {
		errno = 0;
		if (pwrite(test_fd, bad_buf, chunk, (off_t)off) != -1 ||
		    errno != EFAULT)
			bad_faults++;
	}
	TEST_RES(bad_faults, _ret == 0);

	TEST_SUCC(munmap(bad_buf, chunk));

	struct sysinfo after;
	TEST_SUCC(sysinfo(&after));
	size_t free_after = (size_t)after.freeram * after.mem_unit;
	size_t dropped = free_before > free_after ? free_before - free_after :
						    0;

	/* Before the fix, 64 MiB of uninitialized pages stayed pinned here. */
	TEST_RES(dropped < 16 * 1024 * 1024, _ret == 1);

	TEST_SUCC(close(test_fd));
	TEST_SUCC(unlink(path));
}
END_TEST()

/*
 * A single-threaded page-aligned pwrite whose source buffer is a cold mapping
 * of the same file page must fault in the source data without deadlocking.
 */
FN_TEST(pwrite_from_own_cold_mmap_completes)
{
	const size_t page_sz = 4096;
	const char *path = "/ext2/page_cache_self_mmap_pwrite";

	int direct_fd = TEST_SUCC(
		open(path, O_CREAT | O_TRUNC | O_RDWR | O_DIRECT, 0600));
	void *aligned = NULL;
	TEST_RES(posix_memalign(&aligned, page_sz, page_sz), _ret == 0);
	memset(aligned, 0x5a, page_sz);
	TEST_RES(pwrite(direct_fd, aligned, page_sz, 0),
		 _ret == (ssize_t)page_sz);
	TEST_SUCC(close(direct_fd));

	/* Page 0 is on disk but absent from the page cache. */
	int buf_fd = TEST_SUCC(open(path, O_RDWR));
	unsigned char *map =
		TEST_RES(mmap(NULL, page_sz, PROT_READ, MAP_PRIVATE, buf_fd, 0),
			 _ret != MAP_FAILED);

	TEST_RES(pwrite(buf_fd, map, page_sz, 0), _ret == (ssize_t)page_sz);

	unsigned char readback[4096];
	memset(readback, 0, sizeof(readback));
	TEST_RES(pread(buf_fd, readback, page_sz, 0), _ret == (ssize_t)page_sz);
	TEST_RES(memcmp(readback, aligned, page_sz), _ret == 0);

	free(aligned);
	TEST_SUCC(munmap(map, page_sz));
	TEST_SUCC(close(buf_fd));
	TEST_SUCC(unlink(path));
}
END_TEST()
