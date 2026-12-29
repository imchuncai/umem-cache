// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2024-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <pthread.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include "thread.h"
#include "epoll.h"
#include "debug.h"

static void *global_memory;
static uint32_t global_memory_page_size;
static int thread_epfd[CONFIG_THREAD_NR];

static uint64_t thread_memory_size()
{
	uint64_t size = ALIGN_DOWN(THREAD_MAX_MEM, SLAB_SIZE_MAX);
	return ALIGN_DOWN(size, global_memory_page_size);
}

/**
 * conn_malloc - Allocate space for conn
 * 
 * @return: the allocated conn on success, or NULL on failure
 */
static struct conn *conn_malloc(struct thread *t, int fd)
{
	struct conn *conn = fixed_mem_cache_malloc(&t->conn_cache);
	if (conn) {
		conn->state = CONN_STATE_OUT_SUCCESS;
		conn->clock_called = false;
		conn->fd = fd;
	}
	return conn;
}

/**
 * thread_range - Check if @ptr is inside a thread
 */
static bool thread_range(struct thread *t, void *ptr)
{
	// Note: must convert to (uintptr_t), or the behavior is undefined.
	return (uintptr_t)ptr < (uintptr_t)(t->__conns + THREAD_MAX_CONN);
}

static void conn_borrow_kv(struct conn *conn, struct kv *kv)
{
	hlist_add(&kv->borrower_list, &conn->kv_borrower);
	conn->kv = kv;
}

static void conn_return_kv(struct thread *t, struct conn *conn)
{
	hlist_del(&conn->kv_borrower);
	struct kv *kv = conn->kv;
	if (!kv->enabled && kv_no_borrower(kv))
		kv_free(&t->memory, kv);
}

static void conn_lock_key(struct thread *t, struct conn *conn)
{
	hash_add(&t->memory, conn->key);
	list_head_init(&conn->interest);
}

static void __call_clock(struct thread *t, struct conn *conn)
{
	assert(!conn->clock_called);
	conn->clock_called = true;
	hlist_add(&t->clock_probation, &conn->clock);
}

static void call_clock(struct thread *t, struct conn *conn)
{
	if (!conn->clock_called)
		__call_clock(t, conn);
}

static void cancel_clock(struct conn *conn)
{
	if (conn->clock_called) {
		conn->clock_called = false;
		hlist_del(&conn->clock);
	}
}

static void change_to_free(struct thread *t, struct conn *conn);

/**
 * conn_check_read - Update @conn after a read
 * @n: the return value from read()
 * 
 * @return: true on something is read, false otherwise
 */
static bool conn_check_read(struct thread *t, struct conn *conn, ssize_t n)
{
	if (n > 0) {
		assert(conn->unio >= (size_t)n);
		conn->unio -= n;
		return true;
	}

	if (n == 0 || errno != EWOULDBLOCK)
		change_to_free(t, conn);

	return false;
}

/**
 * conn_read - Read from @conn to @buffer
 * 
 * @return: true on something is read, false on nothing is read
 */
static bool conn_read(
struct thread *t, struct conn *conn, unsigned char *buffer)
{
	assert(conn->unio > 0);
	ssize_t n = read(conn->fd, buffer, conn->unio);
	return conn_check_read(t, conn, n);
}

/**
 * conn_read_msg - Read message from @conn to @iov
 * @iovlen: length of @iov
 * 
 * @return: true on something is read, false on nothing is read
 */
static bool conn_read_msg(
struct thread *t, struct conn *conn, struct iovec *iov, size_t iovlen)
{
	struct msghdr msg = {};
	msg.msg_iov = iov;
	msg.msg_iovlen = iovlen;

	assert(conn->unio > 0);
	ssize_t n = recvmsg(conn->fd, &msg, 0);
	return conn_check_read(t, conn, n);
}

/**
 * conn_check_write - Update @conn after a write
 * @n: the return value from write()
 * 
 * @return: true on something is written, false otherwise
 */
static bool conn_check_write(struct thread *t, struct conn *conn, ssize_t n)
{
	if (n > 0) {
		assert(conn->unio >= (size_t)n);
		conn->unio -= n;
		return true;
	}

	assert(n == -1);
	if (errno != EWOULDBLOCK)
		change_to_free(t, conn);

	return false;
}

