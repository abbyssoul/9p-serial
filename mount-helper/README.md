# Mount helpers

`mount.9pserial` and `mount.9ps` connect to a 9P server in their own ways, then
do the same: call `mount(2)` with file system type `9p` and the descriptor of the
connection as `rfdno` and `wfdno`. So they share everything after the connection.

```text
mount_9pserial.c        serial: options, then open -> configure -> mount
  tty.c                 raw mode, speed and flow control of a terminal
mount_9ps.c             TLS: options, then connect -> check -> relay -> mount
  net.c                 host:/path, and TCP
  tls.c                 handshake, certificates, kTLS
  p9check.c             asks the server if it accepts the user and the path
  relay.c               process that encrypts for the kernel

options.c               shared: command line, -o list, data for mount(2)
mount.c                 shared: mount(2), and what its errors mean
error.c                 shared: one line of text that says what went wrong

test_helper.c           unit tests for all but TLS
test_relay.c            tests the relay with a TLS server, and constant new keys
```

The manual pages [mount.9pserial.8](mount.9pserial.8) and
[mount.9ps.8](mount.9ps.8) describe the options:

```sh
man ./mount.9ps.8
```

## Build and test

```sh
make                # both; TLS=no for mount.9pserial alone
make check          # unit tests, without privileges
make install        # see ../docs/install.md
```

`make test` in the directory above runs the helpers against servers, and
`../tests/vm/run.sh` mounts for real.

## Another helper

One for a different kind of connection needs a front end: a `struct helper_spec`
with its options and a function that stores them, and a `main` that calls
`mount_config_parse`, connects, and passes the descriptor on by
`mount_config_data` and `mount_9p`. `mount_9pserial.c` is the shorter example.

## Notes for changes

- They run as root. Everything that comes from the network, in `p9check.c` and
  `relay.c`, is untrusted, also after the handshake.
- The relay must never wait for one side only. If both directions are full, a
  blocked write has to leave room for reads. `test_relay.c` checks that.
- The relay starts before `mount(2)`, as the kernel talks to the server during
  the call. If that fails, closing the kernel's end stops the relay.
- `-f` has to do everything but `mount(2)`, without root.
