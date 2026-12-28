# SPDX-License-Identifier: GPL-2.0-or-later
# Top-level convenience wrapper.  TLS=no leaves out mount.9ps.

PYTHON ?= python3

.PHONY: all check test test-integration test-vm clean

# Build the mount helpers.
all:
	$(MAKE) -C mount-helper

# Unprivileged C unit tests.
check:
	$(MAKE) -C mount-helper check

# Full integration suite (protocol + PTY transport; privileged mount tests
# skip automatically unless run as root on a 9P-capable kernel).
test test-integration: all
	$(PYTHON) tests/integration/test_integration.py
ifneq ($(TLS),no)
	$(PYTHON) tests/integration/test_9ps.py
endif

# The same as root in a virtual machine, with real mounts.  See tests/vm.
test-vm:
	tests/vm/run.sh

clean:
	$(MAKE) -C mount-helper clean
