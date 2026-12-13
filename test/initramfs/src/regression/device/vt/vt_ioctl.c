// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include <fcntl.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../common/test.h"

#define VT_DENYREL 0
#define VT_ALLOWREL 1

#define VT1_NUM 61
#define VT2_NUM 62

#define VT1_PATH "/dev/tty61"
#define VT2_PATH "/dev/tty62"

#define SLEEP_TIME_US (1000 * 1000)
#define VT_POLL_INTERVAL_US (10 * 1000)
#define VT_POLL_RETRIES (SLEEP_TIME_US / VT_POLL_INTERVAL_US)

static int vt1_fd;

struct vt_settings {
	struct vt_mode mode;
	int display;
};

static struct {
	struct vt_settings vt1, vt2;
	int keyboard;
	int active;
	bool captured;
} *initial;

// Keep just the original VT settings across attempts. A replacement
// worker can otherwise mistake the interrupted case's state for them.
static void __attribute__((constructor)) share_vt_snapshot(void)
{
	initial = mmap(NULL, sizeof(*initial), PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
}

static const struct vt_mode auto_mode = {
	.mode = VT_AUTO,
	.waitv = 0,
	.relsig = 0,
	.acqsig = 0,
	.frsig = 0,
};
static const struct vt_mode process_mode = {
	.mode = VT_PROCESS,
	.waitv = 0,
	.relsig = SIGUSR1,
	.acqsig = SIGUSR2,
	.frsig = 0,
};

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

static int get_active_vt(int fd)
{
	struct vt_stat state;

	if (ioctl(fd, VT_GETSTATE, &state) < 0)
		return -1;

	return state.v_active;
}

// Retry VT_WAITACTIVE on EINTR to avoid signal interruptions breaking tests.
static int vt_waitactive(int fd, int vt)
{
	int ret;

#ifndef __asterinas__
	// Linux can accept VT_ACTIVATE without switching under VT_LOCKSWITCH.
	// Do not wait indefinitely for a transition the kernel rejected.
	for (int i = 0;; i++) {
		int active = get_active_vt(fd);
		if (active < 0)
			return -1;
		if (active == vt)
			break;
		if (i == VT_POLL_RETRIES) {
			errno = ETIMEDOUT;
			return -1;
		}
		usleep(VT_POLL_INTERVAL_US);
	}
#endif
	do {
		ret = ioctl(fd, VT_WAITACTIVE, vt);
	} while (ret == -1 && errno == EINTR);

	return ret;
}

static void read_vt_settings(int fd, struct vt_settings *settings)
{
	ASSERT_SUCC(ioctl(fd, VT_GETMODE, &settings->mode));
	ASSERT_SUCC(ioctl(fd, KDGETMODE, &settings->display));
}

static bool active_vt_can_switch(int active)
{
	if (active == VT1_NUM || active == VT2_NUM)
		return true;

	struct vt_settings current;
	int fd = ASSERT_SUCC(open("/dev/tty0", O_RDWR));

	read_vt_settings(fd, &current);
	ASSERT_SUCC(close(fd));
	return current.mode.mode == VT_AUTO && current.display == KD_TEXT;
}

static bool prepare_vt(int fd)
{
	// A dead worker may still be the registered controller.
	return ioctl(fd, VT_SETMODE, &auto_mode) == 0 &&
	       ioctl(fd, KDSETMODE, KD_TEXT) == 0;
}

static bool restore_vt_settings(int fd, struct vt_settings *settings)
{
	int display = ioctl(fd, KDSETMODE, settings->display);
	int mode = ioctl(fd, VT_SETMODE, &settings->mode);
	return display == 0 && mode == 0;
}

static void restore_vt_modes(void)
{
	// Reactivate the original terminal before restoring graphics mode.
	int vt2_fd = open(VT2_PATH, O_RDWR);
	int activated = ioctl(vt1_fd, VT_ACTIVATE, initial->active);
	if (activated == 0)
		activated = vt_waitactive(vt1_fd, initial->active);

	bool vt1_ok = restore_vt_settings(vt1_fd, &initial->vt1);
	ASSERT(vt2_fd >= 0);
	bool vt2_ok = restore_vt_settings(vt2_fd, &initial->vt2);
	ASSERT_SUCC(ioctl(vt2_fd, KDSKBMODE, initial->keyboard));
	ASSERT_SUCC(close(vt2_fd));
	ASSERT(activated == 0);
	ASSERT(vt1_ok);
	ASSERT(vt2_ok);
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
	int vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));
	ASSERT(initial != MAP_FAILED);
	if (!initial->captured) {
		read_vt_settings(vt1_fd, &initial->vt1);
		read_vt_settings(vt2_fd, &initial->vt2);
		ASSERT_SUCC(ioctl(vt2_fd, KDGKBMODE, &initial->keyboard));
		initial->active = ASSERT_SUCC(get_active_vt(vt1_fd));
		// VT_SETMODE registers the caller, not the original controller.
		if (initial->vt1.mode.mode == VT_PROCESS ||
		    initial->vt2.mode.mode == VT_PROCESS ||
		    !active_vt_can_switch(initial->active))
			SKIP_ALL(
				"VT tests skipped: automatic console switching is unavailable");
		initial->captured = true;
	}

	bool ready = prepare_vt(vt1_fd) && prepare_vt(vt2_fd);
	if (!ready) {
		int error = errno;
		restore_vt_settings(vt1_fd, &initial->vt1);
		restore_vt_settings(vt2_fd, &initial->vt2);
		errno = error;
	}
	ASSERT(ready);
	ASSERT_SUCC(close(vt2_fd));
}

