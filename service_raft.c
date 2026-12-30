// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2025-2026, Shu De Zheng <imchuncai@gmail.com>. All Rights Reserved.

#include <sys/timerfd.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include "service.h"
#include "epoll.h"
#include "tls.h"
#include "cluster.h"
#include "socket.h"
#include "debug.h"

#define TIMER_EVENT_U64		0
#define ACCEPT_EVENT_U64	1
#define ACCEPT_ADMIN_EVENT_U64	2

enum server_state {
	SERVER_STATE_LEADER,
	SERVER_STATE_CANDIDATE,
	SERVER_STATE_FOLLOWER,
} __attribute__((__packed__));

/**
 * server -
 * @timer_ticks: +1 when received timer event
 */
struct server {
	uint64_t id;
	uint64_t term;
	int epfd;
	int timerfd;
	unsigned char timer_ticks;
	enum server_state state;
	union {
		struct {
			uint64_t replicate_entry_round;
			int32_t commit_entry_required_old_votes;
			int32_t commit_entry_required_new_votes;
			bool entry_commited;

			bool replicate_entry;

			bool available;
		} leader;
		struct {
			bool pre_vote;
			int32_t required_old_votes;
			int32_t required_new_votes;
		} candidate;
		struct {
			uint64_t voted_for;
			uint64_t leader;
		} follower;
	};
	struct log *log;
	struct hlist_head authority;
	struct cluster *stale_cluster;
	struct cluster *cluster;
};

static void server_borrow_log(struct server *s, struct log *log)
{
	log_borrow(log);
	s->log = log;
}

static void server_replace_log(struct server *s, struct log *new)
{
	debug_printf("replace log: index: %ld term: %ld type: %d version: %ld\n",
			new->index, new->term, new->type, new->version);

	log_return(s->log);
	server_borrow_log(s, new);
}

static int listen_user(int epfd, uint16_t port)
{
	return listen_port(port, epfd, ACCEPT_EVENT_U64);
}

static int listen_admin(int epfd, uint16_t port)
{
	return listen_port(port + 1, epfd, ACCEPT_ADMIN_EVENT_U64);
}

static bool _accept(struct server *s, int sockfd, bool admin)
{
	while (true) {
		struct in6_addr peer;
		int fd = accept2(sockfd, &peer);
		if (fd == -1)
			return errno == EWOULDBLOCK;

		struct raft_conn *conn = raft_in_conn_malloc(fd, admin, peer);
		if (conn == NULL)
			close(fd);
		else if (!epoll_add(s->epfd, conn->fd, (uint64_t)conn))
			raft_conn_free(conn);
	}
}

static bool leader_log_commited(struct server *s)
{
	struct cluster *cl = s->cluster;
	uint32_t old_commited = 0;
	uint32_t new_commited = 0;
	for (uint32_t i = 0; i < cl->members_n; i++) {
		struct member *m = cl->members + i;
		if (m->match_index >= s->log->index) {
			old_commited += MEMBER_IN_OLD(m->type);
			new_commited += MEMBER_IN_NEW(m->type);
		}
	}

	if (s->log->type != LOG_TYPE_GROW_TRANSFORM) {
		return old_commited >= cl->require_old_votes &&
		       new_commited >= cl->require_new_votes;
	}

	return old_commited + server_warmed_up() >= cl->require_old_votes + 1;
}

static void reset_timer(struct server *s)
{
	s->timer_ticks = 0;
}

static void reset_timer_hard(struct server *s)
{
	/**
	 * RAFT: 9.3 Performance
	 * We recommend using a con-
	 * servative election timeout such as 150–300ms; such time-
	 * outs are unlikely to cause unnecessary leader changes and
	 * will still provide good availability.
	 * 
	 * RAFT: 5.6 Timing and availability
	 * The broadcast time should be an order of mag-
	 * nitude less than the election timeout so that leaders can
	 * reliably send the heartbeat messages required to keep fol-
	 * lowers from starting elections;
	 * 
	 * Note: we don't have to persist log to stable storage, so we
	 * definitely have some room to reduce the election_timeout.
	 */
	int broadcast_time = rand() % (15 * 1000000) + (30 - 15) * 1000000;

	struct itimerspec spec;
	spec.it_value.tv_sec = 0;
	spec.it_value.tv_nsec = broadcast_time;
	spec.it_interval = spec.it_value;
	int ret __attribute__((unused));
	ret = timerfd_settime(s->timerfd, 0, &spec, NULL);
	assert(ret != -1);

	reset_timer(s);
}

static void set_timer(struct server *s)
{
	srand(s->id);
	reset_timer_hard(s);
}

static bool election_timeout(struct server *s)
{
	return s->timer_ticks > 10;
}

static void server_replace_cluster(struct server *s, struct cluster *cl)
{
	debug_printf("cluster replaced:\n");

	assert(s->cluster);
	s->cluster->next_stale = s->stale_cluster;
	s->stale_cluster = s->cluster;
	s->cluster = cl;
}

static void reset_follower(struct server *s)
{
	assert(s->state == SERVER_STATE_FOLLOWER);

	s->follower.voted_for = 0;
	s->follower.leader = 0;
}

static void convert_to_follower(struct server *s)
{
	assert(s->state != SERVER_STATE_FOLLOWER);
	debug_printf("convert to follower:\n");

	s->state = SERVER_STATE_FOLLOWER;
	reset_follower(s);
	reset_timer(s);
	server_replace_cluster(s, NULL);
}

/**
 * RAFT: 5.1 Raft basics
 * Current terms are exchanged
 * whenever servers communicate; if one server’s current
 * term is smaller than the other’s, then it updates its current
 * term to the larger value. If a candidate or leader discovers
 * that its term is out of date, it immediately reverts to fol-
 * lower state.
 */
static void server_increase_term(struct server *s, uint64_t term)
{
	assert(term > s->term);
	s->term = term;

	if (s->state == SERVER_STATE_FOLLOWER)
		reset_follower(s);
	else
		convert_to_follower(s);
}

static void must_server_init(struct server *s)
{
	s->term = 0;

	s->epfd = epoll_create1(0);
	must(s->epfd != -1);

	// Note: the timer will be set after a log is received
	s->timerfd = timerfd_create(CLOCK_BOOTTIME, 0);
	must(s->timerfd != -1);
	must(epoll_add_in(s->epfd, s->timerfd, TIMER_EVENT_U64));

	s->state = SERVER_STATE_FOLLOWER;
	reset_follower(s);

	struct log *log = log_malloc(0);
	must(log);
	memset(log, 0, sizeof(struct log));
	server_borrow_log(s, log);

	hlist_head_init(&s->authority);
	s->stale_cluster = NULL;
	s->cluster = NULL;
}

static bool leader_change_available(struct server *s)
{
	debug_printf("leader change available:\n");

	struct log *log = log_malloc_change_available(s->cluster, s->log);
	if (log) {
		server_replace_log(s, log);
		// Note: cluster is not changed.
		s->leader.replicate_entry = true;
	}
	return log;
}

