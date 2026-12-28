/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * tty.h - open and configure a serial/PTY device for raw 9P byte streaming.
 *
 * These functions are the only ones that touch a real device.  They are kept
 * apart from mount(2) so that TTY configuration can be tested over a PTY
 * without any privilege.
 */
#ifndef MOUNT9P_TTY_H
#define MOUNT9P_TTY_H

#include "error.h"

struct tty_settings {
	unsigned long baud;	/* 0 leaves the rate as it is */
	int rtscts;		/* hardware flow control */
	int exclusive;		/* refuse further opens (TIOCEXCL) */
};

/* Parse a baud rate that termios supports. */
int tty_parse_baud(const char *text, unsigned long *baud, struct error *e);

/*
 * Open path with O_RDWR | O_NOCTTY | O_NONBLOCK and verify it is a terminal.
 * Returns the descriptor (>= 0) or -1.
 */
int tty_open(const char *path, struct error *e);

/*
 * Apply raw 8N1 mode: no echo, no canonical processing, no IXON/IXOFF, CS8,
 * no parity, one stop bit, plus the baud rate, optional CRTSCTS, and optional
 * TIOCEXCL.  Drops what was received or waits to be sent.  Returns 0 or -1.
 */
int tty_configure(int fd, const struct tty_settings *settings, struct error *e);

/* Read-back view of the effective line settings, for diagnostics and tests. */
struct tty_report {
	int echo;	/* ECHO */
	int icanon;	/* ICANON */
	int isig;	/* ISIG */
	int ixon;	/* IXON */
	int ixoff;	/* IXOFF */
	int opost;	/* OPOST */
	int cs8;	/* CSIZE == CS8 */
	int parenb;	/* PARENB */
	int cstopb;	/* CSTOPB */
	int crtscts;	/* CRTSCTS */
	unsigned long ospeed;	/* decoded output baud, 0 if unknown */
};

/* Populate report from the device's current termios.  Returns 0 on success. */
int tty_report_get(int fd, struct tty_report *report);

/*
 * Convenience predicate used by tests: 1 if fd is configured the way
 * tty_configure() intends (raw, no echo, no flow-by-XON, 8N1).
 */
int tty_is_raw(int fd);

#endif /* MOUNT9P_TTY_H */
