# Installation of the mount helpers

This is how to build, install and package `mount.9pserial` and `mount.9ps`. The
examples use the former. Everything holds for both unless it says otherwise.

The helpers are expected to remain useful even after related kernel improvements
are released. The kernel can accept and carry a file descriptor, but userspace is
the appropriate place to configure a serial device, or to verify certificates.

## Prerequisites

The running kernel needs:

- `CONFIG_NET_9P`;
- `CONFIG_NET_9P_FD`; and
- `CONFIG_9P_FS`.

For modular kernels, the corresponding modules can normally be loaded with:

```sh
sudo modprobe -a 9p 9pnet_fd
```

Building `mount.9pserial` requires only a C compiler, libc development headers,
and `make`. `mount.9ps` also needs OpenSSL 3.0 or later with its headers, and
`pkg-config` (`libssl-dev pkg-config` on Debian). With `TLS=no` in the call of
`make`, also for `install`, only the former is built. Mounting normally requires root or an environment with
the appropriate mount capability. The user opening the serial device must also
have permission to access it.

## Build from the checkout

From the repository root:

```sh
make -C mount-helper
```

The resulting executables are:

```text
mount-helper/mount.9pserial
mount-helper/mount.9ps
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

The install target installs the binaries under `/usr/local/sbin` and creates the
entries in `/sbin` needed by `mount(8)`, as links:

```sh
sudo make -C mount-helper install
```

After installation, the user-facing command becomes:

```sh
sudo mount -t 9pserial /dev/ttyACM0 /mnt/board \
    -o baud=115200,version=9p2000,msize=4096,cache=none,access=any
```

The helpers are not setuid and must not be made so. Privileged use should go
through the system's normal `sudo`, mount capability, or service policy.

There are the usual overrides for local packaging and distribution builds:

```sh
make -C mount-helper install \
    DESTDIR=/tmp/9p-serial-package \
    PREFIX=/usr \
    MOUNT_HELPER_DIR=/sbin
```

No links are made if `MOUNT_HELPER_DIR` is empty, or the same directory as the one
of the binaries, as with `PREFIX=/usr` where `/sbin` is a link to `/usr/sbin`.

There is a symmetric uninstall target:

```sh
sudo make -C mount-helper uninstall
```

Both refuse to replace or remove an unrelated program of the same name in
`/sbin`.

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

## Future packaging

Once the PTY integration test is reliable, tagged source releases can be
packaged independently of the kernel. A package should contain the helper,
manual page, license, and documentation, with optional udev policy kept
separate from the core executable.
