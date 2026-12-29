// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../../common/test.h"

#define ROUNDS 500
#define BASE "rename_concurrent_cycle"
#define ORIG BASE "/orig"
#define BIND BASE "/bind"
#define PAYLOAD ORIG "/left/a/payload.txt"
#define PROBE_A BASE "/probe_a"
#define PROBE_B BASE "/probe_b"

static const char *const dirs[] = {
	ORIG,	       ORIG "/left",	ORIG "/left/a",	   ORIG "/left/a/a",
	ORIG "/right", ORIG "/right/a", ORIG "/right/a/a",
};

static void remove_dir(const char *path)
{
	CHECK_WITH(rmdir(path), _ret == 0 || errno == ENOENT);
}

static void remove_file(const char *path)
{
	CHECK_WITH(unlink(path), _ret == 0 || errno == ENOENT);
}

static void cleanup_tree(void)
{
	remove_dir(BIND);
	remove_file(PAYLOAD);
	remove_dir(ORIG "/left/a/a/x");
	remove_dir(ORIG "/right/a/a/x");
	for (size_t i = sizeof(dirs) / sizeof(dirs[0]); i > 0; i--)
		remove_dir(dirs[i - 1]);
}

static void create_file(const char *path)
{
	int fd = CHECK(open(path, O_CREAT | O_EXCL | O_WRONLY, 0600));

	CHECK(close(fd));
}

static void create_tree(void)
{
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		CHECK(mkdir(dirs[i], 0755));
	create_file(PAYLOAD);
}

FN_SETUP(setup)
{
	const char *dir = getenv("TEST_TMPDIR");

	CHECK(chdir(dir ? dir : "/tmp"));
	cleanup_tree();
	remove_file(PROBE_A);
	remove_file(PROBE_B);
	remove_dir(BASE);
	CHECK(mkdir(BASE, 0755));
}
END_SETUP()

struct rename_op {
	int old_fd;
	const char *old_name;
	int new_fd;
	const char *new_name;
	bool exchange;
};

static int do_rename(const struct rename_op *op)
{
	if (op->exchange)
		return syscall(SYS_renameat2, op->old_fd, op->old_name,
			       op->new_fd, op->new_name, RENAME_EXCHANGE);
	return renameat(op->old_fd, op->old_name, op->new_fd, op->new_name);
}

static int restore(const struct rename_op *winner)
{
	if (winner->exchange)
		return do_rename(winner);
	return renameat(winner->new_fd, winner->new_name, winner->old_fd,
			winner->old_name);
}

struct worker {
	pthread_barrier_t barrier;
	struct rename_op op;
	int error;
	bool stop;
};

