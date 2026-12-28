#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""End-to-end and protocol-level tests for the 9p-serial Phase 1 deliverables.

Test groups:
  * helper       - option parsing and TTY configuration via the real binary in
                   --dry-run mode (no privilege, no mount).
  * protocol     - the PTY server driven by an in-process 9P client over a
                   socketpair (no kernel involvement), including fragmentation,
                   oversized/malformed rejection, and hangup.
  * mount        - a real kernel mount through mount.9pserial (skipped unless
                   run as root with a 9P-capable kernel).  tests/vm/run.sh
                   runs them in a virtual machine.

Privileged or unavailable-kernel tests report an explicit skip; they are never
silently weakened.
"""

from __future__ import annotations

import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
PTY_SERVER_DIR = os.path.join(REPO, "tests", "pty-server")
HELPER_DIR = os.path.join(REPO, "mount-helper")
HELPER_BIN = os.path.join(HELPER_DIR, "mount.9pserial")
SERVER_PY = os.path.join(PTY_SERVER_DIR, "p9server.py")

sys.path.insert(0, HERE)
sys.path.insert(0, PTY_SERVER_DIR)

import p9client  # noqa: E402
from p9client import Client, RemoteError, parse_dir  # noqa: E402
import p9server  # noqa: E402


HELLO_CONTENT = b"Hello, 9P over serial!\n"


def build_helper():
    """Ensure the helper binary is there and current."""
    try:
        subprocess.run(["make", "-C", HELPER_DIR, "mount.9pserial"], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    except (OSError, subprocess.CalledProcessError):
        return False
    return os.path.exists(HELPER_BIN)


def ninep_supported():
    try:
        with open("/proc/filesystems", encoding="ascii") as f:
            for line in f:
                if line.split()[-1] == "9p":
                    return True
    except OSError:
        pass
    return False


def is_mounted(path):
    try:
        with open("/proc/mounts", encoding="utf-8") as f:
            return any(" " + path + " " in (" " + line) for line in f
                       if path in line)
    except OSError:
        return False


# ---------------------------------------------------------------------------
# helper: option parsing + TTY configuration (unprivileged)
# ---------------------------------------------------------------------------

class HelperDryRunTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not build_helper():
            raise unittest.SkipTest("mount.9pserial not built (run 'make')")

    def run_dry(self, dev, target, opts):
        argv = [HELPER_BIN, dev, target]
        if opts:
            argv += ["-o", opts]
        argv.append("--dry-run")
        res = subprocess.run(argv, capture_output=True, text=True, timeout=15)
        self.assertEqual(res.returncode, 0,
                         "helper failed: %s\n%s" % (res.stdout, res.stderr))
        out = {}
        for line in res.stdout.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                out[k] = v
        return out

    def test_option_parsing_only(self):
        # No device is opened when we ask for --help-style info; here we still
        # need a real TTY, so use a throwaway PTY.
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        name = os.ttyname(slave)

        out = self.run_dry(name, "/mnt/none",
                           "baud=115200,msize=8192,cache=none")
        self.assertEqual(out["baud"], "115200")
        self.assertIn("msize=8192", out["fsdata"])
        self.assertIn("rfdno=", out["fsdata"])
        self.assertIn("wfdno=", out["fsdata"])
        self.assertIn("trans=fd", out["fsdata"])
        # Default secure flags present.
        self.assertIn("nodev", out["ms_flags_str"])
        self.assertIn("nosuid", out["ms_flags_str"])
        self.assertIn("noexec", out["ms_flags_str"])

    def test_tty_configuration_applied(self):
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        name = os.ttyname(slave)

        out = self.run_dry(name, "/mnt/none", "baud=115200,rtscts,exclusive")
        self.assertEqual(out["tty_echo"], "0", "echo not disabled")
        self.assertEqual(out["tty_icanon"], "0", "canonical not disabled")
        self.assertEqual(out["tty_ixon"], "0", "IXON not disabled")
        self.assertEqual(out["tty_ixoff"], "0", "IXOFF not disabled")
        self.assertEqual(out["tty_opost"], "0", "OPOST not disabled")
        self.assertEqual(out["tty_cs8"], "1", "not 8 data bits")
        self.assertEqual(out["tty_parenb"], "0", "parity enabled")
        self.assertEqual(out["tty_cstopb"], "0", "two stop bits")
        self.assertEqual(out["tty_crtscts"], "1", "rtscts not applied")
        self.assertEqual(out["tty_ospeed"], "115200", "baud not applied")
        self.assertEqual(out["exclusive"], "1")

    def test_rejects_bad_baud(self):
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        name = os.ttyname(slave)
        res = subprocess.run(
            [HELPER_BIN, name, "/mnt/none", "-o", "baud=99", "--dry-run"],
            capture_output=True, text=True, timeout=15)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("baud", res.stderr)

    def test_rejects_non_tty(self):
        with tempfile.NamedTemporaryFile() as tf:
            res = subprocess.run(
                [HELPER_BIN, tf.name, "/mnt/none", "--dry-run"],
                capture_output=True, text=True, timeout=15)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("not a terminal", res.stderr)


# ---------------------------------------------------------------------------
# protocol: server + in-process client over a socketpair (unprivileged)
# ---------------------------------------------------------------------------

class ProtocolTests(unittest.TestCase):
    def start_server(self, fragment=0, hangup_after=0):
        a, b = socket.socketpair()
        transport = p9server.Transport(b.fileno(), b.fileno(),
                                       fragment=fragment)
        server = p9server.Server(transport, hangup_after=hangup_after)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()

        def cleanup():
            try:
                a.close()
            except OSError:
                pass
            thread.join(timeout=5)
            b.close()

        self.addCleanup(cleanup)
        client = Client(a.fileno())
        return client, server, thread, a, b

    def full_session(self, client):
        neg, ver = client.version(msize=4096)
        self.assertEqual(ver, "9P2000")
        self.assertGreaterEqual(neg, 4096)
        client.attach(0)
        # Enumerate the root directory.
        client.walk(0, 1, [])
        client.open(1, 0)
        data = client.read(1, 0, neg - 11)
        names = parse_dir(data)
        self.assertEqual(set(names), {"hello", "ctl", "info"})
        client.clunk(1)
        return neg

    def test_basic_session(self):
        client, *_ = self.start_server()
        self.full_session(client)

    def test_read_file(self):
        client, *_ = self.start_server()
        client.version()
        client.attach(0)
        self.assertEqual(client.walk(0, 1, ["hello"]), 1)
        client.open(1, 0)
        self.assertEqual(client.read(1, 0, 4096), HELLO_CONTENT)
        client.clunk(1)

    def test_stat(self):
        client, *_ = self.start_server()
        client.version()
        client.attach(0)
        client.walk(0, 1, ["hello"])
        stat = client.stat(1)
        name = p9client.parse_stat_name(stat)
        self.assertEqual(name, "hello")

    def test_write_readback(self):
        client, *_ = self.start_server()
        client.version()
        client.attach(0)
        self.assertEqual(client.walk(0, 1, ["ctl"]), 1)
        client.open(1, 2)  # ORDWR
        wrote = client.write(1, 0, b"armed\n")
        self.assertEqual(wrote, 6)
        client.clunk(1)
        # Re-open and read the value back.
        client.walk(0, 2, ["ctl"])
        client.open(2, 0)
        self.assertEqual(client.read(2, 0, 4096)[:6], b"armed\n")
        client.clunk(2)

    def test_truncate(self):
        # What Linux does for "echo x > ctl", in addition to opening it.
        client, *_ = self.start_server()
        client.version()
        client.attach(0)
        client.walk(0, 1, ["ctl"])
        client.wstat(1, length=2)
        client.open(1, 0)
        self.assertEqual(client.read(1, 0, 4096), b"id")
        client.wstat(1)     # changes nothing
        with self.assertRaises(RemoteError):
            client.wstat(1, name="other")
        client.walk(0, 2, ["hello"])
        with self.assertRaises(RemoteError):
            client.wstat(2, length=0)

    def test_readonly_file_rejects_write(self):
        client, *_ = self.start_server()
        client.version()
        client.attach(0)
        client.walk(0, 1, ["hello"])
        with self.assertRaises(RemoteError):
            client.open(1, 1)  # OWRITE on a read-only file

    def test_walk_missing(self):
        client, *_ = self.start_server()
        client.version()
        client.attach(0)
        with self.assertRaises(RemoteError):
            client.walk(0, 1, ["does-not-exist"])

    def test_unknown_version(self):
        client, *_ = self.start_server()
        neg, ver = client.version(version="NOPE")
        self.assertEqual(ver, "unknown")

    def test_fragmented_one_byte(self):
        # Every reply is written one byte at a time; the client must still
        # reassemble complete messages.
        client, *_ = self.start_server(fragment=1)
        self.full_session(client)
        client.walk(0, 3, ["hello"])
        client.open(3, 0)
        self.assertEqual(client.read(3, 0, 4096), HELLO_CONTENT)

    def test_oversized_request_rejected(self):
        client, server, thread, a, b = self.start_server()
        client.version(msize=4096)
        client.attach(0)
        # Claim a size far larger than the negotiated msize.
        os.write(a.fileno(),
                 struct.pack("<IBH", 100000, p9client.Tread, 5))
        header = client._read_exact(4)
        size = struct.unpack("<I", header)[0]
        rest = client._read_exact(size - 4)
        self.assertEqual(rest[0], p9client.Rerror)
        (n,) = struct.unpack("<H", rest[3:5])
        msg = rest[5:5 + n].decode()
        self.assertIn("too large", msg)

    def test_malformed_short_size(self):
        client, server, thread, a, b = self.start_server()
        # A frame shorter than the 7-byte minimum is unrecoverable; the server
        # must stop cleanly rather than hang or crash.
        os.write(a.fileno(), struct.pack("<I", 4))
        thread.join(timeout=5)
        self.assertFalse(thread.is_alive(), "server hung on malformed frame")

    def test_hangup_detected(self):
        client, server, thread, a, b = self.start_server(hangup_after=2)
        client.version()          # message 1
        client.attach(0)          # message 2 -> server hangs up afterwards
        thread.join(timeout=5)
        self.assertFalse(thread.is_alive())
        b.close()                 # peer gone: client now sees EOF
        with self.assertRaises((EOFError, OSError)):
            client.walk(0, 1, ["hello"])


# ---------------------------------------------------------------------------
# pty transport: server subprocess over a real PTY, driven by a userspace
# client (unprivileged).  This exercises the actual serial-style byte path -
# raw line discipline, master/slave, fragmentation - that the kernel would use,
# without needing CAP_SYS_ADMIN.
# ---------------------------------------------------------------------------

class PtyTransportTests(unittest.TestCase):
    def start_pty_server(self, fragment=0):
        argv = [sys.executable, SERVER_PY, "--pty"]
        if fragment:
            argv += ["--fragment", str(fragment)]
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL, text=True)

        def cleanup():
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
            if proc.stdout:
                proc.stdout.close()

        self.addCleanup(cleanup)
        line = proc.stdout.readline().strip()
        self.assertTrue(line.startswith("PTY "), "server did not announce PTY")
        dev = line.split(" ", 1)[1]

        fd = os.open(dev, os.O_RDWR | os.O_NOCTTY)
        self.addCleanup(os.close, fd)
        self._make_raw(fd)
        return proc, Client(fd)

    @staticmethod
    def _make_raw(fd):
        import termios
        a = termios.tcgetattr(fd)
        a[0] &= ~(termios.IXON | termios.IXOFF | termios.ICRNL |
                  termios.INLCR | termios.ISTRIP | termios.BRKINT)
        a[1] &= ~termios.OPOST
        a[3] &= ~(termios.ECHO | termios.ICANON | termios.ISIG |
                  termios.IEXTEN)
        termios.tcsetattr(fd, termios.TCSANOW, a)

    def drive(self, client):
        neg, ver = client.version(4096)
        self.assertEqual(ver, "9P2000")
        client.attach(0)
        client.walk(0, 1, [])
        client.open(1, 0)
        self.assertEqual(set(parse_dir(client.read(1, 0, neg - 11))),
                         {"hello", "ctl", "info"})
        client.clunk(1)
        client.walk(0, 2, ["hello"])
        client.open(2, 0)
        self.assertEqual(client.read(2, 0, 4096), HELLO_CONTENT)
        client.clunk(2)

    def test_pty_transport(self):
        _proc, client = self.start_pty_server()
        self.drive(client)

    def test_pty_transport_one_byte_fragments(self):
        _proc, client = self.start_pty_server(fragment=1)
        self.drive(client)


# ---------------------------------------------------------------------------
# mount: real kernel end-to-end (privileged)
# ---------------------------------------------------------------------------

def mount_precondition():
    if os.geteuid() != 0:
        return "requires root (CAP_SYS_ADMIN) to mount"
    if not ninep_supported():
        # Try to load the modules; we are root here.
        subprocess.run(["modprobe", "9p"], check=False)
        subprocess.run(["modprobe", "9pnet_fd"], check=False)
        if not ninep_supported():
            return "kernel 9P filesystem support unavailable"
    if not os.path.exists(HELPER_BIN):
        return "mount.9pserial not built"
    return None


class MountTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        reason = mount_precondition()
        if reason:
            raise unittest.SkipTest(reason)

    def start_pty_server(self, fragment=0, hangup_after=0):
        argv = [sys.executable, SERVER_PY, "--pty"]
        if fragment:
            argv += ["--fragment", str(fragment)]
        if hangup_after:
            argv += ["--hangup-after", str(hangup_after)]
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL, text=True)

        def cleanup():
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
            if proc.stdout:
                proc.stdout.close()

        self.addCleanup(cleanup)
        line = proc.stdout.readline().strip()
        self.assertTrue(line.startswith("PTY "), "server did not announce PTY")
        return proc, line.split(" ", 1)[1]

    def mountpoint(self):
        d = tempfile.mkdtemp(prefix="9pserial-mnt-")
        self.addCleanup(lambda: os.path.isdir(d) and os.rmdir(d))
        return d

    def do_mount(self, dev, mnt, extra=""):
        opts = "baud=115200,msize=4096"
        if extra:
            opts += "," + extra
        res = subprocess.run([HELPER_BIN, dev, mnt, "-o", opts],
                             capture_output=True, text=True, timeout=30)
        self.assertEqual(res.returncode, 0,
                         "mount failed: %s" % res.stderr)
        self.addCleanup(lambda: is_mounted(mnt) and
                        subprocess.run(["umount", "-l", mnt], check=False))

    def test_end_to_end(self):
        _proc, dev = self.start_pty_server()
        mnt = self.mountpoint()
        self.do_mount(dev, mnt)

        self.assertTrue(is_mounted(mnt))
        self.assertEqual(set(os.listdir(mnt)), {"hello", "ctl", "info"})

        st = os.stat(os.path.join(mnt, "hello"))
        self.assertEqual(st.st_size, len(HELLO_CONTENT))
        with open(os.path.join(mnt, "hello"), "rb") as f:
            self.assertEqual(f.read(), HELLO_CONTENT)

        with open(os.path.join(mnt, "ctl"), "w", encoding="ascii") as f:
            f.write("armed\n")
        with open(os.path.join(mnt, "ctl"), "r", encoding="ascii") as f:
            self.assertEqual(f.read().rstrip("\n"), "armed")

        res = subprocess.run(["umount", mnt], capture_output=True, text=True,
                             timeout=20)
        self.assertEqual(res.returncode, 0, "umount failed: %s" % res.stderr)
        self.assertFalse(is_mounted(mnt))

    def test_end_to_end_one_byte_fragments(self):
        _proc, dev = self.start_pty_server(fragment=1)
        mnt = self.mountpoint()
        self.do_mount(dev, mnt)
        with open(os.path.join(mnt, "hello"), "rb") as f:
            self.assertEqual(f.read(), HELLO_CONTENT)
        res = subprocess.run(["umount", mnt], timeout=20)
        self.assertEqual(res.returncode, 0)

    def test_hangup_does_not_wedge_umount(self):
        proc, dev = self.start_pty_server()
        mnt = self.mountpoint()
        self.do_mount(dev, mnt)
        self.assertTrue(is_mounted(mnt))

        # Simulate a device hangup by killing the server (closes the master).
        proc.terminate()
        proc.wait(timeout=5)

        # A lazy unmount must still detach the tree promptly.
        res = subprocess.run(["umount", "-l", mnt], capture_output=True,
                             text=True, timeout=20)
        self.assertEqual(res.returncode, 0, "umount -l failed: %s" % res.stderr)
        # Give the kernel a moment to complete the detach.
        for _ in range(50):
            if not is_mounted(mnt):
                break
            time.sleep(0.1)
        self.assertFalse(is_mounted(mnt), "mount remained after hangup")


if __name__ == "__main__":
    unittest.main(verbosity=2)
