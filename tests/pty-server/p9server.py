#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Minimal 9P2000 server for exercising the Linux 9P client over a byte stream.

This is a protocol *test fixture*, not a general-purpose 9P server.  It exposes
a tiny synthetic filesystem and implements just enough of 9P2000 for a real
Linux mount:

    /             directory
    /hello        read-only file with deterministic content
    /ctl          read/write control file; a written value can be read back
    /info         read-only file describing the server

It can run over an existing byte-stream descriptor (for protocol tests against a
socketpair) or create its own pseudo-terminal (for a real kernel mount).  It
supports deliberate response fragmentation down to one byte, a deliberate
hangup after N messages, and safe rejection of malformed or oversized requests.
"""

from __future__ import annotations

import argparse
import errno
import os
import struct
import sys
import time

# ---- protocol constants ---------------------------------------------------

Tversion, Rversion = 100, 101
Tauth, Rauth = 102, 103
Tattach, Rattach = 104, 105
Rerror = 107
Tflush, Rflush = 108, 109
Twalk, Rwalk = 110, 111
Topen, Ropen = 112, 113
Tcreate, Rcreate = 114, 115
Tread, Rread = 116, 117
Twrite, Rwrite = 118, 119
Tclunk, Rclunk = 120, 121
Tremove, Rremove = 122, 123
Tstat, Rstat = 124, 125
Twstat, Rwstat = 126, 127
Twstat, Rwstat = 126, 127

NOTAG = 0xFFFF
NOFID = 0xFFFFFFFF

QTDIR = 0x80
QTFILE = 0x00

DMDIR = 0x80000000

# Open modes (low two bits) and modifiers.
OREAD, OWRITE, ORDWR, OEXEC = 0, 1, 2, 3
OTRUNC = 0x10

MIN_MSIZE = 4096          # the Linux client rejects anything smaller
DEFAULT_MAX_MSIZE = 65536
HARD_MSG_CAP = 1 << 20    # never buffer a "size" larger than this

MAX_FIDS = 256            # bounded fid table


def _pstr(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack("<H", len(b)) + b


class NineError(Exception):
    """Raised to return an Rerror with the given message."""


class Node:
    __slots__ = ("qid_path", "qid_type", "version", "name", "mode",
                 "children", "content", "writable")

    def __init__(self, qid_path, is_dir, name, mode, writable=False):
        self.qid_path = qid_path
        self.qid_type = QTDIR if is_dir else QTFILE
        self.version = 0
        self.name = name
        self.mode = mode
        self.children = [] if is_dir else None
        self.content = None if is_dir else bytearray()
        self.writable = writable

    @property
    def is_dir(self):
        return self.qid_type == QTDIR

    def qid(self) -> bytes:
        return struct.pack("<BIQ", self.qid_type, self.version, self.qid_path)

    def length(self) -> int:
        return 0 if self.is_dir else len(self.content)

    def stat_bytes(self) -> bytes:
        """Encode a stat structure, including its own leading size[2]."""
        body = b""
        body += struct.pack("<H", 0)          # type[2]
        body += struct.pack("<I", 0)          # dev[4]
        body += self.qid()                    # qid[13]
        body += struct.pack("<I", self.mode)  # mode[4]
        body += struct.pack("<I", 0)          # atime[4]
        body += struct.pack("<I", 0)          # mtime[4]
        body += struct.pack("<Q", self.length())  # length[8]
        body += _pstr(self.name)              # name[s]
        body += _pstr("nobody")               # uid[s]
        body += _pstr("nobody")               # gid[s]
        body += _pstr("nobody")               # muid[s]
        return struct.pack("<H", len(body)) + body


class Filesystem:
    """The synthetic tree exposed by the server."""

    def __init__(self):
        self.nodes = {}
        root = Node(0, True, "", DMDIR | 0o755)
        hello = Node(1, False, "hello", 0o444)
        hello.content = bytearray(b"Hello, 9P over serial!\n")
        ctl = Node(2, False, "ctl", 0o666, writable=True)
        ctl.content = bytearray(b"idle\n")
        info = Node(3, False, "info", 0o444)
        info.content = bytearray(b"9p-serial PTY test server\n")
        for n in (root, hello, ctl, info):
            self.nodes[n.qid_path] = n
        root.children = [hello.qid_path, ctl.qid_path, info.qid_path]
        self.root = root

    def child(self, node: Node, name: str):
        if not node.is_dir:
            return None
        for path in node.children:
            c = self.nodes[path]
            if c.name == name:
                return c
        return None

    def dir_entries(self, node: Node):
        return [self.nodes[p].stat_bytes() for p in node.children]


class Transport:
    """Byte-stream framing with optional response fragmentation."""

    def __init__(self, rfd, wfd, fragment=0, verbose=False):
        self.rfd = rfd
        self.wfd = wfd
        self.fragment = fragment
        self.verbose = verbose

    def read_exact(self, n: int):
        """Read exactly n bytes; return None on clean EOF/hangup."""
        buf = bytearray()
        while len(buf) < n:
            try:
                chunk = os.read(self.rfd, n - len(buf))
            except OSError as e:
                if e.errno == errno.EINTR:
                    continue
                if e.errno == errno.EAGAIN:
                    time.sleep(0.002)
                    continue
                # EIO is how a PTY reports the peer hanging up.
                return None
            if not chunk:
                return None
            buf += chunk
        return bytes(buf)

    def write_all(self, data: bytes):
        step = self.fragment if self.fragment > 0 else len(data)
        if step <= 0:
            step = 1
        off = 0
        while off < len(data):
            piece = data[off:off + step]
            written = 0
            while written < len(piece):
                try:
                    written += os.write(self.wfd, piece[written:])
                except OSError as e:
                    if e.errno in (errno.EINTR, errno.EAGAIN):
                        time.sleep(0.002)
                        continue
                    raise
            off += step
            if self.fragment > 0 and off < len(data):
                time.sleep(0.001)


class Server:
    def __init__(self, transport: Transport, max_msize=DEFAULT_MAX_MSIZE,
                 hangup_after=0, verbose=False):
        self.t = transport
        self.fs = Filesystem()
        self.max_msize = max_msize
        self.msize = MIN_MSIZE
        self.negotiated = False
        self.fids = {}          # fid -> [Node, opened_bool, mode]
        self.hangup_after = hangup_after
        self.served = 0
        self.verbose = verbose

    # -- reply helpers ------------------------------------------------------

    def _send(self, rtype, tag, body: bytes):
        msg = struct.pack("<IBH", 7 + len(body), rtype, tag) + body
        if self.verbose:
            sys.stderr.write("  -> type=%d tag=%d len=%d\n"
                             % (rtype, tag, len(msg)))
        self.t.write_all(msg)

    def _error(self, tag, msg: str):
        self._send(Rerror, tag, _pstr(msg))

    # -- fid helpers --------------------------------------------------------

    def _get_fid(self, fid):
        ent = self.fids.get(fid)
        if ent is None:
            raise NineError("unknown fid")
        return ent

    def _set_fid(self, fid, node, opened=False, mode=0):
        if fid not in self.fids and len(self.fids) >= MAX_FIDS:
            raise NineError("fid table full")
        self.fids[fid] = [node, opened, mode]

    # -- request dispatch ---------------------------------------------------

    def serve_forever(self):
        try:
            while True:
                if not self._serve_one():
                    break
        finally:
            pass

    def _serve_one(self):
        header = self.t.read_exact(4)
        if header is None:
            return False
        size = struct.unpack("<I", header)[0]

        if size < 7:
            # Too small to even contain type+tag; unrecoverable stream state.
            if self.verbose:
                sys.stderr.write("  malformed: size=%d < 7\n" % size)
            return False
        cap = self.msize if self.negotiated else HARD_MSG_CAP
        if size > cap or size > HARD_MSG_CAP:
            # Read (and discard) the type+tag if we can, reply, then stop:
            # we cannot trust stream alignment past an oversized frame.
            rest = self.t.read_exact(min(3, size - 4))
            tag = NOTAG
            if rest is not None and len(rest) >= 3:
                tag = struct.unpack("<H", rest[1:3])[0]
            self._error(tag, "9P message too large")
            return False

        rest = self.t.read_exact(size - 4)
        if rest is None:
            return False
        mtype = rest[0]
        tag = struct.unpack("<H", rest[1:3])[0]
        body = rest[3:]

        try:
            self._dispatch(mtype, tag, body)
        except NineError as e:
            self._error(tag, str(e))
        except struct.error:
            self._error(tag, "malformed request")
        except Exception as e:                      # noqa: BLE001
            self._error(tag, "server error: %s" % e)

        self.served += 1
        if self.hangup_after and self.served >= self.hangup_after:
            if self.verbose:
                sys.stderr.write("  hanging up after %d messages\n"
                                 % self.served)
            return False
        return True

    def _dispatch(self, mtype, tag, body):
        if self.verbose:
            sys.stderr.write("<- type=%d tag=%d len=%d\n"
                             % (mtype, tag, len(body)))
        handler = {
            Tversion: self._t_version,
            Tauth: self._t_auth,
            Tattach: self._t_attach,
            Twalk: self._t_walk,
            Topen: self._t_open,
            Tread: self._t_read,
            Twrite: self._t_write,
            Tclunk: self._t_clunk,
            Tstat: self._t_stat,
            Twstat: self._t_wstat,
            Tflush: self._t_flush,
            Tremove: self._t_remove,
        }.get(mtype)
        if handler is None:
            raise NineError("unsupported message type %d" % mtype)
        handler(tag, body)

    # -- individual handlers ------------------------------------------------

    def _t_version(self, tag, body):
        msize, rest = struct.unpack("<I", body[:4])[0], body[4:]
        version = self._read_str(rest, 0)[0]
        # Reset all session state on (re)negotiation.
        self.fids.clear()
        if not version.startswith("9P2000"):
            self.msize = MIN_MSIZE
            self._send(Rversion, tag,
                       struct.pack("<I", self.msize) + _pstr("unknown"))
            return
        neg = max(MIN_MSIZE, min(msize, self.max_msize))
        self.msize = neg
        self.negotiated = True
        self._send(Rversion, tag,
                   struct.pack("<I", neg) + _pstr("9P2000"))

    def _t_auth(self, tag, body):
        raise NineError("authentication not required")

    def _t_attach(self, tag, body):
        fid = struct.unpack("<I", body[:4])[0]
        # afid[4] uname[s] aname[s] follow but are not needed here.
        self._set_fid(fid, self.fs.root)
        self._send(Rattach, tag, self.fs.root.qid())

    def _t_walk(self, tag, body):
        fid, newfid, nwname = struct.unpack("<IIH", body[:10])
        off = 10
        names = []
        for _ in range(nwname):
            name, off = self._read_str(body, off)
            names.append(name)

        ent = self._get_fid(fid)
        node = ent[0]
        if nwname == 0:
            self._set_fid(newfid, node)
            self._send(Rwalk, tag, struct.pack("<H", 0))
            return
        if not node.is_dir and nwname > 0:
            raise NineError("Not a directory")

        qids = []
        cur = node
        for name in names:
            if name == "..":
                nxt = self.fs.root
            elif name == ".":
                nxt = cur
            else:
                nxt = self.fs.child(cur, name)
            if nxt is None:
                break
            cur = nxt
            qids.append(cur.qid())

        if len(qids) == 0 and nwname > 0:
            raise NineError("No such file or directory")
        if len(qids) == nwname:
            # Full walk succeeded: bind newfid to the destination.
            self._set_fid(newfid, cur)
        out = struct.pack("<H", len(qids)) + b"".join(qids)
        self._send(Rwalk, tag, out)

    def _t_open(self, tag, body):
        fid, mode = struct.unpack("<IB", body[:5])
        ent = self._get_fid(fid)
        node = ent[0]
        access = mode & 3
        wants_write = access in (OWRITE, ORDWR) or (mode & OTRUNC)
        if wants_write and not node.writable:
            raise NineError("Permission denied")
        if node.is_dir and access != OREAD:
            raise NineError("Is a directory")
        if (mode & OTRUNC) and node.writable and not node.is_dir:
            node.content = bytearray()
            node.version += 1
        ent[1] = True
        ent[2] = mode
        self._send(Ropen, tag, node.qid() + struct.pack("<I", 0))

    def _t_read(self, tag, body):
        fid, offset, count = struct.unpack("<IQI", body[:16])
        ent = self._get_fid(fid)
        node, opened, _mode = ent
        if not opened:
            raise NineError("fid not open")
        # Never return more than the negotiated message size allows.
        count = min(count, self.msize - 11)
        if node.is_dir:
            data = self._read_dir(node, offset, count)
        else:
            data = bytes(node.content[offset:offset + count])
        self._send(Rread, tag, struct.pack("<I", len(data)) + data)

    def _read_dir(self, node, offset, count):
        entries = self.fs.dir_entries(node)
        # Directory reads must land on entry boundaries and return whole
        # entries only; compute cumulative offsets to honour that.
        pos = 0
        out = bytearray()
        for e in entries:
            if pos < offset:
                pos += len(e)
                continue
            if len(out) + len(e) > count:
                break
            out += e
            pos += len(e)
        return bytes(out)

    def _t_write(self, tag, body):
        fid, offset, count = struct.unpack("<IQI", body[:16])
        data = body[16:16 + count]
        ent = self._get_fid(fid)
        node, opened, _mode = ent
        if not opened:
            raise NineError("fid not open")
        if node.is_dir or not node.writable:
            raise NineError("Permission denied")
        if offset > len(node.content):
            node.content.extend(b"\x00" * (offset - len(node.content)))
        node.content[offset:offset + len(data)] = data
        node.version += 1
        self._send(Rwrite, tag, struct.pack("<I", len(data)))

    def _t_clunk(self, tag, body):
        fid = struct.unpack("<I", body[:4])[0]
        self.fids.pop(fid, None)
        self._send(Rclunk, tag, b"")

    def _t_remove(self, tag, body):
        fid = struct.unpack("<I", body[:4])[0]
        self.fids.pop(fid, None)
        # Synthetic tree is immutable; report success of the clunk half only.
        raise NineError("remove not supported")

    def _t_stat(self, tag, body):
        fid = struct.unpack("<I", body[:4])[0]
        ent = self._get_fid(fid)
        sb = ent[0].stat_bytes()
        self._send(Rstat, tag, struct.pack("<H", len(sb)) + sb)

    def _t_wstat(self, tag, body):
        """Change the length of a file; nothing else can change.

        Linux needs this to open a file for writing with truncation, such as
        for "echo x > ctl".  Fields with all bits set and empty strings are not
        to be changed.
        """
        fid, _nstat, _size, _type, _dev = struct.unpack("<IHHHI", body[:14])
        mode, _atime, _mtime, length = struct.unpack("<IIIQ", body[27:47])
        name, _ = self._read_str(body, 47)
        node = self._get_fid(fid)[0]
        if mode not in (0xFFFFFFFF, node.mode) or name not in ("", node.name):
            raise NineError("wstat not supported")
        if length != 0xFFFFFFFFFFFFFFFF:
            if node.is_dir or not node.writable:
                raise NineError("Permission denied")
            if length > len(node.content):
                raise NineError("wstat cannot make a file longer")
            del node.content[length:]
            node.version += 1
        self._send(Rwstat, tag, b"")

    def _t_flush(self, tag, body):
        # Requests are processed synchronously, so there is nothing to cancel.
        self._send(Rflush, tag, b"")

    # -- parsing helpers ----------------------------------------------------

    @staticmethod
    def _read_str(buf, off):
        (n,) = struct.unpack("<H", buf[off:off + 2])
        off += 2
        s = buf[off:off + n].decode("utf-8", "replace")
        return s, off + n


# ---- CLI / process entry points ------------------------------------------


def _serve_pty(args):
    master, slave = os.openpty()
    slave_name = os.ttyname(slave)
    # Put the slave line into raw mode immediately so there is no window in
    # which the default line discipline could mangle 9P bytes.
    try:
        import termios
        attrs = termios.tcgetattr(slave)
        attrs[0] &= ~(termios.IXON | termios.IXOFF | termios.ICRNL |
                      termios.INLCR | termios.ISTRIP | termios.BRKINT)
        attrs[1] &= ~termios.OPOST
        attrs[3] &= ~(termios.ECHO | termios.ICANON | termios.ISIG |
                      termios.IEXTEN)
        termios.tcsetattr(slave, termios.TCSANOW, attrs)
    except Exception:  # noqa: BLE001
        pass

    os.set_blocking(master, False)
    # Announce the slave device for the mount helper, then serve on master.
    sys.stdout.write("PTY %s\n" % slave_name)
    sys.stdout.flush()

    transport = Transport(master, master, fragment=args.fragment,
                          verbose=args.verbose)
    server = Server(transport, max_msize=args.max_msize,
                    hangup_after=args.hangup_after, verbose=args.verbose)
    try:
        server.serve_forever()
    finally:
        os.close(master)
        os.close(slave)


def _serve_fd(args):
    os.set_blocking(args.fd, False)
    transport = Transport(args.fd, args.fd, fragment=args.fragment,
                          verbose=args.verbose)
    server = Server(transport, max_msize=args.max_msize,
                    hangup_after=args.hangup_after, verbose=args.verbose)
    server.serve_forever()


def main(argv=None):
    p = argparse.ArgumentParser(description="Minimal 9P2000 PTY test server")
    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument("--pty", action="store_true",
                      help="create a PTY and print 'PTY <slave>' before serving")
    mode.add_argument("--fd", type=int,
                      help="serve over an already-open byte-stream descriptor")
    p.add_argument("--fragment", type=int, default=0,
                   help="write responses in chunks of N bytes (1 = one byte)")
    p.add_argument("--hangup-after", type=int, default=0,
                   help="close the connection after N processed messages")
    p.add_argument("--max-msize", type=int, default=DEFAULT_MAX_MSIZE,
                   help="largest msize the server will negotiate")
    p.add_argument("--verbose", action="store_true")
    args = p.parse_args(argv)

    if args.pty:
        _serve_pty(args)
    else:
        _serve_fd(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
