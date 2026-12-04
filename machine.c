// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2025-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#include <arpa/inet.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>
#include "machine.h"

const char *string_address(struct in6_addr sin6_addr, char str[INET6_ADDRSTRLEN])
{
	return inet_ntop(AF_INET6, &sin6_addr, str, INET6_ADDRSTRLEN);
}

static uint32_t machine_order(const struct machine *m)
{
	return le32toh(m->order);
}

uint64_t machine_id(const struct machine *m)
{
	return le64toh(m->id);
}

uint64_t machine_stability(const struct machine *m)
{
	return le64toh(m->stability);
}

static bool is_power_of_2(uint32_t i)
{
	return (i & (i - 1)) == 0;
}

bool machines_size_valid(uint64_t size)
{
	return size >= MACHINES_SIZE_MIN && size <= MACHINES_SIZE_MAX &&
		size % MACHINE_SIZE == 0 && is_power_of_2(size / MACHINE_SIZE);
}

static bool stability_to_available(uint64_t stability)
{
	return stability & 1;
}

bool machine_available(const struct machine *m)
{
	return stability_to_available(machine_stability(m));
}

void machine_set_stability(struct machine *m, bool available)
{
	uint64_t stability = machine_stability(m);
	if (stability_to_available(stability) != available)
		m->stability = htole64(stability + 1);
}

void machine_copy(struct machine *dest, const struct machine *src)
{
	memcpy(dest, src, MACHINE_SIZE);
}

int machines_cmp(const struct machine *a, const struct machine *b, uint32_t n)
{
	return memcmp(a, b, (uint64_t)n * MACHINE_SIZE);
}

void machines_copy(struct machine *dest, const struct machine *src, uint32_t n)
{
	memcpy(dest, src, (uint64_t)n * MACHINE_SIZE);
}

static int order_cmp(const uint32_t *_a, const uint32_t *_b, struct machine *machines)
{
	uint64_t a = machine_id(machines + *_a);
	uint64_t b = machine_id(machines + *_b);
	return (a > b) - (a < b);
}

static int _order_cmp(const void *a, const void *b, void *arg)
{
	return order_cmp(a, b, arg);
}

void machines_get_order(struct machine *machines, uint32_t n, uint32_t *order)
{
	for (uint32_t i = 0; i < n; i++) {
		order[i] = i;
	}
	qsort_r(order, n, sizeof(uint32_t), _order_cmp, machines);
}

struct machine *machines_order(struct machine *machines, uint32_t i)
{
	return machines + machine_order(machines + i);
}

int machine_addr_cmp(const struct machine *a, const struct machine *b)
{
	static_assert(offsetof(struct machine, sin6_port) ==
		offsetof(struct machine, sin6_addr) + sizeof(struct in6_addr));

	return memcmp(&a->sin6_addr, &b->sin6_addr,
			sizeof(struct in6_addr) + sizeof(in_port_t));
}

static int _machine_addr_cmp(const void *a, const void *b)
{
	return machine_addr_cmp(a, b);
}

void machines_sort_by_addr(struct machine *machines, uint32_t n)
{
	qsort(machines, n, MACHINE_SIZE, _machine_addr_cmp);
}

const struct machine *machines_search_addr(
	const struct machine *machines, uint32_t n, const struct machine *m)
{
	return bsearch(m, machines, n, MACHINE_SIZE, _machine_addr_cmp);
}

struct key {
	const struct machine *machines;
	uint64_t id;
};

static int order_search_cmp(const struct key *key, const struct machine *m)
{
	uint64_t id = machine_id(key->machines + machine_order(m));
	return (key->id > id) - (key->id < id);
}

static int _order_search_cmp(const void *a, const void *b)
{
	return order_search_cmp(a, b);
}

const struct machine *machines_search(
		const struct machine *machines, uint32_t n, uint64_t id)
{
	assert(n < UINT32_MAX);
	struct key key;
	key.machines = machines;
	key.id = id;
	const struct machine *m;
	m = bsearch(&key, machines, n, MACHINE_SIZE, _order_search_cmp);
	if (m == NULL)
		return NULL;

	return machines + machine_order(m);
}