/**
 * conn_write - Write from @buffer to @conn
 * 
 * @return: true on something is written, false on nothing is written
 */
static bool conn_write(
struct thread *t, struct conn *conn, const unsigned char *buffer)
{
	assert(conn->unio > 0);
	ssize_t n = send(conn->fd, buffer, conn->unio, MSG_NOSIGNAL);
	return conn_check_write(t, conn, n);
}

/**
 * conn_full_write - Write from @buffer to @conn
 * 
 * @return: true on full write, false on short write
 */
static bool conn_full_write(
struct thread *t, struct conn *conn, const unsigned char *buffer)
{
	return conn_write(t, conn, buffer) && conn->unio == 0;
}

/**
 * conn_write_msg - Write message from @iov to @conn
 * @iovlen: length of @iov
 * 
 * @return: true on something is written, false on nothing is written
 */
static bool conn_write_msg(
struct thread *t, struct conn *conn, struct iovec *iov, size_t iovlen)
{
	struct msghdr msg = {};
	msg.msg_iov = iov;
	msg.msg_iovlen = iovlen;

	assert(conn->unio > 0);
	ssize_t n = sendmsg(conn->fd, &msg, MSG_NOSIGNAL);
	return conn_check_write(t, conn, n);
}

/**
 * conn_full_write_msg - Write message from @iov to @conn
 * @iovlen: length of @iov
 * 
 * @return: true on full write, false on short write
 */
static bool conn_full_write_msg(
struct thread *t, struct conn *conn, struct iovec *iov, size_t iovlen)
{
	return conn_write_msg(t, conn, iov, iovlen) && conn->unio == 0;
}

/**
 * conn_write_byte_zero - Write byte 0 to @conn
 * 
 * @return: true on byte 0 is written, false on nothing is written
 */
static bool conn_write_byte_zero(struct thread *t, struct conn *conn)
{
	static const unsigned char zero[1] = { 0 };
	ssize_t n = send(conn->fd, &zero, 1, MSG_NOSIGNAL);
	if (n > 0)
		return true;

	assert(n == -1);
	if (errno != EWOULDBLOCK)
		change_to_free(t, conn);

	return false;
}

static void change_to_in_cmd(struct conn *conn)
{
	conn->state = CONN_STATE_IN_CMD;
	conn->unio = CMD_SIZE_MAX;
	/* Don't call state_in_cmd(), it is very likely that we are blocked on
	read. And we just out something, so the read event can not be triggered
	this round, it will be triggered later. */
}

static void state_out_success(struct thread *t, struct conn *conn)
{
	debug_printf("CONN_STATE_OUT_SUCCESS:\n");

	if (conn_write_byte_zero(t, conn))
		change_to_in_cmd(conn);
}

static void change_to_out_success(struct thread *t, struct conn *conn)
{
	conn->state = CONN_STATE_OUT_SUCCESS;
	state_out_success(t, conn);
}

static void state_get_out_hit(struct thread *t, struct conn *conn)
{
	debug_printf("CONN_STATE_GET_OUT_HIT: %lu\n", (uint64_t)conn->kv->val_size);

	uint64_t written = GET_RES_SIZE + conn->kv->val_size - conn->unio;
	struct iovec iov[1 + PAGE_CACHE_SIZE];
	uint64_t iovlen;
	if (written < GET_RES_SIZE) {
		iov[0].iov_base = conn->buffer + written;
		iov[0].iov_len = GET_RES_SIZE - written;
		iovlen = 1 + kv_val_to_iovec(conn->kv, 0, iov + 1);
	} else {
		uint64_t i = conn->kv->val_size - conn->unio;
		iovlen = kv_val_to_iovec(conn->kv, i, iov);
	}

	if (conn_full_write_msg(t, conn, iov, iovlen)) {
		conn_return_kv(t, conn);
		change_to_in_cmd(conn);
	}
}

static void change_to_get_out_hit(struct thread *t, struct conn *conn)
{
	stats_hit(&t->stats);

	conn->state = CONN_STATE_GET_OUT_HIT;
	conn->unio = GET_RES_SIZE + conn->kv->val_size;
	conn->size = htole64(conn->kv->val_size);
	conn->hit = true;
	state_get_out_hit(t, conn);
}

#define SET_EXTRA_BUFFER (16 << 10)

