/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * options.c - parse the command line of a mount helper and compose the options
 * for the kernel.  Has no effect on the system.
 */
#define _GNU_SOURCE
#include "options.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>

#ifndef MS_LAZYTIME
#define MS_LAZYTIME (1 << 25)
#endif

/* ---- MS_* flags ----------------------------------------------------------- */

static const struct {
	const char *name;
	unsigned long set;
	unsigned long clear;
} flag_table[] = {
	{ "ro", MS_RDONLY, 0 },          { "rw", 0, MS_RDONLY },
	{ "nosuid", MS_NOSUID, 0 },      { "suid", 0, MS_NOSUID },
	{ "nodev", MS_NODEV, 0 },        { "dev", 0, MS_NODEV },
	{ "noexec", MS_NOEXEC, 0 },      { "exec", 0, MS_NOEXEC },
	{ "sync", MS_SYNCHRONOUS, 0 },   { "async", 0, MS_SYNCHRONOUS },
	{ "dirsync", MS_DIRSYNC, 0 },
	{ "noatime", MS_NOATIME, 0 },    { "atime", 0, MS_NOATIME },
	{ "nodiratime", MS_NODIRATIME, 0 },
	{ "diratime", 0, MS_NODIRATIME },
	{ "relatime", MS_RELATIME, 0 },  { "norelatime", 0, MS_RELATIME },
	{ "strictatime", MS_STRICTATIME, 0 },
	{ "nostrictatime", 0, MS_STRICTATIME },
	{ "lazytime", MS_LAZYTIME, 0 },  { "nolazytime", 0, MS_LAZYTIME },
	{ "silent", MS_SILENT, 0 },      { "loud", 0, MS_SILENT },
};

/* Options for mount(8) and fstab.  The kernel must never see them. */
static const char *const ignore_table[] = {
	"defaults", "auto", "noauto", "user", "nouser", "users", "nousers",
	"owner", "noowner", "group", "nogroup", "_netdev", "nofail",
	"comment", NULL
};

/* These need something else than a new mount: never do that silently. */
static const char *const refuse_table[] = {
	"remount", "bind", "rbind", "move", NULL
};

void ms_flags_string(unsigned long flags, char *out, size_t outlen)
{
	size_t i, used = 0;

	if (outlen == 0)
		return;
	out[0] = '\0';
	for (i = 0; i < sizeof(flag_table) / sizeof(flag_table[0]); i++) {
		int n;

		if (!(flags & flag_table[i].set))
			continue;
		n = snprintf(out + used, outlen - used, "%s%s",
			     used ? "," : "", flag_table[i].name);
		if (n < 0 || (size_t)n >= outlen - used)
			return;
		used += (size_t)n;
	}
	if (used == 0)
		snprintf(out, outlen, "none");
}

/* ---- small helpers -------------------------------------------------------- */

int parse_number(const char *text, unsigned long min, unsigned long max,
		 unsigned long *value)
{
	unsigned long v;
	char *end;

	if (!text || *text < '0' || *text > '9')
		return -1;
	errno = 0;
	v = strtoul(text, &end, 10);
	if (errno != 0 || *end != '\0' || v < min || v > max)
		return -1;
	*value = v;
	return 0;
}

static int is_in(const char *const *table, const char *name)
{
	for (; *table; table++) {
		if (!strcmp(*table, name))
			return 1;
	}
	return 0;
}

/* Append a comma and a token to a list. */
static int list_append(char *list, size_t size, const char *token)
{
	size_t used = strlen(list);
	int n = snprintf(list + used, size - used, "%s%s",
			 used ? "," : "", token);

	if (n < 0 || (size_t)n >= size - used) {
		list[used] = '\0';
		return -1;
	}
	return 0;
}

static const struct helper_option *find_option(const struct helper_spec *spec,
					       const char *name)
{
	const struct helper_option *option;

	for (option = spec->options; option->name; option++) {
		if (!strcmp(option->name, name))
			return option;
	}
	return NULL;
}

/* ---- one invocation ------------------------------------------------------- */

struct parser {
	struct mount_config *cfg;
	const struct helper_spec *spec;
	void *settings;
	int argc;
	char **argv;
	int next;		/* index of the next argument */
	struct error *error;
};

/* Keep a copy of a value for as long as the configuration. */
static const char *keep(struct parser *p, const char *value)
{
	struct mount_config *cfg = p->cfg;
	size_t size = strlen(value) + 1;
	char *copy = cfg->values + cfg->values_used;

	if (size > sizeof(cfg->values) - cfg->values_used) {
		fail(p->error, "options are too long");
		return NULL;
	}
	memcpy(copy, value, size);
	cfg->values_used += size;
	return copy;
}

