/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * options.h - command line and -o options that all 9P mount helpers share.
 *
 * Nothing here opens a device, connects or mounts, so it can be tested without
 * hardware or privileges.  Options of one helper only are described to the
 * parser by a struct helper_spec.
 */
#ifndef MOUNT9P_OPTIONS_H
#define MOUNT9P_OPTIONS_H

#include <stddef.h>

#include "error.h"

/* mount(2) takes at most one page of options, its terminator included. */
#define MOUNT_DATA_MAX 4096

/* Which kernel mount API the helper should use. */
enum mount_api {
	MOUNT_API_AUTO = 0,	/* pick the best available (currently legacy) */
	MOUNT_API_LEGACY,	/* single-call mount(2) with numeric rfdno/wfdno */
	MOUNT_API_FD		/* reserved for kernels with typed descriptors */
};

/* What the parsed command line asks the helper to do. */
enum helper_action {
	ACTION_MOUNT = 0,
	ACTION_HELP,
	ACTION_VERSION
};

/* An option that only one helper has: "-o name[=value]" or "--name [value]". */
struct helper_option {
	const char *name;
	int takes_value;
};

struct helper_spec {
	const char *name;		/* e.g. "mount.9ps" */
	const char *source_kind;	/* e.g. "device", for messages */
	const struct helper_option *options;	/* ends with a NULL name */
	unsigned long ms_flags;		/* MS_* flags unless told otherwise */
	/*
	 * Store an option of the table in the helper's settings.  The value is
	 * NULL if the option has none.  It lives as long as the configuration.
	 */
	int (*set)(void *settings, const char *name, const char *value,
		   struct error *e);
};

/* The validated intent of one invocation, as far as all helpers share it. */
struct mount_config {
	const char *source;
	const char *target;
	enum helper_action action;
	int verbose;
	int fake;			/* do everything but mount(2) */
	enum mount_api api;
	unsigned long ms_flags;
	const char *mount_namespace;	/* path or process id, NULL for ours */

	/* 9P options for the kernel, without those that a helper controls. */
	char fsdata[MOUNT_DATA_MAX];

	/* Storage of the values given to helper_spec.set. */
	char values[MOUNT_DATA_MAX];
	size_t values_used;
};

/*
 * Parse argv.  Returns 0 or -1.  Has no effect on the system.
 */
int mount_config_parse(struct mount_config *cfg, const struct helper_spec *spec,
		       void *settings, int argc, char **argv, struct error *e);

/*
 * Find a 9P option among those given by the user.  Returns its length and sets
 * value ("" if it has none), or returns -1 if it was not given.  The last one
 * counts, as in the kernel.
 */
int mount_config_9p_option(const struct mount_config *cfg, const char *name,
			   const char **value);

/*
 * Compose the data for mount(2): defaults that the user did not override, the
 * user's options and the descriptor.  defaults ends with NULL and holds
 * "name=value" strings.
 */
int mount_config_data(const struct mount_config *cfg,
		      const char *const *defaults, int fd,
		      char *out, size_t outlen, struct error *e);

/* Parse a decimal number from min to max.  Signs and spaces are refused. */
int parse_number(const char *text, unsigned long min, unsigned long max,
		 unsigned long *value);

/* Render MS_* flags as a stable comma list (e.g. "nosuid,nodev"). */
void ms_flags_string(unsigned long flags, char *out, size_t outlen);

#endif /* MOUNT9P_OPTIONS_H */