static void change_to_set_in_value_size(struct conn *conn)
{
	conn->state = CONN_STATE_SET_IN_VALUE_SIZE;
	conn->unio = SET_REQ_SIZE + SET_EXTRA_BUFFER;
	/* Don't call state_set_in_value_size(), it is very likely that we are
	blocked on read. And we just out miss, so the read event can not be
	triggered this round, it will be triggered later. */
}

static void state_get_out_miss(struct thread *t, struct conn *conn)
{
	debug_printf("CONN_STATE_GET_OUT_MISS:\n");

	uint64_t written = GET_RES_SIZE - conn->unio;
	if (conn_full_write(t, conn, conn->buffer + written))
		change_to_set_in_value_size(conn);
}

static void change_to_get_out_miss(struct thread *t, struct conn *conn)
{
	stats_miss(&t->stats);

	conn->state = CONN_STATE_GET_OUT_MISS;
	conn->unio = GET_RES_SIZE;
	conn->hit = false;
	state_get_out_miss(t, conn);
}

static void cmd_get(struct thread *t, struct conn *conn)
{
	struct hlist_node *node = hash_get(&t->memory, conn->key);
	if (node == NULL) {
		conn_lock_key(t, conn);
		change_to_get_out_miss(t, conn);
	} else if (thread_range(t, node)) {
		struct conn *lock_conn = container_of(node, struct conn, hash_node);
		conn->state = CONN_STATE_GET_BLOCKED;
		list_add(&lock_conn->interest, &conn->interest);
		call_clock(t, lock_conn);
	} else {
		struct kv *kv = container_of(node, struct kv, hash_node);
		conn_borrow_kv(conn, kv);
		kv_touch(&t->memory, kv);
		change_to_get_out_hit(t, conn);
	}
}

static void cmd_del(struct thread *t, struct conn *conn)
{
	stats_del(&t->stats);

	struct hlist_node *node = hash_get(&t->memory, conn->key);
	if (node == NULL) {
	} else if (thread_range(t, node)) {
		struct conn *lock_conn = container_of(node, struct conn, hash_node);
		change_to_free(t, lock_conn);
	} else {
		struct kv *kv = container_of(node, struct kv, hash_node);
		kv_disable(&t->memory, kv);
	}
	change_to_out_success(t, conn);
}

static void state_out_stats(struct thread *t, struct conn *conn)
{
	debug_printf("CONN_STATE_OUT_STATS:\n");

	uint64_t written = sizeof(struct stats_res) - conn->unio;
	if (conn_full_write(t, conn, conn->key + written))
		change_to_in_cmd(conn);
}

static void cmd_stats(struct thread *t, struct conn *conn)
{
	conn->state = CONN_STATE_OUT_STATS;
	conn->unio = sizeof(struct stats_res);


	struct timespec ts;
	int ret __attribute__((unused)) = clock_gettime(CLOCK_BOOTTIME, &ts);
	assert(ret == 0);
	uint64_t nanoseconds = (uint64_t)ts.tv_nsec - (uint64_t)t->stats_from.tv_nsec +
		((uint64_t)ts.tv_sec - (uint64_t)t->stats_from.tv_sec) * 1000000000ULL;

	struct stats *s = &t->stats;
	struct stats_res *res = &conn->stats_res;
	res->nanoseconds = htole64(nanoseconds);
	res->stats.connects = htole64(s->connects);
	res->stats.disconnects = htole64(s->disconnects);
	res->stats.hits = htole64(s->hits);
	res->stats.misses = htole64(s->misses);
	res->stats.dels = htole64(s->dels);

	state_out_stats(t, conn);
}

static void cmd_run(struct thread *t, struct conn *conn)
{
	enum cache_cmd cmd = *(conn->key - 1);
	switch (cmd) {
	case CACHE_CMD_GET_OR_SET:
		debug_printf("CACHE_CMD_GET_OR_SET: key_n: %u\n", conn->key[0]);
		cmd_get(t, conn);
		break;

	case CACHE_CMD_DEL:
		debug_printf("CACHE_CMD_DEL: key_n: %u\n", conn->key[0]);
		cmd_del(t, conn);
		break;

	case CACHE_CMD_STATS:
		debug_printf("CACHE_CMD_STATS:\n");
		cmd_stats(t, conn);
		break;

	default:
		debug_printf("command not found: %d\n", cmd);
		change_to_free(t, conn);
	}
}

