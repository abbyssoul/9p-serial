# Integration tests

This directory will contain end-to-end tests that create a PTY pair, start the
test server, mount through `mount.9pserial`, exercise filesystem operations,
and unmount cleanly.

Tests requiring mount privileges must detect unavailable capabilities and
report a clear skip rather than failing mysteriously.
