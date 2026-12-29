// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#ifndef __UMEM_CACHE_CONFIG_H
#define __UMEM_CACHE_CONFIG_H

#include <stdint.h>
#include <assert.h>

/***************************** CONFIGURABLE BEGIN *****************************/

/**
 * number of threads other than the main thread.
 * 
 * Note: if there are N available CPU threads, it is recommended to set this
 * to N for singleton mode and to (N - 1) for cluster mode.
 */
#ifndef CONFIG_THREAD_NR
#define CONFIG_THREAD_NR 4
#endif

/* only limit connections for threads */
/* Note: user may use system's open fd limitation for further protection */
#ifndef CONFIG_MAX_CONN
#define CONFIG_MAX_CONN 512ULL
#endif

/* maximum available memory space for kv (in bytes) */
/* Note: it's best to align with a power of 2 */
#ifndef CONFIG_MEM_LIMIT
#define CONFIG_MEM_LIMIT (100ULL << 20)
#endif

/* tcp read or write timeout in milliseconds (inaccurate, at least) */
/* Note: we will close the connection if tcp read or write timeout */
#ifndef CONFIG_TCP_TIMEOUT
#define CONFIG_TCP_TIMEOUT 3000
#endif

/***************************** CONFIGURABLE END *******************************/

#ifndef CONFIG_VERSION
#define CONFIG_VERSION 0ULL
#endif

#ifndef LISTEN_BACKLOG
#define LISTEN_BACKLOG 1024
#endif

/* (in bytes) */
#define CONFIG_KEY_SIZE_MAX	UINT8_MAX

static_assert(CONFIG_THREAD_NR > 0 && CONFIG_THREAD_NR < INT32_MAX);
static_assert(CONFIG_TCP_TIMEOUT > 0 && CONFIG_TCP_TIMEOUT <= UINT32_MAX);

#define THREAD_MAX_MEM	(CONFIG_MEM_LIMIT / CONFIG_THREAD_NR)
#define THREAD_MAX_CONN	(CONFIG_MAX_CONN  / CONFIG_THREAD_NR)

#endif