static bool leader_replace_log(struct server *s, struct log *new)
{
	assert(s->state == SERVER_STATE_LEADER);

	struct cluster *cl = cluster_malloc(new, s->id);
	if (cl) {
		server_replace_log(s, new);
		server_replace_cluster(s, cl);
		s->leader.entry_commited = true;
		s->leader.replicate_entry = true;
	}
	return cl;
}

static void convert_to_leader(struct server *s)
{
	assert(s->state == SERVER_STATE_CANDIDATE);
	debug_printf("convert to leader:\n");
	s->state = SERVER_STATE_LEADER;

	/**
	 * RAFT: 5.4.2 Committing entries from previous terms
	 * To eliminate problems like the one in Figure 8, Raft
	 * never commits log entries from previous terms by count-
	 * ing replicas. Only log entries from the leader’s current
	 * term are committed by counting replicas; once an entry
	 * from the current term has been committed in this way,
	 * then all prior entries are committed indirectly because
	 * of the Log Matching Property.
	 */
	struct log *log = s->log;
	log->index++;
	log->term = s->term;

	const struct machine *leader;
	if (log->type & LOG_TYPE_UNSTABLE_MASK) {
		leader = log_machines_search_new(log, s->id);
	} else {
		leader = log_machines_search_old(log, s->id);
	}
	s->leader.replicate_entry_round = 0;
	s->leader.entry_commited = true;
	s->leader.replicate_entry = true;
	if (leader)
		s->leader.available = machine_available(leader);
	else
		s->leader.available = true;
}

static void win_election(struct server *s)
{
	convert_to_leader(s);
}

static void change_to_in_cmd(struct raft_conn *conn)
{
	raft_conn_set_io(conn, RAFT_CONN_STATE_IN_CMD, RAFT_CONN_BUFFER_SIZE);
	/* Don't call state_in_cmd(), it is very likely that we are blocked on
	read. And we just out something, so the read event can not be triggered
	this round, it will be triggered later. */
}

static void state_vote_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_VOTE_OUT:\n");

	if (raft_conn_full_write_buffer(conn, true, sizeof(struct request_vote_res)))
		change_to_in_cmd(conn);
}

static void change_to_vote_out(
	struct server *s, struct raft_conn *conn, bool grant, bool pre_vote)
{
	if (!pre_vote) {
		debug_printf("term: %lu voted for: %lu\n",
			s->term, grant ? s->follower.voted_for : 0);
	}

	struct request_vote_res *res = &conn->request_vote_res;
	res->term = htole64(s->term);
	res->granted = grant;
	res->pre_vote = pre_vote;

	raft_conn_set_io(conn, RAFT_CONN_STATE_VOTE_OUT, sizeof(*res));
	state_vote_out(conn);
}

/**
 * RAFT: Figure 2: RequestVote RPC: Receiver implementation:
 * 1. Reply false if term < currentTerm (§5.1)
 * 2. If votedFor is null or candidateId, and candidate’s log is at
 * least as up-to-date as receiver’s log, grant vote (§5.2, §5.4)
 */
static bool vote(struct server *s, uint64_t term, uint64_t candidate_id,
			uint64_t log_index, uint64_t log_term)
{
	if (term < s->term)
		return false;

	if (!log_at_least_up_to_date(s->log, log_index, log_term))
		return false;

	if (s->state == SERVER_STATE_CANDIDATE)
		return s->candidate.pre_vote;

	assert(s->state == SERVER_STATE_FOLLOWER);
	if (term > s->term)
		return true;

	return s->follower.voted_for == 0 ||
	       s->follower.voted_for == candidate_id;
}

static void state_vote_in(struct server *s, struct raft_conn *conn)
{
	struct request_vote_req *req = &conn->request_vote_req;
	bool pre_vote = req->pre_vote;
	uint64_t candidate_id = le64toh(req->candidate_id);
	uint64_t term = le64toh(req->term);
	uint64_t log_index = le64toh(req->log_index);
	uint64_t log_term = le64toh(req->log_term);

	/**
	 * RAFT: 6
	 * if a server receives a RequestVote RPC within
	 * the minimum election timeout of hearing from a cur-
	 * rent leader, it does not update its term or grant its vote.
	 */
	if (s->state == SERVER_STATE_LEADER ||
	   (s->state == SERVER_STATE_FOLLOWER && s->follower.leader != 0)) {
		change_to_vote_out(s, conn, false, pre_vote);
		return;
	}

	if (term > s->term)
		server_increase_term(s, term);

	bool grant = vote(s, term + pre_vote, candidate_id, log_index, log_term);
	if (!pre_vote && grant) {
		if (s->state == SERVER_STATE_CANDIDATE)
			convert_to_follower(s);

		assert(s->follower.leader == 0);
		reset_timer(s);
		s->follower.voted_for = candidate_id;
	}
	change_to_vote_out(s, conn, grant, pre_vote);
}

static void change_to_request_vote_in(struct raft_conn *conn)
{
	raft_conn_set_io(conn, RAFT_CONN_STATE_REQUEST_VOTE_IN,
					sizeof(struct request_vote_res));
}

static void state_request_vote_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_REQUEST_VOTE_OUT:\n");

	if (raft_conn_full_write_buffer(conn, false, sizeof(struct request_vote_req)))
		change_to_request_vote_in(conn);
}

static void change_to_request_vote_out(struct server *s, struct raft_conn *conn)
{
	assert(s->state == SERVER_STATE_CANDIDATE);

	struct request_vote_req *req = &conn->request_vote_req;
	req->cmd = RAFT_CMD_REQUEST_VOTE;
	req->pre_vote = s->candidate.pre_vote;
	req->candidate_id = htole64(s->id);
	req->term = htole64(s->term);
	req->log_index = htole64(s->log->index);
	req->log_term = htole64(s->log->term);

	raft_conn_set_io(conn, RAFT_CONN_STATE_REQUEST_VOTE_OUT, sizeof(*req));
	state_request_vote_out(conn);
}

static void state_recv_entry_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_RECV_ENTRY_OUT:\n");

	if (raft_conn_full_write_buffer(conn, true, sizeof(struct append_entry_res)))
		change_to_in_cmd(conn);
}

static void change_to_recv_entry_out(struct server *s, struct raft_conn *conn)
{
	struct append_entry_res *res = &conn->append_entry_res;
	res->term = htole64(s->term);
	res->applied = s->log->type != LOG_TYPE_GROW_TRANSFORM || server_warmed_up();

	raft_conn_set_io(conn, RAFT_CONN_STATE_RECV_ENTRY_OUT, sizeof(*res));
	state_recv_entry_out(conn);
}

static void change_to_recv_log_out(struct server *s, struct raft_conn *conn)
{
	raft_conn_return_log(conn);
	change_to_recv_entry_out(s, conn);
}

/**
 * state_recv_log_in -
 * 
 * Note: server will replace the log even it is identical to the current one
 */
