/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * tls.h - agree on keys with a server and prove who both sides are.
 */
#ifndef MOUNT9P_TLS_H
#define MOUNT9P_TLS_H

#include <openssl/ssl.h>
#include <stddef.h>

#include "error.h"

struct tls_settings {
	const char *authorities;	/* PEM file, NULL for those of the system */
	const char *certificate;	/* PEM file with ours, then its issuers */
	const char *key;		/* PEM file */
	const char *server_name;	/* name or address to be in the server's */
	int in_kernel;			/* let the kernel encrypt (kTLS) */
};

/*
 * Do a TLS 1.3 handshake on a connected socket, which stays the caller's.
 * Returns NULL if it fails, or if in_kernel is not possible.
 *
 * A server learns who we are after that: that it refuses us shows on the first
 * read only.
 */
SSL *tls_connect(int fd, const struct tls_settings *settings, struct error *e);

/*
 * User that a certificate file is for: the part before the @ of its only email
 * address.  Returns -1 if there is not exactly one, or it can not be used.
 */
int tls_user_of(const char *certificate, char *user, size_t size,
		struct error *e);

/* Describe why an operation returned a result <= 0.  Always returns -1. */
int tls_fail(struct error *e, const char *what, SSL *ssl, int result);

#endif /* MOUNT9P_TLS_H */
