// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2025-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#include <unistd.h>
#include <errno.h>
#include "service.h"
#include "socket.h"
#include "epoll.h"
#include "tls.h"
#include "service_proto.h"

enum server_conn_state {
	SERVER_CONN_STATE_IN_CMD		= (0 << 3) + EPOLLIN,
	SERVER_CONN_STATE_CONFIG_OUT		= (1 << 3) + EPOLLOUT,
#ifdef CONFIG_KERNEL_TLS
	SERVER_CONN_STATE_TLS_REINIT_OUT	= (2 << 3) + EPOLLOUT,
	SERVER_CONN_STATE_TLS_DIVIDER		= (3 << 3) + 0,
	SERVER_CONN_STATE_TLS_HANDSHAKE_IN	= (4 << 3) + EPOLLIN,
	SERVER_CONN_STATE_TLS_HANDSHAKE_OUT	= (5 << 3) + EPOLLOUT,
#endif
} __attribute__((__packed__));

#define SERVER_CONN_BUFFER_SIZE sizeof(struct connect_req)
static_assert(SERVER_CONN_BUFFER_SIZE <= UINT8_MAX);

struct server_conn {
	int fd;
	enum server_conn_state state;
	uint8_t unio;
	union {
		struct connect_req connect_req;
		struct tls_reinit_res tls_reinit_res;
		unsigned char buffer[SERVER_CONN_BUFFER_SIZE];
	#ifdef CONFIG_KERNEL_TLS
		struct tls_session session;
	#endif
	};
};

static void server_conn_free(struct server_conn *conn)
{
#ifdef CONFIG_KERNEL_TLS
	if (conn->state > SERVER_CONN_STATE_TLS_DIVIDER)
		tls_deinit(&conn->session);
#endif
	close(conn->fd);
	free(conn);
}

/**
 * conn_check_read - Update @conn after a read
 * @n: the return value from read()
 * 
 * @return: true on something is read, false otherwise
 */
static bool conn_check_read(struct server_conn *conn, ssize_t n)
{
	if (n > 0) {
		assert(conn->unio >= (size_t)n);
		conn->unio -= n;
		return true;
	}

	if (n == 0 || errno != EWOULDBLOCK)
		server_conn_free(conn);

	return false;
}

/**
 * conn_check_write - Update @conn after a write
 * @n: the return value from write()
 * 
 * @return: true on something is written, false otherwise
 */
static bool conn_check_write(struct server_conn *conn, ssize_t n)
{
	if (n > 0) {
		assert(conn->unio >= (size_t)n);
		conn->unio -= n;
		return true;
	}

	assert(n == -1);
	if (errno != EWOULDBLOCK)
		server_conn_free(conn);

	return false;
}

/**
 * conn_write - Write from @buffer to @conn
 * 
 * @return: true on something is written, false on nothing is written
 */
static bool conn_write(struct server_conn *conn, const unsigned char *buffer)
{
	assert(conn->unio > 0);
	ssize_t n = send(conn->fd, buffer, conn->unio, MSG_NOSIGNAL);
	return conn_check_write(conn, n);
}

/**
 * conn_full_write - Write from @buffer to @conn
 * 
 * @return: true on full write, false on short write
 */
static bool conn_full_write(struct server_conn *conn, const unsigned char *buffer)
{
	return conn_write(conn, buffer) && conn->unio == 0;
}

static void change_to_in_cmd(struct server_conn *conn)
{
	conn->state = SERVER_CONN_STATE_IN_CMD;
	conn->unio = SERVER_CONN_BUFFER_SIZE;
}

static void state_config_out(struct server_conn *conn)
{
	static struct config_res config;
	config.version = htole64(CONFIG_VERSION);
	config.mem_limit = htole64(CONFIG_MEM_LIMIT);
	config.thread_nr = htole32(CONFIG_THREAD_NR);
	config.tcp_timeout = htole32(CONFIG_TCP_TIMEOUT);
	config.max_conn = htole32(CONFIG_MAX_CONN);
	config.raft = false;
	config.joined_cluster = false;
	config.admin = false;
	config.warmed_up = false;

	if (conn_full_write(conn, (unsigned char *)&config))
		change_to_in_cmd(conn);
}

static void change_to_config_out(struct server_conn *conn)
{
	conn->state = SERVER_CONN_STATE_CONFIG_OUT;
	conn->unio = sizeof(struct config_res);
	state_config_out(conn);
}

#ifdef CONFIG_KERNEL_TLS
/**
 * conn_write_byte - Write @b to @conn
 * 
 * @return: true on @b is written, false on nothing is written
 */
static bool conn_write_byte(struct server_conn *conn, unsigned char b)
{
	ssize_t n = send(conn->fd, &b, 1, MSG_NOSIGNAL);
	if (n > 0)
		return true;

	assert(n == -1);
	if (errno != EWOULDBLOCK)
		server_conn_free(conn);

	return false;
}

static void state_tls_reinit_out(struct server_conn *conn)
{
	if (conn_write_byte(conn, conn->tls_reinit_res.error))
		change_to_in_cmd(conn);
}

static void change_to_tls_reinit_out(struct server_conn *conn)
{
	conn->state = SERVER_CONN_STATE_TLS_REINIT_OUT;
	conn->tls_reinit_res.error = !tls_global_reinit();
	state_tls_reinit_out(conn);
}
#endif

