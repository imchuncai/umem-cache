// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

// Note: The cache eviction algorithm follows the S3-FIFO algorithm.

#include <string.h>
#include "memory.h"
#include "rwonce.h"
#include "murmur_hash3.h"

#define FREE_PAGE_PTR ((void *)1)

bool memory_init(struct memory *m, void *ptr, uint64_t pages)
{
	if (pages < HASH_MIN_PAGES)
		return false;

	m->free_pages = pages - HASH_MIN_PAGES;
	void *from = (char *)ptr + (HASH_MIN_PAGES << PAGE_SHIFT);
	for (int i = 0; i < PAGE_CACHE_SIZE; i++) {
		struct page_cache *cache = m->page_cache_list + i;
		cache->from = from;
		hlist_head_init(&cache->free_list);
		if (m->free_pages & (1ULL << i)) {
			struct kv_free *free = from;
			free->ptr = FREE_PAGE_PTR;
			hlist_add(&cache->free_list, &free->node);
			from = (char *)from + (PAGE_SIZE << i);
		}
	}

	m->s_lru_size = 0;
	list_head_init(&m->s_lru_head);
	list_head_init(&m->m_lru_head);

	m->state = HASH_STATE_NORMAL;
	m->n = 0;
	m->mask = HASH_MIN_BUCKETS - 1;
	m->buckets_size = HASH_MIN_BUCKETS;
	m->buckets = ptr;
	for (uint i = 0; i < HASH_MIN_BUCKETS; i++) {
		struct bucket *bucket = m->buckets + i;
		hlist_head_init(&bucket->list);
		bucket->ghost[0] = 0;
	}

	kv_cache_list_init(m->kv_cache_list);
	return true;
}

static int page_order(struct memory *m, void *ptr)
{
	static_assert(PAGE_CACHE_SIZE > 0);

	int low = 0;
	int high = PAGE_CACHE_SIZE;
	while (low < high) {
		int i = (low + high) / 2; 
		if ((uintptr_t)ptr < (uintptr_t)m->page_cache_list[i].from)
			high = i;
		else
			low = i + 1;
	}
	assert(low == high);
	return low - 1;
}

static void page_replace(struct memory *m, void *old, void *new, uint64_t size)
{
	struct kv_any *any = old;
	if ((uintptr_t)any->ptr < (uintptr_t)m) {
		struct kv *kv = old;
		uint64_t kv_size = KV_SIZE(kv);
		if (kv_size <= SLAB_OBJ_SIZE_MAX) {
			struct kv_cache *cache;
			cache = kv_cache_get(m->kv_cache_list, kv_size);
			assert((PAGE_SIZE << cache->slab_order) == size);
			kv_cache_replace_slab(cache, old, new);
		} else {
			kv_replace_page_head(old, new, size);
		}
		return;
	}

	if ((uintptr_t)any->ptr < (uintptr_t)(m->kv_cache_list + KV_CACHE_LEN)) {
		struct kv_cache *cache = any->ptr;
		assert((PAGE_SIZE << cache->slab_order) == size);
		kv_cache_replace_slab(cache, old, new);
		return;
	}

	struct kv_body *body = old;
	if (!IS_ALIGNED((uint64_t)body->head_slot + 8, PAGE_SIZE)) {
		kv_replace_body(old, new, size);
		return;
	}

	int head_order = page_order(m, body->head_slot);
	struct kv *kv;
	kv = (void *)((char *)body->head_slot + 8 - (PAGE_SIZE << head_order));
	uint64_t pages, cache_size;
	kv_split(KV_SIZE(kv), &pages, &cache_size);
	if (cache_size > 0) {
		struct kv_cache *cache = kv_cache_get(m->kv_cache_list, cache_size);
		assert((PAGE_SIZE << cache->slab_order) == size);
		kv_cache_replace_slab(cache, old, new);
	} else {
		kv_replace_body(old, new, size);
	}
}

