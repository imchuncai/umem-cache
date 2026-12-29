// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_BITS_H
#define __UMEM_CACHE_BITS_H

#define POWER_OF_2(x)	(((x) & ((x) - 1)) == 0)
#define CLZLL(x)	__builtin_clzll(x)
#define CTZLL(x)	__builtin_ctzll(x)
#define POPCOUNTLL(x)	__builtin_popcountll(x)
#define LOWBIT(mask)	((mask) & (-(mask)))

#define bitmask_for_each(curr, temp, mask)				       \
		for (temp = mask; (curr = LOWBIT(temp)); temp ^= curr)

#endif
