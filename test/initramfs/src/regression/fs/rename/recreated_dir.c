// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../../common/test.h"

static char base_dir[PATH_MAX];
static char sub_dir[PATH_MAX];

static void make_sub_path(char *buffer, const char *name)
{
	CHECK_WITH(snprintf(buffer, PATH_MAX, "%s/%s", sub_dir, name),
		   _ret > 0 && _ret < PATH_MAX);
}

static void cleanup_dirs(void)
{
	char path[PATH_MAX];

	make_sub_path(path, "a");
	CHECK_WITH(unlink(path), _ret == 0 || errno == ENOENT);
	make_sub_path(path, "b");
	CHECK_WITH(unlink(path), _ret == 0 || errno == ENOENT);
	CHECK_WITH(rmdir(sub_dir), _ret == 0 || errno == ENOENT);
	CHECK_WITH(rmdir(base_dir), _ret == 0 || errno == ENOENT);
}

FN_TEST(rename_between_unlinked_and_recreated_dir)
{
	const char *dir = getenv("TEST_TMPDIR");

	if (!dir) {
		dir = "/tmp";
	}
	CHECK_WITH(snprintf(base_dir, sizeof(base_dir),
			    "%s/rename_recreated_dir", dir),
		   _ret > 0 && (size_t)_ret < sizeof(base_dir));
	CHECK_WITH(snprintf(sub_dir, sizeof(sub_dir), "%s/sub", base_dir),
		   _ret > 0 && (size_t)_ret < sizeof(sub_dir));

	cleanup_dirs();

	TEST_SUCC(mkdir(base_dir, 0755));
	TEST_SUCC(mkdir(sub_dir, 0755));

	int old_dir_fd = TEST_SUCC(open(sub_dir, O_RDONLY | O_DIRECTORY));

	// Remove the directory and recreate a new directory at the same path
	// while keeping the old directory file descriptor open.
	TEST_SUCC(rmdir(sub_dir));
	TEST_SUCC(mkdir(sub_dir, 0755));

	int new_dir_fd = TEST_SUCC(open(sub_dir, O_RDONLY | O_DIRECTORY));

	int file_fd = TEST_SUCC(
		openat(new_dir_fd, "a", O_CREAT | O_EXCL | O_WRONLY, 0644));
	TEST_SUCC(close(file_fd));

	// Exchanging an existing file in the recreated directory with a missing
	// target in the unlinked directory should fail with `ENOENT` and leave
	// the source file intact.
	TEST_ERRNO(syscall(SYS_renameat2, new_dir_fd, "a", old_dir_fd,
			   "missing", RENAME_EXCHANGE),
		   ENOENT);
	TEST_SUCC(faccessat(new_dir_fd, "a", F_OK, 0));

	TEST_SUCC(syscall(SYS_renameat2, new_dir_fd, "a", new_dir_fd, "b", 0));
	TEST_SUCC(faccessat(new_dir_fd, "b", F_OK, 0));

	TEST_SUCC(close(old_dir_fd));
	TEST_SUCC(close(new_dir_fd));
	cleanup_dirs();
}
END_TEST()
