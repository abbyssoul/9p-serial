/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_helper.c - unprivileged unit tests for what the mount helpers are made
 * of: option parsing, data for mount(2), TTY configuration (against a private
 * PTY), addresses of servers, and the 9P check (against a scripted server).
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#include "net.h"
#include "options.h"
#include "p9check.h"
#include "tty.h"

static int failures;
static int checks;

#define CHECK(cond, ...)                                                   \
	do {                                                               \
		checks++;                                                  \
		if (!(cond)) {                                             \
			failures++;                                       \
			fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); \
			fprintf(stderr, __VA_ARGS__);                     \
			fprintf(stderr, "\n");                            \
		}                                                         \
	} while (0)

/* ---- options -------------------------------------------------------------- */

/* A helper with one option of each kind. */
struct settings {
	const char *color;
	int loud;
};

static int set_option(void *context, const char *name, const char *value,
		      struct error *e)
{
	struct settings *settings = context;

	if (!strcmp(name, "loud"))
		settings->loud = 1;
	else if (!strcmp(value, "none"))
		return fail(e, "color none is no color");
	else
		settings->color = value;
	return 0;
}

static const struct helper_option options[] = {
	{ "color", 1 }, { "loud", 0 }, { NULL, 0 }
};

static const struct helper_spec spec = {
	.name = "mount.test",
	.source_kind = "device",
	.options = options,
	.ms_flags = MS_NODEV | MS_NOSUID,
	.set = set_option,
};

static struct mount_config cfg;
static struct settings settings;
static struct error error;

/* Parse arguments up to a NULL. */
static int parse(const char *first, ...)
{
	static char name[] = "mount.test";
	char *argv[24] = { name };
	int argc = 1;
	const char *argument;
	va_list ap;

	va_start(ap, first);
	for (argument = first; argument; argument = va_arg(ap, const char *))
		argv[argc++] = (char *)(uintptr_t)argument;
	va_end(ap);

	memset(&settings, 0, sizeof(settings));
	error.text[0] = '\0';
	return mount_config_parse(&cfg, &spec, &settings, argc, argv, &error);
}

static int parse_o(const char *list)
{
	return parse("/dev/x", "/mnt", "-o", list, NULL);
}

static void test_arguments(void)
{
	CHECK(parse("/dev/x", "/mnt", NULL) == 0, "%s", error.text);
	CHECK(!strcmp(cfg.source, "/dev/x"), "source wrong");
	CHECK(!strcmp(cfg.target, "/mnt"), "target wrong");
	CHECK(cfg.ms_flags == spec.ms_flags, "flags 0x%lx", cfg.ms_flags);
	CHECK(cfg.api == MOUNT_API_AUTO, "api should default to auto");
	CHECK(!cfg.fake && !cfg.verbose && !cfg.mount_namespace, "defaults");

	CHECK(parse(NULL) != 0, "no arguments");
	CHECK(strstr(error.text, "device"), "%s", error.text);
	CHECK(parse("/dev/x", NULL) != 0, "no mount point");
	CHECK(parse("/dev/x", "/mnt", "/more", NULL) != 0, "one too many");
	CHECK(parse("--", "-x", "/mnt", NULL) == 0, "%s", error.text);
	CHECK(!strcmp(cfg.source, "-x"), "source after --");
}

static void test_own_options(void)
{
	CHECK(parse_o("color=red,loud") == 0, "%s", error.text);
	CHECK(settings.color && !strcmp(settings.color, "red"), "color");
	CHECK(settings.loud, "loud");
	CHECK(cfg.fsdata[0] == '\0', "leaked to the kernel: %s", cfg.fsdata);

	CHECK(parse("--color", "red", "/dev/x", "--loud", "/mnt", NULL) == 0,
	      "%s", error.text);
	CHECK(settings.color && !strcmp(settings.color, "red"), "--color red");
	CHECK(settings.loud && !strcmp(cfg.target, "/mnt"), "--loud");
	CHECK(parse("--color=blue", "/dev/x", "/mnt", NULL) == 0,
	      "%s", error.text);
	CHECK(settings.color && !strcmp(settings.color, "blue"), "--color=blue");

	CHECK(parse_o("color=red,color=blue") == 0, "%s", error.text);
	CHECK(!strcmp(settings.color, "blue"), "the last one counts");

	CHECK(parse_o("color=none") != 0, "refused by the helper");
	CHECK(!strcmp(error.text, "color none is no color"), "%s", error.text);
	CHECK(parse_o("color") != 0, "value missing");
	CHECK(parse_o("color=") != 0, "value empty");
	CHECK(parse_o("loud=1") != 0, "value not expected");
	CHECK(parse("/dev/x", "/mnt", "--color", NULL) != 0, "value missing");
	CHECK(parse("/dev/x", "/mnt", "--shape", NULL) != 0, "unknown flag");
	CHECK(parse("/dev/x", "/mnt", "-q", NULL) != 0, "unknown flag");
	CHECK(parse("/dev/x", "/mnt", "-o", NULL) != 0, "-o without a list");
	CHECK(parse_o("=x") != 0, "option without a name");
}

