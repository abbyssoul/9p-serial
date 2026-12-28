/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * p9check.h - find out if a server lets a user in, before the kernel tries.
 *
 * The kernel reports little more than "I/O error" if the server refuses the
 * certificate, the user or the tree.  A version request starts a new session,
 * so the kernel can use the connection after this as if it was new.
 */
#ifndef MOUNT9P_P9CHECK_H
#define MOUNT9P_P9CHECK_H

#include <stddef.h>
#include <stdint.h>

#include "error.h"

/* A connection.  Both transfer the whole size, or fail and describe why. */
struct p9_stream {
	int (*read)(void *connection, void *data, size_t size, struct error *e);
	int (*write)(void *connection, const void *data, size_t size,
		     struct error *e);
	void *connection;
};

struct p9_request {
	const char *version;	/* as the kernel's option, e.g. "9p2000.L" */
	uint32_t msize;
	const char *uname;
	const char *aname;
};

/*
 * Agree on a version and attach.  Returns 0 if the server accepts both.  Then
 * msize is what the server can do at most.
 */
int p9_check(const struct p9_stream *stream, struct p9_request *request,
	     struct error *e);

#endif /* MOUNT9P_P9CHECK_H */
