# 9p-serial

Experimental tooling and firmware for mounting a synthetic filesystem served
by a microcontroller over a serial byte stream using Linux 9P.

The first milestone deliberately targets an unchanged Linux kernel. A
userspace mount helper will configure a TTY and pass its open descriptor to the
existing `trans=fd` transport.

## Repository layout

```text
docs/                 Design plan and agent handover
mount-helper/         Userspace mount.9pserial implementation
tests/pty-server/     Host-side minimal 9P server over a pseudo-terminal
tests/integration/    End-to-end mount and filesystem tests
firmware/arduino/     Microcontroller-side 9P server
```

The complete roadmap is in [docs/plan.md](docs/plan.md). Local build and
installation requirements are in [docs/install.md](docs/install.md). Start a
new working session with [docs/HANDOVER.md](docs/HANDOVER.md).

## Initial target

The intended command is approximately:

```sh
mount -t 9pserial /dev/ttyACM0 /mnt/board \
    -o baud=115200,msize=4096
```

Internally, the helper will mount filesystem type `9p` with options similar to:

```text
trans=fd,rfdno=<fd>,wfdno=<fd>,version=9p2000,msize=4096,cache=none,access=any
```

Required kernel configuration:

- `CONFIG_NET_9P`
- `CONFIG_NET_9P_FD`
- `CONFIG_9P_FS`

## Status

Repository scaffolded; implementation has not started.

The helper will be usable directly from the checkout and installable as
`/sbin/mount.9pserial` for integration with `mount -t 9pserial`. Its baseline
implementation will retain the legacy 9P FD mount path for older kernels.
