# SPDX-License-Identifier: MPL-2.0

HOST_PLATFORM ?= x86_64-linux

ifneq ($(HOST_PLATFORM), x86_64-linux)
C_OBJS_FILTER += clone_settls
endif

include ../../common/Makefile
