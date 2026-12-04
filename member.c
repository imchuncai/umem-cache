// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2025-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#include <stdlib.h>
#include "member.h"

static int member_id_cmp(const void *_a, const void *_b)
{
	const struct member *a = _a;
	const struct member *b = _b;
	return (a->id > b->id) - (a->id < b->id);
}

struct member *members_search_id(struct member *members, uint32_t n, uint64_t id)
{
	struct member key;
	key.id = id;
	return bsearch(&key, members, n, sizeof(struct member), member_id_cmp);
}

static void init_member(struct member *m, const struct machine *machine, unsigned char type)
{
	m->id = machine_id(machine);
	m->sin6_addr = machine->sin6_addr;
	m->sin6_port = machine->sin6_port;
	m->type = type;
	m->unstable_round = 0;
	m->available = machine_available(machine);
	m->responded_heartbeat = true;
	raft_out_conn_init(&m->conn);
	m->append_entry_round = 0;
	m->next_index = 0;
	m->match_index = 0;
}

uint32_t members_init(struct member *members, struct log *log, uint64_t leader)
{
	struct machine *old_machines = log->machines;
	struct machine *new_machines = log->machines + log->old_n;
	uint32_t i = 0;
	uint32_t j = 0;
	uint32_t k = 0;
	while (i < log->old_n && j < log->new_n) {
		struct machine *old = machines_order(old_machines, i);
		struct machine *new = machines_order(new_machines, j);
		uint64_t old_id = machine_id(old);
		uint64_t new_id = machine_id(new);
		struct machine *m;
		unsigned char type;
		if (old_id < new_id) {
			m = old;
			type = MEMBER_TYPE_OLD;
			i++;
		} else if (old_id > new_id) {
			m = new;
			type = MEMBER_TYPE_NEW;
			j++;
		} else {
			m = old;
			type = MEMBER_TYPE_ALL;
			i++;
			j++;
		}
		if (machine_id(m) != leader) {
			init_member(members + k, m, type);
			k++;
		}
	}
	while (i < log->old_n) {
		struct machine *old = machines_order(old_machines, i);
		if (machine_id(old) != leader) {
			init_member(members + k, old, MEMBER_TYPE_OLD);
			k++;
		}
		i++;
	}
	while (j < log->new_n) {
		struct machine *new = machines_order(new_machines, j);
		if (machine_id(new) != leader) {
			init_member(members + k, new, MEMBER_TYPE_NEW);
			k++;
		}
		j++;
	}
	return k;
}
