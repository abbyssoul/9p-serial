/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mount.9ps - mount a 9P file system from a server, over TLS 1.3, as a user who
 * has a certificate.
 *
 * The 9P client of the Linux kernel has neither TLS nor a way to authenticate.
 * Both are done here.  The kernel then gets one end of a relay, or the
 * connection itself if it can encrypt (kTLS).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#include "mount.h"
#include "net.h"
#include "options.h"
#include "p9check.h"
#include "relay.h"
#include "tls.h"

#ifndef MOUNT9P_VERSION
#define MOUNT9P_VERSION "0.0.0-dev"
#endif

static const char program[] = "mount.9ps";

static const char help[] =
"Usage: mount.9ps <host>:<path> <mountpoint> -o cert=<file>,key=<file>[,...] [flags]\n"
"\n"
"Mount a 9P file system over TLS 1.3. The server verifies your certificate, and\n"
"this program verifies that of the server.\n"
"Also used by 'mount -t 9ps <host>:<path> <mountpoint> -o ...'.\n"
"\n"
"Options, with -o or as long flags:\n"
"  cert=<file>        your certificate, followed by its issuers if any (PEM)\n"
"  key=<file>         its private key, without a passphrase (PEM)\n"
"  ca=<file>          authorities that may issue the server's certificate\n"
"                     (default: those that the system trusts)\n"
"  servername=<name>  name in the server's certificate, if it is not <host>\n"
"  port=<number>      default 5640\n"
"  ktls               let the kernel encrypt, instead of a process that stays\n"
"Others are for mount(2) (ro, nodev, nosuid, noexec, ...) or for the kernel's\n"
"9P client, of which these matter most:\n"
"  uname=<user>       user on the server (default: the one in the certificate)\n"
"  access=<uid>|any   who may use the mount (default: local user named <uname>)\n"
"  cache=none|loose   loose is faster, but does not notice changes by others\n"
"  msize=<bytes>      largest message (default 1048576)\n"
"Defaults: nodev,nosuid,version=9p2000.L,cache=none\n"
"\n"
"Flags:\n"
"  -r, --read-only    same as -o ro\n"
"  -f, --dry-run      connect and check everything, but do not mount\n"
"  -v, --verbose      say what is done\n"
"  -N <namespace>     mount in another mount namespace\n"
"  -s, -n, -t <type>  accepted for mount(8), without effect\n"
"      --mount-api <auto|legacy|fd>  kernel interface to use (default auto)\n"
"      --help, --version\n";

struct settings {
	struct tls_settings tls;
	const char *port;
};

static const struct helper_option tls_options[] = {
	{ "ca", 1 }, { "cert", 1 }, { "key", 1 }, { "servername", 1 },
	{ "port", 1 }, { "ktls", 0 }, { "noktls", 0 },
	{ NULL, 0 }
};

static int set_option(void *context, const char *name, const char *value,
		      struct error *e)
{
	struct settings *settings = context;
	unsigned long port;

	if (!strcmp(name, "ca"))
		settings->tls.authorities = value;
	else if (!strcmp(name, "cert"))
		settings->tls.certificate = value;
	else if (!strcmp(name, "key"))
		settings->tls.key = value;
	else if (!strcmp(name, "servername"))
		settings->tls.server_name = value;
	else if (!strcmp(name, "ktls"))
		settings->tls.in_kernel = 1;
	else if (!strcmp(name, "noktls"))
		settings->tls.in_kernel = 0;
	else if (parse_number(value, 1, 65535, &port) != 0)
		return fail(e, "invalid port: %s", value);
	else
		settings->port = value;
	return 0;
}

static const struct helper_spec spec = {
	.name = program,
	.source_kind = "<host>:<path>",
	.options = tls_options,
	.ms_flags = MS_NODEV | MS_NOSUID,
	.set = set_option,
};

/* ---- 9P options ----------------------------------------------------------- */

