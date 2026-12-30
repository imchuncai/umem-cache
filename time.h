// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_TIME_H
#define __UMEM_CACHE_TIME_H

#include <time.h>
#include <stdint.h>
#include <assert.h>

static inline uint64_t boottime_nanoseconds()
{
	struct timespec t;
	int ret __attribute__((unused)) = clock_gettime(CLOCK_BOOTTIME, &t);
	assert(ret == 0);
	return t.tv_nsec + t.tv_sec * 1000000000ULL;
}

#endif
