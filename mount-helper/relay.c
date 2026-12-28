/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "relay.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <openssl/err.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <syslog.h>
#include <unistd.h>

#include "tls.h"

#ifndef PR_SET_IO_FLUSHER
#define PR_SET_IO_FLUSHER 57
#endif

#define RECORD_SIZE 16384

/*
 * An AES-GCM key is good for 2^24.5 full records (RFC 8446, 5.5).  Both sides
 * change theirs long before that.
 */
#ifndef RECORDS_PER_KEY
#define RECORDS_PER_KEY (1UL << 22)
#endif

struct buffer {
	char data[8 * RECORD_SIZE];
	size_t begin, end;	/* what is still to be passed on */
};

struct relay {
	SSL *ssl;
	int kernel;
	int network;
	struct buffer up, down;		/* to the server, from the server */
	short network_events;		/* what TLS waits for */
	unsigned long records;		/* since the last change of keys */
	int is_write_pending;		/* TLS has to finish a record first */
	int is_unmounted;
};

static int is_empty(const struct buffer *b)
{
	return b->begin == b->end;
}

/*
 * Each step returns 1 if it got something done, 0 if it has to wait, and -1 if
 * the connection to the server is over.
 */

static int tls_result(struct relay *r, int result, const char *what,
		      struct error *e)
{
	switch (SSL_get_error(r->ssl, result)) {
	case SSL_ERROR_WANT_READ:
		r->network_events |= POLLIN;
		return 0;
	case SSL_ERROR_WANT_WRITE:
		r->network_events |= POLLOUT;
		return 0;
	default:
		return tls_fail(e, what, r->ssl, result);
	}
}

static void count_records(struct relay *r, int size)
{
	r->records += (unsigned long)size / RECORD_SIZE + 1;
}

/*
 * TLS does not read while a change of keys waits to be sent.  If the server did
 * not read either, because nobody takes its answers, both would wait for ever.
 * So this starts only when there is room for it.
 */
static int change_keys(struct relay *r, struct error *e)
{
	struct pollfd room = { .fd = r->network, .events = POLLOUT };
	int result;

	if (r->records < RECORDS_PER_KEY || r->is_write_pending ||
	    poll(&room, 1, 0) != 1)
		return 0;
	r->records = 0;
	ERR_clear_error();
	errno = 0;
	if (SSL_key_update(r->ssl, SSL_KEY_UPDATE_REQUESTED) != 1)
		return fail(e, "cannot change the keys");
	result = SSL_do_handshake(r->ssl);
	return result == 1 ? 0 : tls_result(r, result, "changing the keys", e);
}