/* Everything that the kernel is told unless the user says otherwise. */
struct p9_defaults {
	char uname[300];
	char aname[1100];
	char access[32];
	char msize[32];
	const char *list[8];
};

static int copy_option(const struct mount_config *cfg, const char *name,
		       char *out, size_t size)
{
	const char *value;
	int length = mount_config_9p_option(cfg, name, &value);

	if (length < 0)
		return 0;
	if (length == 0 || (size_t)length >= size)
		return -1;
	memcpy(out, value, (size_t)length);
	out[length] = '\0';
	return 1;
}

/* The kernel separates its options by commas, and has no way to quote them. */
static int check_text(const char *what, const char *text, struct error *e)
{
	return strpbrk(text, ",\n") ? fail(e, "%s '%s' has a comma", what, text)
				    : 0;
}

/*
 * Fill in the user, the tree and who may use the mount.  Whoever can use it
 * acts as that one user on the server, so "everybody" has to be asked for.
 */
static int choose_defaults(const struct mount_config *cfg,
			   const struct settings *settings,
			   const struct remote *remote,
			   struct p9_defaults *d, struct error *e)
{
	const char *value;
	const struct passwd *account;
	char uname[256];
	int given = copy_option(cfg, "uname", uname, sizeof(uname));

	if (given < 0)
		return fail(e, "invalid uname");
	if (!given && tls_user_of(settings->tls.certificate,
				  uname, sizeof(uname), e) != 0)
		return -1;
	if (mount_config_9p_option(cfg, "aname", &value) >= 0)
		return fail(e, "aname is a part of the source: <host>:<path>");
	if (check_text("user", uname, e) != 0 ||
	    check_text("path", remote->path, e) != 0)
		return -1;

	snprintf(d->uname, sizeof(d->uname), "uname=%s", uname);
	snprintf(d->aname, sizeof(d->aname), "aname=%s", remote->path);

	d->access[0] = '\0';
	if (mount_config_9p_option(cfg, "access", &value) < 0) {
		account = getpwnam(uname);
		if (!account)
			return fail(e, "there is no user '%s' here: say who may "
				    "use the mount, with access=<uid> or access=any",
				    uname);
		snprintf(d->access, sizeof(d->access), "access=%u",
			 (unsigned int)account->pw_uid);
	}
	return 0;
}

static void list_defaults(struct p9_defaults *d, unsigned int msize)
{
	size_t n = 0;

	snprintf(d->msize, sizeof(d->msize), "msize=%u", msize);
	d->list[n++] = "version=9p2000.L";
	d->list[n++] = d->msize;
	d->list[n++] = "cache=none";
	d->list[n++] = d->uname;
	d->list[n++] = d->aname;
	if (d->access[0])
		d->list[n++] = d->access;
	d->list[n] = NULL;
}

/* ---- connection ----------------------------------------------------------- */

static int stream_read(void *connection, void *data, size_t size,
		       struct error *e)
{
	SSL *ssl = connection;
	char *to = data;

	while (size > 0) {
		int n;

		errno = 0;
		n = SSL_read(ssl, to, (int)size);
		if (n <= 0)
			return tls_fail(e, "the server does not let us in",
					ssl, n);
		to += n;
		size -= (size_t)n;
	}
	return 0;
}

static int stream_write(void *connection, const void *data, size_t size,
			struct error *e)
{
	SSL *ssl = connection;
	const char *from = data;

	while (size > 0) {
		int n;

		errno = 0;
		n = SSL_write(ssl, from, (int)size);
		if (n <= 0)
			return tls_fail(e, "sending", ssl, n);
		from += n;
		size -= (size_t)n;
	}
	return 0;
}

