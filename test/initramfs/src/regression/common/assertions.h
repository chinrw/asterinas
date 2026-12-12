/* SPDX-License-Identifier: MPL-2.0 */

#ifndef ASTER_REGRESSION_ASSERTIONS_H
#define ASTER_REGRESSION_ASSERTIONS_H

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static const char *aster_test_current_name = "main";

static _Noreturn inline void aster_test_fail(const char *file, int line,
					     const char *expression,
					     intmax_t result, int error)
{
	fprintf(stderr,
		"%s:%d: %s: assertion failed: %s (result=%jd, errno=%d)\n",
		file, line, aster_test_current_name, expression, result, error);
	abort();
}

/* Check a condition once and abort the calling process on failure. */
#define ASSERT(condition)                                                  \
	do {                                                               \
		if (!(condition))                                          \
			aster_test_fail(__FILE__, __LINE__, #condition, 0, \
					errno);                            \
	} while (0)

/* Require a nonnegative signed result and return it. */
#define ASSERT_SUCC(expr)                                             \
	ASTER_TEST_SUCC((expr), ASTER_TEST_NAME(result, __COUNTER__), \
			#expr " >= 0")

/* Check pred with the nonnegative result bound to the read-only _ret. */
#define ASSERT_RES(expr, pred)                                               \
	ASTER_TEST_RES((expr), (pred), ASTER_TEST_NAME(result, __COUNTER__), \
		       #expr " >= 0 && (" #pred ")")

/* Evaluate expected first, then require -1 and the specified errno. */
#define ASSERT_ERRNO(expr, expected)                           \
	ASTER_TEST_ERRNO((expr), (expected),                   \
			 ASTER_TEST_NAME(result, __COUNTER__), \
			 ASTER_TEST_NAME(error, __COUNTER__),  \
			 ASTER_TEST_NAME(wanted, __COUNTER__), \
			 #expr " == -1 && errno == " #expected)

/* Keep the caller's names visible in nested expressions and predicates. */
#define ASTER_TEST_NAME_(prefix, id) aster_test_##prefix##_##id
#define ASTER_TEST_NAME(prefix, id) ASTER_TEST_NAME_(prefix, id)

#define ASTER_TEST_IS_SIGNED(expr) \
	_Generic((expr),           \
		signed char: 1,    \
		short: 1,          \
		int: 1,            \
		long: 1,           \
		long long: 1,      \
		default: 0)

/* Preserve the original signed type and the call's errno, even if a
 * predicate makes another call. */
#define ASTER_TEST_CALL(expr, result, error, condition, description)     \
	({                                                               \
		_Static_assert(ASTER_TEST_IS_SIGNED(expr),               \
			       "expected a signed integer");             \
		errno = 0;                                               \
		const __auto_type result = (expr);                       \
		const int error = errno;                                 \
		if (!(condition))                                        \
			aster_test_fail(__FILE__, __LINE__, description, \
					result, error);                  \
		errno = error;                                           \
		result;                                                  \
	})

#define ASTER_TEST_SUCC(expr, result, description)                         \
	ASTER_TEST_CALL(expr, result, ASTER_TEST_NAME(error, __COUNTER__), \
			result >= 0, description)

#define ASTER_TEST_RES(expr, pred, result, description)                    \
	ASTER_TEST_CALL(expr, result, ASTER_TEST_NAME(error, __COUNTER__), \
			result >= 0 && ({                                  \
				const __auto_type _ret                     \
					__attribute__((unused)) = result;  \
				!!(pred);                                  \
			}),                                                \
			description)

#define ASTER_TEST_ERRNO(expr, expected, result, error, wanted, description)   \
	({                                                                     \
		const int wanted = (expected);                                 \
		ASTER_TEST_CALL(expr, result, error,                           \
				result == -1 && error == wanted, description); \
	})

#endif /* ASTER_REGRESSION_ASSERTIONS_H */
