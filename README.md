# 9p-serial

Programs that mount 9P file systems on Linux from places the kernel can not reach
by itself, without any change to the kernel:

| | Mounts from | Needs |
| --- | --- | --- |
| [`mount.9pserial`](mount-helper/mount.9pserial.8) | a serial device, such as an Arduino or a Raspberry Pi Pico that speaks 9P | the C library |
| [`mount.9ps`](mount-helper/mount.9ps.8) | a server over TLS 1.3, where users and servers have certificates, such as [libapsio](https://github.com/abbyssoul/libapsio) | OpenSSL 3 |

Both are helpers of `mount(8)`: they open and set up the connection, then give it
to the 9P client of the kernel (`trans=fd`).

## Quick start

```sh
make                # build both; TLS=no builds only mount.9pserial
make check test     # tests that need no privileges
sudo make -C mount-helper install
```

A board:

```sh
sudo mount -t 9pserial /dev/ttyACM0 /mnt/board -o baud=115200
```

A server, after a check that needs no privileges and says what is wrong if
something is. [libapsio's guide](https://github.com/abbyssoul/libapsio/blob/master/docs/tls.md)
has a server and the certificates to try it.

```sh
mount.9ps files.example.org:/files /mnt/files -o cert=me.crt,key=me.key,ca=servers-ca.crt -f
sudo mount -t 9ps files.example.org:/files /mnt/files -o cert=$PWD/me.crt,key=$PWD/me.key,ca=$PWD/servers-ca.crt
```

The kernel needs `CONFIG_9P_FS`, `CONFIG_NET_9P` and `CONFIG_NET_9P_FD`, which
distributions have as modules: `sudo modprobe -a 9p 9pnet_fd`.

## Status

Verified on Linux 6.17, x86-64: all tests, including real mounts in a virtual
machine, with a pseudo-terminal in place of the serial device, and with
`mount.9ps` against a small test server and libapsio on the same machine.

Not verified: a real serial device, mounts between two computers, and other
kernels. The firmware for a board does not exist yet.

Limits of both: the kernel does not reconnect, so after a lost connection the
file system has to be mounted again. 9P over a noisy serial line has no checksum
that would notice a lost byte.

## Repository layout

```text
mount-helper/         both helpers, their manual pages and unit tests
tests/pty-server/     small 9P server over a pseudo-terminal
tests/integration/    tests of the helpers with servers, and of real mounts
tests/vm/             runs them as root in a virtual machine, without being root
firmware/arduino/     9P server for a microcontroller (planned)
docs/                 installation, plan, and handover
```

Read [docs/install.md](docs/install.md) to install or package it,
[docs/plan.md](docs/plan.md) for the plan of the serial part, and
[docs/HANDOVER.md](docs/HANDOVER.md) before working on it.

## License

GPL-2.0-or-later, see [COPYING](COPYING). Each file says so in its first line.