static void state_in_cmd(struct server_conn *conn, int epfd)
{
	assert(conn->unio > 0);
	uint64_t readed = SERVER_CONN_BUFFER_SIZE - conn->unio;
	ssize_t n = read(conn->fd, conn->buffer + readed, conn->unio);
	if (!conn_check_read(conn, n))
		return;

	readed = SERVER_CONN_BUFFER_SIZE - conn->unio;
	enum service_cmd cmd = conn->buffer[0];
	switch (cmd) {
	case RAFT_CMD_CONNECT:
		if (readed == sizeof(struct connect_req)) {
			uint32_t thread_id = le32toh(conn->connect_req.thread_id);
			if (thread_id >= CONFIG_THREAD_NR) {
				server_conn_free(conn);
				return;
			}

			epoll_del(epfd, conn->fd);
			thread_dispatch(thread_id, conn->fd);
			free(conn);
		}
		break;
	case RAFT_CMD_CONFIG:
		assert(readed == 1);
		change_to_config_out(conn);
		break;
#ifdef CONFIG_KERNEL_TLS
	case RAFT_CMD_TLS_REINIT:
		assert(readed == 1);
		change_to_tls_reinit_out(conn);
		break;
#endif
	default:
		assert(0 == 1);
		server_conn_free(conn);
	}
}

#ifdef CONFIG_KERNEL_TLS
struct server_conn *server_conn_malloc(int fd, struct in6_addr peer)
{
	struct server_conn *conn = malloc(sizeof(struct server_conn));
	if (conn) {
		if (!tls_init_server(&conn->session, fd, peer)) {
			free(conn);
			return NULL;
		}

		conn->fd = fd;
		conn->state = SERVER_CONN_STATE_TLS_HANDSHAKE_IN;
	}
	return conn;
}

static void state_tls_handshake(struct server_conn *conn, int epfd)
{
	int ret = tls_handshake(&conn->session);
	if (ret == GNUTLS_E_SUCCESS) {
		tls_deinit(&conn->session);
		change_to_in_cmd(conn);
		state_in_cmd(conn, epfd);
	} else if (ret != GNUTLS_E_AGAIN) {
		server_conn_free(conn);
	} else if (tls_record_require_write(&conn->session)) {
		conn->state = SERVER_CONN_STATE_TLS_HANDSHAKE_OUT;
	} else {
		conn->state = SERVER_CONN_STATE_TLS_HANDSHAKE_IN;
	}
}
#else
struct server_conn *server_conn_malloc(int fd, struct in6_addr)
{
	struct server_conn *conn = malloc(sizeof(struct server_conn));
	if (conn) {
		conn->fd = fd;
		conn->state = SERVER_CONN_STATE_IN_CMD;
		conn->unio = SERVER_CONN_BUFFER_SIZE;
	}
	return conn;
}
#endif

static void process_conn(struct server_conn *conn, int epfd)
{
	switch (conn->state) {
	case SERVER_CONN_STATE_IN_CMD:
		state_in_cmd(conn, epfd);
		break;
	case SERVER_CONN_STATE_CONFIG_OUT:
		state_config_out(conn);
		break;
#ifdef CONFIG_KERNEL_TLS
	case SERVER_CONN_STATE_TLS_REINIT_OUT:
		state_tls_reinit_out(conn);
		break;
	case SERVER_CONN_STATE_TLS_HANDSHAKE_IN:
	case SERVER_CONN_STATE_TLS_HANDSHAKE_OUT:
		state_tls_handshake(conn, epfd);
		break;
	case SERVER_CONN_STATE_TLS_DIVIDER:
		__builtin_unreachable();
#endif
	}
}

/**
 * _accept - Accept new connections from @sockfd and add to @epfd
 * 
 * @return: true on success, false on failure
 */
static bool _accept(int sockfd, int epfd)
{
	while (true) {
		struct in6_addr peer;
		int fd = accept2(sockfd, &peer);
		if (fd == -1)
			return errno == EWOULDBLOCK;

		struct server_conn *conn = server_conn_malloc(fd, peer);
		if (conn == NULL)
			close(fd);
		else if (!epoll_add(epfd, fd, (uint64_t)conn))
			server_conn_free(conn);
	}
}

#define MAX_EPOLL_EVENTS 64

void must_service_run(uint16_t port)
{
	int epfd = epoll_create1(0);
	must(epfd != -1);

	int fd = listen_port(port, epfd, 0);
	must(fd != -1);

	threads_must_run();

	while (true) {
		struct epoll_event events[MAX_EPOLL_EVENTS];
		int n;
		if (fd == -1) {
			sleep(3);
			fd = listen_port(port, epfd, 0);
			/* in case listen failed, don't wait epoll */
			n = epoll_wait(epfd, events, MAX_EPOLL_EVENTS, 0);
		} else {
			n = epoll_wait(epfd, events, MAX_EPOLL_EVENTS, -1);
		}

		for (int i = 0; i < n; i++) {
			if (events[i].data.ptr) {
				struct server_conn *conn = events[i].data.ptr;
				if (events[i].events & ~(EPOLLIN | EPOLLOUT))
					server_conn_free(conn);
				else if (events[i].events & conn->state)
					process_conn(conn, epfd);
			} else if (!_accept(fd, epfd)) {
				close(fd);
				fd = -1;
			}
		}
	}
}
