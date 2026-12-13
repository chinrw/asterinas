// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include <fcntl.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../../common/legacy.h"

#define VT_DENYREL 0
#define VT_ALLOWREL 1

#define VT1_NUM 61
#define VT2_NUM 62

#define VT1_PATH "/dev/tty61"
#define VT2_PATH "/dev/tty62"

#define SLEEP_TIME_US 1000 * 1000

static int vt1_fd;

static volatile int sigusr1_received;
static volatile int sigusr2_received;

static void sigusr1_handler(int sig, siginfo_t *info, void *ctx)
{
	(void)sig;
	(void)info;
	(void)ctx;
	sigusr1_received = 1;
}

static void sigusr2_handler(int sig, siginfo_t *info, void *ctx)
{
	(void)sig;
	(void)info;
	(void)ctx;
	sigusr2_received = 1;
}

FN_SETUP(setup_signals_and_vt)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = sigusr1_handler;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGUSR1, &sa, NULL));

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = sigusr2_handler;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGUSR2, &sa, NULL));

	vt1_fd = CHECK(open(VT1_PATH, O_RDWR));
}
END_SETUP()

FN_TEST(vt_openqry_reflects_opened_vt)
{
	alarm(12);
	int next_vt, next_vt_fd, next_vt_after_open, next_vt_after_close;
	char next_vt_path[32];

	// Get the next available VT
	TEST_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt));
	SKIP_TEST_IF(next_vt == -1);
	TEST_RES(next_vt, _ret >= 1 && _ret <= 63);

	// Open the VT and verify the next available VT changes
	snprintf(next_vt_path, sizeof(next_vt_path), "/dev/tty%d", next_vt);
	next_vt_fd = TEST_SUCC(open(next_vt_path, O_RDWR));
	TEST_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt_after_open));
	TEST_RES(next_vt_after_open, _ret == -1 || _ret != next_vt);

	// Close the VT and verify it becomes available again
	TEST_SUCC(close(next_vt_fd));
	TEST_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt_after_close));
	TEST_RES(next_vt_after_close, _ret == next_vt);
}
END_TEST()

FN_SETUP(cleanup)
{
	CHECK(close(vt1_fd));
}
END_SETUP()