FN_TEST(vt_index_validation)
{
	// Test VT_ACTIVATE rejects invalid VT indices
	ASSERT_ERRNO(ioctl(vt1_fd, VT_ACTIVATE, 0), ENXIO);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_ACTIVATE, 64), ENXIO);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_ACTIVATE, -1), ENXIO);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_ACTIVATE, 257), ENXIO);

	// Test VT_WAITACTIVE rejects invalid VT indices
	ASSERT_ERRNO(ioctl(vt1_fd, VT_WAITACTIVE, 0), ENXIO);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_WAITACTIVE, 64), ENXIO);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_WAITACTIVE, -1), ENXIO);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_WAITACTIVE, 257), ENXIO);

	// Test VT_DISALLOCATE rejects invalid VT indices
	ASSERT_ERRNO(ioctl(vt1_fd, VT_DISALLOCATE, 64), ENXIO);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_DISALLOCATE, -1), ENXIO);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_DISALLOCATE, 257), ENXIO);
}

FN_TEST(kd_and_keyboard_mode_validation)
{
	char kb_type;
	int kb_mode, gfx_mode;

	// Test keyboard type query
	ASSERT_RES(ioctl(vt1_fd, KDGKBTYPE, &kb_type), kb_type == KB_101);

	// Test keyboard mode get/set with valid and invalid values
	ASSERT_SUCC(ioctl(vt1_fd, KDGKBMODE, &kb_mode));
	ASSERT_SUCC(ioctl(vt1_fd, KDSKBMODE, kb_mode));
	ASSERT_ERRNO(ioctl(vt1_fd, KDSKBMODE, 0x7fffffff), EINVAL);

	// Test graphics mode get/set with valid and invalid values
	ASSERT_SUCC(ioctl(vt1_fd, KDGETMODE, &gfx_mode));
	ASSERT_SUCC(ioctl(vt1_fd, KDSETMODE, gfx_mode));
	ASSERT_ERRNO(ioctl(vt1_fd, KDSETMODE, 0x7fffffff), EINVAL);
}

