/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "p9check.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

enum {
	Tversion = 100, Rversion = 101,
	Tattach = 104, Rattach = 105,
	Rlerror = 7, Rerror = 107,
	HEADER = 7,		/* size[4] type[1] tag[2] */
	MESSAGE_MAX = 4096,	/* more than any message here needs */
	NOTAG = 0xffff
};

#define NOFID 0xffffffffU

struct message {
	unsigned char data[MESSAGE_MAX];
	size_t size;		/* so far, or in total when received */
	size_t position;	/* of the next field to read */
	int is_bad;		/* a field did not fit */
};

static void put_number(struct message *m, uint32_t value, size_t bytes)
{
	if (bytes > sizeof(m->data) - m->size) {
		m->is_bad = 1;
		return;
	}
	while (bytes--) {
		m->data[m->size++] = (unsigned char)value;
		value >>= 8;
	}
}

static void put_string(struct message *m, const char *text)
{
	size_t length = strlen(text);

	put_number(m, (uint32_t)length, 2);
	if (m->is_bad || length > sizeof(m->data) - m->size) {
		m->is_bad = 1;
		return;
	}
	memcpy(m->data + m->size, text, length);
	m->size += length;
}

static uint32_t get_number(struct message *m, size_t bytes)
{
	uint32_t value = 0;
	size_t i;

	if (bytes > m->size - m->position) {
		m->is_bad = 1;
		return 0;
	}
	for (i = 0; i < bytes; i++)
		value |= (uint32_t)m->data[m->position++] << (8 * i);
	return value;
}

/* Text from a server ends up on a terminal: keep it to one printable line. */
static void get_string(struct message *m, char *text, size_t size)
{
	size_t length = get_number(m, 2);
	size_t i;

	text[0] = '\0';
	if (m->is_bad || length > m->size - m->position) {
		m->is_bad = 1;
		return;
	}
	for (i = 0; i < length && i + 1 < size; i++) {
		unsigned char c = m->data[m->position + i];

		text[i] = isprint(c) ? (char)c : '?';
	}
	text[i] = '\0';
	m->position += length;
}

static void start(struct message *m, int type, unsigned int tag)
{
	memset(m, 0, sizeof(*m));
	put_number(m, 0, 4);
	put_number(m, (uint32_t)type, 1);
	put_number(m, tag, 2);
}

/* Send a request and receive its response in the same place. */
static int exchange(const struct p9_stream *stream, struct message *m,
		    unsigned int tag, struct error *e)
{
	size_t size = m->size;

	if (m->is_bad)
		return fail(e, "9P: the names are too long");
	m->size = 0;
	put_number(m, (uint32_t)size, 4);
	if (stream->write(stream->connection, m->data, size, e) != 0)
		return -1;

	memset(m, 0, sizeof(*m));
	if (stream->read(stream->connection, m->data, HEADER, e) != 0)
		return -1;
	m->size = HEADER;
	size = get_number(m, 4);
	if (size < HEADER || size > sizeof(m->data))
		return fail(e, "the server does not speak 9P");
	if (stream->read(stream->connection, m->data + HEADER,
			 size - HEADER, e) != 0)
		return -1;
	m->size = size;
	m->position = HEADER;
	if ((m->data[5] | m->data[6] << 8) != (int)tag)
		return fail(e, "the server does not speak 9P");
	return 0;
}

static int refused(struct message *m, const char *what, struct error *e)
{
	char text[256];
	uint32_t code;

	switch (m->data[4]) {
	case Rerror:
		get_string(m, text, sizeof(text));
		break;
	case Rlerror:
		code = get_number(m, 4);
		snprintf(text, sizeof(text), "%s",
			 code < 4096 ? strerror((int)code) : "unknown error");
		break;
	default:
		m->is_bad = 1;
	}
	if (m->is_bad)
		return fail(e, "the server does not speak 9P");
	return fail(e, "the server refuses %s: %s", what, text);
}

int p9_check(const struct p9_stream *stream, struct p9_request *request,
	     struct error *e)
{
	struct message m;
	char version[32], what[400];
	uint32_t msize;

	/* The option has a small letter where the protocol has not. */
	snprintf(version, sizeof(version), "%s", request->version);
	if (!strncmp(version, "9p", 2))
		version[1] = 'P';

	start(&m, Tversion, NOTAG);
	put_number(&m, request->msize, 4);
	put_string(&m, version);
	if (exchange(stream, &m, NOTAG, e) != 0)
		return -1;
	if (m.data[4] != Rversion)
		return refused(&m, "the version", e);
	msize = get_number(&m, 4);
	get_string(&m, version, sizeof(version));
	if (m.is_bad || msize > request->msize)
		return fail(e, "the server does not speak 9P");
	if (strncmp(version, "9P2000", 6))
		return fail(e, "the server does not support version %s",
			    request->version);
	request->msize = msize;

	start(&m, Tattach, 1);
	put_number(&m, 0, 4);
	put_number(&m, NOFID, 4);
	put_string(&m, request->uname);
	put_string(&m, request->aname);
	if (!strcmp(version, "9P2000.L") || !strcmp(version, "9P2000.u"))
		put_number(&m, NOFID, 4);	/* no numeric user */
	if (exchange(stream, &m, 1, e) != 0)
		return -1;
	if (m.data[4] != Rattach) {
		snprintf(what, sizeof(what), "user '%s' the tree '%s'",
			 request->uname, request->aname);
		return refused(&m, what, e);
	}
	return 0;
}
