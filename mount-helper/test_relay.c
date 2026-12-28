/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_relay.c - unprivileged test of the relay between the kernel and TLS.
 *
 * A child process is the server.  It sends back all that it gets, or stops
 * half-way.  This process is the kernel.  The relay is built to change keys
 * after every few records.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "relay.h"

#define TOTAL (48u << 20)
#define CLOSED 3	/* exit status of a server that got a proper goodbye */

static int failures;

static void check(int condition, const char *what)
{
	printf("%s %s\n", condition ? "ok  " : "FAIL", what);
	failures += !condition;
}

static void die(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	ERR_print_errors_fp(stderr);
	exit(EXIT_FAILURE);
}

/* A certificate that nobody checks. */
static SSL_CTX *server_context(void)
{
	SSL_CTX *context = SSL_CTX_new(TLS_server_method());
	EVP_PKEY *key = EVP_EC_gen("P-256");
	X509 *x509 = X509_new();

	if (!context || !key || !x509 ||
	    !X509_gmtime_adj(X509_getm_notBefore(x509), 0) ||
	    !X509_gmtime_adj(X509_getm_notAfter(x509), 3600) ||
	    !X509_set_pubkey(x509, key) || !X509_sign(x509, key, EVP_sha256()) ||
	    SSL_CTX_use_certificate(context, x509) != 1 ||
	    SSL_CTX_use_PrivateKey(context, key) != 1)
		die("certificate");
	X509_free(x509);
	EVP_PKEY_free(key);
	return context;
}