static int set_option(struct parser *p, const struct helper_option *option,
		      const char *value)
{
	if (option->takes_value && (!value || !*value))
		return fail(p->error, "option %s needs a value", option->name);
	if (!option->takes_value && value)
		return fail(p->error, "option %s takes no value", option->name);
	if (value) {
		value = keep(p, value);
		if (!value)
			return -1;
	}
	return p->spec->set(p->settings, option->name, value, p->error);
}

/*
 * A token of -o is an option of the helper, a flag for mount(2), something for
 * mount(8) only, or else a 9P option for the kernel.
 */
static int parse_token(struct parser *p, const char *token)
{
	struct mount_config *cfg = p->cfg;
	const struct helper_option *option;
	const char *value = strchr(token, '=');
	char name[64];
	size_t i, length = value ? (size_t)(value - token) : strlen(token);

	if (length == 0)
		return *token ? fail(p->error, "invalid option: %s", token) : 0;
	if (length >= sizeof(name))
		return fail(p->error, "unknown option: %s", token);
	memcpy(name, token, length);
	name[length] = '\0';
	if (value)
		value++;

	option = find_option(p->spec, name);
	if (option)
		return set_option(p, option, value);

	for (i = 0; !value && i < sizeof(flag_table) / sizeof(flag_table[0]); i++) {
		if (!strcmp(name, flag_table[i].name)) {
			cfg->ms_flags |= flag_table[i].set;
			cfg->ms_flags &= ~flag_table[i].clear;
			return 0;
		}
	}

	if (is_in(refuse_table, name))
		return fail(p->error, "%s is not supported: unmount, then mount again",
			    name);
	if (is_in(ignore_table, name) || !strncasecmp(name, "x-", 2))
		return 0;

	/* What connects the kernel to the server is up to the helper. */
	if (!strcmp(name, "rfdno") || !strcmp(name, "wfdno") ||
	    !strcmp(name, "trans")) {
		if (cfg->verbose)
			fprintf(stderr, "%s: ignoring %s: the helper sets it\n",
				p->spec->name, token);
		return 0;
	}

	if (list_append(cfg->fsdata, sizeof(cfg->fsdata), token) != 0)
		return fail(p->error, "too many 9P options");
	return 0;
}

static int parse_list(struct parser *p, const char *list)
{
	char *copy = strdup(list);
	char *rest = copy;
	char *token;
	int result = 0;

	if (!copy)
		return fail(p->error, "out of memory");
	while (result == 0 && (token = strsep(&rest, ",")) != NULL)
		result = parse_token(p, token);
	free(copy);
	return result;
}

static int parse_api(struct parser *p, const char *value)
{
	if (!strcmp(value, "auto"))
		p->cfg->api = MOUNT_API_AUTO;
	else if (!strcmp(value, "legacy"))
		p->cfg->api = MOUNT_API_LEGACY;
	else if (!strcmp(value, "fd"))
		p->cfg->api = MOUNT_API_FD;
	else
		return fail(p->error,
			    "invalid --mount-api value '%s' (auto|legacy|fd)",
			    value);
	return 0;
}

/* The value of an option that is not in the same argument. */
static const char *next_argument(struct parser *p, const char *option)
{
	if (p->next >= p->argc) {
		fail(p->error, "%s requires a value", option);
		return NULL;
	}
	return p->argv[p->next++];
}

static int parse_long(struct parser *p, const char *argument)
{
	struct mount_config *cfg = p->cfg;
	const struct helper_option *option;
	const char *value = strchr(argument, '=');
	char name[64];
	size_t length = value ? (size_t)(value - argument) : strlen(argument);
	int takes_value;

	if (length >= sizeof(name))
		return fail(p->error, "unknown option: %s", argument);
	memcpy(name, argument, length);
	name[length] = '\0';
	if (value)
		value++;

	option = find_option(p->spec, name + 2);
	takes_value = option ? option->takes_value :
		      !strcmp(name, "--options") || !strcmp(name, "--mount-api") ||
		      !strcmp(name, "--namespace");
	if (takes_value && !value) {
		value = next_argument(p, name);
		if (!value)
			return -1;
	}
	if (!takes_value && value)
		return fail(p->error, "option %s takes no value", name);
	if (option)
		return set_option(p, option, value);

	if (!strcmp(name, "--help"))
		cfg->action = ACTION_HELP;
	else if (!strcmp(name, "--version"))
		cfg->action = ACTION_VERSION;
	else if (!strcmp(name, "--verbose"))
		cfg->verbose = 1;
	else if (!strcmp(name, "--dry-run") || !strcmp(name, "--fake") ||
		 !strcmp(name, "--no-mount"))
		cfg->fake = 1;
	else if (!strcmp(name, "--read-only"))
		cfg->ms_flags |= MS_RDONLY;
	else if (!strcmp(name, "--read-write"))
		cfg->ms_flags &= ~(unsigned long)MS_RDONLY;
	else if (!strcmp(name, "--sloppy"))
		return 0;
	else if (!strcmp(name, "--options"))
		return parse_list(p, value);
	else if (!strcmp(name, "--mount-api"))
		return parse_api(p, value);
	else if (!strcmp(name, "--namespace"))
		cfg->mount_namespace = value;
	else
		return fail(p->error, "unknown option: %s", argument);
	return 0;
}

