/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * net.h - find and connect to a server.
 */
#ifndef MOUNT9P_NET_H
#define MOUNT9P_NET_H

#include "error.h"

struct remote {
	char host[256];		/* name or address, without brackets */
	char path[1024];	/* tree on the server, "" for the default one */
};

/*
 * Parse "host", "host:/path" or "[address]:/path".  An IPv6 address needs the
 * brackets.  Returns 0 or -1.
 */
int remote_parse(const char *source, struct remote *remote, struct error *e);

/*
 * Connect by TCP to the first address of the host that answers.  Reads and
 * writes fail if they take too long, until net_ready is called.  Returns the
 * socket or -1.
 */
int net_connect(const char *host, const char *port, struct error *e);

/*
 * End the time limits of the set-up.  From now on only a server that does not
 * even acknowledge data for two minutes ends the connection.
 */
int net_ready(int fd, struct error *e);

#endif /* MOUNT9P_NET_H */
