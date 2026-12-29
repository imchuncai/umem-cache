// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_KV_H
#define __UMEM_CACHE_KV_H

#include <stdint.h>
#include "list.h"

struct kv_any {
	void *ptr;
	unsigned char data[];
};

struct kv_body {
	void **head_slot;
	unsigned char data[];
};

struct kv_free {
	void *ptr;
	struct hlist_node node;
	unsigned char data[];
};

/**
 * kv -
 * @borrower_list: the list of kv borrower
 * @lru: kv is on lru and is ready to serve command GET if enabled
 * @val_size: value size
 * @hash_node: resides in a hash_table if enabled
 * @data: data of key and value (and concat slots)
 */
struct kv {
	struct hlist_head borrower_list;
	union {
		struct list_head lru;
		uint64_t enabled;
	};

	uint64_t val_size : 63;
	uint64_t on_s_lru : 1;

	struct hlist_node hash_node;
	unsigned char data[];
};

static_assert(offsetof(struct kv, borrower_list) == 0);

/* this offset is required for hashtable to locate the key */
static_assert(offsetof(struct kv, data) - offsetof(struct kv, hash_node) ==
		sizeof(struct hlist_node));

#define KV_KEY(kv)	((kv)->data)
#define KEY_SIZE(key)	(1 + (key)[0])
#define KV_KEY_SIZE(kv)	KEY_SIZE(KV_KEY(kv))
#define KV_VAL(kv)	((kv)->data + KV_KEY_SIZE(kv))
#define KV_SIZE(_kv)	(sizeof(struct kv) + KV_KEY_SIZE(_kv) + (_kv)->val_size)

void kv_init(struct kv *kv, const unsigned char *key, uint64_t val_size);
bool kv_no_borrower(struct kv *kv);
void kv_split(uint64_t size, uint64_t *pages, uint64_t *cache_size);
void kv_replace_cache_head(void *old, struct kv *new, uint64_t size);
void kv_replace_page_head(void *old, struct kv *new, uint64_t size);
void kv_replace_body(void *old, struct kv_body *new, uint64_t size);

#endif