static void test_vfs_flags(void)
{
	char text[128];

	CHECK(parse_o("ro,dev,noexec") == 0, "%s", error.text);
	CHECK(cfg.ms_flags == (MS_RDONLY | MS_NOSUID | MS_NOEXEC),
	      "flags 0x%lx", cfg.ms_flags);
	CHECK(cfg.fsdata[0] == '\0', "leaked to the kernel: %s", cfg.fsdata);
	CHECK(parse("/dev/x", "/mnt", "-r", NULL) == 0, "%s", error.text);
	CHECK(cfg.ms_flags & MS_RDONLY, "-r");
	CHECK(parse("/dev/x", "/mnt", "-r", "-o", "rw", NULL) == 0,
	      "%s", error.text);
	CHECK(!(cfg.ms_flags & MS_RDONLY), "rw after -r");

	CHECK(parse_o("remount,ro") != 0, "remount would mount a second time");
	CHECK(parse_o("bind") != 0, "bind");

	ms_flags_string(MS_NODEV | MS_NOSUID | MS_NOEXEC, text, sizeof(text));
	CHECK(!strcmp(text, "nosuid,nodev,noexec"), "%s", text);
	ms_flags_string(0, text, sizeof(text));
	CHECK(!strcmp(text, "none"), "%s", text);
}

/* The way that mount(8) calls its helpers. */
static void test_called_by_mount(void)
{
	CHECK(parse("/dev/x", "/mnt/board", "-sfnv", "-o",
		    "rw,_netdev,nofail,x-systemd.automount,noauto,color=red",
		    "-t", "test", "-N", "/proc/1/ns/mnt", NULL) == 0,
	      "%s", error.text);
	CHECK(!strcmp(cfg.target, "/mnt/board"), "target");
	CHECK(cfg.fake && cfg.verbose, "-f and -v in a cluster");
	CHECK(!strcmp(settings.color, "red"), "color");
	CHECK(cfg.fsdata[0] == '\0', "leaked to the kernel: %s", cfg.fsdata);
	CHECK(cfg.mount_namespace &&
	      !strcmp(cfg.mount_namespace, "/proc/1/ns/mnt"), "namespace");

	CHECK(parse("--help", NULL) == 0 && cfg.action == ACTION_HELP, "help");
	CHECK(parse("-V", NULL) == 0 && cfg.action == ACTION_VERSION, "-V");
}

static void test_mount_data(void)
{
	static const char *const defaults[] = {
		"version=9p2000", "msize=4096", "cache=none", NULL
	};
	char data[MOUNT_DATA_MAX], small[40];
	char many[MOUNT_DATA_MAX + 64];
	const char *value;

	CHECK(parse("/dev/x", "/mnt", NULL) == 0, "%s", error.text);
	CHECK(mount_config_data(&cfg, defaults, 3, data, sizeof(data),
				&error) == 0, "%s", error.text);
	CHECK(!strcmp(data, "trans=fd,version=9p2000,msize=4096,cache=none,"
			    "rfdno=3,wfdno=3"), "%s", data);

	/* A name that only starts like a default does not replace it. */
	CHECK(parse_o("msize=8192,cachetag=x,rfdno=99,wfdno=99,trans=tcp") == 0,
	      "%s", error.text);
	CHECK(mount_config_data(&cfg, defaults, 7, data, sizeof(data),
				&error) == 0, "%s", error.text);
	CHECK(!strcmp(data, "trans=fd,version=9p2000,cache=none,msize=8192,"
			    "cachetag=x,rfdno=7,wfdno=7"), "%s", data);
	CHECK(mount_config_data(&cfg, defaults, 7, small, sizeof(small),
				&error) != 0, "must not be cut short");

	CHECK(parse_o("uname=a,uname=bcd,posixacl") == 0, "%s", error.text);
	CHECK(mount_config_9p_option(&cfg, "uname", &value) == 3 &&
	      !strncmp(value, "bcd", 3), "last uname");
	CHECK(mount_config_9p_option(&cfg, "posixacl", &value) == 0, "flag");
	CHECK(mount_config_9p_option(&cfg, "una", &value) == -1, "part");

	memset(many, 'a', sizeof(many) - 1);
	many[sizeof(many) - 1] = '\0';
	CHECK(parse_o(many) != 0, "too much for mount(2)");
}