static void state_recv_log_in(struct server *s, struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_RECV_LOG_IN:\n");

	uint64_t machines_size = le64toh(conn->append_log_req.machines_size);
	uint64_t readed = machines_size - conn->unio;
	struct log *log = conn->log;
	if (!raft_conn_full_read(conn, true, (unsigned char *)log->machines + readed))
		return;

	struct append_log_req *req = &conn->append_log_req;
	enum log_type type = req->type;
	uint64_t term = le64toh(req->term);
	uint64_t leader = le64toh(req->leader_id);
	uint64_t follower = le64toh(req->follower_id);
	uint64_t log_index = le64toh(req->log_index);
	uint64_t log_term = le64toh(req->log_term);
	uint64_t version = le64toh(req->version);
	uint64_t next_machine_version = le64toh(req->next_machine_version);
	uint64_t next_machine_id = le64toh(req->next_machine_id);
	uint32_t new_machine_nr = le32toh(req->new_machine_nr);
	uint32_t distinct_machines_n = le32toh(req->distinct_machines_n);

	/**
	 * RAFT: Figure 2: AppendEntries RPC
	 * 1. Reply false if term < currentTerm (§5.1)
	 * 2. Reply false if log doesn’t contain an entry at prevLogIndex
	 *    whose term matches prevLogTerm (§5.3)
	 */
	if (term < s->term) {
		change_to_recv_log_out(s, conn);
		return;
	}

	if (term > s->term)
		server_increase_term(s, term);
	else if (s->state != SERVER_STATE_FOLLOWER)
		convert_to_follower(s);

	assert(s->state == SERVER_STATE_FOLLOWER);
	s->id = follower;
	s->follower.leader = leader;
	if (s->log->index == 0)
		set_timer(s);
	else
		reset_timer(s);

	log->index = log_index;
	log->term = log_term;
	log->version = version;
	log->next_machine_version = next_machine_version;
	log->next_machine_id = next_machine_id;
	log->type = type;
	log->old_n = machines_size / MACHINE_SIZE - new_machine_nr;
	log->new_n = new_machine_nr;
	log->distinct_machines_n = distinct_machines_n;

	server_replace_log(s, log);

	change_to_recv_log_out(s, conn);
}

static void change_to_recv_log_in(struct server *s, struct raft_conn *conn)
{
	uint64_t machines_size = le64toh(conn->append_log_req.machines_size);
	struct log *log = log_malloc(machines_size);
	if (log) {
		raft_conn_borrow_log(
			conn, log, RAFT_CONN_STATE_RECV_LOG_IN, machines_size);
		state_recv_log_in(s, conn);
	} else {
		raft_conn_free(conn);
	}
}

static bool state_authority_in(struct server *s, struct raft_conn *conn) {
	uint64_t k = 0;
	unsigned char buffer[1024];
	while (true) {
		ssize_t n = read(conn->fd, buffer, 1024);
		if (n == -1) {
			if (errno == EWOULDBLOCK) {
				break;
			} else {
				raft_conn_free(conn);
				return false;
			}
		} else {
			for (int i = 0; i < n; i++)
				k += buffer[i];

			if (n < 1024)
				break;
		}
	}
	debug_printf("RAFT_CONN_STATE_AUTHORITY_IN: %lu\n", k);

	// Note: don't check (conn->authority_pending_nr > 0), make it faster
	conn->authority_pending_nr += k;
	s->leader.replicate_entry = true;
	return true;
}

static void change_to_authority_pending(struct raft_conn *conn)
{
	conn->state = RAFT_CONN_STATE_AUTHORITY_PENDING;
}

static void state_authority_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_AUTHORITY_OUT:\n");

	if (raft_conn_full_write_buffer(conn, true, sizeof(struct authority_approval)))
		change_to_authority_pending(conn);
}

static void change_to_authority_out(struct server *s, struct raft_conn *conn)
{
	struct authority_approval *res = &conn->authority_approval;
	res->version = htole64(s->log->version);
	res->count = htole64(conn->authority_succeed_nr);
	conn->authority_succeed_nr = 0;
	raft_conn_set_io(conn, RAFT_CONN_STATE_AUTHORITY_OUT, sizeof(*res));
	state_authority_out(conn);
}

static void conn_authority_approved(struct server *s, struct raft_conn *conn)
{
	conn->authority_succeed_nr += conn->authority_processing_nr;
	conn->authority_processing_nr = 0;

	/**
	 * Note: we don't have to worry about the new authority_succeed_nr can't
	 * be sent when (conn->state == RAFT_CONN_STATE_AUTHORITY_OUT), because
	 * we have heartbeat to keep things moving on.
	 */
	if (conn->authority_succeed_nr > 0 && conn->state == RAFT_CONN_STATE_AUTHORITY_PENDING)
		change_to_authority_out(s, conn);
}

static void server_authority_approved(struct server *s)
{
	struct raft_conn *curr, *temp;
	hlist_for_each_entry_safe(curr, temp, &s->authority, authority)
		conn_authority_approved(s, curr);
}

static void server_authority_process(struct server *s)
{
	struct raft_conn *curr;
	hlist_for_each_entry(curr, &s->authority, authority) {
		curr->authority_processing_nr += curr->authority_pending_nr;
		curr->authority_pending_nr = 0;
	}
}

static bool member_commited_entry(struct server *s, struct member *m)
{
	if (m->match_index == m->next_index - 1)
		return true;

	m->match_index = m->next_index - 1;
	struct log *log = s->log;
	if (m->match_index != log->index || !leader_log_commited(s))
		return true;

	struct log *new = NULL;
	switch (log->type) {
	case LOG_TYPE_OLD:
		/**
		 * RAFT: 6
		 * The second issue is that the cluster leader may not be
		 * part of the new configuration. In this case, the leader steps
		 * down (returns to follower state) once it has committed the
		 * Cnew log entry.
		 */
		if (log->old_n == s->cluster->members_n) {
			debug_printf("EXIT.................................\n");
			exit(EXIT_SUCCESS);
		}
		return true;

	case LOG_TYPE_GROW_TRANSFORM:
		new = log_malloc_grow_complete(log);
		break;

	default:
		assert(log->type & LOG_TYPE_UNSTABLE_MASK);

	#ifdef TEST_ELECTION_WITH_UNSTABLE_LOG
		if (s->term == 1)
			exit(EXIT_SUCCESS);
	#endif

	#ifdef TEST_ELECTION_WITH_UNSTABLE_GROW_LOG
		if ((log->type == LOG_TYPE_GROW_COMPLETE ||
		     log->type == LOG_TYPE_GROW_CHANGE_AVAILABLE) &&
		     s->term == 1) {
			exit(EXIT_SUCCESS);
		}
	#endif

		new = log_malloc_stable(log);
		break;
	}

	if (new) {
		if ((log->type & LOG_TYPE_JOINT_MASK) == 0) {
			server_replace_log(s, new);
			return true;
		}
		if (leader_replace_log(s, new))
			return true;

		free(new);
	}
	return false;
}

static void change_to_append_log_in(struct raft_conn *conn)
{
	raft_conn_return_log(conn);
	raft_conn_set_io(conn, RAFT_CONN_STATE_APPEND_LOG_IN,
					sizeof(struct append_entry_res));
}

