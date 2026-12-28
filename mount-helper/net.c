/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "net.h"

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CONNECT_TIMEOUT_MS 10000
#define SETUP_TIMEOUT_S 30
#define LOST_AFTER_S 120

static int copy(char *out, size_t size, const char *text, size_t length)
{
	if (length >= size)
		return -1;
	memcpy(out, text, length);
	out[length] = '\0';
	return 0;
}

int remote_parse(const char *source, struct remote *remote, struct error *e)
{
	const char *host = source;
	const char *rest;
	size_t length;

	if (*source == '[') {
		host = source + 1;
		length = strcspn(host, "]");
		if (host[length] != ']' || !memchr(host, ':', length))
			return fail(e, "'%s' is not [IPv6 address]:/path", source);
		rest = host + length + 1;
	} else {
		length = strcspn(host, ":/");
		rest = host + length;
	}

	if (length == 0 || *host == '-' ||
	    (*rest != '\0' && !(rest[0] == ':' && rest[1] == '/')))
		return fail(e, "'%s' is not host:/path. The port is an option, "
			    "and an IPv6 address needs brackets", source);
	if (*rest)
		rest++;
	if (copy(remote->host, sizeof(remote->host), host, length) != 0 ||
	    copy(remote->path, sizeof(remote->path), rest, strlen(rest)) != 0)
		return fail(e, "'%s' is too long", source);
	return 0;
}

static int set_timeout(int fd, time_t seconds)
{
	struct timeval limit = { .tv_sec = seconds };

	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) != 0)
		return -1;
	return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
}

/* Returns a socket, or -1 with errno set. */
static int connect_to(const struct addrinfo *address)
{
	struct pollfd wait = { .events = POLLOUT };
	socklen_t size = sizeof(int);
	int error = 0, on = 1, off = 0;
	int fd = socket(address->ai_family,
			SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	if (connect(fd, address->ai_addr, address->ai_addrlen) != 0) {
		error = errno;
		if (error == EINPROGRESS) {
			int ready;

			wait.fd = fd;
			do {
				ready = poll(&wait, 1, CONNECT_TIMEOUT_MS);
			} while (ready < 0 && errno == EINTR);
			error = ready == 0 ? ETIMEDOUT : 0;
			if (ready > 0)
				getsockopt(fd, SOL_SOCKET, SO_ERROR,
					   &error, &size);
		}
	}

	/* 9P sends small requests and waits for each: never hold them back. */
	if (error == 0 &&
	    (ioctl(fd, FIONBIO, &off) != 0 ||
	     setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) != 0 ||
	     set_timeout(fd, SETUP_TIMEOUT_S) != 0))
		error = errno;
	if (error != 0) {
		close(fd);
		errno = error;
		return -1;
	}
	return fd;
}

int net_connect(const char *host, const char *port, struct error *e)
{
	struct addrinfo hints = { .ai_socktype = SOCK_STREAM };
	struct addrinfo *addresses;
	const struct addrinfo *address;
	int fd = -1;
	int result = getaddrinfo(host, port, &hints, &addresses);

	if (result != 0)
		return fail(e, "cannot find host '%s': %s", host,
			    result == EAI_SYSTEM ? strerror(errno)
						 : gai_strerror(result));

	for (address = addresses; address && fd < 0; address = address->ai_next)
		fd = connect_to(address);
	if (fd < 0)
		fail(e, "cannot connect to '%s' port %s: %s",
		     host, port, strerror(errno));
	freeaddrinfo(addresses);
	return fd;
}

int net_ready(int fd, struct error *e)
{
	int on = 1, idle = 60, interval = 10;
	int count = (LOST_AFTER_S - idle) / interval;
	unsigned int limit = LOST_AFTER_S * 1000;

	/*
	 * The kernel's 9P client waits for an answer for ever.  Without this a
	 * server that has vanished would leave every process that uses the
	 * mount hanging.
	 */
	if (set_timeout(fd, 0) != 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) != 0 ||
	    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) != 0 ||
	    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval,
		       sizeof(interval)) != 0 ||
	    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count)) != 0 ||
	    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &limit,
		       sizeof(limit)) != 0)
		return fail(e, "cannot set up the connection: %s",
			    strerror(errno));
	return 0;
}