static bool cmd_full_readed(struct conn *conn)
{
	uint64_t readed = CMD_SIZE_MAX - conn->unio;
	return readed == CMD_SIZE_MIN + (uint64_t)conn->key[0];
}

static void state_in_cmd(struct thread *t, struct conn *conn)
{
	debug_printf("CONN_STATE_IN_CMD: ..........................\n");

	uint64_t readed = CMD_SIZE_MAX - conn->unio;
	if (conn_read(t, conn, conn->key - 1 + readed) && cmd_full_readed(conn))
		cmd_run(t, conn);
}

static void conn_unlock_key_for_failure(struct thread *t, struct conn *conn)
{
	cancel_clock(conn);
	if (list_empty(&conn->interest)) {
		hash_del(&t->memory, conn->key);
		return;
	}

	struct conn *first;
	first = list_first_entry(&conn->interest, struct conn, interest);
	list_del(&conn->interest);
	first->hash_node = conn->hash_node;
	hlist_node_fix(&first->hash_node);
	__call_clock(t, first);
	change_to_get_out_miss(t, first);
}

static bool conn_borrowed_kv(struct conn *conn)
{
	return conn->state == CONN_STATE_GET_OUT_HIT ||
	       conn->state == CONN_STATE_SET_IN_VALUE;
}

static bool conn_with_key_locked(struct conn *conn)
{
	return conn->state > CONN_STATE_FREE;
}

static void change_to_free(struct thread *t, struct conn *conn)
{
	debug_printf("free conn:\n");

	if (conn_borrowed_kv(conn))
		conn_return_kv(t, conn);

	if (conn_with_key_locked(conn))
		conn_unlock_key_for_failure(t, conn);
	else if (conn->state == CONN_STATE_GET_BLOCKED)
		list_del(&conn->interest);

	conn->state = CONN_STATE_FREE;
	hlist_add(&t->conn_free_list, &conn->free_node);
}

static void conn_unlock_key_for_success(struct thread *t, struct conn *conn)
{
	cancel_clock(conn);
	kv_enable(&t->memory, conn);
	conn_return_kv(t, conn);

	struct conn *curr;
	list_for_each_entry(curr, &conn->interest, interest) {
		conn_borrow_kv(curr, conn->kv);
		// Note: skip touch kv is ok
		change_to_get_out_hit(t, curr);
	}
}

static void state_set_in_value(struct thread *t, struct conn *conn)
{
	debug_printf("CONN_STATE_SET_IN_VALUE:\n");

	uint64_t readed = conn->kv->val_size + CMD_SIZE_MAX - conn->unio;
	struct iovec iov[PAGE_CACHE_SIZE + 2];
	int n = kv_val_to_iovec(conn->kv, readed, iov);

	unsigned char cmd;
	iov[n].iov_base = &cmd;
	iov[n].iov_len = 1;
	iov[n + 1].iov_base = conn->key;
	iov[n + 1].iov_len = 1 + CONFIG_KEY_SIZE_MAX;

	if (conn_read_msg(t, conn, iov, n + 2) && conn->unio <= CMD_SIZE_MAX) {
		conn_unlock_key_for_success(t, conn);

		conn->state = CONN_STATE_IN_CMD;
		*(enum cache_cmd *)(conn->key - 1) = cmd;
		if (cmd_full_readed(conn))
			cmd_run(t, conn);
	}
}

