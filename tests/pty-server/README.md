# PTY 9P server

This directory will contain a minimal host-side `9P2000` server used to test
the Linux client over a pseudo-terminal without Arduino hardware.

The test server should support deliberate fragmentation, malformed responses,
hangup, and small negotiated message sizes in addition to the basic synthetic
filesystem operations listed in `../../docs/plan.md`.