static void state_append_log_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_APPEND_LOG_OUT:\n");

	struct append_log_req *req = &conn->append_log_req;
	uint64_t machines_size = le64toh(req->machines_size);
	struct iovec iov[2];
	int iov_len;
	if (conn->unio <= machines_size) {
		iov_len = 1;
		uint64_t written = machines_size - conn->unio;
		iov[0].iov_base = (unsigned char *)conn->log->machines + written;
		iov[0].iov_len = conn->unio;
	} else {
		iov_len = 2;
		uint64_t written = sizeof(*req) + machines_size - conn->unio;
		iov[0].iov_base = conn->buffer + written;
		iov[0].iov_len = conn->unio - machines_size;
		iov[1].iov_base = conn->log->machines;
		iov[1].iov_len = machines_size;
	}
	if (raft_conn_full_write_msg(conn, false, iov, iov_len))
		change_to_append_log_in(conn);
}

static void change_to_append_log_out(struct server *s, struct member *member)
{
	struct raft_conn *conn = &member->conn;
	struct log *log = s->log;
	uint64_t machines_size = MACHINE_SIZE * (uint64_t)(log->old_n + log->new_n);

	struct append_log_req *req = &conn->append_log_req;
	req->cmd = RAFT_CMD_APPEND_LOG;
	req->type = log->type;
	req->machines_size = htole64(machines_size);
	req->term = htole64(s->term);
	req->leader_id = htole64(s->id);
	req->follower_id = htole64(member->id);
	req->log_index = htole64(log->index);
	req->log_term = htole64(log->term);
	req->version = htole64(log->version);
	req->next_machine_version = htole64(log->next_machine_version);
	req->next_machine_id = htole64(log->next_machine_id);
	req->new_machine_nr = htole32(log->new_n);
	req->distinct_machines_n = htole32(log->distinct_machines_n);

	uint64_t size = sizeof(*req) + machines_size;
	raft_conn_borrow_log(conn, log, RAFT_CONN_STATE_APPEND_LOG_OUT, size);
	member->next_index = log->index;
	state_append_log_out(conn);
}

static void state_recv_heartbeat_in(struct server *s, struct raft_conn *conn)
{
	/**
	 * RAFT: Figure 2: AppendEntries RPC
	 * 1. Reply false if term < currentTerm (§5.1)
	 * 2. Reply false if log doesn’t contain an entry at prevLogIndex
	 *    whose term matches prevLogTerm (§5.3)
	 * 
	 * Note: we don't have to check prevLogIndex, because leader always
	 * apply the log first before sending heartbeat.
	 */
	struct heartbeat_req *req = &conn->heartbeat_req;
	uint64_t term = le64toh(req->term);
	assert(term <= s->term);
	if (term == s->term) {
		assert(s->state == SERVER_STATE_FOLLOWER);
		reset_timer(s);
	}
	change_to_recv_entry_out(s, conn);
}

static void change_to_heartbeat_in(struct raft_conn *conn)
{
	raft_conn_set_io(conn, RAFT_CONN_STATE_HEARTBEAT_IN,
					sizeof(struct append_entry_res));
}

static void state_heartbeat_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_HEARTBEAT_OUT:\n");

	if (raft_conn_full_write_buffer(conn, false, sizeof(struct heartbeat_req)))
		change_to_heartbeat_in(conn);
}

static void change_to_heartbeat_out(struct server *s, struct raft_conn *conn)
{
	struct heartbeat_req *req = &conn->heartbeat_req;
	req->cmd = RAFT_CMD_HEARTBEAT;
	req->term = htole64(s->term);

	raft_conn_set_io(conn, RAFT_CONN_STATE_HEARTBEAT_OUT, sizeof(*req));
	state_heartbeat_out(conn);
}

static void change_to_append_entry_out(struct server *s, struct member *member)
{
	assert(s->state == SERVER_STATE_LEADER);
	if (member->append_entry_round <= s->leader.replicate_entry_round) {
		member->append_entry_round = s->leader.replicate_entry_round;
		if (member->next_index <= s->log->index)
			change_to_append_log_out(s, member);
		else
			change_to_heartbeat_out(s, &member->conn);
	}
}

static void state_request_vote_in(struct server *s, struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_REQUEST_VOTE_IN:\n");

	if (!raft_conn_full_read_to_buffer(conn, false, sizeof(struct request_vote_res)))
		return;

	struct request_vote_res *res = &conn->request_vote_res;
	uint64_t term = le64toh(res->term);
	bool vote_granted = res->granted;
	bool pre_vote = res->pre_vote;

	if (term > s->term) {
		server_increase_term(s, term);
		return;
	}

	struct member *m = container_of(conn, struct member, conn);
	if (s->state == SERVER_STATE_LEADER) {
		change_to_append_entry_out(s, m);
		return;
	}

	assert(s->state == SERVER_STATE_CANDIDATE);
	if (s->candidate.pre_vote != pre_vote) {
		assert(pre_vote);
		change_to_request_vote_out(s, conn);
		return;
	}

	conn->state = RAFT_CONN_STATE_READY_FOR_USE;
	if (!vote_granted)
		return;

	s->candidate.required_old_votes -= MEMBER_IN_OLD(m->type);
	s->candidate.required_new_votes -= MEMBER_IN_NEW(m->type);

	debug_printf("pre-vote: %d, vote granted, still require: %d, %d\n",
		s->candidate.pre_vote, s->candidate.required_old_votes,
		s->candidate.required_new_votes);

	if (s->candidate.required_old_votes <= 0 &&
	    s->candidate.required_new_votes <= 0) {
		if (pre_vote) {
			s->term++;
			s->candidate.pre_vote = false;
			for (uint32_t i = 0; i < s->cluster->members_n; i++) {
				struct raft_conn *conn;
				conn = &s->cluster->members[i].conn;
				if (conn->state == RAFT_CONN_STATE_READY_FOR_USE)
					change_to_request_vote_out(s, conn);
			}
		} else {
			win_election(s);
		}
	}
}

static void state_append_entry_in(struct server *s, struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_APPEND_ENTRY_IN:\n");

	if (!raft_conn_full_read_to_buffer(conn, false, sizeof(struct append_entry_res)))
		return;

	enum raft_conn_state state = conn->state;
	struct append_entry_res *res = &conn->append_entry_res;
	uint64_t term = le64toh(res->term);
	bool applied = res->applied;

	if (term > s->term) {
		server_increase_term(s, term);
		return;
	}

	// Note: once leader steps down, we will stop process outgoing
	// connections in this epoll round.
	assert(term == s->term && s->state == SERVER_STATE_LEADER);
	conn->state = RAFT_CONN_STATE_READY_FOR_USE;

	struct member *m = container_of(conn, struct member, conn);
	m->append_entry_round++;
	m->responded_heartbeat = true;
	if (state == RAFT_CONN_STATE_APPEND_LOG_IN) {
		/* Note: prevent send log again on not applied */
		m->next_index++;
	}

	if (applied && !member_commited_entry(s, m)) {
		convert_to_follower(s);
	} else if (m->append_entry_round > s->leader.replicate_entry_round) {
		s->leader.commit_entry_required_old_votes -= MEMBER_IN_OLD(m->type);
		s->leader.commit_entry_required_new_votes -= MEMBER_IN_NEW(m->type);
	} else {
		change_to_append_entry_out(s, m);
	}
}

