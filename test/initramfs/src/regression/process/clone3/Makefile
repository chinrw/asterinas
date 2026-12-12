# SPDX-License-Identifier: MPL-2.0

HOST_PLATFORM ?= x86_64-linux

# `clone_settls` exercises x86-64 `CLONE_SETTLS` and `ARCH_GET_FS` semantics.
ifneq ($(HOST_PLATFORM), x86_64-linux)
C_OBJS_FILTER += clone_settls
endif

include ../../common/Makefile
