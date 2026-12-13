// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include "../../common/assertions.h"
#include <stdbool.h>
#include <linux/prctl.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <unistd.h>

#define NOBODY_UID 65534

int main(void)
{
	// Do not let a lost flag select the control case's expectations.
	bool no_new_privs = getenv("EXPECT_NO_NEW_PRIVS") != NULL;
	uid_t uid;

	ASSERT_RES(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0),
		   _ret == no_new_privs);

	if (no_new_privs) {
		uid = getuid();
		ASSERT(geteuid() == uid);
		errno = 0;
		ASSERT(getauxval(AT_SECURE) == 0 && errno == 0);
		return EXIT_SUCCESS;
	}

	ASSERT(getuid() == NOBODY_UID);
	ASSERT(geteuid() == 0);
	errno = 0;
	ASSERT(getauxval(AT_SECURE) == 1 && errno == 0);
	return EXIT_SUCCESS;
}