static void state_change_cluster_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_CHANGE_CLUSTER_OUT:\n");

	if (raft_conn_write_byte(conn, true, 0))
		change_to_in_cmd(conn);
}

static void change_to_change_cluster_out(struct raft_conn *conn)
{
	raft_conn_return_log(conn);

	conn->state = RAFT_CONN_STATE_CHANGE_CLUSTER_OUT;
	state_change_cluster_out(conn);
}

static void change_to_init_cluster_out(struct raft_conn *conn)
{
	change_to_change_cluster_out(conn);
}

static void state_init_cluster_in(struct server *s, struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_INIT_CLUSTER_IN:\n");

	struct log *log = conn->log;
	uint64_t machines_size = le64toh(conn->change_cluster_req.machines_size);
	uint64_t readed = machines_size - conn->unio;
	if (!raft_conn_full_read(conn, true, (unsigned char *)log->machines + readed))
		return;

	if (s->log->index == 0) {
		uint64_t id = log_complete_init(log);
		if (id > 0) {
			assert(s->cluster == NULL);
			s->cluster = cluster_malloc(log, id);
			must(s->cluster);

			s->id = id;
			s->term = 1;
			assert(s->term == log->term);
			set_timer(s);

			s->state = SERVER_STATE_LEADER;
			s->leader.replicate_entry_round = 0;
			s->leader.entry_commited = true;
			s->leader.replicate_entry = true;
			s->leader.available = true;

			server_replace_log(s, log);
		}
	}
	change_to_init_cluster_out(conn);
}

static void change_to_init_cluster_in(struct server *s, struct raft_conn *conn)
{
	struct change_cluster_req *req = &conn->change_cluster_req;
	uint64_t machines_size = le64toh(req->machines_size);
	if (machines_size_valid(machines_size)) {
		struct log *log = log_malloc_init(machines_size);
		if (log) {
			uint64_t preread = RAFT_CONN_BUFFER_SIZE - sizeof(*req);
			unsigned char *machines = conn->buffer + sizeof(*req);
			memcpy(log->machines, machines, preread);
			uint64_t size = machines_size - preread;
			raft_conn_borrow_log(conn, log,
					RAFT_CONN_STATE_INIT_CLUSTER_IN, size);
			state_init_cluster_in(s, conn);
			return;
		}
	}
	raft_conn_free(conn);
}

static void state_change_cluster_in(struct server *s, struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_CHANGE_CLUSTER_IN:\n");

	struct log *log = conn->log;
	uint64_t machines_size = le64toh(conn->change_cluster_req.machines_size);
	uint64_t readed = machines_size - conn->unio;
	unsigned char *machines = (unsigned char *)(log->machines + log->old_n);
	if (!raft_conn_full_read(conn, true, machines + readed))
		return;

	if (s->state == SERVER_STATE_LEADER &&
	    s->log->type == LOG_TYPE_OLD &&
	    s->log->old_n == log->old_n &&
	    log_complete_change(log, s->log)) {
		leader_replace_log(s, log);

	#ifdef TEST_VOTE_WITH_CHANGE_LOG
		convert_to_follower(s);
	#endif
	}
	change_to_change_cluster_out(conn);
}

static void change_to_change_cluster_in(struct server *s, struct raft_conn *conn)
{
	struct change_cluster_req *req = &conn->change_cluster_req;
	uint64_t machines_size = le64toh(req->machines_size);
	if (machines_size_valid(machines_size)) {
		uint32_t n = machines_size / MACHINE_SIZE;
		struct log *log = log_malloc_unstable(s->log->old_n, n);
		if (log) {
			uint64_t preread = RAFT_CONN_BUFFER_SIZE - sizeof(*req);
			unsigned char *machines = conn->buffer + sizeof(*req);
			memcpy(log->machines + log->old_n, machines, preread);
			uint64_t size = machines_size - preread;
			raft_conn_borrow_log(conn, log,
				RAFT_CONN_STATE_CHANGE_CLUSTER_IN, size);
			state_change_cluster_in(s, conn);
			return;
		}
	}
	raft_conn_free(conn);
}

static void state_leader_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_LEADER_OUT:\n");

	if (raft_conn_full_write_buffer(conn, true, sizeof(struct leader_res)))
		change_to_in_cmd(conn);
}

static void change_to_leader_out(struct server *s, struct raft_conn *conn)
{
	uint64_t leader = 0;
	switch (s->state) {
	case SERVER_STATE_LEADER:
		leader = s->id;
		break;
	case SERVER_STATE_FOLLOWER:
		leader = s->follower.leader;
		break;
	case SERVER_STATE_CANDIDATE:
	}

	struct leader_res *res = &conn->leader_res;
	res->lost = true;
	if (leader > 0) {
		// Note: when the cluster is changing and the leader is not in
		// the new-config, there is a possibility that the leader can
		// not be found
		const struct machine *m = log_machines_search(s->log, leader);
		if (m) {
			res->sin6_addr = m->sin6_addr;
			res->sin6_port = m->sin6_port;
			res->lost = false;
		}
	}

	raft_conn_set_io(conn, RAFT_CONN_STATE_LEADER_OUT, sizeof(*res));
	state_leader_out(conn);
}

static void state_cluster_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_CLUSTER_OUT:\n");

	struct cluster_res *res = &conn->cluster_res;
	uint64_t machines_size = le64toh(res->machines_size);
	struct iovec iov[2];
	int iov_len;
	if (conn->unio <= machines_size) {
		iov_len = 1;
		uint64_t written = machines_size - conn->unio;
		iov[0].iov_base = (unsigned char *)conn->log->machines + written;
		iov[0].iov_len = conn->unio;
	} else {
		iov_len = 2;
		uint64_t written = sizeof(*res) + machines_size - conn->unio;
		iov[0].iov_base = conn->buffer + written;
		iov[0].iov_len = conn->unio - machines_size;
		iov[1].iov_base = conn->log->machines;
		iov[1].iov_len = machines_size;
	}
	if (raft_conn_full_write_msg(conn, true, iov, iov_len)) {
		raft_conn_return_log(conn);
		change_to_in_cmd(conn);
	}
}

static void change_to_cluster_out(struct server *s, struct raft_conn *conn)
{
	struct log *log = s->log;
	uint64_t machines_size = MACHINE_SIZE * (uint64_t)log->old_n;

	struct cluster_res *res = &conn->cluster_res;
	res->type = log->type;
	res->machines_size = htole64(machines_size);
	res->version = htole64(log->version);

	uint64_t size = sizeof(*res) + machines_size;
	raft_conn_borrow_log(conn, log, RAFT_CONN_STATE_CLUSTER_OUT, size);
	state_cluster_out(conn);
}

static void state_connect_in(struct server *s, struct raft_conn *conn)
{
	uint32_t thread_id = le32toh(conn->connect_req.thread_id);
	if (thread_id >= CONFIG_THREAD_NR) {
		raft_conn_free(conn);
	} else {
		epoll_del(s->epfd, conn->fd);
		thread_dispatch(thread_id, conn->fd);
		free(conn);
	}
}

