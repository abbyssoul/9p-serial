# Integration tests

`test_integration.py` tests `mount.9pserial` and `test_9ps.py` tests `mount.9ps`.
Run them from anywhere:

```sh
make test                       # both
tests/vm/run.sh                 # both as root in a virtual machine: see there
```

It builds the helper if needed and creates/cleans up all PTYs, servers, and
temporary directories itself, leaving nothing behind.

## Test groups of test_integration.py

| Group               | Privilege | What it covers                                          |
| ------------------- | --------- | ------------------------------------------------------- |
| `HelperDryRunTests` | none      | option parsing and real TTY configuration via the helper binary in `--dry-run` (echo/canonical/IXON off, 8N1, baud, RTS/CTS, exclusive), plus bad-baud and non-TTY rejection |
| `ProtocolTests`     | none      | the PTY server driven by an in-process 9P client over a socketpair: version/attach/walk/open/read/write/stat/clunk, read-back of the control file, read-only enforcement, one-byte fragmentation, oversized/malformed rejection, and hangup detection |
| `PtyTransportTests` | none      | the server subprocess over a **real PTY**, driven by a userspace client — the actual serial-style byte path (raw line discipline, master/slave, one-byte fragmentation), minus the kernel |
| `MountTests`        | **root** + 9P kernel support | a real `mount.9pserial` mount: `ls`, `stat`, read the synthetic file, write and read back the control value, clean unmount; a one-byte-fragmented mount; and a hangup that must not wedge unmount |

`MountTests` reports an explicit skip when not run as root or when the kernel
lacks 9P support (`CONFIG_9P_FS`, `CONFIG_NET_9P`, `CONFIG_NET_9P_FD` /
`modprobe -a 9p 9pnet_fd`).  It is never silently weakened.

## Test groups of test_9ps.py

| Group        | Privilege | What it covers                                          |
| ------------ | --------- | ------------------------------------------------------- |
| `CheckTests` | none      | `mount.9ps -f` against a TLS server: names and authorities of the server, users that are refused, keys, options, and servers that are missing, silent or do not speak 9P |
| `MountTests` | **root**  | mounts through the relay: files, who can use them, unmount, lost connections, namespaces, and that the relay has no privileges |
| `KtlsTests`  | **root**, module `tls` | the same with encryption by the kernel      |
| `ApsioTests` | **root**, `APSIO_TLS_9P` | several processes at once on a mount from libapsio |

## Files

```text
test_integration.py   tests of mount.9pserial and of the PTY server
test_9ps.py           tests of mount.9ps
p9client.py           a tiny 9P2000 client used only by the tests
```

## Running the privileged groups

`tests/vm/run.sh` is the easy way. On a real system:

```sh
sudo modprobe -a 9p 9pnet_fd tls
sudo make test
```
