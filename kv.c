// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#include <string.h>
#include "conn.h"
#include "slab.h"
#include "bits.h"

void kv_init(struct kv *kv, const unsigned char *key, uint64_t val_size)
{
	hlist_head_init(&kv->borrower_list);
	kv->enabled = false;
	kv->val_size = val_size;
	memcpy(KV_KEY(kv), key, KEY_SIZE(key));
}

/**
 * kv_no_borrower - Check if @kv don't have any borrower
 */
bool kv_no_borrower(struct kv *kv)
{
	return hlist_empty(&kv->borrower_list);
}

void kv_split(uint64_t size, uint64_t *pages, uint64_t *cache_size)
{
	if (size <= SLAB_OBJ_SIZE_MAX) {
		*pages = 0;
		*cache_size = size;
		return;
	}

	if (size <= PAGE_SIZE) {
		*pages = 1;
		*cache_size = 0;
		return;
	}

	*pages = size >> PAGE_SHIFT;
	while(true) {
		uint64_t page_size;
		page_size = (*pages << PAGE_SHIFT) - (POPCOUNTLL(*pages) - 1) * 16;
		if (page_size >= size) {
			*cache_size = 0;
			return;
		}

		*cache_size = size - page_size;
		if (*cache_size <= SLAB_OBJ_SIZE_MAX) {
			*cache_size += 16;
			if (*cache_size > SLAB_OBJ_SIZE_MAX) {
				(*pages)++;
				*cache_size = 0;
			}
			return;
		}

		(*pages)++;
	}
}

void kv_replace_cache_head(void *old, struct kv *new, uint64_t size)
{
	memcpy(new, old, size);
	if (new->enabled) {
		list_fix(&new->lru);
		hlist_node_fix(&new->hash_node);
	}

	if (!hlist_empty(&new->borrower_list)) {
		struct hlist_node *first = new->borrower_list.first;
		first->prev_next = &new->borrower_list.first;

		struct conn *curr;
		hlist_for_each_entry(curr, &new->borrower_list, kv_borrower)
			curr->kv = new;
	}
}

void kv_replace_page_head(void *old, struct kv *new, uint64_t size)
{
	kv_replace_cache_head(old, new, size);
	uint64_t kv_size = KV_SIZE(new);
	if (kv_size <= size)
		return;

	uint64_t pages, cache_size;
	kv_split(kv_size, &pages, &cache_size);

	int n = POPCOUNTLL(pages);
	if (cache_size == 0)
		n--;

	for (int i = 0; i < n; i++) {
		void **next = (void **)((char *)new + size - 8 * (i + 1));
		struct kv_body *body = *next;
		body->head_slot = next;
	}
}

void kv_replace_body(void *old, struct kv_body *new, uint64_t size)
{
	memcpy(new, old, size);
	*new->head_slot = new;
}
