// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#include "kv_cache.h"
#include "kv.h"
#include "debug.h"

#define SIZE_TO_IDX_IDX(size)	(((size) + 7 - SLAB_OBJ_SIZE_MIN) >> 3)
#define KV_CACHE_IDX_LEN	(SIZE_TO_IDX_IDX(SLAB_OBJ_SIZE_MAX) + 1)
static const unsigned char kv_cache_idx[KV_CACHE_IDX_LEN] = {
	  0,   1,   2,   3,   4,   5,   6,   7,   8,   9,  10,  11,  12,  13,
	 14,  15,  16,  17,  18,  19,  20,  21,  22,  23,  24,  25,  26,  27,
	 28,  29,  30,  31,  32,  33,  34,  35,  36,  37,  38,  39,  40,  41,
	 42,  43,  44,  45,  46,  47,  48,  49,  50,  51,  52,  53,  54,  55,
	 56,  57,  58,  59,  60,  61,  62,  63,  64,  65,  66,  67,  68,  69,
	 70,  71,  72,  73,  74,  75,  76,  77,  78,  79,  80,  81,  82,  83,
	 84,  85,  86,  87,  88,  89,  90,  91,  92,  93,  94,  95,  96,  97,
	 97,  98,  99, 100, 100, 101, 102, 103, 103, 104, 105, 105, 106, 107,
	107, 108, 108, 109, 110, 110, 111, 111, 112, 112, 113, 113, 114, 114,
	115, 115, 116, 116, 117, 117, 118, 118, 119, 119, 120, 120, 120, 121,
	121, 122, 122, 122, 123, 123, 124, 124, 124, 125, 125, 125, 126, 126,
	126, 127, 127, 127, 128, 128, 128, 129, 129, 129, 129, 130, 130, 130,
	131, 131, 131, 131, 132, 132, 132, 132, 133, 133, 133, 133, 134, 134,
	134, 134, 135, 135, 135, 135, 136, 136, 136, 136, 136, 137, 137, 137,
	137, 138, 138, 138, 138, 138, 139, 139, 139, 139, 139, 139, 140, 140,
	140, 140, 140, 141, 141, 141, 141, 141, 141, 142, 142, 142, 142, 142,
	142, 143, 143, 143, 143, 143, 143, 143, 144, 144, 144, 144, 144, 144,
	145, 145, 145, 145, 145, 145, 145, 145, 146, 146, 146, 146, 146, 146,
	146, 146, 147, 147, 147, 147, 147, 147, 147, 147, 148, 148, 148, 148,
	148, 148, 148, 148, 148, 149, 149, 149, 149, 149, 149, 149, 149, 149,
	150, 150, 150, 150, 150, 150, 150, 150, 150, 150, 151, 151, 151, 151,
	151, 151, 151, 151, 151, 151, 151, 152, 152, 152, 152, 152, 152, 152,
	152, 152, 152, 152, 152, 153, 153, 153, 153, 153, 153, 153, 153, 153,
	153, 153, 153, 154, 154, 154, 154, 154, 154, 154, 154, 154, 154, 154,
	154, 154, 154, 155, 155, 155, 155, 155, 155, 155, 155, 155, 155, 155,
	155, 155, 155, 155, 156, 156, 156, 156, 156, 156, 156, 156, 156, 156,
	156, 156, 156, 156, 156, 156, 157, 157, 157, 157, 157, 157, 157, 157,
	157, 157, 157, 157, 157, 157, 157, 157, 157, 157, 158, 158, 158, 158,
	158, 158, 158, 158, 158, 158, 158, 158, 158, 158, 158, 158, 158, 158,
	158, 159, 159, 159, 159, 159, 159, 159, 159, 159, 159, 159, 159, 159,
	159, 159, 159, 159, 159, 159, 159, 159, 159, 160, 160, 160, 160, 160,
	160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160,
	160, 160, 160, 160, 160, 161, 161, 161, 161, 161, 161, 161, 161, 161,
	161, 161, 161, 161, 161, 161, 161, 161, 161, 161, 161, 161, 161, 161,
	161, 161, 161
};

static void kv_cache_init(struct kv_cache *cache, uint16_t obj_size)
{
	assert(obj_size == ALIGN(obj_size, 8));
	assert(obj_size <= SLAB_OBJ_SIZE_MAX);

	cache->slab_order = slab_calculate_order(obj_size);
	int slab_size = PAGE_SIZE << cache->slab_order;
	cache->slab_objects = slab_size / obj_size;
	cache->free_objects = 0;
	cache->obj_size = ALIGN_DOWN(slab_size / cache->slab_objects, 8);
	hlist_head_init(&cache->free_obj_list);
}