FN_TEST(vt_setmode_edge_cases)
{
	struct vt_mode old_mode, invalid_mode, process_mode, new_mode;

	ASSERT_SUCC(ioctl(vt1_fd, VT_GETMODE, &old_mode));

	// Test invalid mode value is rejected
	invalid_mode = old_mode;
	invalid_mode.mode = 0x7f;
	ASSERT_ERRNO(ioctl(vt1_fd, VT_SETMODE, &invalid_mode), EINVAL);

	// Test invalid `relsig` is accepted
	invalid_mode = old_mode;
	invalid_mode.relsig = 256;
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &invalid_mode));

	// Test invalid `acqsig` is accepted
	invalid_mode = old_mode;
	invalid_mode.acqsig = 256;
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &invalid_mode));

	// Test multiple invalid fields are clamped to valid ranges
	invalid_mode = old_mode;
	invalid_mode.waitv = 2;
	invalid_mode.relsig = 256;
	invalid_mode.acqsig = 256;
	invalid_mode.frsig = 256;
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &invalid_mode));
	ASSERT_SUCC(ioctl(vt1_fd, VT_GETMODE, &new_mode));

	// Test forced-release signal is exposed as `0`
	ASSERT(new_mode.frsig == 0);

	// FIXME: Asterinas converts `struct vt_mode` fields when applying VT_SETMODE:
	// - `waitv` is treated as a boolean; any non-zero value is exposed as `1`.
	// - Out-of-range `relsig`/`acqsig` are treated as no signal.
#ifdef __asterinas__
	ASSERT(new_mode.waitv == 1);
	ASSERT(new_mode.relsig == 0);
	ASSERT(new_mode.acqsig == 0);
#else
	ASSERT(new_mode.waitv == 2);
	ASSERT(new_mode.relsig == 256);
	ASSERT(new_mode.acqsig == 256);
#endif

	// Test switching to VT_PROCESS mode with valid signals
	process_mode = old_mode;
	process_mode.mode = VT_PROCESS;
	process_mode.relsig = SIGUSR1;
	process_mode.acqsig = SIGUSR2;
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &process_mode));

	// Verify VT_PROCESS mode signals are properly set
	ASSERT_SUCC(ioctl(vt1_fd, VT_GETMODE, &new_mode));
	ASSERT(new_mode.mode == VT_PROCESS);
	ASSERT(new_mode.relsig == SIGUSR1);
	ASSERT(new_mode.acqsig == SIGUSR2);

	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &old_mode));
}

static void check_vt_open_and_close(int next_vt)
{
	int next_vt_fd, next_vt_after_open, next_vt_after_close;
	char next_vt_path[32];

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
	// Linux drops the last VT port reference in a workqueue after close.
	for (int i = 0; i < VT_POLL_RETRIES && next_vt_after_close != next_vt;
	     i++) {
		usleep(VT_POLL_INTERVAL_US);
		ASSERT_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt_after_close));
	}
#endif
	ASSERT(next_vt_after_close == next_vt);
}

FN_TEST(vt_openqry_reflects_opened_vt)
{
	// Linux can release the ports opened by setup between queries.
	// Hold both references so the set of other free VTs stays fixed.
	int active_fd = ASSERT_SUCC(open("/dev/tty0", O_RDWR));
	int vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));
	int next_vt;

	ASSERT_SUCC(ioctl(vt1_fd, VT_OPENQRY, &next_vt));
	if (next_vt != -1)
		check_vt_open_and_close(next_vt);

	ASSERT_SUCC(close(vt2_fd));
	ASSERT_SUCC(close(active_fd));
	SKIP_TEST_IF(next_vt == -1);
}