static void state_config_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_CONFIG_OUT:\n");

	if (raft_conn_full_write_buffer(conn, true, sizeof(struct config_res)))
		change_to_in_cmd(conn);
}

static void change_to_config_out(struct server *s, struct raft_conn *conn)
{
	struct config_res *res = &conn->config_res;
	res->version = htole64(CONFIG_VERSION);
	res->mem_limit = htole64(CONFIG_MEM_LIMIT);
	res->thread_nr = htole32(CONFIG_THREAD_NR);
	res->tcp_timeout = htole32(CONFIG_TCP_TIMEOUT);
	res->max_conn = htole32(CONFIG_MAX_CONN);
	res->raft = true;
	res->joined_cluster = s->id > 0;
	res->admin = conn->admin;
	res->warmed_up = server_warmed_up();
	raft_conn_set_io(conn, RAFT_CONN_STATE_CONFIG_OUT, sizeof(*res));
	state_config_out(conn);
}

#ifdef CONFIG_KERNEL_TLS
static void state_tls_reinit_out(struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_TLS_REINIT_OUT:\n");

	if (raft_conn_write_byte(conn, true, conn->tls_reinit_res.error))
		change_to_in_cmd(conn);
}

static void change_to_tls_reinit_out(struct raft_conn *conn)
{
	conn->tls_reinit_res.error = !tls_global_reinit();
	conn->state = RAFT_CONN_STATE_TLS_REINIT_OUT;
	state_tls_reinit_out(conn);
}
#endif

static void state_in_cmd(struct server *s, struct raft_conn *conn)
{
	uint64_t readed = RAFT_CONN_BUFFER_SIZE - conn->unio;
	if (!raft_conn_read(conn, true, conn->buffer + readed))
		return;

	enum service_cmd cmd = conn->buffer[0];
	if (cmd > RAFT_CMD_ADMIN_DIVIDER && !conn->admin) {
		raft_conn_free(conn);
		return;
	}

	readed = RAFT_CONN_BUFFER_SIZE - conn->unio;

	switch (cmd) {
	case RAFT_CMD_CONNECT:
		debug_printf("RAFT_CMD_CONNECT:\n");
		if (readed == sizeof(struct connect_req))
			state_connect_in(s, conn);

		break;
	case RAFT_CMD_CONFIG:
		debug_printf("RAFT_CMD_CONFIG:\n");
		assert(readed == 1);
		change_to_config_out(s, conn);
		break;
#ifdef CONFIG_KERNEL_TLS
	case RAFT_CMD_TLS_REINIT:
		debug_printf("RAFT_CMD_TLS_REINIT:\n");
		assert(readed == 1);
		change_to_tls_reinit_out(conn);
		break;
#endif
	case RAFT_CMD_LEADER:
		assert(readed == 1);
		debug_printf("RAFT_CMD_LEADER:\n");
		change_to_leader_out(s, conn);
		break;
	case RAFT_CMD_CLUSTER:
		assert(readed == 1);
		debug_printf("RAFT_CMD_CLUSTER:\n");
		change_to_cluster_out(s, conn);
		break;
	case RAFT_CMD_AUTHORITY:
		assert(readed == 1);
		debug_printf("RAFT_CMD_AUTHORITY:\n");
		hlist_add(&s->authority, &conn->authority);
		conn->authority_pending_nr = 0;
		conn->authority_processing_nr = 0;
		conn->authority_succeed_nr = 0;
		change_to_authority_out(s, conn);
		break;
	case RAFT_CMD_REQUEST_VOTE:
		debug_printf("RAFT_CMD_REQUEST_VOTE:\n");
		if (readed == sizeof(struct request_vote_req))
			state_vote_in(s, conn);

		break;
	case RAFT_CMD_APPEND_LOG:
		debug_printf("RAFT_CMD_APPEND_LOG:\n");
		if (readed == RAFT_CONN_BUFFER_SIZE)
			change_to_recv_log_in(s, conn);

		break;
	case RAFT_CMD_HEARTBEAT:
		debug_printf("RAFT_CMD_HEARTBEAT:\n");
		if (readed == sizeof(struct heartbeat_req))
			state_recv_heartbeat_in(s, conn);

		break;
	case RAFT_CMD_INIT_CLUSTER:
		debug_printf("RAFT_CMD_INIT_CLUSTER:\n");
		if (readed == RAFT_CONN_BUFFER_SIZE)
			change_to_init_cluster_in(s, conn);

		break;
	case RAFT_CMD_CHANGE_CLUSTER:
		debug_printf("RAFT_CMD_CHANGE_CLUSTER:\n");
		if (readed == RAFT_CONN_BUFFER_SIZE)
			change_to_change_cluster_in(s, conn);

		break;
	default:
		debug_printf("unrecognized command.........................\n");
		assert(0 == 1);
		raft_conn_free(conn);
	}
}

static void change_to_ready_for_use(struct server *s, struct raft_conn *conn)
{
	conn->state = RAFT_CONN_STATE_READY_FOR_USE;
	switch (s->state) {
	case SERVER_STATE_LEADER:
		struct member *m = container_of(conn, struct member, conn);
		change_to_append_entry_out(s, m);
		break;
	case SERVER_STATE_CANDIDATE:
		change_to_request_vote_out(s, conn);
		break;
	case SERVER_STATE_FOLLOWER:
	}
}

#ifdef CONFIG_KERNEL_TLS
static void state_tls_server_handshake(struct server *s, struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_TLS_SERVER_HANDSHAKE:\n");

	int ret = tls_handshake(&conn->session);
	if (ret == GNUTLS_E_SUCCESS) {
		tls_deinit(&conn->session);
		change_to_in_cmd(conn);
		state_in_cmd(s, conn);
	} else if (ret != GNUTLS_E_AGAIN) {
		raft_conn_free(conn);
	} else if (tls_record_require_write(&conn->session)) {
		conn->state = RAFT_CONN_STATE_TLS_SERVER_HANDSHAKE_OUT;
	} else {
		conn->state = RAFT_CONN_STATE_TLS_SERVER_HANDSHAKE_IN;
	}
}

static void state_tls_client_handshake(struct server *s, struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_TLS_CLIENT_HANDSHAKE:\n");

	int ret = tls_handshake(&conn->session);
	if (ret == GNUTLS_E_SUCCESS) {
		tls_deinit(&conn->session);
		change_to_ready_for_use(s, conn);
	} else if (ret != GNUTLS_E_AGAIN) {
		raft_conn_reset(conn);
	} else if (tls_record_require_write(&conn->session)) {
		conn->state = RAFT_CONN_STATE_TLS_CLIENT_HANDSHAKE_OUT;
	} else {
		conn->state = RAFT_CONN_STATE_TLS_CLIENT_HANDSHAKE_IN;
	}
}

