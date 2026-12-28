/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * tty.c - device open and termios configuration for mount.9pserial.
 */
#define _GNU_SOURCE
#include "tty.h"

#include "options.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static const struct {
	unsigned long baud;
	speed_t speed;
} speed_table[] = {
	{ 1200, B1200 },     { 2400, B2400 },     { 4800, B4800 },
	{ 9600, B9600 },     { 19200, B19200 },   { 38400, B38400 },
	{ 57600, B57600 },   { 115200, B115200 }, { 230400, B230400 },
	{ 460800, B460800 }, { 500000, B500000 }, { 576000, B576000 },
	{ 921600, B921600 }, { 1000000, B1000000 }, { 1152000, B1152000 },
	{ 1500000, B1500000 }, { 2000000, B2000000 }, { 2500000, B2500000 },
	{ 3000000, B3000000 }, { 3500000, B3500000 }, { 4000000, B4000000 },
};

#define SPEED_COUNT (sizeof(speed_table) / sizeof(speed_table[0]))

static int speed_of(unsigned long baud, speed_t *speed)
{
	size_t i;

	for (i = 0; i < SPEED_COUNT; i++) {
		if (speed_table[i].baud == baud) {
			*speed = speed_table[i].speed;
			return 0;
		}
	}
	return -1;
}

int tty_parse_baud(const char *text, unsigned long *baud, struct error *e)
{
	speed_t speed;

	if (parse_number(text, 1, 100000000, baud) != 0)
		return fail(e, "invalid baud rate: %s", text);
	if (speed_of(*baud, &speed) != 0)
		return fail(e, "unsupported baud rate: %lu", *baud);
	return 0;
}

int tty_open(const char *path, struct error *e)
{
	int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return fail(e, "cannot open device '%s': %s",
			    path, strerror(errno));
	if (!isatty(fd)) {
		close(fd);
		return fail(e, "device '%s' is not a terminal (serial/PTY expected)",
			    path);
	}
	return fd;
}

int tty_configure(int fd, const struct tty_settings *settings, struct error *e)
{
	struct termios t;
	speed_t speed;

	if (tcgetattr(fd, &t) != 0)
		return fail(e, "tcgetattr failed: %s", strerror(errno));

	/* Start from a clean raw baseline, then be explicit about 8N1. */
	cfmakeraw(&t);

	t.c_cflag |= CLOCAL | CREAD;	/* ignore modem lines, enable receiver */
	t.c_cflag &= ~(tcflag_t)CSIZE;
	t.c_cflag |= CS8;		/* 8 data bits */
	t.c_cflag &= ~(tcflag_t)PARENB;	/* no parity */
	t.c_cflag &= ~(tcflag_t)CSTOPB;	/* one stop bit */

	/* 9P payloads carry arbitrary bytes: software flow control must be off. */
	t.c_iflag &= ~(tcflag_t)(IXON | IXOFF | IXANY);
	t.c_iflag &= ~(tcflag_t)(INLCR | IGNCR | ICRNL | ISTRIP | INPCK |
				 IGNBRK | BRKINT | PARMRK);

	/* No echo, no canonical mode, no signals, no output processing. */
	t.c_lflag &= ~(tcflag_t)(ECHO | ECHOE | ECHOK | ECHONL | ICANON |
				 ISIG | IEXTEN);
	t.c_oflag &= ~(tcflag_t)OPOST;

	if (settings->rtscts)
		t.c_cflag |= CRTSCTS;
	else
		t.c_cflag &= ~(tcflag_t)CRTSCTS;

	/* Fully non-blocking reads; the kernel transport polls the descriptor. */
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;

	if (settings->baud) {
		if (speed_of(settings->baud, &speed) != 0 ||
		    cfsetispeed(&t, speed) != 0 || cfsetospeed(&t, speed) != 0)
			return fail(e, "cannot set baud rate %lu", settings->baud);
	}

	if (tcsetattr(fd, TCSANOW, &t) != 0)
		return fail(e, "tcsetattr failed: %s", strerror(errno));

	/*
	 * tcsetattr succeeds if *any* requested change took effect, so read the
	 * settings back and confirm the essentials really hold.
	 */
	if (!tty_is_raw(fd))
		return fail(e, "device did not accept raw 8N1 configuration");

	if (settings->exclusive && ioctl(fd, TIOCEXCL) != 0)
		return fail(e, "cannot set exclusive mode: %s", strerror(errno));

	/* What came before, such as boot messages, is no 9P. */
	if (tcflush(fd, TCIOFLUSH) != 0)
		return fail(e, "tcflush failed: %s", strerror(errno));

	return 0;
}

int tty_report_get(int fd, struct tty_report *report)
{
	struct termios t;
	size_t i;

	if (tcgetattr(fd, &t) != 0)
		return -1;

	memset(report, 0, sizeof(*report));
	report->echo = (t.c_lflag & ECHO) ? 1 : 0;
	report->icanon = (t.c_lflag & ICANON) ? 1 : 0;
	report->isig = (t.c_lflag & ISIG) ? 1 : 0;
	report->ixon = (t.c_iflag & IXON) ? 1 : 0;
	report->ixoff = (t.c_iflag & IXOFF) ? 1 : 0;
	report->opost = (t.c_oflag & OPOST) ? 1 : 0;
	report->cs8 = ((t.c_cflag & CSIZE) == CS8) ? 1 : 0;
	report->parenb = (t.c_cflag & PARENB) ? 1 : 0;
	report->cstopb = (t.c_cflag & CSTOPB) ? 1 : 0;
	report->crtscts = (t.c_cflag & CRTSCTS) ? 1 : 0;

	for (i = 0; i < SPEED_COUNT; i++) {
		if (speed_table[i].speed == cfgetospeed(&t))
			report->ospeed = speed_table[i].baud;
	}
	return 0;
}

int tty_is_raw(int fd)
{
	struct tty_report r;

	if (tty_report_get(fd, &r) != 0)
		return 0;
	return !r.echo && !r.icanon && !r.ixon && !r.ixoff && !r.opost &&
	       r.cs8 && !r.parenb && !r.cstopb;
}
