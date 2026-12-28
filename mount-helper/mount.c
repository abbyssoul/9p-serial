/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "mount.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

/* mount(8) passes a path to another mount namespace, or a process in it. */
static int enter_namespace(const char *name, struct error *e)
{
	unsigned long pid;
	char path[64];
	int fd, result;

	if (parse_number(name, 1, 0x7fffffff, &pid) == 0) {
		snprintf(path, sizeof(path), "/proc/%lu/ns/mnt", pid);
		name = path;
	}

	fd = open(name, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return fail(e, "cannot open namespace '%s': %s",
			    name, strerror(errno));
	result = setns(fd, CLONE_NEWNS);
	if (result != 0)
		fail(e, "cannot enter namespace '%s': %s",
		     name, strerror(errno));
	close(fd);
	return result;
}

static int describe(const struct mount_config *cfg, int error, struct error *e)
{
	switch (error) {
	case ENODEV:
		return fail(e, "the kernel has no 9P support: try 'modprobe -a 9p 9pnet_fd'\n"
			    "  It needs CONFIG_9P_FS, CONFIG_NET_9P and CONFIG_NET_9P_FD");
	case EPERM:
		return fail(e, "cannot mount '%s' on '%s': %s%s",
			    cfg->source, cfg->target, strerror(error),
			    geteuid() == 0 ? "" : ". Only root can mount");
	case ENOENT:
		return fail(e, "mount point '%s' does not exist", cfg->target);
	case ENOTDIR:
		return fail(e, "mount point '%s' is not a directory", cfg->target);
	case EBUSY:
		return fail(e, "'%s' is mounted already or busy", cfg->target);
	case EINVAL:
		return fail(e, "the kernel rejected the 9P options, see dmesg");
	default:
		return fail(e, "cannot mount '%s' on '%s': %s",
			    cfg->source, cfg->target, strerror(error));
	}
}

int mount_9p(const struct mount_config *cfg, const char *data, struct error *e)
{
	/*
	 * Numeric descriptors only work with the single call of mount(2).  No
	 * kernel has 9P options for the other API yet, so all choices of
	 * cfg->api come here.
	 */
	if (cfg->api == MOUNT_API_FD)
		fprintf(stderr, "warning: no kernel supports --mount-api=fd yet, "
			"using mount(2)\n");

	if (cfg->mount_namespace &&
	    enter_namespace(cfg->mount_namespace, e) != 0)
		return -1;
	if (mount(cfg->source, cfg->target, "9p", cfg->ms_flags, data) != 0)
		return describe(cfg, errno, e);
	return 0;
}

void print_settings(const struct mount_config *cfg, const char *data)
{
	char flags[256];

	ms_flags_string(cfg->ms_flags, flags, sizeof(flags));
	printf("source=%s\n", cfg->source);
	printf("target=%s\n", cfg->target);
	printf("fstype=9p\n");
	printf("ms_flags=0x%lx\n", cfg->ms_flags);
	printf("ms_flags_str=%s\n", flags);
	printf("fsdata=%s\n", data);
}
