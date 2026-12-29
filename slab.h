// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_SLAB_H
#define __UMEM_CACHE_SLAB_H

#include <stdint.h>
#include "align.h"

#define PAGE_SHIFT	12
#define PAGE_SIZE	(1ULL << PAGE_SHIFT)

#define SLAB_ORDER_MAX	4
#define SLAB_SIZE_MAX	(PAGE_SIZE << SLAB_ORDER_MAX)

#define SLAB_OBJ_SIZE_MIN 24
#define SLAB_OBJ_SIZE_MAX						       \
		ALIGN_DOWN((SLAB_SIZE_MAX / ((1ULL << SLAB_ORDER_MAX) + 1)), 8)

uint8_t slab_calculate_order(uint16_t obj_size);

#endif