static void test_numbers(void)
{
	unsigned long value;

	CHECK(parse_number("5640", 1, 65535, &value) == 0 && value == 5640,
	      "5640");
	CHECK(parse_number("65536", 1, 65535, &value) != 0, "above the limit");
	CHECK(parse_number("0", 1, 65535, &value) != 0, "below the limit");
	CHECK(parse_number("-1", 0, ~0UL, &value) != 0, "negative");
	CHECK(parse_number("12x", 0, 100, &value) != 0, "text after it");
	CHECK(parse_number("", 0, 100, &value) != 0, "empty");
}

/* ---- TTY ------------------------------------------------------------------ */

static void test_baud(void)
{
	unsigned long baud = 0;

	CHECK(tty_parse_baud("115200", &baud, &error) == 0 && baud == 115200,
	      "115200");
	CHECK(tty_parse_baud("123", &baud, &error) != 0, "unsupported rate");
	CHECK(tty_parse_baud("abc", &baud, &error) != 0, "not a number");
}

static void test_tty_configure(void)
{
	struct tty_settings tty = { .baud = 115200, .rtscts = 1 };
	struct tty_report r;
	char name[256];
	int slave, master = posix_openpt(O_RDWR | O_NOCTTY);

	if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 ||
	    ptsname_r(master, name, sizeof(name)) != 0) {
		fprintf(stderr, "SKIP tty test: no PTY\n");
		return;
	}

	slave = tty_open(name, &error);
	CHECK(slave >= 0, "tty_open(%s): %s", name, error.text);
	if (slave < 0) {
		close(master);
		return;
	}
	CHECK(tty_configure(slave, &tty, &error) == 0, "%s", error.text);
	CHECK(tty_is_raw(slave), "tty not raw after configure");
	CHECK(tty_report_get(slave, &r) == 0, "report_get failed");
	CHECK(!r.echo, "echo still on");
	CHECK(!r.icanon, "canonical still on");
	CHECK(!r.ixon && !r.ixoff, "software flow control still on");
	CHECK(r.cs8 && !r.parenb && !r.cstopb, "not 8N1");
	CHECK(r.crtscts, "rtscts not applied");
	CHECK(r.ospeed == 115200, "baud not applied: %lu", r.ospeed);

	close(slave);
	close(master);
}

/* ---- servers -------------------------------------------------------------- */

static void check_remote(const char *source, const char *host, const char *path)
{
	struct remote remote;
	int result = remote_parse(source, &remote, &error);

	if (!host) {
		CHECK(result != 0, "%s should be refused", source);
		return;
	}
	CHECK(result == 0, "%s: %s", source, error.text);
	CHECK(!strcmp(remote.host, host) && !strcmp(remote.path, path),
	      "%s: host '%s' path '%s'", source, remote.host, remote.path);
}

static void test_remote(void)
{
	char name[2000];

	check_remote("server", "server", "");
	check_remote("server:/", "server", "/");
	check_remote("server.example.org:/a:b", "server.example.org", "/a:b");
	check_remote("192.0.2.1:/files", "192.0.2.1", "/files");
	check_remote("[2001:db8::1]:/files", "2001:db8::1", "/files");
	check_remote("[fe80::1%eth0]", "fe80::1%eth0", "");

	check_remote("", NULL, NULL);
	check_remote(":/files", NULL, NULL);
	check_remote("server:", NULL, NULL);
	check_remote("server:5640", NULL, NULL);
	check_remote("server/files", NULL, NULL);
	check_remote("2001:db8::1:/files", NULL, NULL);
	check_remote("[2001:db8::1", NULL, NULL);
	check_remote("[2001:db8::1]files", NULL, NULL);
	check_remote("[server]:/files", NULL, NULL);
	check_remote("[]:/files", NULL, NULL);
	check_remote("-server:/files", NULL, NULL);

	memset(name, 'a', sizeof(name) - 1);
	name[sizeof(name) - 1] = '\0';
	check_remote(name, NULL, NULL);
}

/* ---- 9P check ------------------------------------------------------------- */

/* A server that says what it is told to, whatever it is asked. */
struct script {
	const char *answers;
	size_t size, position;
	char asked[512];
	size_t asked_size;
};

static int script_read(void *context, void *data, size_t size, struct error *e)
{
	struct script *s = context;

	if (size > s->size - s->position)
		return fail(e, "script ended");
	memcpy(data, s->answers + s->position, size);
	s->position += size;
	return 0;
}

static int script_write(void *context, const void *data, size_t size,
			struct error *e)
{
	struct script *s = context;

	if (size > sizeof(s->asked) - s->asked_size)
		return fail(e, "script is full");
	memcpy(s->asked + s->asked_size, data, size);
	s->asked_size += size;
	return 0;
}