FN_TEST(vt_reldisp_without_pending_switch)
{
	struct vt_mode old_mode;

	ASSERT_SUCC(ioctl(vt1_fd, VT_GETMODE, &old_mode));

	// In VT_AUTO mode, VT_ACKACQ should fail without pending switch
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &auto_mode));
	ASSERT_ERRNO(ioctl(vt1_fd, VT_RELDISP, VT_ACKACQ), EINVAL);

	// In VT_PROCESS mode, VT_ACKACQ succeeds but
	// VT_DENYREL/VT_ALLOWREL fail without pending switch
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &process_mode));
	ASSERT_SUCC(ioctl(vt1_fd, VT_RELDISP, VT_ACKACQ));
	ASSERT_ERRNO(ioctl(vt1_fd, VT_RELDISP, VT_DENYREL), EINVAL);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_RELDISP, VT_ALLOWREL), EINVAL);

	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &old_mode));
}

FN_TEST(vt_reldisp_ackacq_completes_switch)
{
	struct vt_mode old_mode;
	int vt2_fd;

	ASSERT_SUCC(ioctl(vt1_fd, VT_GETMODE, &old_mode));
	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));

	// Activate VT1
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	// Set VT1 to process mode
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &process_mode));

	// Request a VT2 switch
	sigusr1_received = 0;
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT2_NUM));
	// Sleep to allow signal handler to run
	usleep(SLEEP_TIME_US);
	ASSERT(sigusr1_received == 1);

	// Test VT_ACKACQ completes the switch immediately
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);
	ASSERT_SUCC(ioctl(vt1_fd, VT_RELDISP, VT_ACKACQ));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT2_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT2_NUM);

	// VT_ACKACQ without a pending switch is a no-op
	ASSERT_SUCC(ioctl(vt1_fd, VT_RELDISP, VT_ACKACQ));

	// Switch back to VT1
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &old_mode));
	ASSERT_SUCC(close(vt2_fd));
}

FN_TEST(vt_reldisp_ackacq_on_inactive_process_vt)
{
	struct vt_mode old_mode;
	int vt2_fd;

	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));

	// Activate VT1 so VT2 is inactive
	ASSERT_SUCC(ioctl(vt2_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt2_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt2_fd), _ret == VT1_NUM);

	// Set VT2 to process mode while inactive
	ASSERT_SUCC(ioctl(vt2_fd, VT_GETMODE, &old_mode));
	ASSERT_SUCC(ioctl(vt2_fd, VT_SETMODE, &process_mode));

	// Test VT_ACKACQ on inactive VT succeeds, but VT_ALLOWREL fails
	ASSERT_SUCC(ioctl(vt2_fd, VT_RELDISP, VT_ACKACQ));
	ASSERT_ERRNO(ioctl(vt2_fd, VT_RELDISP, VT_ALLOWREL), EINVAL);

	ASSERT_SUCC(ioctl(vt2_fd, VT_SETMODE, &old_mode));
	ASSERT_SUCC(close(vt2_fd));
}

FN_TEST(vt_reldisp_nonstandard_value_treated_as_allow_release)
{
	struct vt_mode old_mode;
	int vt2_fd;

	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));
	ASSERT_SUCC(ioctl(vt1_fd, VT_GETMODE, &old_mode));

	// Activate VT1
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	// Set VT1 to process mode
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &process_mode));

	// Request a VT2 switch
	sigusr1_received = 0;
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT2_NUM));
	// Sleep to allow signal handler to run
	usleep(SLEEP_TIME_US);
	ASSERT(sigusr1_received == 1);
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	// Test a non-standard VT_RELDISP value is treated as VT_ALLOWREL
	ASSERT_SUCC(ioctl(vt1_fd, VT_RELDISP, 123));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT2_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT2_NUM);

	// Switch back to VT1
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &old_mode));
	ASSERT_SUCC(close(vt2_fd));
}