/* Send everything back until limit bytes have come. */
static int serve(int fd, size_t limit)
{
	static char data[100000];
	SSL *ssl = SSL_new(server_context());
	size_t total = 0;

	SSL_set_fd(ssl, fd);
	if (SSL_accept(ssl) != 1)
		die("accept");
	while (total < limit) {
		int size = SSL_read(ssl, data, sizeof(data));

		if (size <= 0)
			return SSL_get_error(ssl, size) == SSL_ERROR_ZERO_RETURN
			       ? CLOSED : EXIT_FAILURE;
		total += (size_t)size;
		if (SSL_write(ssl, data, size) != size)
			return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

static void pair(int ends[2])
{
	int size = 20000;	/* small, for many partial writes */

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0)
		die("socketpair");
	setsockopt(ends[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
	setsockopt(ends[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
}

static SSL *connect_tls(int fd)
{
	SSL_CTX *context = SSL_CTX_new(TLS_client_method());
	SSL *ssl;

	SSL_CTX_set_mode(context, SSL_MODE_ENABLE_PARTIAL_WRITE |
				  SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
	ssl = SSL_new(context);
	SSL_CTX_free(context);
	SSL_set_fd(ssl, fd);
	if (SSL_connect(ssl) != 1)
		die("connect");
	return ssl;
}

struct run {
	pid_t server, relay;
	int kernel;
};

static struct run start(size_t limit)
{
	struct run run;
	int network[2], kernel[2];
	struct error e;
	SSL *ssl;

	pair(network);
	run.server = fork();
	if (run.server == 0) {
		alarm(60);
		close(network[0]);
		_exit(serve(network[1], limit));
	}
	close(network[1]);

	ssl = connect_tls(network[0]);
	pair(kernel);
	run.relay = fork();
	if (run.relay == 0) {
		alarm(60);
		close(kernel[0]);
		if (relay_run(ssl, kernel[1], &e) == 0)
			_exit(EXIT_SUCCESS);
		fprintf(stderr, "  relay: %s\n", e.text);
		_exit(EXIT_FAILURE);
	}
	close(kernel[1]);
	close(network[0]);
	SSL_free(ssl);
	run.kernel = kernel[0];
	return run;
}

static int status_of(pid_t pid)
{
	int status;

	return waitpid(pid, &status, 0) == pid && WIFEXITED(status)
	       ? WEXITSTATUS(status) : -1;
}

/* Data that shows if anything is lost, doubled or out of order. */
static unsigned char byte_at(size_t i)
{
	return (unsigned char)(i ^ i >> 8 ^ i >> 16);
}

/* Both directions at once.  Returns how much came back intact. */
static size_t pump(int fd, size_t total)
{
	static unsigned char data[70000];
	struct pollfd wait = { .fd = fd };
	size_t sent = 0, received = 0, i;

	fcntl(fd, F_SETFL, O_NONBLOCK);
	while (received < total) {
		ssize_t size;

		wait.events = (short)(POLLIN | (sent < total ? POLLOUT : 0));
		if (poll(&wait, 1, 5000) <= 0)
			return received;
		if (sent < total) {
			size_t next = total - sent < sizeof(data)
				      ? total - sent : sizeof(data);

			for (i = 0; i < next; i++)
				data[i] = byte_at(sent + i);
			size = write(fd, data, next);
			if (size > 0)
				sent += (size_t)size;
			else if (errno != EAGAIN)
				return received;
		}
		size = read(fd, data, sizeof(data));
		if (size == 0 || (size < 0 && errno != EAGAIN))
			return received;
		for (i = 0; size > 0 && i < (size_t)size; i++) {
			if (data[i] != byte_at(received + i))
				return received + i;
		}
		received += size > 0 ? (size_t)size : 0;
	}
	return received;
}

static double cpu_seconds(pid_t pid)
{
	unsigned long user = 0, system = 0;
	char path[64];
	FILE *file;

	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	file = fopen(path, "r");
	if (!file ||
	    fscanf(file, "%*d %*s %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u"
			 " %lu %lu", &user, &system) != 2)
		die(path);
	fclose(file);
	return (double)(user + system) / (double)sysconf(_SC_CLK_TCK);
}

/* Unmounted while a server that does not read for a while has data for us. */
static void test_unmount_when_busy(void)
{
	static unsigned char data[70000];
	struct run run = start(~(size_t)0);
	struct pollfd wait = { .fd = run.kernel, .events = POLLOUT };
	double before;

	/* Nobody reads the answers, so all buffers fill up. */
	fcntl(run.kernel, F_SETFL, O_NONBLOCK);
	while (poll(&wait, 1, 300) == 1) {
		if (write(run.kernel, data, sizeof(data)) < 0 && errno != EAGAIN)
			die("write");
	}
	kill(run.server, SIGSTOP);
	close(run.kernel);
	usleep(100000);
	before = cpu_seconds(run.relay);
	usleep(300000);
	check(cpu_seconds(run.relay) - before < 0.1,
	      "a relay that waits for a slow server sleeps");
	kill(run.server, SIGCONT);
	check(status_of(run.relay) == 0, "a busy relay ends with the mount");
	status_of(run.server);	/* its unread answers may end it either way */
}

int main(void)
{
	struct run run;
	double before;
	char byte;

	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(60);

	run = start(~(size_t)0);
	check(pump(run.kernel, TOTAL) == TOTAL,
	      "all data passes in both directions, with many changes of keys");
	before = cpu_seconds(run.relay);
	usleep(300000);
	check(cpu_seconds(run.relay) - before < 0.1, "an idle relay sleeps");
	close(run.kernel);
	check(status_of(run.relay) == 0, "the relay ends with the mount");
	check(status_of(run.server) == CLOSED, "the server is told");

	run = start(1000000);
	pump(run.kernel, TOTAL);
	check(status_of(run.server) == 0, "the server stops half-way");
	check(status_of(run.relay) == EXIT_FAILURE, "the relay ends with it");
	fcntl(run.kernel, F_SETFL, 0);
	while (read(run.kernel, &byte, 1) > 0)
		;
	check(read(run.kernel, &byte, 1) <= 0, "the kernel sees the end");
	close(run.kernel);

	test_unmount_when_busy();

	printf("%d failures\n", failures);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
