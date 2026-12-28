# PTY 9P server

`p9server.py` is a minimal host-side 9P2000 server used to test the Linux 9P
client (and the `mount.9pserial` helper) over a byte stream without Arduino
hardware.  It is a protocol *test fixture*, not a general-purpose 9P server;
it uses only the Python standard library.

## Synthetic filesystem

```text
/            directory
/hello       read-only file, deterministic content "Hello, 9P over serial!\n"
/ctl         read/write control file; a written value can be read back
/info        read-only file describing the server
```

QIDs are stable, the fid table is bounded (`MAX_FIDS`), and request tags are
preserved in every reply.

## Implemented protocol

`Tversion`, `Tattach`, `Twalk`, `Topen`, `Tread`, `Twrite`, `Tclunk`, `Tstat`,
`Twstat` and `Tflush`, with correctly encoded directory stat records.  `Twstat`
can only shorten a file: Linux sends it for `echo x > ctl`.  `Tauth`, `Tcreate`,
`Tremove` and any unknown message get an `Rerror`.  Error
strings use canonical Linux spellings (e.g. `No such file or directory`) so the
kernel's `p9_errstr2errno()` maps them correctly.

## Modes

```sh
# Create a PTY, print "PTY <slave>" on stdout, then serve on the master.
./p9server.py --pty

# Serve over an already-open byte-stream descriptor (used by the socketpair
# protocol tests).
./p9server.py --fd 3
```

Test knobs:

| Flag                 | Effect                                                   |
| -------------------- | -------------------------------------------------------- |
| `--fragment N`       | write every reply in N-byte chunks (`1` = one byte)      |
| `--hangup-after N`   | close the connection after N processed messages          |
| `--max-msize N`      | largest `msize` the server will negotiate                |
| `--verbose`          | log each request/reply to stderr                         |

Malformed frames (size < 7) and oversized frames (size beyond the negotiated
`msize`, capped at 1 MiB) are rejected safely without desynchronising or
hanging.

## Manual smoke test

```sh
./p9server.py --pty          # note the printed /dev/pts/N
```

Then drive it from another terminal with the client in
`../integration/p9client.py`, or simply run the integration suite, which does
this automatically.
