// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_CONN_H
#define __UMEM_CACHE_CONN_H

#include <sys/epoll.h>
#include "kv.h"
#include "stats.h"
#include "config.h"

enum cache_cmd {
	CACHE_CMD_GET_OR_SET,
	CACHE_CMD_DEL,
	CACHE_CMD_STATS,
} __attribute__((__packed__));

static_assert(sizeof(enum cache_cmd) == 1);

#define CMD_SIZE_MAX	(1 + (1 + CONFIG_KEY_SIZE_MAX))
#define CMD_SIZE_MIN	(1 + 1)
#define GET_RES_SIZE	(8 + 1)
#define SET_REQ_SIZE	8

/* see README.rst -> CACHE PROTOCOL */
enum conn_state {
	CONN_STATE_IN_CMD		= (0 << 3) + EPOLLIN,
	CONN_STATE_GET_BLOCKED		= (1 << 3) + 0,
	CONN_STATE_OUT_SUCCESS		= (2 << 3) + EPOLLOUT,
	CONN_STATE_GET_OUT_HIT		= (3 << 3) + EPOLLOUT,
	CONN_STATE_OUT_STATS		= (4 << 3) + EPOLLOUT,

	CONN_STATE_FREE			= (5 << 3) + 0,
	/* Note: following states holds a key lock */

	CONN_STATE_GET_OUT_MISS		= (6 << 3) + EPOLLOUT,
	CONN_STATE_SET_IN_VALUE_SIZE	= (7 << 3) + EPOLLIN,
	CONN_STATE_SET_IN_VALUE		= (8 << 3) + EPOLLIN,
} __attribute__((__packed__));

/**
 * conn - Structure describes connection
 * @fd: connection bound socket file descriptor
 * @kv_borrower: borrows kv for operation
 * @kv: the borrowed kv
 * @clock: resides in (struct thread->clock_probation) when clock is called and
 * may move to (struct thread->clock_death) later
 * @unio: number of bytes not read() or write()
 * @hash_node: resides in (struct thread->hash_table) before malloc kv
 * @free_node: resides in (struct thread->conn_free_list) wait for free
 * @key: key received from client
 */
struct conn {
	union {
		unsigned char buffer[GET_RES_SIZE];
		struct {
			uint64_t size;
			bool hit;

			enum conn_state state;
			bool clock_called;
			int fd;
		};
	};

	struct hlist_node kv_borrower;
	struct kv *kv;

	struct hlist_node clock;
	struct list_head interest;
	uint64_t unio;
	union {
		struct hlist_node hash_node;
		struct hlist_node free_node;
	};
	union {
		unsigned char key[1 + CONFIG_KEY_SIZE_MAX];
		struct stats_res stats_res;
	};
} __attribute__((aligned(8)));
/* alignment is required by loop_forever */

/* this offset is required for hash table to locate the key, also kind of
required by CONN_STATE_IN_CMD */
static_assert(offsetof(struct conn, key) - offsetof(struct conn, hash_node) ==
		sizeof(struct hlist_node));

#endif