static void wait_barrier(pthread_barrier_t *barrier)
{
	CHECK_WITH(pthread_barrier_wait(barrier),
		   _ret == 0 || _ret == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *rename_worker(void *arg)
{
	struct worker *worker = arg;

	for (;;) {
		wait_barrier(&worker->barrier);
		if (worker->stop)
			return NULL;
		worker->error = do_rename(&worker->op) == 0 ? 0 : errno;
		wait_barrier(&worker->barrier);
	}
}

// Each move is valid alone, but together they would detach both subtrees.
// The second barrier keeps the winner in place until both calls finish.
static bool race_renames(struct rename_op first, struct rename_op second)
{
	struct worker worker = { .op = second };
	int t1_wins = 0, t2_wins = 0, both_ok = 0, other_err = 0;
	pthread_t thread;

	if (pthread_barrier_init(&worker.barrier, NULL, 2) != 0)
		return false;
	if (pthread_create(&thread, NULL, rename_worker, &worker) != 0) {
		pthread_barrier_destroy(&worker.barrier);
		return false;
	}

	for (int i = 0; i < ROUNDS; i++) {
		wait_barrier(&worker.barrier);
		int error = do_rename(&first) == 0 ? 0 : errno;
		wait_barrier(&worker.barrier);

		if (!error && !worker.error) {
			both_ok++;
			break;
		}
		if (!error)
			t1_wins++;
		else if (!worker.error)
			t2_wins++;
		else {
			other_err++;
			break;
		}

		const struct rename_op *winner = error ? &second : &first;
		int loser_error = error ? error : worker.error;

		if (restore(winner) < 0 || loser_error != EINVAL) {
			other_err++;
			break;
		}
	}

	worker.stop = true;
	wait_barrier(&worker.barrier);
	CHECK_WITH(pthread_join(thread, NULL), _ret == 0);
	CHECK_WITH(pthread_barrier_destroy(&worker.barrier), _ret == 0);
	fprintf(stderr, "t1_wins=%d t2_wins=%d both_ok=%d other_err=%d\n",
		t1_wins, t2_wins, both_ok, other_err);
	return both_ok == 0 && other_err == 0 && t1_wins + t2_wins == ROUNDS;
}

enum race_mode { SAME_MOUNT, BIND_MOUNT, EXCHANGE };

static bool is_rename_race_acyclic(enum race_mode mode)
{
	int left_parent_fd = -1, right_parent_fd = -1;
	int left_leaf_fd = -1, right_leaf_fd = -1;
	struct rename_op first, second;
	char buf[PATH_MAX];
	struct stat st;
	bool ok = false;

	// Each rename must stay on one mount, even when the threads use
	// different mounts of the same tree.
	left_parent_fd = open(ORIG "/left", O_RDONLY | O_DIRECTORY);
	right_leaf_fd = open(ORIG "/right/a/a", O_RDONLY | O_DIRECTORY);
	right_parent_fd =
		open(mode == BIND_MOUNT ? BIND "/right" : ORIG "/right",
		     O_RDONLY | O_DIRECTORY);
	left_leaf_fd =
		open(mode == BIND_MOUNT ? BIND "/left/a/a" : ORIG "/left/a/a",
		     O_RDONLY | O_DIRECTORY);
	if (left_parent_fd < 0 || right_parent_fd < 0 || left_leaf_fd < 0 ||
	    right_leaf_fd < 0)
		goto out;

	if (mode == EXCHANGE) {
		// Reverse the second exchange to exercise both cycle checks.
		first = (struct rename_op){ left_parent_fd, "a", right_leaf_fd,
					    "x", true };
		second = (struct rename_op){ left_leaf_fd, "x", right_parent_fd,
					     "a", true };
	} else {
		first = (struct rename_op){ left_parent_fd, "a", right_leaf_fd,
					    "a", false };
		second = (struct rename_op){ right_parent_fd, "a", left_leaf_fd,
					     "a", false };
	}

	// Do not let getcwd() walk a possible cycle after a failed round.
	if (!race_renames(first, second) || stat(PAYLOAD, &st) < 0)
		goto out;

	int orig_cwd = open(".", O_RDONLY | O_DIRECTORY);
	if (orig_cwd < 0)
		goto out;
	if (fchdir(left_leaf_fd) == 0) {
		ok = getcwd(buf, sizeof(buf)) != NULL;
		CHECK(fchdir(orig_cwd));
	}
	CHECK(close(orig_cwd));
out:
	if (left_parent_fd >= 0)
		CHECK(close(left_parent_fd));
	if (right_parent_fd >= 0)
		CHECK(close(right_parent_fd));
	if (left_leaf_fd >= 0)
		CHECK(close(left_leaf_fd));
	if (right_leaf_fd >= 0)
		CHECK(close(right_leaf_fd));
	return ok;
}

FN_TEST(same_mount_rename)
{
	create_tree();
	TEST_RES(is_rename_race_acyclic(SAME_MOUNT), _ret);
	cleanup_tree();
}
END_TEST()

FN_TEST(bind_mount_rename)
{
	create_tree();
	CHECK(mkdir(BIND, 0755));
	if (TEST_SUCC(mount(ORIG, BIND, NULL, MS_BIND, NULL)) == 0) {
		TEST_RES(is_rename_race_acyclic(BIND_MOUNT), _ret);
		CHECK(umount(BIND));
	}
	cleanup_tree();
}
END_TEST()

FN_TEST(exchange)
{
	create_file(PROBE_A);
	create_file(PROBE_B);
	int ret = syscall(SYS_renameat2, AT_FDCWD, PROBE_A, AT_FDCWD, PROBE_B,
			  RENAME_EXCHANGE);
	int error = ret == 0 ? 0 : errno;
	remove_file(PROBE_A);
	remove_file(PROBE_B);
	SKIP_TEST_IF(error == EINVAL || error == ENOSYS || error == EOPNOTSUPP);
	if (TEST_RES(ret, _ret == 0) == 0) {
		create_tree();
		CHECK(mkdir(ORIG "/left/a/a/x", 0755));
		CHECK(mkdir(ORIG "/right/a/a/x", 0755));
		TEST_RES(is_rename_race_acyclic(EXCHANGE), _ret);
		cleanup_tree();
	}
}
END_TEST()

FN_SETUP(cleanup)
{
	remove_dir(BASE);
}
END_SETUP()