static int read_kernel(struct relay *r)
{
	ssize_t size;

	if (!is_empty(&r->up) || r->is_unmounted)
		return 0;
	size = read(r->kernel, r->up.data, sizeof(r->up.data));
	if (size < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	if (size <= 0) {
		r->is_unmounted = 1;
		return 1;
	}
	r->up.begin = 0;
	r->up.end = (size_t)size;
	return 1;
}

static int write_network(struct relay *r, struct error *e)
{
	int size;

	if (change_keys(r, e) != 0)
		return -1;
	if (is_empty(&r->up))
		return 0;
	ERR_clear_error();
	errno = 0;
	size = SSL_write(r->ssl, r->up.data + r->up.begin,
			 (int)(r->up.end - r->up.begin));
	r->is_write_pending = size <= 0;
	if (size <= 0)
		return tls_result(r, size, "sending", e);
	r->up.begin += (size_t)size;
	count_records(r, size);
	return 1;
}

static int read_network(struct relay *r, struct error *e)
{
	int size;

	if (!is_empty(&r->down))
		return 0;
	ERR_clear_error();
	errno = 0;
	size = SSL_read(r->ssl, r->down.data, sizeof(r->down.data));
	if (size <= 0)
		return tls_result(r, size, "receiving", e);
	r->down.begin = 0;
	r->down.end = (size_t)size;
	count_records(r, size);
	return 1;
}

static int write_kernel(struct relay *r)
{
	ssize_t size;

	if (is_empty(&r->down))
		return 0;
	if (r->is_unmounted) {
		/* Nobody wants it, but the server may have to get rid of it. */
		r->down.begin = r->down.end;
		return 1;
	}
	size = write(r->kernel, r->down.data + r->down.begin,
		     r->down.end - r->down.begin);
	if (size < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	if (size <= 0) {
		r->is_unmounted = 1;
		return 1;
	}
	r->down.begin += (size_t)size;
	return 1;
}

static int wait_for_data(const struct relay *r, struct error *e)
{
	short events = 0;
	struct pollfd fds[2];

	if (!r->is_unmounted && is_empty(&r->up))
		events |= POLLIN;
	if (!is_empty(&r->down))
		events |= POLLOUT;

	/* A descriptor that nothing is wanted from would still report its end. */
	fds[0].fd = events ? r->kernel : -1;
	fds[0].events = events;
	fds[1].fd = r->network_events ? r->network : -1;
	fds[1].events = r->network_events;
	if (poll(fds, 2, -1) < 0 && errno != EINTR)
		return fail(e, "poll: %s", strerror(errno));
	return 0;
}

int relay_run(SSL *ssl, int kernel, struct error *e)
{
	static struct relay r;	/* large, and there is one per process */

	memset(&r, 0, sizeof(r));
	r.ssl = ssl;
	r.kernel = kernel;
	r.network = SSL_get_fd(ssl);
	if (fcntl(r.kernel, F_SETFL, O_NONBLOCK) != 0 ||
	    fcntl(r.network, F_SETFL, O_NONBLOCK) != 0)
		return fail(e, "fcntl: %s", strerror(errno));

	while (1) {
		int down, up, progress;

		r.network_events = 0;
		progress = read_kernel(&r);
		up = write_network(&r, e);
		down = up < 0 ? up : read_network(&r, e);
		if (down < 0) {
			/* The kernel first gets what has arrived already. */
			while (write_kernel(&r) > 0)
				;
			return r.is_unmounted && is_empty(&r.up) ? 0 : -1;
		}
		progress |= up | down | write_kernel(&r);

		if (r.is_unmounted && is_empty(&r.up)) {
			SSL_shutdown(ssl);
			return 0;
		}
		if (!progress && wait_for_data(&r, e) != 0)
			return -1;
	}
}

/*
 * The kernel may need this process to free memory: written data has to pass
 * through it.  So it must not wait for memory itself, nor be killed for it.
 * All of this makes trouble less likely, and none is essential.
 */
static void prepare_for_low_memory(void)
{
	struct rlimit unlimited = { RLIM_INFINITY, RLIM_INFINITY };
	int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);

	if (fd >= 0) {
		ssize_t ignored = write(fd, "-1000", 5);

		(void)ignored;
		close(fd);
	}
	if (setrlimit(RLIMIT_MEMLOCK, &unlimited) == 0)
		mlockall(MCL_CURRENT | MCL_FUTURE);
	prctl(PR_SET_IO_FLUSHER, 1, 0, 0, 0);
}

/* What the network can reach must not be root. */
static int drop_privileges(struct error *e)
{
	const struct passwd *nobody;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		return fail(e, "cannot drop privileges: %s", strerror(errno));
	if (geteuid() == 0) {
		nobody = getpwnam("nobody");
		if (!nobody || nobody->pw_uid == 0)
			return fail(e, "cannot drop privileges: no account 'nobody'");
		if (setgroups(0, NULL) != 0 ||
		    setresgid(nobody->pw_gid, nobody->pw_gid, nobody->pw_gid) != 0 ||
		    setresuid(nobody->pw_uid, nobody->pw_uid, nobody->pw_uid) != 0)
			return fail(e, "cannot drop privileges: %s", strerror(errno));
	}
	/* Other processes of the same user must not read the keys. */
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)
		return fail(e, "cannot drop privileges: %s", strerror(errno));
	return 0;
}

/* Let go of everything that belongs to the caller: it waits for that. */
static int detach(struct error *e)
{
	int fd = open("/dev/null", O_RDWR);

	if (setsid() < 0 || chdir("/") != 0 || fd < 0 ||
	    dup2(fd, 0) < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0)
		return fail(e, "cannot run in the background: %s",
			    strerror(errno));
	if (fd > 2)
		close(fd);
	return 0;
}

static void close_others(int first, int second)
{
	unsigned int low = (unsigned int)(first < second ? first : second);
	unsigned int high = (unsigned int)(first < second ? second : first);

	if (low > 3)
		close_range(3, low - 1, 0);
	if (high > low + 1)
		close_range(low + 1, high - 1, 0);
	close_range(high + 1, ~0U, 0);
}

__attribute__((noreturn))
static void relay_main(SSL *ssl, int kernel, const char *source)
{
	struct error e;

	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	close_others(kernel, SSL_get_fd(ssl));
	openlog("mount.9ps", LOG_PID | LOG_NDELAY, LOG_DAEMON);
	if (geteuid() == 0)
		prepare_for_low_memory();

	if (detach(&e) != 0 || drop_privileges(&e) != 0 ||
	    relay_run(ssl, kernel, &e) != 0) {
		syslog(LOG_ERR, "%s: %s. Unmount and mount again", source, e.text);
		_exit(EXIT_FAILURE);
	}
	_exit(EXIT_SUCCESS);
}

int relay_start(SSL *ssl, const char *source, struct error *e)
{
	int ends[2];
	pid_t child;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0)
		return fail(e, "socketpair: %s", strerror(errno));

	child = fork();
	if (child == 0) {
		close(ends[0]);
		relay_main(ssl, ends[1], source);
	}
	close(ends[1]);
	if (child < 0) {
		close(ends[0]);
		return fail(e, "fork: %s", strerror(errno));
	}
	return ends[0];
}
