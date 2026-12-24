// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "../../common/test.h"

static int master, slave;

FN_SETUP(openpty)
{
	CHECK(openpty(&master, &slave, NULL, NULL, NULL));
	CHECK(fcntl(master, F_SETFL, O_NONBLOCK));
	CHECK(fcntl(slave, F_SETFL, O_NONBLOCK));
}
END_SETUP()

static void reset_termios(struct termios *t)
{
	char buf[256];

	while (read(slave, buf, sizeof(buf)) > 0)
		;
	while (read(master, buf, sizeof(buf)) > 0)
		;

	CHECK(tcgetattr(slave, t));
	t->c_iflag = 0;
	t->c_oflag = 0;
	t->c_lflag = ICANON | IEXTEN;
	t->c_cc[VINTR] = _POSIX_VDISABLE;
	t->c_cc[VQUIT] = _POSIX_VDISABLE;
	t->c_cc[VSUSP] = _POSIX_VDISABLE;
	t->c_cc[VERASE] = 0x7f;
	t->c_cc[VKILL] = 0x15;
	t->c_cc[VEOF] = 0x04;
	t->c_cc[VEOL] = _POSIX_VDISABLE;
	t->c_cc[VEOL2] = _POSIX_VDISABLE;
	t->c_cc[VMIN] = 1;
	t->c_cc[VTIME] = 0;
}

static int poll_in(int fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	return poll(&pfd, 1, 2000) == 1 && (pfd.revents & POLLIN) != 0;
}

static ssize_t read_ready(int fd, char *buf, size_t len)
{
	if (!poll_in(fd)) {
		errno = ETIMEDOUT;
		return -1;
	}
	return read(fd, buf, len);
}

static ssize_t read_exact_ready(int fd, char *buf, size_t expected)
{
	size_t total = 0;

	while (total < expected) {
		if (!poll_in(fd)) {
			errno = ETIMEDOUT;
			return -1;
		}
		ssize_t n = read(fd, buf + total, expected - total);
		if (n <= 0) {
			return -1;
		}
		total += (size_t)n;
	}
	return (ssize_t)total;
}

FN_TEST(printable_veol_and_veol2)
{
	struct termios t;
	char buf[32];

	reset_termios(&t);
	t.c_cc[VEOL] = 'A';
	t.c_cc[VEOL2] = 'B';
	TEST_SUCC(tcsetattr(slave, TCSAFLUSH, &t));

	TEST_RES(write(master, "hiA", 3), _ret == 3);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 3 && memcmp(buf, "hiA", 3) == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);

	TEST_RES(write(master, "yoB", 3), _ret == 3);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 3 && memcmp(buf, "yoB", 3) == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);

	// The next line must not receive any leaked `VEOL` or `VEOL2` byte.
	TEST_RES(write(master, "ok\n", 3), _ret == 3);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 3 && memcmp(buf, "ok\n", 3) == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);
}
END_TEST()

FN_TEST(printable_veof)
{
	struct termios t;
	char buf[32];

	reset_termios(&t);
	t.c_cc[VEOF] = 'E';
	TEST_SUCC(tcsetattr(slave, TCSAFLUSH, &t));

	TEST_RES(write(master, "abcE", 4), _ret == 4);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 3 && memcmp(buf, "abc", 3) == 0);

	// The next line must not start with a leaked `VEOF` byte.
	TEST_RES(write(master, "d\n", 2), _ret == 2);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 2 && memcmp(buf, "d\n", 2) == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);
}
END_TEST()

FN_TEST(printable_verase_and_vkill_precedence)
{
	struct termios t;
	char buf[32];

	reset_termios(&t);
	t.c_cc[VERASE] = 'X';
	t.c_cc[VKILL] = 'K';
	t.c_cc[VEOL] = 'K';
	TEST_SUCC(tcsetattr(slave, TCSAFLUSH, &t));

	// Printable `VERASE` erases the previous character without being stored.
	TEST_RES(write(master, "abXc\n", 5), _ret == 5);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 3 && memcmp(buf, "ac\n", 3) == 0);

	// Printable `VKILL` takes precedence over `VEOL` and is not stored.
	TEST_RES(write(master, "abcKd\n", 6), _ret == 6);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 2 && memcmp(buf, "d\n", 2) == 0);

	// Printable `VERASE` takes precedence over both `VKILL` and `VEOL`.
	t.c_cc[VERASE] = 'Z';
	t.c_cc[VKILL] = 'Z';
	t.c_cc[VEOL] = 'Z';
	TEST_SUCC(tcsetattr(slave, TCSANOW, &t));

	TEST_RES(write(master, "123Z4\n", 6), _ret == 6);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 4 && memcmp(buf, "124\n", 4) == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);
}
END_TEST()

