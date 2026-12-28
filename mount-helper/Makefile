# SPDX-License-Identifier: GPL-2.0-or-later
# Makefile for the mount helpers mount.9pserial and mount.9ps.
#
# Targets:
#   all       build the helpers (default)
#   check     build and run the unprivileged unit tests
#   install   install the binaries, mount(8) helper entries and man pages
#   uninstall remove only the files this project installed
#   clean     remove build artefacts
#
# TLS=no builds mount.9pserial only, which needs nothing but the C library.
# Staging / packaging overrides: DESTDIR, PREFIX, MOUNT_HELPER_DIR.

VERSION      ?= 0.2.0
TLS          ?= yes

CC           ?= cc
PKG_CONFIG   ?= pkg-config
WARNFLAGS    := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion \
                -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 \
                -Wold-style-definition
# mount.9ps talks to the network as root for a moment: harden it by default.
CFLAGS       ?= -O2 -g -fstack-protector-strong -U_FORTIFY_SOURCE \
                -D_FORTIFY_SOURCE=2 -fPIE
LDFLAGS      ?= -pie -Wl,-z,relro,-z,now
CPPFLAGS     += -DMOUNT9P_VERSION=\"$(VERSION)\"
ALL_CFLAGS    = $(WARNFLAGS) $(CFLAGS)

# Installation layout.
PREFIX          ?= /usr/local
SBINDIR         ?= $(PREFIX)/sbin
MANDIR          ?= $(PREFIX)/share/man
MAN8DIR         ?= $(MANDIR)/man8
# Directory in which mount(8) looks for external helpers.  Set empty to skip
# creating the entries there (e.g. per-user installs).
MOUNT_HELPER_DIR ?= /sbin

INSTALL         ?= install

SHARED_OBJS      = error.o options.o mount.o
SERIAL_OBJS      = mount_9pserial.o tty.o $(SHARED_OBJS)
TLS_OBJS         = mount_9ps.o net.o tls.o p9check.o relay.o $(SHARED_OBJS)

BINS             = mount.9pserial
TESTS            = test_helper
ifneq ($(TLS),no)
BINS            += mount.9ps
TESTS           += test_relay
SSL_CFLAGS      := $(shell $(PKG_CONFIG) --cflags 'openssl >= 3.0')
SSL_LIBS        := $(shell $(PKG_CONFIG) --libs 'openssl >= 3.0')
endif

.PHONY: all check install uninstall clean

all: $(BINS)

mount.9pserial: $(SERIAL_OBJS)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $^

mount.9ps: $(TLS_OBJS)
	@[ -n "$(SSL_LIBS)" ] || { echo "mount.9ps needs OpenSSL 3 and its" \
		"headers. TLS=no builds without it" >&2; exit 1; }
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $^ $(SSL_LIBS)

test_helper: test_helper.o tty.o net.o p9check.o $(SHARED_OBJS)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $^

test_relay: test_relay.o relay_often.o tls.o error.o
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $^ $(SSL_LIBS)

# The relay, but with new keys all the time instead of every 64 GB.
relay_often.o: relay.c
	$(CC) $(ALL_CFLAGS) $(CPPFLAGS) $(SSL_CFLAGS) -DRECORDS_PER_KEY=3 -c -o $@ $<

%.o: %.c
	$(CC) $(ALL_CFLAGS) $(CPPFLAGS) $(SSL_CFLAGS) -c -o $@ $<

$(SERIAL_OBJS) $(TLS_OBJS) test_helper.o test_relay.o relay_often.o: \
	$(wildcard *.h) Makefile

check: $(TESTS)
	@set -e; for test in $(TESTS); do echo "$$test:"; ./$$test; done

# An entry for mount(8) is a link to the binary.  It is not made if it is
# disabled, or if both directories are the same one, also by way of a link
# between them.  Nothing that belongs to somebody else is touched.
ENTRY_DIR = $(DESTDIR)$(MOUNT_HELPER_DIR)
HAS_ENTRIES = [ -n "$(MOUNT_HELPER_DIR)" ] && \
	! [ "$(ENTRY_DIR)" -ef "$(DESTDIR)$(SBINDIR)" ]

install: all
	$(INSTALL) -d "$(DESTDIR)$(SBINDIR)" "$(DESTDIR)$(MAN8DIR)"
	@set -e; if [ -n "$(MOUNT_HELPER_DIR)" ]; then \
		$(INSTALL) -d "$(ENTRY_DIR)"; fi; \
	if $(HAS_ENTRIES); then for bin in $(BINS); do \
		entry="$(ENTRY_DIR)/$$bin"; \
		case "$$(readlink "$$entry" || true)" in \
		*/$$bin) ;; \
		*) if [ -e "$$entry" ] || [ -L "$$entry" ]; then \
			echo "refusing to overwrite unrelated $$entry" >&2; \
			exit 1; fi ;; \
		esac; done; fi
	@set -e; for bin in $(BINS); do \
		$(INSTALL) -m 0755 $$bin "$(DESTDIR)$(SBINDIR)/$$bin"; \
		$(INSTALL) -m 0644 $$bin.8 "$(DESTDIR)$(MAN8DIR)/$$bin.8"; \
		echo "installed $(DESTDIR)$(SBINDIR)/$$bin"; \
		if $(HAS_ENTRIES); then \
			ln -sf "$(SBINDIR)/$$bin" "$(ENTRY_DIR)/$$bin"; \
			echo "linked $(ENTRY_DIR)/$$bin"; \
		fi; done

# Removes both helpers, whatever TLS is now.
uninstall:
	@for bin in mount.9pserial mount.9ps; do \
		entry="$(ENTRY_DIR)/$$bin"; \
		if $(HAS_ENTRIES); then \
			case "$$(readlink "$$entry" || true)" in \
			*/$$bin) rm -f "$$entry"; echo "removed $$entry" ;; \
			*) if [ -e "$$entry" ] || [ -L "$$entry" ]; then \
				echo "leaving unrelated $$entry in place" >&2; \
			   fi ;; \
			esac; \
		fi; \
		rm -f "$(DESTDIR)$(SBINDIR)/$$bin" \
			"$(DESTDIR)$(MAN8DIR)/$$bin.8"; \
	done

clean:
	rm -f mount.9pserial mount.9ps test_helper test_relay *.o
