# Arduino firmware

This directory will contain the microcontroller-side `9P2000` synthetic
filesystem server after the PTY proof of concept establishes the host contract.

The first firmware target should prioritize a small bounded fid table, stable
QIDs, streaming message handling, and simple sensor/control files over broad
protocol coverage.
