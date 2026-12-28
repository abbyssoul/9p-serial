/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mount.9pserial - mount a 9P file system that a device serves over a serial
 * line, with the trans=fd transport of the Linux kernel.
 *
 * The device is opened and configured here.  The kernel then has its own
 * reference to it, so nothing of this program remains.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#include "mount.h"
#include "options.h"
#include "tty.h"

#ifndef MOUNT9P_VERSION
#define MOUNT9P_VERSION "0.0.0-dev"
#endif

static const char program[] = "mount.9pserial";

static const char help[] =
"Usage: mount.9pserial <device> <mountpoint> [-o options] [flags]\n"
"\n"
"Mount a 9P2000 file system that a device serves over a serial line.\n"
"Also used by 'mount -t 9pserial <device> <mountpoint> -o ...'.\n"
"\n"
"Options, with -o or as long flags:\n"
"  baud=<rate>        baud rate, e.g. 115200 (default: leave as it is)\n"
"  rtscts             RTS/CTS hardware flow control\n"
"  exclusive          refuse other programs that open the device\n"
"Others are for mount(2) (ro, nodev, nosuid, noexec, ...) or for the kernel's\n"
"9P client (version=, msize=, cache=, access=, ...).\n"
"Defaults: nodev,nosuid,noexec,version=9p2000,msize=4096,cache=none,access=any\n"
"\n"
"Flags:\n"
"  -r, --read-only    same as -o ro\n"
"  -f, --dry-run      configure the device and show the settings, do not mount\n"
"  -v, --verbose      say what is done\n"
"  -N <namespace>     mount in another mount namespace\n"
"  -s, -n, -t <type>  accepted for mount(8), without effect\n"
"      --mount-api <auto|legacy|fd>  kernel interface to use (default auto)\n"
"      --help, --version\n";

static const struct helper_option serial_options[] = {
	{ "baud", 1 },
	{ "flow", 1 },
	{ "rtscts", 0 },     { "crtscts", 0 },
	{ "nortscts", 0 },   { "no-rtscts", 0 },
	{ "exclusive", 0 },  { "excl", 0 },
	{ "noexclusive", 0 }, { "noexcl", 0 }, { "no-exclusive", 0 },
	{ NULL, 0 }
};

static const char *const defaults[] = {
	"version=9p2000", "msize=4096", "cache=none", "access=any", NULL
};

static int set_option(void *context, const char *name, const char *value,
		      struct error *e)
{
	struct tty_settings *settings = context;

	if (!strcmp(name, "baud"))
		return tty_parse_baud(value, &settings->baud, e);

	if (!strcmp(name, "flow")) {
		if (strcmp(value, "none") && strcmp(value, "rtscts") &&
		    strcmp(value, "hard"))
			return fail(e, "invalid flow control: %s (none|rtscts)",
				    value);
		settings->rtscts = strcmp(value, "none") != 0;
	} else if (strstr(name, "rtscts")) {
		settings->rtscts = name[0] != 'n';
	} else {
		settings->exclusive = name[0] != 'n';
	}
	return 0;
}

static const struct helper_spec spec = {
	.name = program,
	.source_kind = "device",
	.options = serial_options,
	.ms_flags = MS_NODEV | MS_NOSUID | MS_NOEXEC,
	.set = set_option,
};

static void print_dry_run(const struct mount_config *cfg,
			  const struct tty_settings *settings,
			  const char *data, int fd)
{
	struct tty_report r;

	print_settings(cfg, data);
	printf("baud=%lu\n", settings->baud);
	printf("rtscts=%d\n", settings->rtscts);
	printf("exclusive=%d\n", settings->exclusive);

	if (tty_report_get(fd, &r) == 0) {
		printf("tty_echo=%d\n", r.echo);
		printf("tty_icanon=%d\n", r.icanon);
		printf("tty_isig=%d\n", r.isig);
		printf("tty_ixon=%d\n", r.ixon);
		printf("tty_ixoff=%d\n", r.ixoff);
		printf("tty_opost=%d\n", r.opost);
		printf("tty_cs8=%d\n", r.cs8);
		printf("tty_parenb=%d\n", r.parenb);
		printf("tty_cstopb=%d\n", r.cstopb);
		printf("tty_crtscts=%d\n", r.crtscts);
		printf("tty_ospeed=%lu\n", r.ospeed);
	}
}

static int run(const struct mount_config *cfg,
	       const struct tty_settings *settings, struct error *e)
{
	char data[MOUNT_DATA_MAX];
	int fd, result;

	fd = tty_open(cfg->source, e);
	if (fd < 0)
		return -1;

	result = tty_configure(fd, settings, e);
	if (result == 0)
		result = mount_config_data(cfg, defaults, fd,
					   data, sizeof(data), e);
	if (result == 0 && cfg->verbose)
		fprintf(stderr, "%s: 9P options: %s\n", program, data);
	if (result == 0 && cfg->fake)
		print_dry_run(cfg, settings, data, fd);
	else if (result == 0)
		result = mount_9p(cfg, data, e);

	close(fd);
	return result;
}

int main(int argc, char **argv)
{
	static struct mount_config cfg;
	struct tty_settings settings = { 0 };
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

	if (run(&cfg, &settings, &e) != 0) {
		fprintf(stderr, "%s: %s\n", program, e.text);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
