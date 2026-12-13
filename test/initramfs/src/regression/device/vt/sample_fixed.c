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

#include "../../common/test.h"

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

FN_BEFORE_ALL(setup_signals_and_vt)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = sigusr1_handler;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	ASSERT_SUCC(sigaction(SIGUSR1, &sa, NULL));

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = sigusr2_handler;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	ASSERT_SUCC(sigaction(SIGUSR2, &sa, NULL));

	vt1_fd = ASSERT_SUCC(open(VT1_PATH, O_RDWR));
}


FN_TEST(vt_openqry_reflects_opened_vt)
{
	alarm(12);
	int next_vt, next_vt_fd, next_vt_after_open, next_vt_after_close;
	char next_vt_path[32];

	// Get the next available VT
	ASSERT_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt));
	SKIP_TEST_IF(next_vt == -1);
	ASSERT(next_vt >= 1 && next_vt <= 63);

	// Open the VT and verify the next available VT changes
	snprintf(next_vt_path, sizeof(next_vt_path), "/dev/tty%d", next_vt);
	next_vt_fd = ASSERT_SUCC(open(next_vt_path, O_RDWR));
	ASSERT_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt_after_open));
	ASSERT(next_vt_after_open == -1 || next_vt_after_open != next_vt);

	// Close the VT and verify it becomes available again
	ASSERT_SUCC(close(next_vt_fd));
	ASSERT_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt_after_close));
#ifndef __asterinas__
    for (int i=0; i<100 && next_vt_after_close != next_vt; ++i) {
        usleep(10000);
        ASSERT_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt_after_close));
    }
#endif
	ASSERT(next_vt_after_close == next_vt);
}


FN_AFTER_ALL(cleanup)
{
	ASSERT_SUCC(close(vt1_fd));
}

