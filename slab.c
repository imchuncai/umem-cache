// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#include "slab.h"

uint8_t slab_calculate_order(uint16_t obj_size)
{
	uint64_t n = SLAB_SIZE_MAX / obj_size;
	for (int i = SLAB_ORDER_MAX - 1; i >= 0; i--) {
		if (n > (((PAGE_SIZE << i) / obj_size) << SLAB_ORDER_MAX >> i))
			return i + 1;
	}
	return 0;
}