static void __page_free(struct memory *m, int order, void *ptr)
{
	struct kv_free *free = ptr;
	free->ptr = FREE_PAGE_PTR;
	hlist_add(&m->page_cache_list[order].free_list, &free->node);
}

static void page_free(struct memory *m, int order, void *ptr)
{
	m->free_pages += 1ULL << order;
	__page_free(m, order, ptr);
}

static void _kv_cache_free(struct memory *m, void *obj, uint16_t size)
{
	struct kv_cache *cache = kv_cache_get(m->kv_cache_list, size);
	void *p = kv_cache_free(cache, obj);
	if (p)
		page_free(m, cache->slab_order, p);
}

/**
 * kv_free - Deallocates the space related to @kv
 * 
 * Note: caller should make sure @kv is disabled and has no borrower
 */
void kv_free(struct memory *m, struct kv *kv)
{
	assert(kv_no_borrower(kv) && !kv->enabled);

	uint64_t pages, cache_size;
	kv_split(KV_SIZE(kv), &pages, &cache_size);
	if (pages == 0) {
		_kv_cache_free(m, kv, cache_size);
		return;
	}

	/* Note: no page is moved */
	int head_order = CTZLL(pages);
	page_free(m, head_order, kv);
	void **next = (void **)((char *)kv + (PAGE_SIZE << head_order) - 8);
	if (cache_size > 0) {
		_kv_cache_free(m, *next, cache_size);
		next--;
	}

	uint64_t curr, temp;
	bitmask_for_each(curr, temp, pages ^ (1ULL << head_order)) {
		page_free(m, CTZLL(curr), *next);
		next--;
	}
}

/**
 * kv_disable -
 * 
 * Note: we don't need to call clock on the kv if it is still borrowed after
 * disabled, because the conns that borrows this kv is busy on io writing,
 * TCP_USER_TIMEOUT will takes care of that for us.
 */
void kv_disable(struct memory *m, struct kv *kv)
{
	list_lru_del(&kv->lru);
	m->s_lru_size -= kv->on_s_lru;
	hash_del(m, KV_KEY(kv));

	assert(kv->enabled);
	kv->enabled = false;

	if (kv_no_borrower(kv))
		kv_free(m, kv);
}

#ifdef CONFIG_RAFT
static bool warmed_up = false;

bool server_warmed_up()
{
	return READ_ONCE(warmed_up);
}
#endif

static bool reclaim_lru(struct memory *m)
{
#ifdef CONFIG_RAFT
	if (!READ_ONCE(warmed_up))
		WRITE_ONCE(warmed_up, true);
#endif

	struct list_head *lru_head;
	if (m->s_lru_size * 10 > m->n)
		lru_head = &m->s_lru_head;
	else if (!list_empty(&m->m_lru_head))
		lru_head = &m->m_lru_head;
	else
		return false;

	struct kv *kv = container_of(list_lru_peek(lru_head), struct kv, lru);
	kv_disable(m, kv);
	return true;
}

/**
 * page_cache_malloc -
 * 
 * Note: caller should make sure page is reserved
 */
static void *page_cache_malloc(struct page_cache *cache)
{
	struct hlist_node *node = cache->free_list.first;
	hlist_del(node);
	return container_of(node, struct kv_free, node);
}

/**
 * page_malloc -
 * 
 * Note: caller should make sure page is reserved
 */
static void *page_malloc(struct memory *m, int order)
{
	struct page_cache *cache = m->page_cache_list + order;
	return page_cache_malloc(cache);
}

