# Local installation of mount.9pserial

Status: the helper has not been implemented yet. This document defines the
local build and installation interface that Milestone 1 must provide. The
commands below should become executable as soon as the helper and its Makefile
land.

The helper is expected to remain useful even after related kernel improvements
are released. The kernel can accept and carry a file descriptor, but userspace
is still the appropriate place to open a serial device and configure baud rate,
raw mode, parity, flow control, permissions, and board-reset behavior.

## Prerequisites

The running kernel needs:

- `CONFIG_NET_9P`;
- `CONFIG_NET_9P_FD`; and
- `CONFIG_9P_FS`.

For modular kernels, the corresponding modules can normally be loaded with:

```sh
sudo modprobe 9pnet_fd
sudo modprobe 9p
```

Building the first helper should require only a C compiler, libc development
headers, and `make`. Mounting normally requires root or an environment with
the appropriate mount capability. The user opening the serial device must also
have permission to access it.

## Build from the checkout

From the repository root:

```sh
make -C mount-helper
```

The resulting executable should be:

```text
mount-helper/mount.9pserial
```

Run the test suite before installation:

```sh
make -C mount-helper check
```

## Try it without installing

Create a mountpoint and invoke the helper by its explicit path:

```sh
sudo mkdir -p /mnt/board
sudo ./mount-helper/mount.9pserial \
    /dev/ttyACM0 /mnt/board \
    -o baud=115200,version=9p2000,msize=4096,cache=none,access=any
```

Unmount normally:

```sh
sudo umount /mnt/board
```

Invoking the executable directly is the best development workflow. It avoids
changing the host system and does not depend on where a distribution searches
for external mount helpers.

## Install as an external mount helper

The util-linux `mount` helper interface uses this command shape:

```text
/sbin/mount.<type> source target [-sfnv] [-N namespace] [-o options]
```

For the filesystem type `9pserial`, `mount(8)` therefore expects:

```text
/sbin/mount.9pserial
```

The helper's Makefile should provide an install target that installs the real
binary under `/usr/local/sbin` and creates the `/sbin/mount.9pserial` entry
needed by `mount(8)`:

```sh
sudo make -C mount-helper install
```

After installation, the user-facing command becomes:

```sh
sudo mount -t 9pserial /dev/ttyACM0 /mnt/board \
    -o baud=115200,version=9p2000,msize=4096,cache=none,access=any
```

The install target must not make the helper setuid. Privileged use should go
through the system's normal `sudo`, mount capability, or service policy.

The Makefile should support standard overrides for local packaging and
distribution builds:

```sh
make -C mount-helper install \
    DESTDIR=/tmp/9p-serial-package \
    PREFIX=/usr \
    MOUNT_HELPER_DIR=/sbin
```

It should also provide a symmetric uninstall target:

```sh
sudo make -C mount-helper uninstall
```

Uninstall must remove only paths created by this project and must refuse to
replace or remove an unrelated existing `/sbin/mount.9pserial`.

## Per-user installation

A non-root installation may place the executable and manual page under the
user's home directory:

```sh
make -C mount-helper install \
    PREFIX="$HOME/.local" \
    MOUNT_HELPER_DIR=
```

This does not integrate it with `mount -t 9pserial`, because `mount(8)` looks
for the external helper under `/sbin`. Invoke the installed executable by its
absolute path instead:

```sh
sudo "$HOME/.local/sbin/mount.9pserial" \
    /dev/ttyACM0 /mnt/board -o baud=115200
```

Depending on `sudo` configuration, `$HOME` may change for the privileged
process. Resolve the path before invoking `sudo` if necessary.

## Old and new kernel compatibility

The first release must use the existing legacy `mount(2)` interface with
numeric `rfdno` and `wfdno` options. This is the compatibility path for kernels
that already provide the 9P FD transport but do not have the proposed typed-FD
mount parameters.

If typed FD support is later merged, the helper should select its mount API by
runtime feature detection, not by parsing the kernel version:

1. Prefer `fsopen()` plus `fsconfig(FSCONFIG_SET_FD)` when the running kernel
   accepts the typed 9P parameter.
2. Fall back to the legacy single-call `mount(2)` path on `ENOSYS`,
   `EOPNOTSUPP`, or an unsupported-parameter result.
3. Keep the serial descriptor open until filesystem creation has completed.
4. Offer a diagnostic option such as `--mount-api=auto|legacy|fd` so both paths
   can be tested explicitly.

The helper should continue supporting the legacy path for a substantial period
after a new kernel API is released. Distribution kernels, embedded systems,
and developer machines often lag upstream releases.

## Installation acceptance criteria

Before the helper is considered ready for external testers, it should provide:

- `make`, `make check`, `make install`, and `make uninstall`;
- `DESTDIR`, `PREFIX`, and `MOUNT_HELPER_DIR` overrides;
- a `mount.9pserial(8)` manual page;
- `--help` and `--version` output;
- direct invocation from the build tree;
- invocation through `mount -t 9pserial` after system installation;
- clear diagnostics for missing kernel modules, device permissions, termios
  failures, and mount failures;
- no setuid installation; and
- tested cleanup that does not overwrite or delete unrelated system files.

## Future packaging

Once the PTY integration test is reliable, tagged source releases can be
packaged independently of the kernel. A package should contain the helper,
manual page, license, and documentation, with optional udev policy kept
separate from the core executable.