/* Let the server judge the user and the tree, to report a refusal well. */
static int check_server(const struct mount_config *cfg,
			const struct p9_defaults *d, SSL *ssl,
			uint32_t *msize, struct error *e)
{
	struct p9_stream stream = { stream_read, stream_write, ssl };
	struct p9_request request = {
		.version = "9p2000.L",
		.msize = *msize,
		.uname = strchr(d->uname, '=') + 1,
		.aname = strchr(d->aname, '=') + 1,
	};
	char version[32], text[32];
	unsigned long number;
	int given;

	given = copy_option(cfg, "version", version, sizeof(version));
	if (given < 0)
		return fail(e, "invalid version");
	if (given)
		request.version = version;

	given = copy_option(cfg, "msize", text, sizeof(text));
	if (given < 0 ||
	    (given && parse_number(text, 4096, 0x7fffffff, &number) != 0))
		return fail(e, "invalid msize: it is at least 4096");
	if (given)
		request.msize = (uint32_t)number;

	if (p9_check(&stream, &request, e) != 0)
		return -1;
	*msize = request.msize;
	return 0;
}

static int run(const struct mount_config *cfg, struct settings *settings,
	       struct error *e)
{
	char data[MOUNT_DATA_MAX];
	struct remote remote;
	struct p9_defaults d;
	uint32_t msize = 1024 * 1024;
	int network, kernel = -1, result = -1;
	SSL *ssl;

	if (remote_parse(cfg->source, &remote, e) != 0)
		return -1;
	if (!settings->tls.certificate || !settings->tls.key)
		return fail(e, "the options cert= and key= are needed");
	if (!settings->tls.server_name)
		settings->tls.server_name = remote.host;
	if (choose_defaults(cfg, settings, &remote, &d, e) != 0)
		return -1;

	network = net_connect(remote.host, settings->port, e);
	if (network < 0)
		return -1;
	ssl = tls_connect(network, &settings->tls, e);
	if (ssl && cfg->verbose)
		fprintf(stderr, "%s: connected: %s, %s\n", program,
			SSL_get_version(ssl), SSL_get_cipher(ssl));
	if (!ssl || check_server(cfg, &d, ssl, &msize, e) != 0 ||
	    net_ready(network, e) != 0)
		goto out;

	/* What arrived in advance would be missing from the kernel's view. */
	if (settings->tls.in_kernel && SSL_has_pending(ssl)) {
		fail(e, "the server sent more than was asked for");
		goto out;
	}

	list_defaults(&d, msize);
	if (cfg->fake || settings->tls.in_kernel)
		kernel = dup(network);
	else
		kernel = relay_start(ssl, cfg->source, e);
	if (kernel < 0)
		goto out;

	result = mount_config_data(cfg, d.list, kernel, data, sizeof(data), e);
	if (result == 0 && cfg->verbose)
		fprintf(stderr, "%s: 9P options: %s\n", program, data);
	if (result == 0 && cfg->fake) {
		print_settings(cfg, data);
		printf("ktls=%d\n", settings->tls.in_kernel);
	} else if (result == 0) {
		result = mount_9p(cfg, data, e);
	}
	close(kernel);
out:
	/* Without a goodbye: the connection may belong to the mount now. */
	SSL_free(ssl);
	close(network);
	return result;
}

int main(int argc, char **argv)
{
	static struct mount_config cfg;
	struct settings settings = { .port = "5640" };
	struct error e;

	if (mount_config_parse(&cfg, &spec, &settings, argc, argv, &e) != 0) {
		fprintf(stderr, "%s: %s\nTry '%s --help'.\n",
			program, e.text, program);
		return EXIT_FAILURE;
	}
	if (cfg.action == ACTION_HELP) {
		fputs(help, stdout);
		return EXIT_SUCCESS;
	}
	if (cfg.action == ACTION_VERSION) {
		printf("%s %s\n", program, MOUNT9P_VERSION);
		return EXIT_SUCCESS;
	}

	signal(SIGPIPE, SIG_IGN);	/* a write reports the end by itself */
	if (run(&cfg, &settings, &e) != 0) {
		fprintf(stderr, "%s: %s\n", program, e.text);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