static void page_cache_shrink_down(struct memory *m, int order)
{
	uint64_t size = PAGE_SIZE << order;
	struct page_cache *curr = m->page_cache_list + order;
	struct page_cache *next = curr + 1;
	struct hlist_head *list = &curr->free_list;
	while (list->first && list->first->next) {
		struct kv_free *b = (void *)((char *)(next->from) - size);
		struct kv_free *a = (void *)((char *)b - size);
		if (a->ptr == FREE_PAGE_PTR) {
			hlist_del(&a->node);
		}
		if (b->ptr == FREE_PAGE_PTR) {
			hlist_del(&b->node);
		} else {
			struct kv_free *free = page_cache_malloc(curr);
			page_replace(m, b, free, size);
		}
		if (a->ptr != FREE_PAGE_PTR) {
			struct kv_free *free = page_cache_malloc(curr);
			page_replace(m, a, free, size);
			a->ptr = FREE_PAGE_PTR;
		}
		next->from = a;
		hlist_add(&next->free_list, &a->node);
	}
}

static void page_cache_shrink_up(struct memory *m, int order)
{
	uint64_t size = PAGE_SIZE << order;
	struct page_cache *curr = m->page_cache_list + order;
	assert(!hlist_empty(&curr->free_list));

	struct kv_free *a = curr->from;
	if (a->ptr == FREE_PAGE_PTR) {
		hlist_del(&a->node);
	} else {
		struct kv_free *free = page_cache_malloc(curr);
		page_replace(m, a, free, size);
		a->ptr = FREE_PAGE_PTR;
	}
	curr->from = (char *)curr->from + size;

	struct page_cache *prev = curr - 1;
	struct kv_free *b = (void *)((char *)a + (size >> 1));
	b->ptr = FREE_PAGE_PTR;
	hlist_add(&prev->free_list, &a->node);
	hlist_add(&prev->free_list, &b->node);
}

static void __reserve_page(struct memory *m, int order)
{
	struct page_cache *cache = m->page_cache_list + order;
	if (hlist_empty(&cache->free_list)) {
		int i = order + 1;
		while (hlist_empty(&m->page_cache_list[i].free_list)) {
			i++;
		}
		while (i > order) {
			page_cache_shrink_up(m, i);
			i--;
		}
	}
}

static void __reserve_pages(struct memory *m, uint64_t order_from, uint64_t pages)
{
	for (int i = order_from; pages > 0; i++) {
		page_cache_shrink_down(m, i);
		if (pages & (1ULL << i)) {
			pages ^= 1ULL << i;
			__reserve_page(m, i);
		}
	}
}

static bool reserve_pages(struct memory *m, uint64_t pages)
{
	while (m->free_pages < pages) {
		if (!reclaim_lru(m))
			return false;
	}

	m->free_pages -= pages;
	__reserve_pages(m, 0, pages);
	return true;
}

static bool reserve(struct memory *m, uint64_t pages, struct kv_cache *cache)
{
	if (cache == NULL)
		return reserve_pages(m, pages);

	while (m->free_pages < pages) {
		if (!reclaim_lru(m))
			return false;
	}

	uint64_t slab_pages = 1ULL << cache->slab_order;
	while (cache->free_objects == 0 && m->free_pages < pages + slab_pages) {
		if (!reclaim_lru(m))
			return false;
	}

	if (cache->free_objects > 0) {
		m->free_pages -= pages;
		__reserve_pages(m, 0, pages);
		return true;
	}

	m->free_pages -= pages + slab_pages;

	uint64_t low = pages & (slab_pages - 1);
	__reserve_pages(m, 0, low | slab_pages);
	void *slab = page_malloc(m, cache->slab_order);
	kv_cache_add_slab(cache, slab);
	__reserve_pages(m, cache->slab_order, pages ^ low);
	return true;
}

static void hash_extend_page(struct memory *m)
{
	bool ret __attribute__((unused)) = reserve_pages(m, 1);
	assert(ret);
	void *p = page_malloc(m, 0);

	struct page_cache *cache = m->page_cache_list;
	struct kv_free *t = cache->from;
	if (p != t) {
		if (t->ptr == FREE_PAGE_PTR) {
			hlist_del(&t->node);
			__page_free(m, 0, p);
		} else {
			page_replace(m, t, p, PAGE_SIZE);
		}
	}
	cache->from = (char *)cache->from + PAGE_SIZE;
}

