# Mount helper

This directory will contain the userspace `mount.9pserial` helper.

The first implementation should be a small C program that opens and configures
a TTY, then invokes `mount(2)` directly with the existing 9P `trans=fd`,
`rfdno`, and `wfdno` options. See `../docs/plan.md` and
`../docs/HANDOVER.md` before implementation.

It must also be a normally installable userspace tool rather than a throwaway
test binary. The Makefile and manual page requirements, direct-run workflow,
`/sbin/mount.9pserial` integration, uninstall behavior, and old/new kernel
compatibility policy are specified in `../docs/install.md`.

The expected development interface is:

```sh
make
make check
sudo ./mount.9pserial /dev/ttyACM0 /mnt/board -o baud=115200
```

The expected installed interface is:

```sh
sudo make install
sudo mount -t 9pserial /dev/ttyACM0 /mnt/board -o baud=115200
```