FN_TEST(vt_switch_in_process_mode)
{
	struct vt_mode old_mode;
	int vt2_fd;

	ASSERT_SUCC(ioctl(vt1_fd, VT_GETMODE, &old_mode));
	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));

	// Activate VT1
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	// Set VT1 to process mode
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &process_mode));

	// Request a VT2 switch
	sigusr1_received = 0;
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT2_NUM));
	// Sleep to allow signal handler to run
	usleep(SLEEP_TIME_US);
	ASSERT(sigusr1_received == 1);

	// Test denying the switch
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);
	ASSERT_SUCC(ioctl(vt1_fd, VT_RELDISP, VT_DENYREL));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_RELDISP, VT_ALLOWREL), EINVAL);

	// Request a VT2 switch
	sigusr1_received = 0;
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT2_NUM));
	// Sleep to allow signal handler to run
	usleep(SLEEP_TIME_US);
	ASSERT(sigusr1_received == 1);
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	// Test allowing the switch
	ASSERT_SUCC(ioctl(vt1_fd, VT_RELDISP, VT_ALLOWREL));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT2_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT2_NUM);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_RELDISP, VT_ALLOWREL), EINVAL);

	// Switch back to VT1
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	ASSERT_SUCC(close(vt2_fd));
	ASSERT_SUCC(ioctl(vt1_fd, VT_SETMODE, &old_mode));
}

FN_TEST(vt_activate_ignores_switch_rejection)
{
	int vt2_fd;
	int old_mode;

	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));

	// Activate VT1
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	// Set KD_GRAPHICS mode which can reject VT switches
	ASSERT_SUCC(ioctl(vt1_fd, KDGETMODE, &old_mode));
	ASSERT_SUCC(ioctl(vt1_fd, KDSETMODE, KD_GRAPHICS));

	// Test VT_ACTIVATE succeeds even though the switch may be rejected
	int activated = ioctl(vt1_fd, VT_ACTIVATE, VT2_NUM);
	int active = get_active_vt(vt1_fd);
	ASSERT_SUCC(ioctl(vt1_fd, KDSETMODE, old_mode));
	ASSERT(activated == 0);
	ASSERT(active == VT1_NUM);
	ASSERT_SUCC(close(vt2_fd));
}

FN_TEST(vt_cannot_disallocate_while_open)
{
	int vt2_fd;

	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));
	ASSERT_SUCC(close(vt2_fd));

	// Test VT2 cannot be deallocated while active
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT2_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT2_NUM));
	ASSERT_ERRNO(ioctl(vt1_fd, VT_DISALLOCATE, VT2_NUM), EBUSY);

	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));

	// Test VT2 cannot be deallocated while open
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_ERRNO(ioctl(vt1_fd, VT_DISALLOCATE, VT2_NUM), EBUSY);

	// Test closing the file allows deallocation
	ASSERT_SUCC(close(vt2_fd));
	// Sleep to ensure kernel has processed the close
	usleep(SLEEP_TIME_US);
	ASSERT_SUCC(ioctl(vt1_fd, VT_DISALLOCATE, VT2_NUM));

	// Test reopening resets open file tracking
	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT2_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT2_NUM));
	ASSERT_ERRNO(ioctl(vt1_fd, VT_DISALLOCATE, VT2_NUM), EBUSY);

	// Test closing the file allows deallocation
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_SUCC(close(vt2_fd));
	// Sleep to ensure kernel has processed the close
	usleep(SLEEP_TIME_US);
	ASSERT_SUCC(ioctl(vt1_fd, VT_DISALLOCATE, VT2_NUM));
}