static void change_to_conn_established(struct server *s, struct raft_conn *conn)
{
	assert(conn->state == RAFT_CONN_STATE_IN_PROGRESS);

	struct member *m = container_of(conn, struct member, conn);
	if (tls_init_client(&conn->session, conn->fd, m->sin6_addr)) {
		conn->state = RAFT_CONN_STATE_TLS_CLIENT_HANDSHAKE_OUT;
		state_tls_client_handshake(s, conn);
	} else {
		raft_conn_reset(conn);
	}
}
#else
static void change_to_conn_established(struct server *s, struct raft_conn *conn)
{
	change_to_ready_for_use(s, conn);
}
#endif

static void state_in_progress(struct server *s, struct raft_conn *conn)
{
	debug_printf("RAFT_CONN_STATE_IN_PROGRESS:\n");

	int optval;
	socklen_t optlen = sizeof(int);
	int ret = getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, &optval, &optlen);
	if (ret == 0 && optval == 0)
		change_to_conn_established(s, conn);
	else
		raft_conn_reset(conn);
}

static void member_connect(struct server *s, struct member *m)
{
	struct raft_conn *conn = &m->conn;
	assert(conn->state == RAFT_CONN_STATE_NOT_CONNECTED);

	char str[INET6_ADDRSTRLEN] __attribute__((unused));
	debug_printf("try connect: id: %lu addr: %s port: %d\n", m->id,
		string_address(m->sin6_addr, str), ntohs(m->sin6_port));

	int fd = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
	if (fd == -1)
		return;

	int opt = 1;
	struct linger ling = {0, 0};
	if (setsockopt(fd, SOL_SOCKET, SO_LINGER, &ling, sizeof(ling))  ||
	    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt)) ||
	    !epoll_add(s->epfd, fd, (uint64_t)conn | 1)) {
		close(fd);
		return;
	};

	struct sockaddr_storage __addr;
	struct sockaddr_in6 *addr = (struct sockaddr_in6 *)&__addr;
	addr->sin6_family = AF_INET6;
	addr->sin6_port = m->sin6_port;
	addr->sin6_flowinfo = 0;
	addr->sin6_addr = m->sin6_addr;
	addr->sin6_scope_id = 0;

	conn->fd = fd;
	int ret = connect(fd, (struct sockaddr *)addr, sizeof(*addr));
	if (ret == 0) {
		conn->state = RAFT_CONN_STATE_IN_PROGRESS;
		change_to_conn_established(s, conn);
	} else if (errno == EINPROGRESS) {
		conn->state = RAFT_CONN_STATE_IN_PROGRESS;
	} else {
		close(fd);
	}
}

static void replicate_entry(struct server *s)
{
	assert(s->state == SERVER_STATE_LEADER);

	if (!s->leader.entry_commited) {
		if (s->leader.commit_entry_required_old_votes > 0 ||
		    s->leader.commit_entry_required_new_votes > 0) {
			return;
		}

		s->leader.entry_commited = true;
		server_authority_approved(s);
	}

	if (!s->leader.replicate_entry)
		return;

	server_authority_process(s);

	struct cluster *cl = s->cluster;
	s->leader.replicate_entry_round++;
	s->leader.commit_entry_required_old_votes = cl->require_old_votes;
	s->leader.commit_entry_required_new_votes = cl->require_new_votes;
	s->leader.entry_commited = false;
	s->leader.replicate_entry = false;

	for (uint32_t i = 0; i < cl->members_n; i++) {
		struct member *m = cl->members + i;
		if (m->conn.state == RAFT_CONN_STATE_READY_FOR_USE)
			change_to_append_entry_out(s, m);
		else if (m->conn.state == RAFT_CONN_STATE_NOT_CONNECTED)
			member_connect(s, m);
	}
}

static void reset_conn(struct server *s, struct raft_conn *conn)
{
	raft_conn_change_to_wait_reset(conn);
	epoll_mod(s->epfd, conn->fd, (uint64_t)conn);
}

/**
 * RAFT: Figure 2: Rules for Servers: Candidates (§5.2)
 * • On conversion to candidate, start election:
 * • Increment currentTerm
 * • Vote for self
 * • Reset election timer
 * • Send RequestVote RPCs to all other servers
 * 
 * RAFT: 5.2 Leader election
 * Each candidate
 * restarts its randomized election timeout at the start of an
 * election, and it waits for that timeout to elapse before
 * starting the next election; this reduces the likelihood of
 * another split vote in the new election.
 */
static void convert_to_candidate(struct server *s)
{
	if (s->state == SERVER_STATE_FOLLOWER) {
		struct cluster *cl = cluster_malloc(s->log, s->id);
		if (cl == NULL)
			return;

		s->state = SERVER_STATE_CANDIDATE;
		assert(s->cluster == NULL);
		s->cluster = cl;
	}
	assert(s->state == SERVER_STATE_CANDIDATE);

	struct cluster *cl = s->cluster;
	s->candidate.pre_vote = true;
	s->candidate.required_old_votes = cl->require_old_votes;
	s->candidate.required_new_votes = cl->require_new_votes;
	reset_timer_hard(s);
	debug_printf("convert to candidate: %ld\n", s->term);

	for (uint32_t i = 0; i < cl->members_n; i++) {
		struct member *m = cl->members + i;
		if (m->conn.state == RAFT_CONN_STATE_READY_FOR_USE)
			change_to_request_vote_out(s, &m->conn);
		else if (m->conn.state == RAFT_CONN_STATE_NOT_CONNECTED)
			member_connect(s, m);
		else
			reset_conn(s, &m->conn);
	}
}

static void start_election(struct server *s)
{
	convert_to_candidate(s);
}

/**
 * leader_timer_ticked - Check leader authority and member availability
 * 
 * @return: true if leader can remain, false otherwise
 */
static bool leader_timer_ticked(struct server *s)
{
	bool available_changed = !s->leader.available;
	struct cluster *cl = s->cluster;
	uint32_t old_available = 0;
	uint32_t new_available = 0;
	for (uint32_t i = 0; i < cl->members_n; i++) {
		struct member *m = cl->members + i;
		if (m->responded_heartbeat == m->available) {
			m->unstable_round = 0;
		} else {
			m->unstable_round++;
			if (m->unstable_round >= 20) {
				m->available = !m->available;
				m->unstable_round = 0;
				available_changed = true;
			}
		}

		if (m->available) {
			old_available += MEMBER_IN_OLD(m->type);
			new_available += MEMBER_IN_NEW(m->type);
		}

		if (m->conn.state == RAFT_CONN_STATE_NOT_CONNECTED)
			member_connect(s, m);
		else if (!m->responded_heartbeat && !m->available)
			reset_conn(s, &m->conn);

		m->responded_heartbeat = false;
	}

	if (old_available < cl->require_old_votes ||
	    new_available < cl->require_new_votes) {
		return false;
	}

	if (available_changed && (s->log->type & LOG_TYPE_UNSTABLE_MASK) == 0) {
		s->leader.available = true;
		return leader_change_available(s);
	}

	return true;
}