static void hash_shrink_page(struct memory *m)
{
	m->free_pages++;
	struct page_cache *cache = m->page_cache_list;
	cache->from = (char *)cache->from - PAGE_SIZE;
	struct kv_free *p = cache->from;
	p->ptr = FREE_PAGE_PTR;
	hlist_add(&cache->free_list, &p->node);
}

static const unsigned char *hash_node_to_key(const struct hlist_node *node)
{
	return (const unsigned char *)(node + 1);
}

static struct hlist_node *hash_key_to_node(const unsigned char *key)
{
	return (struct hlist_node *)key - 1;
}

static void hash(const unsigned char *key, uint64_t *hkey, uint32_t *fingerprint)
{
	uint64_t out[2];
	MurmurHash3_x64_128(key, (int)key[0] + 1, 47, &out);
	*fingerprint = out[0];
	*hkey = out[1];
}

/**
 * key_hash - Compute hash of @key using MurmurHash3 algorithm
 */
static uint64_t key_hash(const unsigned char *key)
{
	uint64_t hkey;
	uint32_t fingerprint;
	hash(key, &hkey, &fingerprint);
	return hkey;
}

/**
 * key_equal - Check if @a and @b are equal
 */
static bool key_equal(const unsigned char *a, const unsigned char *b)
{
	return memcmp(a, b, (a[0] & b[0]) + 1) == 0;
}

static struct bucket *__hash_bucket(const struct memory *m, uint64_t hkey)
{
	uint64_t i = hkey & m->mask;
	if (i < m->buckets_size)
		return &m->buckets[i];
	else
		return &m->buckets[hkey & (m->mask >> 1)];
}

/**
 * hash_bucket - Get the hash bucket that @key resides
 */
static struct bucket *hash_bucket(const struct memory *m, const unsigned char *key)
{
	uint64_t hkey = key_hash(key);
	return __hash_bucket(m, hkey);
}

/**
 * should_grow - Check if the number of buckets should be increased
 */
static bool should_grow(const struct memory *m)
{
	return m->n > (m->mask << 3);
}

/**
 * should_shrink - Check if the number of buckets should be reduced
 */
static bool should_shrink(const struct memory *m)
{
	return m->mask > HASH_MIN_BUCKETS && m->n < (m->mask << 1);
}

/**
 * hash_add - Add @key to @ht
 * 
 * Note: we will not check if @key has been added before
 */
void hash_add(struct memory *m, const unsigned char *key)
{
	m->n++;
	struct bucket *bucket = hash_bucket(m, key);
	hlist_add(&bucket->list, hash_key_to_node(key));
}

static void hash_resize(struct memory *m)
{
	switch (m->state) {
	case HASH_STATE_NORMAL:
		if (should_grow(m)) {
			m->state = HASH_STATE_GROW;
			m->mask = (m->mask << 1) | 1;
		} else if (should_shrink(m)) {
			m->state = HASH_STATE_SHRINK;
		}
		break;
	case HASH_STATE_GROW:
		struct bucket *from = m->buckets + (m->buckets_size & (m->mask >> 1));
		struct bucket *to = m->buckets + m->buckets_size;
		if (to == m->page_cache_list[0].from)
			hash_extend_page(m);

		hlist_head_init(&to->list);
		memcpy(to->ghost, from->ghost, sizeof(to->ghost));
		struct kv *curr, *temp;
		hlist_for_each_entry_safe(curr, temp, &from->list, hash_node) {
			uint64_t hkey = key_hash(KV_KEY(curr));
			hlist_del(&curr->hash_node);
			hlist_add(&m->buckets[hkey & m->mask].list, &curr->hash_node);
		}

		m->buckets_size++;
		if (m->buckets_size > m->mask)
			m->state = HASH_STATE_NORMAL;
		break;
	case HASH_STATE_SHRINK:
		from = m->buckets + m->buckets_size - 1;
		to = m->buckets + ((m->buckets_size - 1) & (m->mask >> 1));
		hlist_for_each_entry_safe(curr, temp, &from->list, hash_node) {
			hlist_add(&to->list, &curr->hash_node);
		}
		if ((char *)from + PAGE_SIZE == m->page_cache_list[0].from)
			hash_shrink_page(m);

		m->buckets_size--;
		if (m->buckets_size == (m->mask >> 1) + 1)
			m->state = HASH_STATE_NORMAL;
		break;
	}
}