/* A cluster such as -sfnv, -oOPTIONS or -o OPTIONS. */
static int parse_short(struct parser *p, const char *argument)
{
	struct mount_config *cfg = p->cfg;
	const char *c;

	for (c = argument + 1; *c; c++) {
		char name[] = { '-', *c, '\0' };
		const char *value;

		switch (*c) {
		case 's':	/* sloppy */
		case 'n':	/* no mtab */
			break;
		case 'f':
			cfg->fake = 1;
			break;
		case 'v':
			cfg->verbose = 1;
			break;
		case 'r':
			cfg->ms_flags |= MS_RDONLY;
			break;
		case 'w':
			cfg->ms_flags &= ~(unsigned long)MS_RDONLY;
			break;
		case 'h':
			cfg->action = ACTION_HELP;
			return 0;
		case 'V':
			cfg->action = ACTION_VERSION;
			return 0;
		case 'o':
		case 't':
		case 'N':
			value = c[1] ? c + 1 : next_argument(p, name);
			if (!value)
				return -1;
			if (*c == 'o')
				return parse_list(p, value);
			if (*c == 'N')
				cfg->mount_namespace = value;
			return 0;	/* -t names this helper */
		default:
			return fail(p->error, "unknown option: %s", name);
		}
	}
	return 0;
}

static int parse_positional(struct parser *p, const char *argument)
{
	if (!p->cfg->source)
		p->cfg->source = argument;
	else if (!p->cfg->target)
		p->cfg->target = argument;
	else
		return fail(p->error, "unexpected extra argument: %s", argument);
	return 0;
}

int mount_config_parse(struct mount_config *cfg, const struct helper_spec *spec,
		       void *settings, int argc, char **argv, struct error *e)
{
	struct parser p = {
		.cfg = cfg, .spec = spec, .settings = settings,
		.argc = argc, .argv = argv, .next = 1, .error = e,
	};
	int only_positional = 0;

	memset(cfg, 0, sizeof(*cfg));
	cfg->ms_flags = spec->ms_flags;

	while (p.next < argc) {
		const char *argument = argv[p.next++];
		int result;

		if (only_positional || argument[0] != '-' || !argument[1])
			result = parse_positional(&p, argument);
		else if (!strcmp(argument, "--"))
			result = 0, only_positional = 1;
		else if (argument[1] == '-')
			result = parse_long(&p, argument);
		else
			result = parse_short(&p, argument);

		if (result != 0)
			return -1;
		if (cfg->action != ACTION_MOUNT)
			return 0;
	}

	if (!cfg->source)
		return fail(e, "missing %s argument", spec->source_kind);
	if (!cfg->target)
		return fail(e, "missing mount point argument");
	return 0;
}

/* ---- data for mount(2) ---------------------------------------------------- */

int mount_config_9p_option(const struct mount_config *cfg, const char *name,
			   const char **value)
{
	size_t length = strlen(name);
	const char *token = cfg->fsdata;
	int found = -1;

	while (*token) {
		size_t size = strcspn(token, ",");

		if (size >= length && !strncmp(token, name, length) &&
		    (size == length || token[length] == '=')) {
			size_t skipped = length + (size > length);

			*value = token + skipped;
			found = (int)(size - skipped);
		}
		token += size;
		token += (*token == ',');
	}
	return found;
}

int mount_config_data(const struct mount_config *cfg,
		      const char *const *defaults, int fd,
		      char *out, size_t outlen, struct error *e)
{
	char descriptors[64];
	int result;

	out[0] = '\0';
	result = list_append(out, outlen, "trans=fd");
	for (; *defaults; defaults++) {
		const char *value;
		char name[32];

		snprintf(name, sizeof(name), "%.*s",
			 (int)strcspn(*defaults, "="), *defaults);
		if (mount_config_9p_option(cfg, name, &value) < 0)
			result |= list_append(out, outlen, *defaults);
	}
	if (cfg->fsdata[0])
		result |= list_append(out, outlen, cfg->fsdata);
	snprintf(descriptors, sizeof(descriptors), "rfdno=%d,wfdno=%d", fd, fd);
	result |= list_append(out, outlen, descriptors);

	return result ? fail(e, "too many 9P options") : 0;
}
