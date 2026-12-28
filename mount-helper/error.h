/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * error.h - text of a failure, passed up to the program that reports it.
 */
#ifndef MOUNT9P_ERROR_H
#define MOUNT9P_ERROR_H

struct error {
	char text[512];
};

/* Describe a failure.  Always returns -1, for "return fail(e, ...)". */
int fail(struct error *e, const char *format, ...)
	__attribute__((format(printf, 2, 3)));

#endif /* MOUNT9P_ERROR_H */
