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
#define READ_SIZE (256 * 1024)
#define MAX_RECLAIM_WAITS 1000
#define MAX_MAPPED_BYTES ((size_t)8 * 1024 * 1024)

static const char zeros[READ_SIZE];
static pthread_barrier_t ready;
static size_t total_bytes, file_bytes, ballast_bytes, page_size;
static size_t prefix_bytes, mapped_bytes;
static char *ballast, *mapped;
static int fd, num_workers;

struct worker {
	pthread_t thread;
	int index;
};

static void sync_readers(void)
{
	CHECK_WITH(pthread_barrier_wait(&ready),
		   _ret == 0 || _ret == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void read_range(int index, char *buffer, size_t begin, size_t end)
{
	for (size_t offset = begin + (size_t)index * READ_SIZE; offset < end;
	     offset += (size_t)num_workers * READ_SIZE) {
		CHECK_WITH(pread(fd, buffer, READ_SIZE, offset),
			   _ret == READ_SIZE &&
				   memcmp(buffer, zeros, READ_SIZE) == 0);

#ifdef __asterinas__
		/*
		 * Pause at the reclaim worker's 10% low watermark. Give
		 * reclaim up to ten seconds to catch up each time. Linux
		 * keeps clean cache resident rather than restoring this
		 * raw freeram threshold.
		 */
		int reclaim_waits = 0;
		struct sysinfo info;
		CHECK(sysinfo(&info));
		while ((size_t)info.freeram * info.mem_unit <
		       total_bytes / 10) {
			if (reclaim_waits == MAX_RECLAIM_WAITS) {
				fprintf(stderr,
					"Timed out waiting for page cache reclaim\n");
				exit(EXIT_FAILURE);
			}
			struct timespec pause = { .tv_nsec = 10000000 };
			CHECK(nanosleep(&pause, NULL));
			reclaim_waits++;
			CHECK(sysinfo(&info));
		}
#endif
	}
}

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

	sync_readers();

	if (mapped_bytes != 0) {
		read_range(index, buffer, 0, prefix_bytes);
		sync_readers();

		read_range(index, buffer, prefix_bytes,
			   prefix_bytes + mapped_bytes);
		volatile const char *mapped_view = mapped;
		for (size_t off = (size_t)index * page_size; off < mapped_bytes;
		     off += (size_t)num_workers * page_size) {
			char byte = mapped_view[off];
			CHECK_WITH(byte, _ret == 0);
		}
		sync_readers();
	}

	read_range(index, buffer, prefix_bytes + mapped_bytes, file_bytes);

	free(buffer);
	return NULL;
}

static int run_reclaim_pressure(size_t max_mapped_bytes)
{
	struct sysinfo info;
	CHECK(sysinfo(&info));
	total_bytes = (size_t)info.totalram * info.mem_unit;
	size_t free_bytes = (size_t)info.freeram * info.mem_unit;
	page_size = CHECK_WITH(sysconf(_SC_PAGESIZE), _ret > 0);

	/* Prefer one reader per CPU to consume CPU-local free memory. */
	cpu_set_t allowed_cpus;
	CHECK(sched_getaffinity(0, sizeof(allowed_cpus), &allowed_cpus));
	size_t cpu_count = CPU_COUNT(&allowed_cpus);

	/*
	 * Reserve 1 MiB per reader for thread overhead.
	 * Limit readers to half of free RAM. They check memory pressure only
	 * after the first read, so that batch must fit in half the cache budget.
	 */
	const size_t worker_bytes = 1024 * 1024 + READ_SIZE;
	size_t cache_bytes = total_bytes / 8;
	size_t worker_budget = MIN(cache_bytes, free_bytes / 2);
	num_workers = MIN(cpu_count, worker_budget / worker_bytes);
	if (num_workers == 0)
		return -1;

	/* Leave an eighth of RAM for file cache, then read a fifth of RAM. */
	if (max_mapped_bytes != 0) {
		/*
		 * Cap the mapped window so it fits comfortably inside the
		 * cache budget and add it to `reserve` to preserve clean-cache
		 * headroom. Size the clean prefix just past the 1/8-to-1/10
		 * watermark gap so reading the prefix and mapped window enters
		 * memory pressure before the disjoint suffix reads begin.
		 */
		mapped_bytes = MIN(max_mapped_bytes, cache_bytes / 8);
		mapped_bytes = mapped_bytes / READ_SIZE * READ_SIZE;
		prefix_bytes =
			((cache_bytes - total_bytes / 10) / READ_SIZE + 1) *
			READ_SIZE;
		file_bytes = (total_bytes / 5 / READ_SIZE + 1) * READ_SIZE +
			     mapped_bytes;
		if (mapped_bytes == 0 || prefix_bytes == 0 ||
		    READ_SIZE % page_size != 0 ||
		    prefix_bytes + mapped_bytes >= file_bytes)
			return -1;
	} else {
		prefix_bytes = 0;
		mapped_bytes = 0;
		file_bytes = (total_bytes / 5 / READ_SIZE + 1) * READ_SIZE;
	}

	size_t reserve =
		cache_bytes + num_workers * worker_bytes + mapped_bytes;
	ballast_bytes = free_bytes > reserve ? free_bytes - reserve : 0;
	ballast_bytes = ballast_bytes / page_size * page_size;

	fd = CHECK(open(TEST_FILE, O_CREAT | O_EXCL | O_RDWR, 0600));
	CHECK(unlink(TEST_FILE));
	CHECK(ftruncate(fd, file_bytes));

	if (ballast_bytes != 0)
		ballast = CHECK_WITH(mmap(NULL, ballast_bytes,
					  PROT_READ | PROT_WRITE,
					  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
				     _ret != MAP_FAILED);

	if (mapped_bytes != 0)
		mapped = CHECK_WITH(mmap(NULL, mapped_bytes, PROT_READ,
					 MAP_SHARED, fd, prefix_bytes),
				    _ret != MAP_FAILED);

	struct worker *workers =
		CHECK_WITH(calloc(num_workers, sizeof(*workers)), _ret != NULL);
	CHECK_WITH(pthread_barrier_init(&ready, NULL, num_workers), _ret == 0);

	int index = 0;
	for (int cpu = 0; cpu < CPU_SETSIZE && index < num_workers; cpu++) {
		if (!CPU_ISSET(cpu, &allowed_cpus))
			continue;

		cpu_set_t affinity;
		CPU_ZERO(&affinity);
		CPU_SET(cpu, &affinity);

		/* Request one CPU per reader on kernels that inherit affinity. */
		CHECK(sched_setaffinity(0, sizeof(affinity), &affinity));
		workers[index].index = index;
		CHECK_WITH(pthread_create(&workers[index].thread, NULL,
					  read_file, &workers[index]),
			   _ret == 0);
		index++;
	}
	CHECK(sched_setaffinity(0, sizeof(allowed_cpus), &allowed_cpus));

	for (int i = 0; i < num_workers; i++)
		CHECK_WITH(pthread_join(workers[i].thread, NULL), _ret == 0);

	int intact = 1;
	if (mapped_bytes != 0) {
		for (size_t off = 0; off < mapped_bytes; off += READ_SIZE)
			intact &= memcmp(mapped + off, zeros, READ_SIZE) == 0;
		CHECK(munmap(mapped, mapped_bytes));
		mapped = NULL;
	}
	if (ballast_bytes != 0) {
		CHECK(munmap(ballast, ballast_bytes));
		ballast = NULL;
	}
	CHECK(close(fd));
	CHECK_WITH(pthread_barrier_destroy(&ready), _ret == 0);
	free(workers);
	return intact;
}

/*
 * Sparse ext2 holes create clean cache pages without data-block I/O.
 * Keep the inode and anonymous pages alive until all reads finish:
 * completing the reads then requires reclaiming earlier cache pages.
 */
FN_TEST(read_file_under_memory_pressure)
{
	int res = run_reclaim_pressure(0);
	SKIP_TEST_IF(res < 0);
	TEST_RES(res, _ret == 1);
}
END_TEST()

/*
 * Keep a bounded shared-mapped window resident while reading disjoint sparse
 * offsets larger than the clean-cache budget under memory pressure. All
 * buffered reads must complete and the mapped window must stay intact.
 */
FN_TEST(read_file_with_mapped_pages_under_memory_pressure)
{
	int res = run_reclaim_pressure(MAX_MAPPED_BYTES);
	SKIP_TEST_IF(res < 0);
	TEST_RES(res, _ret == 1);
}
END_TEST()
