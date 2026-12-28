# Agent Handover

## Objective

Build an experiment that mounts a synthetic filesystem served by an Arduino or
similar development board through a serial device. The project should first
prove that this works on an unchanged Linux kernel, then pursue independent
kernel improvements only where the experiment demonstrates a need.

Read `docs/plan.md` for the full milestone plan. This handover captures the
investigation and decisions that led to it.

## Workspace

- Experiment repository: `/home/soultaker/workspace/9p-serial`
- Linux checkout: `/home/soultaker/workspace/external/linux`
- Linux checkout state at handover: no 9P implementation changes were made.
  The plan was moved out of that checkout into this repository.

## Key finding

A new kernel serial transport is not needed for the first working version.
Linux already has a generic 9P file-descriptor transport:

```text
serial device -> open file descriptor -> 9P trans=fd -> Linux VFS
```

`net/9p/trans_fd.c` retains readable and writable file references, sets them
nonblocking, polls them, and moves the raw byte stream with `kernel_read()` and
`kernel_write()`. A TTY supplies the file operations this transport needs.

The existing legacy mount options are:

```text
trans=fd,rfdno=N,wfdno=N
```

A userspace program can open and configure a TTY, call `mount(2)` with those
descriptor numbers, and close its local descriptor after the syscall returns.
The kernel has acquired its own references during the mount.

There is prior art for this exact architecture: the ForthFS project used a
small `4mount` helper to mount a microcontroller's 9P synthetic filesystem over
serial.

## Decisions already made

1. Keep baud rate, parity, flow control, DTR/reset handling, permissions, and
   udev naming in userspace.
2. Put the experiment, mount helper, PTY server, and firmware in this separate
   repository rather than the Linux checkout.
3. Start with protocol dialect `9P2000`, not `9P2000.L`.
4. Start with `msize=4096`, `cache=none`, and `access=any`.
5. Apply `MS_NODEV | MS_NOSUID | MS_NOEXEC` by default.
6. Test with a pseudo-terminal before depending on Arduino hardware.
7. Do not add `trans=serial` unless a later requirement needs early-boot
   mounting, kernel-managed framing, or kernel-managed reconnection.

## Immediate milestone

Implement the zero-kernel-change proof of concept.

The host helper should:

1. Open a device such as `/dev/ttyACM0` with
   `O_RDWR | O_NOCTTY | O_NONBLOCK`.
2. Configure raw 8N1 termios mode.
3. Disable echo, canonical processing, `IXON`, and `IXOFF`.
4. Optionally support `CRTSCTS`, `TIOCEXCL`, and Arduino DTR/reset behavior.
5. Call `mount(2)` directly with filesystem type `9p` and the open descriptor
   supplied as both `rfdno` and `wfdno`.
6. Close the userspace descriptor after the mount succeeds.

The first helper can be a small C program with a simple Makefile. Calling the
syscall directly avoids uncertainty about whether an intermediate `mount(8)`
process preserves arbitrary descriptors.

The helper is intended to remain useful beyond the experiment. It must support
direct execution from the checkout and installation as
`/sbin/mount.9pserial`, with `make check`, `make install`, `make uninstall`, a
manual page, and staged-install variables. Its baseline path must remain usable
on older kernels through legacy `mount(2)`. If typed FD support is later
available, detect it at runtime and fall back rather than checking kernel
version strings. See `docs/install.md` for the complete contract.

In parallel, implement a host-side minimal `9P2000` server connected to one end
of a PTY pair. Python is suitable for the test server because iteration and
intentional packet fragmentation matter more than throughput. The kernel mount
helper receives the other PTY endpoint.

## First success criteria

Against the PTY server, demonstrate:

- mount and clean unmount;
- root directory enumeration with `ls`;
- metadata through `stat`;
- reading a synthetic file with `cat`;
- writing a short value to a control file;
- responses split into one-byte fragments; and
- a server hangup that returns an error and does not prevent unmount.

## Minimal firmware/server protocol

For the basic filesystem, implement:

- `Tversion`, `Tattach`, `Twalk`, `Topen`, `Tread`, `Twrite`, `Tclunk`, and
  `Tstat` with their replies;
- `Twstat` for the length of a file, which `echo on > file` needs;
- encoded stat records in directory reads;
- `Tflush` or safe cancellation behavior; and
- `Rerror` for unsupported requests.