static void process_timer_event(struct server *s)
{
	uint64_t exp;
	size_t tn __attribute__((unused)) = read(s->timerfd, &exp, sizeof(exp));
	assert(tn == sizeof(exp) && exp > 0);
	/* ignore exp, we may miss some timer event */
	s->timer_ticks++;
	debug_printf("timer ticks: %d\n", s->timer_ticks);

	if (s->state == SERVER_STATE_LEADER) {
		if (leader_timer_ticked(s))
			s->leader.replicate_entry = true;
		else
			convert_to_follower(s);
	} else if (election_timeout(s)) {
		/**
		 * RAFT:
		 * Candidates (§5.2):
		 * • If election timeout elapses: start new election
		 * 
		 * RAFT: Figure 2: Rules for Servers
		 * Followers (§5.2):
		 * • Respond to RPCs from candidates and leaders
		 * • If election timeout elapses without receiving AppendEntries
		 * RPC from current leader or granting vote to candidate:
		 * convert to candidate
		 */
		start_election(s);
	}
}

static void process(struct server *s, struct raft_conn *conn)
{
	switch (conn->state) {
	case RAFT_CONN_STATE_IN_PROGRESS:
		state_in_progress(s, conn);
		break;
#ifdef CONFIG_KERNEL_TLS
	case RAFT_CONN_STATE_TLS_CLIENT_HANDSHAKE_IN:
	case RAFT_CONN_STATE_TLS_CLIENT_HANDSHAKE_OUT:
		state_tls_client_handshake(s, conn);
		break;
	case RAFT_CONN_STATE_TLS_SERVER_HANDSHAKE_IN:
	case RAFT_CONN_STATE_TLS_SERVER_HANDSHAKE_OUT:
		state_tls_server_handshake(s, conn);
		break;
	case RAFT_CONN_STATE_TLS_REINIT_OUT:
		state_tls_reinit_out(conn);
		break;
#endif
	case RAFT_CONN_STATE_IN_CMD:
		state_in_cmd(s, conn);
		break;
	case RAFT_CONN_STATE_CONFIG_OUT:
		state_config_out(conn);
		break;
	case RAFT_CONN_STATE_REQUEST_VOTE_OUT:
		state_request_vote_out(conn);
		break;
	case RAFT_CONN_STATE_REQUEST_VOTE_IN:
		state_request_vote_in(s, conn);
		break;
	case RAFT_CONN_STATE_VOTE_OUT:
		state_vote_out(conn);
		break;
	case RAFT_CONN_STATE_APPEND_LOG_OUT:
		state_append_log_out(conn);
		break;
	case RAFT_CONN_STATE_HEARTBEAT_OUT:
		state_heartbeat_out(conn);
		break;
	case RAFT_CONN_STATE_APPEND_LOG_IN:
	case RAFT_CONN_STATE_HEARTBEAT_IN:
		state_append_entry_in(s, conn);
		break;
	case RAFT_CONN_STATE_RECV_LOG_IN:
		state_recv_log_in(s, conn);
		break;
	case RAFT_CONN_STATE_RECV_ENTRY_OUT:
		state_recv_entry_out(conn);
		break;
	case RAFT_CONN_STATE_INIT_CLUSTER_IN:
		state_init_cluster_in(s, conn);
		break;
	case RAFT_CONN_STATE_CHANGE_CLUSTER_IN:
		state_change_cluster_in(s, conn);
		break;
	case RAFT_CONN_STATE_LEADER_OUT:
		state_leader_out(conn);
		break;
	case RAFT_CONN_STATE_CLUSTER_OUT:
		state_cluster_out(conn);
		break;
	case RAFT_CONN_STATE_CHANGE_CLUSTER_OUT:
		state_change_cluster_out(conn);
		break;
	case RAFT_CONN_STATE_AUTHORITY_OUT:
		if (state_authority_in(s, conn))
			state_authority_out(conn);
		break;
	case RAFT_CONN_STATE_AUTHORITY_PENDING:
		state_authority_in(s, conn);
		break;
	case RAFT_CONN_STATE_NOT_CONNECTED:
	case RAFT_CONN_STATE_WAIT_RESET:
	case RAFT_CONN_STATE_READY_FOR_USE:
	case RAFT_CONN_OUTGOING_INCOMING_DIVIDER:
	case RAFT_CONN_STATE_AUTHORITY_DIVIDER:
#ifdef CONFIG_KERNEL_TLS
	case RAFT_CONN_STATE_TLS_CLIENT_DIVIDER:
	case RAFT_CONN_STATE_TLS_SERVER_DIVIDER:
#endif
		__builtin_unreachable();
	}
}

#define MAX_EPOLL_EVENTS 4096

static void loop_forever(struct server *s, int fd, int admin_fd, in_port_t port)
{
	while (true) {
		struct epoll_event events[MAX_EPOLL_EVENTS];
		int n;
		if (fd != -1 && admin_fd != -1) {
			n = epoll_wait(s->epfd, events, MAX_EPOLL_EVENTS, -1);
		} else {
			sleep(3);
			if (fd == -1)
				fd = listen_user(s->epfd, port);

			if (admin_fd == -1)
				admin_fd = listen_admin(s->epfd, port);

			/* in case listen failed, don't wait epoll */
			n = epoll_wait(s->epfd, events, MAX_EPOLL_EVENTS, 0);
		}

		for (int i = 0; i < n; i++) {
			static_assert(__alignof__(struct raft_conn) % 8 == 0);

			switch (events[i].data.u64) {
			case TIMER_EVENT_U64:
				process_timer_event(s);
				break;
			case ACCEPT_EVENT_U64:
				if (!_accept(s, fd, false)) {
					close(fd);
					fd = -1;
				}
				break;
			case ACCEPT_ADMIN_EVENT_U64:
				if (!_accept(s, admin_fd, true)) {
					close(admin_fd);
					admin_fd = -1;
				}
				break;
			default:
				struct raft_conn *conn;
				if (events[i].data.u64 & 1) {
					/* outgoing connection */
					conn = (void *)(events[i].data.u64 & ~1);
					if (!cluster_has_conn(s->cluster, conn))
						break;
				} else {
					/* incoming connection */
					conn = events[i].data.ptr;
				}

				if (events[i].events & ~(EPOLLIN | EPOLLOUT)) {
					if (raft_conn_outgoing(conn))
						raft_conn_reset(conn);
					else
						raft_conn_free(conn);
				} else if (events[i].events & conn->state) {
					process(s, conn);
				} else if (conn->state == RAFT_CONN_STATE_WAIT_RESET) {
					raft_conn_complete_reset(conn);
					struct member *m;
					m = container_of(conn, struct member, conn);
					member_connect(s, m);
				}
			}
		}

		if (s->state == SERVER_STATE_LEADER) {
			replicate_entry(s);
		} else {
			struct raft_conn *curr, *temp;
			hlist_for_each_entry_safe(curr, temp, &s->authority, authority)
				raft_conn_free(curr);
		}

		while (s->stale_cluster) {
			struct cluster *stale = s->stale_cluster;
			s->stale_cluster = stale->next_stale;
			cluster_free(stale);
		}
	}
}

void must_service_run(uint16_t port)
{
	static struct server s;
	must_server_init(&s);
	threads_must_run();

	int fd = listen_user(s.epfd, port);
	must(fd != -1);
	int admin_fd = listen_admin(s.epfd, port);
	must(admin_fd != -1);

	loop_forever(&s, fd, admin_fd, port);
}
