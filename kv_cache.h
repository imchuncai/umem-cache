// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_KV_CACHE_H
#define __UMEM_CACHE_KV_CACHE_H

#include "slab.h"
#include "list.h"

#define KV_CACHE_LEN	162

/**
 * kv_cache - Manage memory for (struct kv) and (struct kv_body)
 * @slab_order: the order of pages the underlay slab requires
 * @obj_size: the size of the allocated object (in bytes)
 * @slab_objects: the number of objects the underlay slab can allocate
 * @free_objects: the number of free objects
 * @next_free_soo: the information of next free object
 * 
 * Note: objects allocated from (struct kv_cache) always 8 bytes aligned
 */
struct kv_cache {
	uint8_t slab_order;
	uint16_t obj_size;
	uint16_t slab_objects;
	uint16_t free_objects;
	struct hlist_head free_obj_list;
};

/* make sure uint16_t will not overflow */
static_assert(UINT16_MAX >= SLAB_OBJ_SIZE_MAX);
static_assert(UINT16_MAX >= 2 * (SLAB_SIZE_MAX / SLAB_OBJ_SIZE_MIN));

void kv_cache_idx_generate_print();
void kv_cache_list_init(struct kv_cache kv_cache_list[KV_CACHE_LEN]);
void kv_cache_add_slab(struct kv_cache *cache, void *slab);
void kv_cache_replace_slab(struct kv_cache *cache, void *old, void *new);
void *kv_cache_malloc(struct kv_cache *cache);
void *kv_cache_free(struct kv_cache *cache, void *obj);
struct kv_cache *kv_cache_get(
		struct kv_cache kv_cache_list[KV_CACHE_LEN], uint16_t size);

#endif