static void state_set_in_value_size(struct thread *t, struct conn *conn)
{
	debug_printf("CONN_STATE_SET_IN_VALUE_SIZE:\n");

	struct iovec iov[2];
	uint64_t readed = SET_REQ_SIZE + SET_EXTRA_BUFFER - conn->unio;
	iov[0].iov_base = conn->buffer + readed;
	iov[0].iov_len = SET_REQ_SIZE - readed;

	unsigned char buffer[SET_EXTRA_BUFFER];
	iov[1].iov_base = buffer;
	iov[1].iov_len = SET_EXTRA_BUFFER;

	if (!conn_read_msg(t, conn, iov, 2) || conn->unio > SET_EXTRA_BUFFER)
		return;

	uint64_t val_size = le64toh(conn->size);
	struct kv *kv = kv_malloc(&t->memory, conn->key, val_size);
	if (kv == NULL) {
		change_to_free(t, conn);
		return;
	}

	conn_borrow_kv(conn, kv);

	uint64_t buffer_n = SET_EXTRA_BUFFER - conn->unio;
	uint64_t n = kv_val_copy(kv, buffer, buffer_n);
	if (n < val_size) {
		assert(n == buffer_n);
		conn->state = CONN_STATE_SET_IN_VALUE;
		conn->unio = val_size + CMD_SIZE_MAX - n;
		if (buffer_n == SET_EXTRA_BUFFER) {
			state_set_in_value(t, conn);
		}
		return;
	}

	assert(n == val_size);
	conn_unlock_key_for_success(t, conn);

	conn->state = CONN_STATE_IN_CMD;
	conn->unio = CMD_SIZE_MAX - (buffer_n - n);
	memcpy(conn->key - 1, buffer + n, buffer_n - n);
	if (cmd_full_readed(conn))
		cmd_run(t, conn);
	else if (buffer_n == SET_EXTRA_BUFFER)
		state_in_cmd(t, conn);
}

static void process_conn(struct thread *t, struct conn *conn)
{
	switch (conn->state) {
	case CONN_STATE_IN_CMD:
		state_in_cmd(t, conn);
		break;
	case CONN_STATE_OUT_SUCCESS:
		state_out_success(t, conn);
		break;
	case CONN_STATE_GET_OUT_HIT:
		state_get_out_hit(t, conn);
		break;
	case CONN_STATE_OUT_STATS:
		state_out_stats(t, conn);
		break;

	case CONN_STATE_GET_OUT_MISS:
		state_get_out_miss(t, conn);
		break;
	case CONN_STATE_SET_IN_VALUE_SIZE:
		state_set_in_value_size(t, conn);
		break;
	case CONN_STATE_SET_IN_VALUE:
		state_set_in_value(t, conn);
		break;

	case CONN_STATE_GET_BLOCKED:
	case CONN_STATE_FREE:
		__builtin_unreachable();
	}
}

void thread_dispatch(uint32_t id, int fd)
{
	if (!epoll_add_out(thread_epfd[id], fd, ((uint64_t)fd << 32) | 1))
		close(fd);
}

static void thread_accept(struct thread *t, int epfd, int fd)
{
	stats_connected(&t->stats);
	struct conn *conn = conn_malloc(t, fd);
	if (conn) {
		epoll_mod(epfd, fd, (uint64_t)conn);
	} else {
		stats_disconnected(&t->stats);
		close(fd);
	}
}

static void clock_service(struct thread *t, int timerfd)
{
	uint64_t exp;
	size_t n __attribute__((unused)) = read(timerfd, &exp, sizeof(exp));
	assert(n == sizeof(exp));

	struct conn *curr, *temp;
	hlist_for_each_entry_safe(curr, temp, &t->clock_death, clock)
		change_to_free(t, curr);

	if (!hlist_empty(&t->clock_probation)) {
		t->clock_death = t->clock_probation;
		t->clock_death.first->prev_next = &t->clock_death.first;
		hlist_head_init(&t->clock_probation);
	}
}

/**
 * grab_epoll_events - Grab events from epoll
 */
static void grab_epoll_events(struct thread *t, int epfd)
{
	struct epoll_event *events = t->events;
	int n = epoll_wait(epfd, events, THREAD_EVENTS_SIZE, -1);
	for (int i = 0; i < n; i++) {
		static_assert(__alignof__(struct conn) % 8 == 0);

		if (events[i].data.u64 & 1) {
			/* main thread distribute socket fd to us */
			thread_accept(t, epfd, events[i].data.u64 >> 32);
		} else if (events[i].data.u64 & 2) {
			/* this is a clock service */
			clock_service(t, events[i].data.u64 >> 32);
		} else {
			struct conn *conn = events[i].data.ptr;
			if (events[i].events & ~(EPOLLIN | EPOLLOUT)) {
				debug_printf("events: %u\n", events[i].events);
				change_to_free(t, conn);
			} else if (events[i].events & conn->state) {
				process_conn(t, conn);
			}
		}
	}

	struct conn *curr, *temp;
	hlist_for_each_entry_safe(curr, temp, &t->conn_free_list, free_node) {
		stats_disconnected(&t->stats);

		close(curr->fd);
		fixed_mem_cache_free(&t->conn_cache, curr);
	}
	hlist_head_init(&t->conn_free_list);
}