static struct script script;
static struct p9_request request;

static int check_9p(const char *answers, size_t size)
{
	struct p9_stream stream = { script_read, script_write, &script };

	memset(&script, 0, sizeof(script));
	script.answers = answers;
	script.size = size;
	request = (struct p9_request){ "9p2000.L", 65536, "me", "/files" };
	error.text[0] = '\0';
	return p9_check(&stream, &request, &error);
}
#define CHECK_9P(answers) check_9p(answers, sizeof(answers) - 1)

#define RVERSION_L "\x15\0\0\0\x65\xff\xff\0\x20\0\0\x08\0" "9P2000.L"
#define RVERSION   "\x13\0\0\0\x65\xff\xff\0\x20\0\0\x06\0" "9P2000"
#define RATTACH    "\x14\0\0\0\x69\x01\0\x80\0\0\0\0\x01\0\0\0\0\0\0\0"

static void test_9p_accepted(void)
{
	static const char asked[] =
		"\x15\0\0\0\x64\xff\xff\0\0\x01\0\x08\0" "9P2000.L"
		"\x1f\0\0\0\x68\x01\0\0\0\0\0\xff\xff\xff\xff\x02\0me"
		"\x06\0/files\xff\xff\xff\xff";

	CHECK(CHECK_9P(RVERSION_L RATTACH) == 0, "%s", error.text);
	CHECK(request.msize == 8192, "msize %u", request.msize);
	CHECK(script.position == script.size, "answers left");
	CHECK(script.asked_size == sizeof(asked) - 1 &&
	      !memcmp(script.asked, asked, sizeof(asked) - 1), "requests wrong");

	/* A server without extensions gets no number of the user. */
	CHECK(CHECK_9P(RVERSION RATTACH) == 0, "%s", error.text);
	CHECK(script.asked_size == sizeof(asked) - 5 &&
	      script.asked[21] == 0x1b, "attach for plain 9P2000 wrong");
}

static void test_9p_refused(void)
{
	CHECK(CHECK_9P(RVERSION_L "\x0b\0\0\0\x07\x01\0\x0d\0\0\0") != 0, "Rlerror");
	CHECK(!strcmp(error.text, "the server refuses user 'me' the tree "
				  "'/files': Permission denied"),
	      "%s", error.text);
	CHECK(CHECK_9P(RVERSION "\x0d\0\0\0\x6b\x01\0\x04\0no\x1b!") != 0,
	      "Rerror");
	CHECK(strstr(error.text, ": no?!"), "%s", error.text);
	CHECK(CHECK_9P("\x14\0\0\0\x65\xff\xff\0\x20\0\0\x07\0unknown") != 0,
	      "unknown version");
	CHECK(strstr(error.text, "version"), "%s", error.text);
}

/* What a broken or hostile server may say. */
static void test_9p_nonsense(void)
{
	size_t i;

	CHECK(CHECK_9P("HTTP/1.1 400 Bad Request\r\n") != 0, "HTTP");
	CHECK(strstr(error.text, "does not speak 9P"), "%s", error.text);
	CHECK(CHECK_9P("\x06\0\0\0\x65\xff\xff") != 0, "size too small");
	CHECK(CHECK_9P("\x07\0\0\0\x65\xff\xff") != 0, "without fields");
	CHECK(CHECK_9P("\x15\0\0\0\x65\x01\0\0\x20\0\0\x08\0" "9P2000.L") != 0,
	      "tag of another request");
	CHECK(CHECK_9P("\x15\0\0\0\x65\xff\xff\0\x20\0\0\xff\xff" "9P2000.L") != 0,
	      "string longer than its message");
	CHECK(CHECK_9P("\x15\0\0\0\x65\xff\xff\0\0\x02\0\x08\0" "9P2000.L"
		       RATTACH) != 0,
	      "larger msize than asked for");
	CHECK(CHECK_9P(RVERSION "\x09\0\0\0\x6b\x01\0\x50\0") != 0,
	      "error text longer than its message");
	CHECK(CHECK_9P(RVERSION_L "\x07\0\0\0\x07\x01\0") != 0,
	      "error without a code");

	for (i = 0; i < sizeof(RVERSION_L RATTACH) - 1; i++)
		CHECK(check_9p(RVERSION_L RATTACH, i) != 0,
		      "ended after %zu bytes", i);
}

int main(void)
{
	test_arguments();
	test_own_options();
	test_vfs_flags();
	test_called_by_mount();
	test_mount_data();
	test_numbers();
	test_baud();
	test_tty_configure();
	test_remote();
	test_9p_accepted();
	test_9p_refused();
	test_9p_nonsense();

	printf("%d checks, %d failures\n", checks, failures);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