#ifdef DEBUG
void kv_cache_idx_generate_print()
{
	struct kv_cache cache;
	kv_cache_init(&cache, SLAB_OBJ_SIZE_MIN);
	int i = 0;
	printf("{\n\t  0");
	unsigned int size;
	for (size = SLAB_OBJ_SIZE_MIN + 8; size <= SLAB_OBJ_SIZE_MAX; size += 8) {
		if (cache.obj_size < size) {
			struct kv_cache temp;
			kv_cache_init(&temp, size);
			i++;
			cache = temp;
		}

		if (SIZE_TO_IDX_IDX(size) % 14 == 0)
			printf(",\n\t%3d", i);
		else
			printf(", %3d", i);
	}
	printf("\n}\n\n");
}
#endif

void kv_cache_list_init(struct kv_cache kv_cache_list[KV_CACHE_LEN])
{
	assert(KV_CACHE_LEN == kv_cache_idx[KV_CACHE_IDX_LEN - 1] + 1);

	kv_cache_init(&kv_cache_list[0], SLAB_OBJ_SIZE_MIN);
	for (unsigned int i = 1; i < KV_CACHE_IDX_LEN; i++) {
		if (kv_cache_idx[i] != kv_cache_idx[i - 1]) {
			uint16_t size = SLAB_OBJ_SIZE_MIN + 8 * i;
			kv_cache_init(&kv_cache_list[kv_cache_idx[i]], size);
		}
	}
	assert(kv_cache_list[KV_CACHE_LEN - 1].obj_size == SLAB_OBJ_SIZE_MAX);
}

/**
 * kv_cache_get - Get the kv_cache that manages memory for objects of @size bytes
 */
struct kv_cache *kv_cache_get(
		struct kv_cache kv_cache_list[KV_CACHE_LEN], uint16_t size)
{
	struct kv_cache *cache;
	cache = &kv_cache_list[kv_cache_idx[SIZE_TO_IDX_IDX(size)]];
	assert(cache->obj_size >= size);
	assert(cache == kv_cache_list || (cache - 1)->obj_size < size);
	return cache;
}

static void *__kv_cache_malloc(struct kv_cache *cache)
{
	struct hlist_node *node = cache->free_obj_list.first;
	hlist_del(node);
	return container_of(node, struct kv_free, node);
}

void *kv_cache_malloc(struct kv_cache *cache)
{
	assert(cache->free_objects > 0);

	cache->free_objects--;
	return __kv_cache_malloc(cache);
}

static void __kv_cache_reclaim_slab(struct kv_cache *cache, void *slab)
{
	for (int i = 0; i < cache->slab_objects; i++) {
		struct kv_free *obj = (void *)((char *)slab + i * cache->obj_size);
		if (obj->ptr == cache)
			hlist_del(&obj->node);
	}

	for (int i = 0; i < cache->slab_objects; i++) {
		struct kv_any *obj = (void *)((char *)slab + i * cache->obj_size);
		if (obj->ptr != cache) {
			void *new = __kv_cache_malloc(cache);
			if ((uintptr_t)obj->ptr < (uintptr_t)cache)
				kv_replace_cache_head(obj, new, cache->obj_size);
			else
				kv_replace_body(obj, new, cache->obj_size);
		}
	}
}

static void *kv_cache_slab(struct kv_cache *cache, void *ptr)
{
	int shift = PAGE_SHIFT + cache->slab_order;
	return (void *)((uint64_t)ptr >> shift << shift);
}

/**
 * reclaim_slab - Reclaim one slab from @cache
 */
static void *kv_cache_reclaim(struct kv_cache *cache)
{
	assert(cache->free_objects == (cache->slab_objects << 1));

	void *slab = kv_cache_slab(cache, cache->free_obj_list.first);
	__kv_cache_reclaim_slab(cache, slab);
	cache->free_objects = cache->slab_objects;
	return slab;
}

static void __add_free_obj(struct kv_cache *cache, struct kv_free *obj)
{
	obj->ptr = cache;
	hlist_add(&cache->free_obj_list, &obj->node);
}

void *kv_cache_free(struct kv_cache *cache, void *obj)
{
	cache->free_objects++;
	__add_free_obj(cache, obj);
	if (cache->free_objects == (cache->slab_objects << 1))
		return kv_cache_reclaim(cache);
	else
		return NULL;
}

static void __kv_cache_add_slab(struct kv_cache *cache, void *slab)
{
	assert(kv_cache_slab(cache, slab) == slab);

	for (int i = 0; i < cache->slab_objects; i++) {
		void *obj = (char *)slab + i * cache->obj_size;
		__add_free_obj(cache, obj);
	}
}

void kv_cache_add_slab(struct kv_cache *cache, void *slab)
{
	assert(cache->free_objects == 0);

	cache->free_objects = cache->slab_objects;
	__kv_cache_add_slab(cache, slab);
}

void kv_cache_replace_slab(struct kv_cache *cache, void *old, void *new)
{
	assert(kv_cache_slab(cache, old) == old);

	__kv_cache_add_slab(cache, new);
	__kv_cache_reclaim_slab(cache, old);
}
