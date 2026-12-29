// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_MEMORY_H
#define __UMEM_CACHE_MEMORY_H

#include <sys/uio.h>
#include "conn.h"
#include "bits.h"
#include "kv_cache.h"

#define BUCKET_GHOST 14
#define BUCKET_GHOST_INDEX_MASK (BUCKET_GHOST + 1)

enum hash_state {
	HASH_STATE_NORMAL,
	HASH_STATE_GROW,
	HASH_STATE_SHRINK,
} __attribute__((__packed__));

struct page_cache {
	void *from;
	struct hlist_head free_list;
};

struct bucket {
	struct hlist_head list;
	uint32_t ghost[BUCKET_GHOST];
};

/* Note: ensure enough pages for hash table expanding */
#define PAGE_BUCKETS (PAGE_SIZE / sizeof(struct bucket))
static_assert(POWER_OF_2(PAGE_BUCKETS));
static_assert(THREAD_MAX_CONN > 0);
#define __MIN_BUCKETS	 ALIGN(((THREAD_MAX_CONN + 3) / 4), PAGE_BUCKETS)
#define HASH_MIN_BUCKETS (1ULL << (63 - CLZLL(__MIN_BUCKETS * 2 - 1)))
#define HASH_MIN_PAGES	 (HASH_MIN_BUCKETS / PAGE_BUCKETS)

#define THREAD_MAX_PAGES (THREAD_MAX_MEM >> PAGE_SHIFT)
static_assert(THREAD_MAX_PAGES > HASH_MIN_PAGES + 1);
#define PAGE_CACHE_SIZE	(64 - CLZLL(THREAD_MAX_PAGES - HASH_MIN_PAGES - 1))

/**
 * memory - Manage memory for each thread
 * @free_pages: the number of free pages
 * @s_lru_size: number of enabled kv on s_lru
 * @s_lru_head: for S3-FIFO algorithm and enabled kv only
 * @m_lru_head: for S3-FIFO algorithm and enabled kv only
 * 
 * Note: we try to keep (@mask * 2 <= @n <= @mask * 8)
 */
struct memory {
	uint64_t free_pages;
	struct page_cache page_cache_list[PAGE_CACHE_SIZE];

	uint64_t s_lru_size;
	struct list_head s_lru_head;
	struct list_head m_lru_head;

	enum hash_state state;
	uint64_t n;
	uint64_t mask;
	uint64_t buckets_size;
	struct bucket *buckets;

	struct kv_cache kv_cache_list[KV_CACHE_LEN];
};

#ifdef CONFIG_RAFT
bool server_warmed_up();
#endif
bool memory_init(struct memory *m, void *ptr, uint64_t pages);

struct hlist_node *hash_get(struct memory *m, const unsigned char *key);
void hash_add(struct memory *m, const unsigned char *key);
void hash_del(struct memory *m, const unsigned char *key);
bool hash_remove_ghost(struct memory *m, const unsigned char *key);

struct kv *kv_malloc(struct memory *m, unsigned char *key, uint64_t val_size);
void kv_free(struct memory *m, struct kv *kv);
void kv_enable(struct memory *m, struct conn *conn);
void kv_disable(struct memory *m, struct kv *kv);
void kv_touch(struct memory *m, struct kv *kv);
int kv_val_to_iovec(struct kv *kv, uint64_t i, struct iovec iov[PAGE_CACHE_SIZE]);
int kv_val_copy(struct kv *kv, unsigned char *buffer, uint64_t n);

#endif
