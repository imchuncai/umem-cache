// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_THREAD_H
#define __UMEM_CACHE_THREAD_H

#include <stdlib.h>
#include "memory.h"
#include "fixed_mem_cache.h"

struct thread {
	struct conn __conns[THREAD_MAX_CONN];
	struct fixed_mem_cache conn_cache;

	struct timespec stats_from;
	struct stats stats;

	struct memory memory;
	struct hlist_head conn_free_list;
	struct hlist_head clock_probation;
	struct hlist_head clock_death;

	struct epoll_event events[];
};

#define THREAD_SIZE							       \
ALIGN(sizeof(struct thread) + sizeof(struct epoll_event) * THREAD_MAX_CONN, PAGE_SIZE)

#define THREAD_EVENTS_SIZE						       \
((THREAD_SIZE - offsetof(struct thread, events)) / sizeof(struct epoll_event))

static_assert(offsetof(struct thread, __conns) < offsetof(struct thread, memory));

/* required by epoll_wait() */
static_assert(THREAD_EVENTS_SIZE < INT32_MAX);

void threads_must_run();
void thread_dispatch(uint32_t id, int fd);

/**
 * must - Check x and abort() on false
 */
static inline void must(bool x)
{
	if (!x)
		abort();
}

#endif