static void must_create_clock_service(int epfd)
{
	int timerfd = timerfd_create(CLOCK_BOOTTIME, 0);
	must(timerfd >= 0);

	struct itimerspec timer;
	timer.it_value.tv_sec = CONFIG_TCP_TIMEOUT / 1000;
	timer.it_value.tv_nsec = (CONFIG_TCP_TIMEOUT % 1000) * 1000000;
	timer.it_interval = timer.it_value;
	must(timerfd_settime(timerfd, 0, &timer, NULL) == 0);
	must(epoll_add_in(epfd, timerfd, ((uint64_t)timerfd << 32) | 2));
}

static struct thread *must_thread_get(int i)
{
	uint64_t size = thread_memory_size();
	struct thread *t = (void *)((char *)global_memory + i * size);
	assert(IS_ALIGNED((uint64_t)t, SLAB_SIZE_MAX));
	for (uint64_t i = 0; i < size; i += global_memory_page_size)
		*((char *)t + i) = 1;

	stats_init(&t->stats);
	hlist_head_init(&t->conn_free_list);
	hlist_head_init(&t->clock_probation);
	hlist_head_init(&t->clock_death);
	fixed_mem_cache_init(&t->conn_cache, t->__conns, sizeof(struct conn),
							THREAD_MAX_CONN);

	uint64_t pages = (size - THREAD_SIZE) >> PAGE_SHIFT;
	must(memory_init(&t->memory, (char *)t + THREAD_SIZE, pages));
	must(clock_gettime(CLOCK_BOOTTIME, &t->stats_from) == 0);
	must_create_clock_service(thread_epfd[i]);
	return t;
}

static void *must_loop(void *ptr)
{
	uint32_t i = (uint64_t)ptr;
	struct thread *t = must_thread_get(i);
	while (true) {
		debug_printf("----------loop: %d----------\n", thread_epfd[i]);
		grab_epoll_events(t, thread_epfd[i]);
	}
	__builtin_unreachable();
}

static bool init_global_memory(uint64_t size, int extra_flags)
{
	int prot = PROT_READ | PROT_WRITE;
	int flags = MAP_ANONYMOUS | MAP_PRIVATE;
	global_memory = mmap(NULL, size, prot, flags | extra_flags, -1, 0);
	return global_memory != MAP_FAILED;
}

static void must_init_global_memory()
{
	global_memory_page_size = sysconf(_SC_PAGESIZE);
	uint64_t thread_size = thread_memory_size();
	must(thread_size > THREAD_SIZE);

	/* Note: make sure huge page is slab size aligned */
	static_assert(SLAB_SIZE_MAX <= (2 << 20));

	uint64_t size = thread_size * CONFIG_THREAD_NR;
	if (IS_ALIGNED(thread_size, 1 << 30) &&
	    init_global_memory(size, MAP_HUGETLB | MAP_HUGE_1GB)) {
		global_memory_page_size = 1 << 30;
		return;
	}

	if (IS_ALIGNED(thread_size, 2 << 20) &&
	    init_global_memory(size, MAP_HUGETLB | MAP_HUGE_2MB)) {
		global_memory_page_size = 2 << 20;
		return;
	}

	must(init_global_memory(size + SLAB_SIZE_MAX, 0));
	global_memory = (void *)ALIGN((uint64_t)global_memory, SLAB_SIZE_MAX);
	/* Note: no need to munmap() the unused pages, we won't touch these pages */
}

static void must_init_thread_epfd()
{
	for (int i = 0; i < CONFIG_THREAD_NR; i++) {
		thread_epfd[i] = epoll_create1(0);
		must(thread_epfd[i] >= 0);
	}
}

void threads_must_run()
{
#ifdef DEBUG
	kv_cache_idx_generate_print();
#endif
	must_init_global_memory();
	must_init_thread_epfd();

	for (uint64_t i = 0; i < CONFIG_THREAD_NR; i++) {
		pthread_t tid;
		must(pthread_create(&tid, NULL, must_loop, (void *)i) == 0);
	}
}