struct hlist_node *hash_get(struct memory *m, const unsigned char *key)
{
	hash_resize(m);

	struct bucket *bucket = hash_bucket(m, key);
	struct hlist_node *node;
	hlist_for_each(node, &bucket->list) {
		if (key_equal(hash_node_to_key(node), key))
			return node;
	}
	return NULL;
}

static void __hash_remove_ghost(struct bucket *bucket, int i)
{
	uint8_t next = bucket->ghost[0] & BUCKET_GHOST_INDEX_MASK;
	if (next == 0)
		next = BUCKET_GHOST - 1;
	else
		next--;
	bucket->ghost[i] = bucket->ghost[next];
	bucket->ghost[0] = (bucket->ghost[0] & ~BUCKET_GHOST_INDEX_MASK) | next;
}

bool hash_remove_ghost(struct memory *m, const unsigned char *key)
{
	uint64_t hkey;
	uint32_t fingerprint;
	hash(key, &hkey, &fingerprint);

	struct bucket *bucket = __hash_bucket(m, hkey);
	for (int i = 1; i < BUCKET_GHOST; i++) {
		if (bucket->ghost[i] == fingerprint) {
			__hash_remove_ghost(bucket, i);
			return true;
		}
	}
	if ((~BUCKET_GHOST_INDEX_MASK & bucket->ghost[0]) ==
	    (~BUCKET_GHOST_INDEX_MASK & fingerprint)) {
		__hash_remove_ghost(bucket, 0);
		return true;
	}
	return false;
}

static void hash_add_ghost(struct memory *m, const unsigned char *key)
{
	uint64_t hkey;
	uint32_t fingerprint;
	hash(key, &hkey, &fingerprint);

	struct bucket *bucket = __hash_bucket(m, hkey);
	uint8_t i = bucket->ghost[0] & BUCKET_GHOST_INDEX_MASK;
	bucket->ghost[i] = fingerprint;

	bucket->ghost[0] &= ~BUCKET_GHOST_INDEX_MASK;
	if (i < BUCKET_GHOST - 1)
		bucket->ghost[0] |= (i + 1);
}

/**
 * hash_del - Del @key from @ht
 * 
 * Note: caller should make sure @key has been added to @ht
 */
void hash_del(struct memory *m, const unsigned char *key)
{
	m->n--;
	hlist_del(hash_key_to_node(key));
	hash_add_ghost(m, key);
}

static struct kv *__malloc_kv(struct memory *m, unsigned char *key, uint64_t val_size)
{
	uint64_t size = sizeof(struct kv) + KEY_SIZE(key) + val_size;
	uint64_t pages, cache_size;
	kv_split(size, &pages, &cache_size);
	struct kv_cache *cache = NULL;
	if (cache_size > 0) {
		cache = kv_cache_get(m->kv_cache_list, cache_size);
	}
	if (!reserve(m, pages, cache))
		return NULL;

	if (pages == 0)
		return kv_cache_malloc(cache);

	uint64_t head_order = CTZLL(pages);
	struct kv *kv = page_malloc(m, head_order);
	void **slot = (void **)((char *)kv + (PAGE_SIZE << head_order) - 8);
	if (cache) {
		struct kv_body *body = kv_cache_malloc(cache);
		*slot = body;
		body->head_slot = slot;
		slot--;
	}

