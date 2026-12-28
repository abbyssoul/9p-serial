/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * relay.h - a process that encrypts what the kernel sends, and the reverse.
 */
#ifndef MOUNT9P_RELAY_H
#define MOUNT9P_RELAY_H

#include <openssl/ssl.h>

#include "error.h"

/*
 * Pass data between the kernel's end of a mount and a TLS connection until one
 * side ends.  Returns 0 if that was the kernel, which means an unmount.
 */
int relay_run(SSL *ssl, int kernel, struct error *e);

/*
 * Start a process for relay_run that has no privileges and outlives us.
 * Returns the descriptor to give to the kernel.  The process ends when that is
 * closed.  Errors that come later go to the system log.
 */
int relay_start(SSL *ssl, const char *source, struct error *e);

#endif /* MOUNT9P_RELAY_H */