Use stable QIDs, a bounded fid table, and correct request tags. Linux can have
multiple tagged requests outstanding even if the firmware processes ordinary
requests sequentially.

## Relevant Linux code

- `fs/9p/v9fs.c`
  - `v9fs_param_spec[]` defines `trans`, `version`, `msize`, `rfdno`, and
    `wfdno`.
  - `v9fs_parse_param()` parses all filesystem, client, and transport options.
- `fs/9p/vfs_super.c`
  - `v9fs_init_fs_context()` establishes defaults.
  - `v9fs_free_fc()` owns filesystem-context cleanup.
- `net/9p/trans_fd.c`
  - `p9_fd_open()` converts descriptor numbers to retained `struct file *`
    references.
  - `p9_fd_read()`, `p9_fd_write()`, and `p9_fd_poll()` carry the stream.
- `net/9p/client.c`
  - `p9_client_version()` performs `Tversion`/`Rversion` negotiation.
  - The current client rejects `msize < 4096`.
- `include/net/9p/client.h`
  - `struct p9_fd_opts` currently stores numeric descriptor values.
- `Documentation/filesystems/9p.rst`
  - documents `trans=fd`, `rfdno`, and `wfdno`.

The Linux tree inspected during planning has already converted 9P to the new
mount API in commit `1f3e4142c0eb`.

## Likely later kernel patches

### Typed descriptors

The current parser treats `rfdno` and `wfdno` as integers. A later patch should
add a typed bidirectional `fd` parameter, optionally typed `rfd` and `wfd`, and
retain the numeric options for compatibility. It should acquire `struct file *`
references during `fsconfig(FSCONFIG_SET_FD)` so closing or reusing a descriptor
before `FSCONFIG_CMD_CREATE` cannot redirect the mount.

### Smaller msize

The current 4096-byte floor came from commit `574d356b7a02` after a syzbot
allocation failure. Its commit message intentionally described 4 KiB as a
temporary defensive minimum pending a real smaller-message use case. Before
lowering it, audit all `msize` arithmetic, allocation, stat, directory, name,
and walk paths. Introduce a named minimum justified by the audit, with 256 or
512 bytes only as initial hypotheses.

## Transport caveats

9P has a message-length prefix but no checksum, retransmission, or stream
resynchronization. USB CDC is a reasonable initial raw byte stream. A noisy
physical UART can lose synchronization permanently after one dropped byte.

If this becomes a problem, prefer a persistent userspace bridge using a
socketpair on the kernel-facing side and COBS or SLIP plus CRC on the
serial-facing side. This preserves the generic kernel FD transport and gives
userspace control over reconnection.

The existing 9P FD transport does not automatically reconnect after unplug or
hangup.

## Useful references

- Linux 9P documentation:
  https://www.kernel.org/doc/html/latest/filesystems/9p.html
- 9P2000 protocol:
  https://ericvh.github.io/9p-rfc/rfc9p2000.html
- ForthFS serial microcontroller experiment:
  https://hub.darcs.net/pointfree/ForthFS
- Upstream discussion list: `v9fs@lists.linux.dev`
- Local installation contract: `docs/install.md`

## Status

Phase 1, the proof of concept without changes to the kernel, is built and works:
mounts of the PTY server were verified as root in a virtual machine with Linux
6.17, including one-byte fragments and a hangup. A real board has not been tried.

- `mount-helper/` has two helpers that share option parsing, the mount call and
  errors: `mount.9pserial` for a serial device, and `mount.9ps` for a server over
  TLS. The latter is the client side of libapsio's `tls:` endpoint.
- `tests/pty-server/p9server.py` is a 9P2000 server with fragmentation, hangup
  and malformed-input handling. The tests of `mount.9ps` put TLS around it.
- `tests/vm/run.sh` runs all tests as root without being root. Use it after every
  change: only it does real mounts.

Things that were not obvious:

- Linux sends `Twstat` when a shell opens a file for writing. A server without
  it makes `echo on > file` fail with the odd error 526.
- OpenSSL does not read while a change of keys waits to be sent. The relay only
  starts one when the socket has room, or it could wait for ever.
- `mount(8)` treats `-f` as "do everything but the system call". Both helpers do.
- The VM's root is an overlay over two devices, which libapsio's `HostFS` refuses
  to serve. Data for it goes to a tmpfs.

## Next steps

Firmware for a real board, see `docs/plan.md`. For `mount.9ps`: CI that runs
`tests/vm`, mounts between two machines, and packages.