	uint64_t curr, temp;
	bitmask_for_each(curr, temp, pages ^ (1ULL << head_order)) {
		struct kv_body *body = page_malloc(m, CTZLL(curr));
		*slot = body;
		body->head_slot = slot;
		slot--;
	}
	return kv;
}

struct kv *kv_malloc(struct memory *m, unsigned char *key, uint64_t val_size)
{
	struct kv *kv = __malloc_kv(m, key, val_size);
	if (kv) {
		kv_init(kv, key, val_size);
	}
	return kv;
}

void kv_enable(struct memory *m, struct conn *conn)
{
	struct kv *kv = conn->kv;
	kv->hash_node = conn->hash_node;
	hlist_node_fix(&kv->hash_node);

	if (hash_remove_ghost(m, KV_KEY(kv))) {
		kv->on_s_lru = 0;
		list_lru_add(&m->m_lru_head, &kv->lru);
	} else {
		kv->on_s_lru = 1;
		list_lru_add(&m->s_lru_head, &kv->lru);
		m->s_lru_size++;
	}
}

void kv_touch(struct memory *m, struct kv *kv)
{
	list_lru_del(&kv->lru);
	list_lru_add(&m->m_lru_head, &kv->lru);
	m->s_lru_size -= kv->on_s_lru;
	kv->on_s_lru = 0;
}

int kv_val_to_iovec(struct kv *kv, uint64_t i, struct iovec iov[PAGE_CACHE_SIZE])
{
	uint64_t pages, cache_size;
	kv_split(KV_SIZE(kv), &pages, &cache_size);
	if (pages == 0 || (cache_size == 0 && POWER_OF_2(pages))) {
		iov[0].iov_base = KV_VAL(kv) + i;
		iov[0].iov_len = kv->val_size - i;
		return 1;
	}

	int n = 0;
	uint64_t head_page = LOWBIT(pages);
	uint64_t body_page = pages ^ head_page;
	uint64_t body_val_size;
	body_val_size = (body_page << PAGE_SHIFT) - (POPCOUNTLL(pages) - 1) * 8;
	void **slot = (void **)((char *)kv + (head_page << PAGE_SHIFT) - 8);
	if (cache_size > 0) {
		iov[n].iov_base = (char *)*slot + 8;
		iov[n].iov_len = cache_size - 8;
		body_val_size += iov[n].iov_len;
		n++;
		slot--;
	}

	uint64_t curr, temp;
	bitmask_for_each(curr, temp, body_page) {
		iov[n].iov_base = (char *)*slot + 8;
		iov[n].iov_len = (curr << PAGE_SHIFT) - 8;
		n++;
		slot--;
	}

	iov[n].iov_base = KV_VAL(kv);
	iov[n].iov_len = kv->val_size - body_val_size;
	n++;

	for (int k = 0; ; k++) {
		if (iov[k].iov_len <= i) {
			i -= iov[k].iov_len;
		} else {
			iov[k].iov_base = (char *)iov[k].iov_base + i;
			iov[k].iov_len -= i;
			memmove(iov, &iov[k], (n - k) * sizeof(struct iovec));
			return n - k;
		}
	}
}

/**
 * kv_val_copy - Copy value from @buffer at most @n bytes
 * 
 * @return: number of copied bytes
 */
int kv_val_copy(struct kv *kv, unsigned char *buffer, uint64_t n)
{
	if (kv->val_size < n)
		n = kv->val_size;

	struct iovec iov[PAGE_CACHE_SIZE];
	int iovlen = kv_val_to_iovec(kv, 0, iov);
	uint64_t copied = 0;
	for (int i = 0; i < iovlen; i++) {
		if (copied + iov[i].iov_len > n) {
			memcpy(iov[i].iov_base, buffer + copied, n - copied);
			break;
		}
		memcpy(iov[i].iov_base, buffer + copied, iov[i].iov_len);
		copied += iov[i].iov_len;
	}
	return n;
}
