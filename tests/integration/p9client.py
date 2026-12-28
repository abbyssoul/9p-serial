#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A tiny 9P2000 client, just enough to drive the test server in unit tests.

Not a general-purpose client; it exists so protocol-level tests can run without
a kernel mount.
"""

from __future__ import annotations

import errno
import os
import struct
import time

Tversion, Rversion = 100, 101
Tattach, Rattach = 104, 105
Rerror = 107
Tflush, Rflush = 108, 109
Twalk, Rwalk = 110, 111
Topen, Ropen = 112, 113
Tread, Rread = 116, 117
Twrite, Rwrite = 118, 119
Tclunk, Rclunk = 120, 121
Tstat, Rstat = 124, 125
Twstat, Rwstat = 126, 127

NOTAG = 0xFFFF
NOFID = 0xFFFFFFFF


def _pstr(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack("<H", len(b)) + b


class RemoteError(Exception):
    pass


class Client:
    def __init__(self, rfd, wfd=None, timeout=5.0):
        self.rfd = rfd
        self.wfd = rfd if wfd is None else wfd
        self._tag = 0
        self.timeout = timeout
        self.msize = 4096

    # -- framing ------------------------------------------------------------

    def _read_exact(self, n):
        buf = bytearray()
        deadline = time.time() + self.timeout
        while len(buf) < n:
            if time.time() > deadline:
                raise TimeoutError("timed out reading %d bytes" % n)
            try:
                chunk = os.read(self.rfd, n - len(buf))
            except OSError as e:
                if e.errno in (errno.EAGAIN, errno.EINTR):
                    time.sleep(0.001)
                    continue
                raise
            if not chunk:
                raise EOFError("connection closed")
            buf += chunk
        return bytes(buf)

    def _write_all(self, data):
        off = 0
        while off < len(data):
            try:
                off += os.write(self.wfd, data[off:])
            except OSError as e:
                if e.errno in (errno.EAGAIN, errno.EINTR):
                    time.sleep(0.001)
                    continue
                raise

    def _rpc(self, mtype, body):
        tag = NOTAG if mtype == Tversion else self._tag
        if mtype != Tversion:
            self._tag = (self._tag + 1) & 0xFFFE
        msg = struct.pack("<IBH", 7 + len(body), mtype, tag) + body
        self._write_all(msg)

        header = self._read_exact(4)
        size = struct.unpack("<I", header)[0]
        rest = self._read_exact(size - 4)
        rtype = rest[0]
        rtag = struct.unpack("<H", rest[1:3])[0]
        payload = rest[3:]
        if rtype == Rerror:
            (n,) = struct.unpack("<H", payload[:2])
            raise RemoteError(payload[2:2 + n].decode("utf-8", "replace"))
        if rtag != tag:
            raise RemoteError("tag mismatch: sent %d got %d" % (tag, rtag))
        if rtype != mtype + 1:
            raise RemoteError("unexpected reply type %d" % rtype)
        return payload

    # -- operations ---------------------------------------------------------

    def version(self, msize=4096, version="9P2000"):
        body = struct.pack("<I", msize) + _pstr(version)
        payload = self._rpc(Tversion, body)
        neg = struct.unpack("<I", payload[:4])[0]
        (n,) = struct.unpack("<H", payload[4:6])
        ver = payload[6:6 + n].decode()
        self.msize = neg
        return neg, ver

    def attach(self, fid, uname="nobody", aname=""):
        body = struct.pack("<II", fid, NOFID) + _pstr(uname) + _pstr(aname)
        return self._rpc(Tattach, body)  # returns qid[13]

    def walk(self, fid, newfid, names):
        body = struct.pack("<IIH", fid, newfid, len(names))
        for name in names:
            body += _pstr(name)
        payload = self._rpc(Twalk, body)
        (nwqid,) = struct.unpack("<H", payload[:2])
        return nwqid

    def open(self, fid, mode=0):
        payload = self._rpc(Topen, struct.pack("<IB", fid, mode))
        return payload  # qid[13] iounit[4]

    def read(self, fid, offset, count):
        payload = self._rpc(Tread, struct.pack("<IQI", fid, offset, count))
        (n,) = struct.unpack("<I", payload[:4])
        return payload[4:4 + n]

    def write(self, fid, offset, data):
        body = struct.pack("<IQI", fid, offset, len(data)) + data
        payload = self._rpc(Twrite, body)
        return struct.unpack("<I", payload[:4])[0]

    def wstat(self, fid, mode=0xFFFFFFFF, length=0xFFFFFFFFFFFFFFFF, name=""):
        """Change what is given, and nothing else."""
        stat = (struct.pack("<HI", 0xFFFF, 0xFFFFFFFF) + b"\xff" * 13 +
                struct.pack("<IIIQ", mode, 0xFFFFFFFF, 0xFFFFFFFF, length) +
                _pstr(name) + _pstr("") * 3)
        stat = struct.pack("<H", len(stat)) + stat
        self._rpc(Twstat, struct.pack("<IH", fid, len(stat)) + stat)

    def stat(self, fid):
        payload = self._rpc(Tstat, struct.pack("<I", fid))
        # n[2] then stat (which begins with its own size[2]).
        return payload[2:]

    def clunk(self, fid):
        self._rpc(Tclunk, struct.pack("<I", fid))

    def flush(self, oldtag):
        self._rpc(Tflush, struct.pack("<H", oldtag))


def parse_stat_name(stat_bytes):
    """Extract the name field from an encoded stat structure."""
    # size[2] type[2] dev[4] qid[13] mode[4] atime[4] mtime[4] length[8] name[s]
    off = 2 + 2 + 4 + 13 + 4 + 4 + 4 + 8
    (n,) = struct.unpack("<H", stat_bytes[off:off + 2])
    return stat_bytes[off + 2:off + 2 + n].decode("utf-8", "replace")


def parse_dir(data):
    """Split a directory read payload into entry names."""
    names = []
    off = 0
    while off + 2 <= len(data):
        (sz,) = struct.unpack("<H", data[off:off + 2])
        entry = data[off:off + 2 + sz]
        names.append(parse_stat_name(entry))
        off += 2 + sz
    return names
