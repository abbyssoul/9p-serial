/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mount.h - give a connection to a 9P server to the kernel.
 */
#ifndef MOUNT9P_MOUNT_H
#define MOUNT9P_MOUNT_H

#include "options.h"

/*
 * Mount file system type 9p.  data is from mount_config_data.  The kernel has
 * its own reference to the descriptor in it when this returns.
 */
int mount_9p(const struct mount_config *cfg, const char *data, struct error *e);

/* Print the settings that all helpers share, for --dry-run. */
void print_settings(const struct mount_config *cfg, const char *data);

#endif /* MOUNT9P_MOUNT_H */