FN_TEST(full_buffer_printable_veol_switch_to_noncanonical_mode)
{
	struct termios t;
	char line[4096];

	reset_termios(&t);
	t.c_cc[VEOL] = 'A';
	TEST_SUCC(tcsetattr(slave, TCSAFLUSH, &t));

	memset(line, 'x', 4095);
	line[4095] = 'A';

	// Fill the canonical buffer with lines terminated by printable `VEOL`
	// until the master rejects further input with `EAGAIN`.
	size_t total_written = 0;
	int hit_eagain = 0;
	for (int i = 0; i < 256; i++) {
		ssize_t n = write(master, line, sizeof(line));
		if (n < 0) {
			int err = errno;
			TEST_RES(err, _ret == EAGAIN);
			hit_eagain = 1;
			break;
		}
		total_written += (size_t)n;
		if ((size_t)n < sizeof(line)) {
			break;
		}
	}
	TEST_RES(total_written, _ret >= sizeof(line));
#ifdef __asterinas__
	TEST_RES(hit_eagain, _ret == 1);
	TEST_RES(total_written % sizeof(line), _ret == 0);
	struct pollfd pfd = { .fd = master, .events = POLLOUT };
	TEST_RES(poll(&pfd, 1, 0), _ret == 0);
#else
	(void)hit_eagain;
#endif

	// Switching off `ICANON` exposes any buffered canonical bytes; no extra
	// `'A'` byte may have been retained beyond the terminated lines.
	t.c_lflag &= ~ICANON;
	TEST_SUCC(tcsetattr(slave, TCSANOW, &t));

	size_t total_read = 0;
	int mismatch = 0;
	char buf[4096];
	while (total_read < total_written) {
		ssize_t n =
			TEST_RES(read_ready(slave, buf, sizeof(buf)), _ret > 0);
		if (n <= 0) {
			break;
		}
		for (ssize_t i = 0; i < n; i++) {
			char expected =
				((total_read + (size_t)i) % sizeof(line) ==
				 4095) ?
					'A' :
					'x';
			if (buf[i] != expected) {
				mismatch = 1;
				break;
			}
		}
		total_read += (size_t)n;
	}
	TEST_RES(total_read, _ret == total_written);
	TEST_RES(mismatch, _ret == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);
}
END_TEST()

FN_TEST(disabled_control_chars_preserve_nul)
{
	struct termios t;
	char buf[32];

	reset_termios(&t);
	t.c_lflag = ICANON | IEXTEN | ECHO | ECHOCTL;
	t.c_cc[VERASE] = _POSIX_VDISABLE;
	t.c_cc[VKILL] = _POSIX_VDISABLE;
	t.c_cc[VEOF] = _POSIX_VDISABLE;
	t.c_cc[VEOL] = _POSIX_VDISABLE;
	t.c_cc[VEOL2] = _POSIX_VDISABLE;
	TEST_SUCC(tcsetattr(slave, TCSAFLUSH, &t));

	// Disabled special characters (`_POSIX_VDISABLE`) must not match NUL
	// input or echo it as a backspace, and NUL must remain in the line.
	TEST_RES(write(master, "ab\0", 3), _ret == 3);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);

	TEST_RES(write(master, "\n", 1), _ret == 1);
	TEST_RES(read_exact_ready(master, buf, 5),
		 _ret == 5 && memcmp(buf, "ab^@\n", 5) == 0);
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == 4 && memcmp(buf, "ab\0\n", 4) == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);

	// Non-printable tabs and high bytes (e.g. UTF-8) are also preserved.
	const unsigned char extra[] = { '\t', 0x80, 0xff, '\n' };
	TEST_RES(write(master, extra, sizeof(extra)),
		 _ret == (ssize_t)sizeof(extra));
	TEST_RES(read_ready(slave, buf, sizeof(buf)),
		 _ret == (ssize_t)sizeof(extra) &&
			 memcmp(buf, extra, sizeof(extra)) == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);
}
END_TEST()

FN_TEST(canonical_nul_switch_to_noncanonical)
{
	struct termios t;
	char buf[32];
	const char msg[] = "hello\n";

	reset_termios(&t);
	TEST_SUCC(tcsetattr(slave, TCSAFLUSH, &t));

	// Write a terminated line followed by a trailing NUL (`sizeof(msg) == 7`),
	// then switch off `ICANON` and read all 7 bytes (matching gVisor's
	// `SwitchCanonToNonCanonNewline` contract).
	TEST_RES(write(master, msg, sizeof(msg)), _ret == (ssize_t)sizeof(msg));

	t.c_lflag &= ~ICANON;
	TEST_SUCC(tcsetattr(slave, TCSANOW, &t));

	TEST_RES(read_exact_ready(slave, buf, sizeof(msg)),
		 _ret == (ssize_t)sizeof(msg) &&
			 memcmp(buf, msg, sizeof(msg)) == 0);
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);
}
END_TEST()

FN_TEST(poll_notified_after_switch_to_noncanonical)
{
	struct termios t;
	struct pollfd pfd = { .fd = slave, .events = POLLIN };
	char buf[16];

	reset_termios(&t);
	TEST_SUCC(tcsetattr(slave, TCSAFLUSH, &t));

	// Buffer a single unterminated NUL in canonical mode, then observe the
	// non-readable state via `poll` before switching off `ICANON`.
	TEST_RES(write(master, "\0", 1), _ret == 1);
	TEST_RES(poll(&pfd, 1, 0), _ret == 0);

	t.c_lflag &= ~ICANON;
	TEST_SUCC(tcsetattr(slave, TCSANOW, &t));

	TEST_RES(poll_in(slave), _ret == 1);
	TEST_RES(read(slave, buf, sizeof(buf)), _ret == 1 && buf[0] == '\0');
	TEST_ERRNO(read(slave, buf, sizeof(buf)), EAGAIN);
}
END_TEST()

FN_SETUP(cleanup)
{
	CHECK(close(slave));
	CHECK(close(master));
}
END_SETUP()
