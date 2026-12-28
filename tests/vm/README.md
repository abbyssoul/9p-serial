# Tests in a virtual machine

`run.sh` runs the integration tests as root in a virtual machine, so that real
mounts are tested without being root here. It takes about ten seconds with KVM.

```sh
sudo install -m 644 /boot/vmlinuz-$(uname -r) /tmp/vmlinuz    # often only root can read it
KERNEL=/tmp/vmlinuz tests/vm/run.sh
```

The machine sees the files of this one read-only, and what it writes is gone
afterwards. It has no network. It needs `qemu-system-x86_64`, a static `busybox`,
`cpio`, `zstd`, and the modules of the kernel in `/lib/modules`.

The start of [run.sh](run.sh) lists the settings. With `APSIO_TLS_9P` set to the
path of libapsio's example `tls-9p`, it also tests `mount.9ps` with that server
under load.

`COMMAND` runs something else instead, with `mount.9ps` installed. The server
[apsiod](https://github.com/abbyssoul/apsiod) tests its mounts with that.

## What is different in this machine

- **No udev**, so modules are not loaded for the hardware. Run `modprobe aesni_intel` before measuring encryption by the
  kernel: AES was ten times slower without it.
- **Files that only root can read outside are missing**, such as `/etc/shadow`. Append accounts to `/etc/passwd` and
  `/etc/group` instead of using `useradd`.
- **systemd mounts a new `/tmp`** if a command starts it. Put what it needs into `/opt`.
- **Nothing has to be deleted**, as all changes are thrown away. Scripts that remove system files look dangerous to
  people and tools, even if they are only meant for here.
- **Speed depends on the host.** Compare only within one run, and build nothing meanwhile.