FN_TEST(vt_disallocate_resets_vt_state)
{
	struct vt_mode mode;
	int gfx_mode;
	int kb_mode;
	int vt2_fd;

	// Activate VT1
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));

	// Set VT2 to process mode
	mode = process_mode;
	mode.waitv = 1;
	ASSERT_SUCC(ioctl(vt2_fd, VT_SETMODE, &mode));
	ASSERT_SUCC(ioctl(vt2_fd, VT_GETMODE, &mode));
	ASSERT(mode.mode == VT_PROCESS);
	ASSERT(mode.waitv == 1);
	ASSERT(mode.relsig == SIGUSR1);
	ASSERT(mode.acqsig == SIGUSR2);

	// Move VT2 away from its default graphics and keyboard modes
	ASSERT_SUCC(ioctl(vt2_fd, KDSETMODE, KD_GRAPHICS));
	ASSERT_SUCC(ioctl(vt2_fd, KDGETMODE, &gfx_mode));
	ASSERT(gfx_mode == KD_GRAPHICS);
	ASSERT_SUCC(ioctl(vt2_fd, KDSKBMODE, K_XLATE));
	ASSERT_SUCC(ioctl(vt2_fd, KDGKBMODE, &kb_mode));
	ASSERT(kb_mode == K_XLATE);

	// Deallocate VT2
	ASSERT_SUCC(close(vt2_fd));
	// Sleep to ensure kernel has processed the close
	usleep(SLEEP_TIME_US);
	ASSERT_SUCC(ioctl(vt1_fd, VT_DISALLOCATE, VT2_NUM));

	// Reopen and verify mode behavior matches deallocation result
	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));
	ASSERT_SUCC(ioctl(vt2_fd, VT_GETMODE, &mode));
	ASSERT(mode.mode == VT_AUTO);
	ASSERT(mode.waitv == 0);
	ASSERT(mode.relsig == 0);
	ASSERT(mode.acqsig == 0);
	ASSERT(mode.frsig == 0);
	ASSERT_SUCC(ioctl(vt2_fd, KDGETMODE, &gfx_mode));
	ASSERT(gfx_mode == KD_TEXT);
	ASSERT_SUCC(ioctl(vt2_fd, KDGKBMODE, &kb_mode));
	ASSERT(kb_mode == K_UNICODE);

	ASSERT_SUCC(close(vt2_fd));
}

static void check_tty0(void)
{
	int vt2_fd, tty0_fd;

	vt2_fd = ASSERT_SUCC(open(VT2_PATH, O_RDWR));

	// Activate VT2 and open `/dev/tty0` which should point to VT2
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT2_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT2_NUM));
	int active = get_active_vt(vt1_fd);
	tty0_fd = open("/dev/tty0", O_RDWR);
	int open_error = errno;

	// Switch back even if opening the alias failed.
	ASSERT_SUCC(ioctl(vt1_fd, VT_ACTIVATE, VT1_NUM));
	ASSERT_SUCC(vt_waitactive(vt1_fd, VT1_NUM));
	ASSERT_RES(get_active_vt(vt1_fd), _ret == VT1_NUM);

	ASSERT(active == VT2_NUM);
	errno = open_error;
	ASSERT(tty0_fd >= 0);

	// Test VT2 is busy due to `tty0_fd` reference
	ASSERT_SUCC(close(vt2_fd));
	// Sleep to ensure kernel has processed the close
	usleep(SLEEP_TIME_US);
	ASSERT_ERRNO(ioctl(vt1_fd, VT_DISALLOCATE, VT2_NUM), EBUSY);

	// Close `tty0_fd` and verify VT2 can now be deallocated
	ASSERT_SUCC(close(tty0_fd));
	// Sleep to ensure kernel has processed the close
	usleep(SLEEP_TIME_US);
	ASSERT_SUCC(ioctl(vt1_fd, VT_DISALLOCATE, VT2_NUM));
}

FN_TEST(tty0_keeps_vt_busy_across_switches)
{
	// There is no replacement worker after the final case. Keep the
	// owner of the saved modes alive if a VT assertion fails.
	pid_t pid = fork();
	if (pid == 0) {
		die_with_worker();
		check_tty0();
		_exit(EXIT_SUCCESS);
	}
	bool ok = wait_for_child_success(pid);
	if (!ok)
		restore_vt_modes();
	ASSERT(ok);
}

FN_AFTER_ALL(cleanup)
{
	restore_vt_modes();
	ASSERT_SUCC(close(vt1_fd));
}
