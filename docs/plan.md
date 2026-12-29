# Mounting a 9P Filesystem over a Serial Device

Project repository: <https://github.com/abbyssoul/9p-serial>

## Goal

Mount a synthetic filesystem served by an Arduino or similar development
board over a serial device such as `/dev/ttyACM0`, `/dev/ttyUSB0`, or
`/dev/ttyS*`.

The intended user experience is approximately:

```sh
mount -t 9pserial /dev/ttyACM0 /mnt/board \
    -o baud=115200,msize=4096
```

The first implementation should reuse the existing 9P file-descriptor
transport. A dedicated kernel serial transport is not required unless a later
requirement calls for early-boot mounting, kernel-managed framing, or automatic
reconnection.

## Recommended architecture

```text
mount.9pserial
  |-- open the serial device read/write
  |-- configure raw mode, baud rate, parity, and flow control
  `-- pass the open file descriptor to the 9P mount
                |
                v
         Linux 9P trans=fd
                |
          raw 9P byte stream
                |
                v
         Arduino 9P server
```

TTY policy belongs in userspace. In particular, baud rate, parity, flow
control, DTR/reset behavior, device permissions, and stable udev names should
not become 9P kernel mount options.

## Existing kernel support

The existing `trans=fd` transport already:

- accepts separate readable and writable file descriptors through `rfdno` and
  `wfdno`;
- retains kernel references to the corresponding files;
- uses `kernel_read()`, `kernel_write()`, and `poll()`;
- sets the file descriptions to nonblocking mode; and
- reconstructs complete 9P messages from the length-prefixed byte stream.

Relevant code:

- `fs/9p/v9fs.c`: mount parameter definitions and parsing;
- `fs/9p/vfs_super.c`: filesystem context setup and cleanup;
- `net/9p/trans_fd.c`: FD, TCP, and Unix-socket transports;
- `net/9p/client.c`: version negotiation, request handling, and `msize`
  validation;
- `include/net/9p/client.h`: mount context and FD option structures; and
- `Documentation/filesystems/9p.rst`: public 9P mount documentation.

## Milestone 1: zero-kernel-change proof of concept

Status: implemented; automated non-privileged and PTY-transport tests pass. The
real kernel end-to-end mount test is implemented and skips cleanly where mount
privilege or 9P kernel support is unavailable (see the note at the end of this
section).

Build a small `mount.9pserial` helper that:

1. Opens the device with `O_RDWR | O_NOCTTY | O_NONBLOCK`.
2. Configures it with termios:
   - raw mode and 8N1;
   - no echo or canonical processing;
   - no `IXON`/`IXOFF`, because arbitrary 9P bytes may contain XON/XOFF;
   - optional `CRTSCTS` hardware flow control;
   - the requested baud rate; and
   - optional `TIOCEXCL` ownership.
3. Mounts filesystem type `9p` with options similar to:

   ```text
   trans=fd,rfdno=<fd>,wfdno=<fd>,version=9p2000,msize=4096,cache=none,access=any
   ```

4. Uses `MS_NODEV | MS_NOSUID | MS_NOEXEC` by default.
5. Closes its userspace descriptor after the mount succeeds; the kernel has
   acquired its own references during `mount(2)`.

Start with the original `9P2000` dialect. It is simpler for constrained
firmware than `9P2000.L` and is sufficient for a basic synthetic filesystem.

The first test server should run against a pseudo-terminal pair. Real Arduino
hardware should only be introduced after the host-side stream behavior is
reproducible in an automated test.

Deliverables:

- an installable mount helper with direct-run, `make check`, install,
  uninstall, manual-page, and staged-package support as defined in
  `docs/install.md`;
- a PTY-based 9P test server;
- successful `mount`, `ls`, `stat`, `cat`, write, and `umount` operations; and
- a documented command line for real serial hardware.

### Implementation notes

Delivered:

- `mount-helper/` — C helper (`options`/`tty`/`mount`/`mount_9pserial` separated
  for testability), `Makefile` (`all`/`check`/`install`/`uninstall` with
  `DESTDIR`/`PREFIX`/`MOUNT_HELPER_DIR`), `mount.9pserial(8)`, and a warning
  when `--mount-api=fd` is requested (Phase 1 uses the legacy path).
- `tests/pty-server/p9server.py` — stdlib-only 9P2000 server (Tversion,
  Tattach, Twalk, Topen, Tread, Twrite, Tclunk, Tstat, Twstat, Tflush; Rerror
  otherwise) with a read-only file, a read/write control file, stable QIDs, a
  bounded fid table, response fragmentation, hangup, and safe malformed/
  oversized rejection.
- `tests/integration/test_integration.py` — option/TTY, protocol, real-PTY
  transport, and privileged mount groups.

Verified without privilege in the development environment: the helper builds
warning-clean; `make check` passes; the protocol and real-PTY-transport tests
pass (including one-byte fragmentation); staged install/uninstall behaves and
refuses to clobber an unrelated helper.

Verified as root in a virtual machine with Linux 6.17 (`tests/vm/run.sh`): the
real `mount(2)` end to end, through a PTY, with one-byte fragments and with a
hangup. This found one gap in the server: Linux sends `Twstat` to truncate a
file when a shell writes to it. Not verified: a real serial device.

## Milestone 2: typed file descriptors in the kernel mount API

Status: not started.

The current 9P parser declares `rfdno` and `wfdno` as ordinary integer
parameters. This works with the legacy single-call `mount(2)` API, but using
numeric descriptor values across separate `fsconfig()` and
`FSCONFIG_CMD_CREATE` calls creates a descriptor-close/reuse window.

Proposed kernel changes:

1. Add a typed `fd` parameter for the common bidirectional case.
2. Optionally add typed `rfd` and `wfd` parameters for split channels.
3. Define the new parameters with `fsparam_fd()`.
4. Retain `rfdno` and `wfdno` as compatibility aliases for legacy callers.
5. Store acquired `struct file *` references in `struct v9fs_context`.
6. Acquire or steal the references while parsing the parameter, not later
   during filesystem creation.
7. Transfer or duplicate the references into `struct p9_trans_fd` during
   `p9_fd_create()`.
8. Release all unused references from `v9fs_free_fc()` and all active
   references from `p9_fd_close()`.
9. Validate read/write modes and reject incomplete or conflicting FD option
   combinations with useful error messages.

The intended new-mount-API sequence is:

```c
fsfd = fsopen("9p", FSOPEN_CLOEXEC);
fsconfig(fsfd, FSCONFIG_SET_STRING, "trans", "fd", 0);
fsconfig(fsfd, FSCONFIG_SET_FD, "fd", NULL, serial_fd);
fsconfig(fsfd, FSCONFIG_SET_STRING, "version", "9p2000", 0);
fsconfig(fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0);
```

Deliverables:

- typed-FD support without breaking numeric `rfdno`/`wfdno` mounts;
- tests covering descriptor closure and reuse between mount API calls;
- mode validation and reference-lifetime tests; and
- updated 9P documentation.

## Milestone 3: support smaller `msize` values

Status: not started.

The Linux client currently rejects an `msize` below 4096 both when parsing the
mount option and when processing `Rversion`. Commit `574d356b7a02` introduced
that defensive floor after a syzbot report. Its commit message described 4096
as a provisional minimum pending a real smaller-message use case.

Before lowering the limit, audit every assumption involving:

- `msize - P9_IOHDRSZ` and `msize - P9_READDIRHDRSZ`;
- request and response allocation;
- `kmem_cache_create_usercopy()` parameters;
- version, attach, walk, open, read, write, directory, and stat messages;
- long names and multi-component walks;
- minimum useful read/write payloads; and
- behavior when an individual operation cannot fit within the negotiated
  message size.

Then:

1. Introduce a single named `P9_MIN_MSIZE` constant.
2. Choose its value from the audit rather than simply deleting validation. A
   starting hypothesis is 256 or 512 bytes.
3. Apply the same limit to the mount parameter and the server's `Rversion`.
4. Ensure too-large operations fail cleanly without integer underflow, slab
   errors, hangs, or protocol desynchronization.
5. Add boundary tests immediately below, at, and above the new minimum.

An Arduino server can initially negotiate 4096 while streaming requests rather
than allocating a complete 4 KiB buffer. This milestone becomes necessary when
the firmware or desired operations cannot safely honor that advertised size.

Deliverables:

- an audited and justified minimum;
- regression tests for all affected allocation and arithmetic paths; and
- a separate upstreamable patch independent of serial-device support.

## Milestone 4: userspace-quality mount experience

Status: in part. Installation, the manual page, errors, `-N` and hardware flow
control are done. Parity, stop bits, DTR reset and the typed-FD API are not.

Turn the proof-of-concept helper into a robust tool:

- preserve compatibility with old kernels by retaining the legacy numeric-FD
  `mount(2)` path;
- detect typed-FD mount support at runtime when it becomes available and fall
  back automatically;
- install as `/sbin/mount.9pserial` so util-linux can invoke it through
  `mount -t 9pserial`;
- provide a manual page, versioned releases, uninstall support, and
  distribution-friendly staged installation;
- support device, mountpoint, baud rate, parity, stop bits, and hardware flow
  control;
- use the typed-FD mount API when available and fall back to legacy `mount(2)`;
- handle Arduino DTR reset and bootloader delays where requested;
- produce actionable errors for permission, termios, version, and mount
  failures;
- use stable udev paths rather than enumeration-dependent names where
  possible;
- document the lack of automatic reconnect after unplug; and
- optionally remain resident when termios restoration or reconnect policy is
  required.

This tool may live outside the kernel repository, with a small test utility or
sample retained in the kernel tree if useful for regression testing.

Even if typed FD support lands in the kernel, the helper remains the natural
home for TTY configuration and compatibility fallback. It should not be
treated as disposable scaffolding.

## Arduino server contract

For a useful read/write synthetic filesystem using `9P2000`, implement at
least:

- `Tversion` / `Rversion`;
- `Tattach` / `Rattach`;
- `Twalk` / `Rwalk`;
- `Topen` / `Ropen`;
- `Tread` / `Rread`;
- `Twrite` / `Rwrite`;
- `Tclunk` / `Rclunk`;
- `Tstat` / `Rstat`;
- `Twstat` / `Rwstat`, at least for the length of a writable file and for
  requests that change nothing: Linux needs it for `echo on > file`;
- directory reads containing encoded stat entries;
- `Tflush` / `Rflush`, or safe cancellation behavior; and
- `Rerror` for unsupported or invalid requests.

QIDs must be stable and unique for the lifetime of the exposed objects. The
server needs a bounded fid table and must preserve request tags in replies.
Linux may have multiple tagged requests outstanding. The firmware may process
ordinary requests sequentially, provided operations complete promptly and
flush behavior cannot deadlock the session.

Use `cache=none` initially so sensor and control files reflect current board
state rather than stale client-side data.

## Transport reliability

9P provides message lengths but no checksum, retransmission, or stream
resynchronization. USB CDC is expected to be adequate for the first raw-stream
implementation. On a noisy physical UART, one lost or corrupted byte can
invalidate the rest of the session.

If reliability becomes a problem, introduce a persistent userspace bridge:

```text
kernel trans=fd <-> socketpair <-> host bridge <-> framed UART <-> Arduino
```

The bridge and firmware can add COBS or SLIP framing, a CRC, timeouts, and
reconnection while continuing to present an ordinary reliable byte stream to
the kernel 9P client. This should be tried before creating a kernel serial
transport.

## Test matrix

The PTY-based integration suite should cover:

- normal mount, lookup, directory enumeration, reads, writes, and unmount;
- responses fragmented down to one byte per read;
- multiple messages arriving in one read;
- `EAGAIN` and partial writes;
- concurrent requests and tag matching;
- request cancellation and `Tflush`;
- device hangup and unplug during idle and active I/O;
- unmount after transport failure;
- malformed lengths, oversized packets, unknown tags, and truncated packets;
- descriptor closure and number reuse after `fsconfig()`;
- reference cleanup after every failure stage;
- legacy numeric-FD compatibility;
- typed bidirectional and split-FD configurations; and
- the full `msize` boundary range.

Hardware tests should additionally cover reset-on-open, flow control,
sustained transfers, reconnect expectations, and repeated mount/unmount
cycles.

## Upstream strategy

Keep the work as independent, generally useful patches:

1. `9p: accept typed file descriptors for the fd transport`
2. `9p: lower and centralize the minimum negotiated msize`
3. `Documentation: describe 9p over generic byte-stream descriptors`
4. Tests, either accompanying the relevant patches or as a separate series.

Send an RFC with proof-of-concept results to `v9fs@lists.linux.dev` and copy
the maintainers listed under `9P FILE SYSTEM` in `MAINTAINERS`. The RFC should
show that the existing FD transport works over a fragmented PTY stream and
explain why typed descriptors and a smaller `msize` are useful beyond Arduino.

## Non-goals for the initial work

- A new `trans=serial` kernel transport.
- Configuring termios from kernel code.
- Transparent reconnection after device unplug.
- Authentication or encryption over the serial link.
- Implementing the full `9P2000.L` dialect on the first firmware version.
- Treating a noisy UART as a reliable stream without an additional framing
  layer.

## Definition of done

The project is successful when a user can connect a supported development
board, run one documented mount command, and reliably use ordinary filesystem
operations to inspect and control the board, while legacy Linux 9P transports
and mount syntax continue to work unchanged.
