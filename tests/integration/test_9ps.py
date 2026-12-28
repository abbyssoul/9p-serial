#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""End-to-end tests of mount.9ps.

Test groups:
  * CheckTests    - the real binary with --dry-run, which does everything but
                    mount(2), against a TLS server around the server of the
                    serial tests (no privilege).
  * MountTests    - mounts through the relay (root, 9P in the kernel).
  * KtlsTests     - the same with the kernel doing TLS (module "tls" as well).
  * ApsioTests    - load with the example server "tls-9p" of libapsio, if the
                    environment variable APSIO_TLS_9P has its path.

Certificates are made for each run with the openssl command.  SLOW_TESTS=1 adds
tests that wait for a time limit of 30 seconds.  MOUNT_9PS=path tests another
build, such as one with sanitizers.
"""

from __future__ import annotations

import hashlib
import os
import pwd
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
HELPER_DIR = os.path.join(REPO, "mount-helper")
HELPER = os.environ.get("MOUNT_9PS") or os.path.join(HELPER_DIR, "mount.9ps")

sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "tests", "pty-server"))

import p9server  # noqa: E402
from test_integration import (HELLO_CONTENT, is_mounted,  # noqa: E402
                              ninep_supported)

ME = pwd.getpwuid(os.getuid()).pw_name
NOBODY = pwd.getpwnam("nobody")


# ---------------------------------------------------------------------------
# certificates
# ---------------------------------------------------------------------------

def ordinary_accounts():
    """One that is not of the system, if any.  libapsio lets nobody else in."""
    return [a for a in pwd.getpwall() if 1000 <= a.pw_uid < 60000][:1]


class Certificates:
    """Two authorities, for servers and users, and what they have issued."""

    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="9ps-test-")
        os.chmod(self.dir, 0o755)
        for name in ("servers", "users"):
            self.openssl("req", "-x509", "-newkey", "ec", "-pkeyopt",
                         "ec_paramgen_curve:P-256", "-nodes", "-days", "2",
                         "-subj", "/CN=%s authority" % name,
                         "-keyout", self[name + "-ca.key"],
                         "-out", self[name + "-ca.crt"])
        self.issue("server", "servers",
                   "DNS:localhost,IP:127.0.0.1,IP:::1", "serverAuth")
        self.issue("other-server", "servers", "DNS:other.example",
                   "serverAuth")
        self.issue("user", "users", "email:%s@example.org" % ME, "clientAuth")
        self.issue("guest", "users", "email:9p-guest@example.org",
                   "clientAuth")
        self.issue("nameless", "users", "DNS:nameless", "clientAuth")
        self.issue("two", "users",
                   "email:a@example.org,email:b@example.org", "clientAuth")
        for account in ordinary_accounts():
            self.issue("account", "users",
                       "email:%s@example.org" % account.pw_name, "clientAuth")
        self.issue("foreign", "servers", "email:%s@example.org" % ME,
                   "clientAuth")

    def __getitem__(self, name):
        return os.path.join(self.dir, name)

    @staticmethod
    def openssl(*args):
        subprocess.run(["openssl", *args], check=True, capture_output=True)

    def issue(self, name, authority, subject, usage):
        extensions = self[name + ".ext"]
        with open(extensions, "w", encoding="ascii") as f:
            f.write("subjectAltName=%s\nextendedKeyUsage=%s\n"
                    % (subject, usage))
        self.openssl("req", "-newkey", "ec", "-pkeyopt",
                     "ec_paramgen_curve:P-256", "-nodes", "-subj",
                     "/CN=" + name, "-keyout", self[name + ".key"],
                     "-out", self[name + ".csr"])
        self.openssl("x509", "-req", "-in", self[name + ".csr"], "-days", "2",
                     "-CA", self[authority + "-ca.crt"],
                     "-CAkey", self[authority + "-ca.key"],
                     "-CAcreateserial", "-extfile", extensions,
                     "-out", self[name + ".crt"])


CERTS = None


def setUpModule():
    global CERTS
    subprocess.run(["make", "-s", "-C", HELPER_DIR, "mount.9ps"], check=True)
    CERTS = Certificates()


def tearDownModule():
    shutil.rmtree(CERTS.dir)


# ---------------------------------------------------------------------------
# server
# ---------------------------------------------------------------------------

class TlsTransport:
    def __init__(self, connection):
        self.connection = connection

    def read_exact(self, n):
        data = b""
        while len(data) < n:
            try:
                chunk = self.connection.recv(n - len(data))
            except OSError:
                return None
            if not chunk:
                return None
            data += chunk
        return data

    def write_all(self, data):
        self.connection.sendall(data)


class Session(p9server.Server):
    """Accepts the user of the certificate, and the tree /files."""

    def _t_attach(self, tag, body):
        uname, offset = self._read_str(body, 8)
        aname, offset = self._read_str(body, offset)
        names = self.t.connection.getpeercert()["subjectAltName"]
        users = [v.split("@")[0] for kind, v in names if kind == "email"]
        if uname not in users:
            raise p9server.NineError("this is not your certificate")
        if aname != "/files":
            raise p9server.NineError("no such tree")
        super()._t_attach(tag, body)


class TlsServer:
    """One thread per connection, until close()."""

    def __init__(self, address="127.0.0.1", certificate="server",
                 version=ssl.TLSVersion.TLSv1_3, session=Session):
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.maximum_version = version
        self.context.load_cert_chain(CERTS[certificate + ".crt"],
                                     CERTS[certificate + ".key"])
        self.context.load_verify_locations(CERTS["users-ca.crt"])
        self.context.verify_mode = ssl.CERT_REQUIRED
        self.session = session
        self.ended = threading.Semaphore(0)     # one for each session
        self.connections = []
        family = socket.AF_INET6 if ":" in address else socket.AF_INET
        self.listener = socket.create_server((address, 0), family=family)
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                connection, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(connection,),
                             daemon=True).start()

    def serve(self, connection):
        try:
            with self.context.wrap_socket(connection, server_side=True) as tls:
                self.connections.append(tls)
                self.session(TlsTransport(tls)).serve_forever()
        except OSError:
            pass
        finally:
            self.ended.release()

    def hang_up(self):
        for connection in self.connections:
            try:
                connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def close(self):
        try:
            self.listener.shutdown(socket.SHUT_RDWR)    # ends accept()
        except OSError:
            pass
        self.listener.close()
        self.hang_up()


class HelperTestCase(unittest.TestCase):
    ktls = False

    def server(self, **options):
        server = TlsServer(**options)
        self.addCleanup(server.close)
        return server

    def options(self, server, user="user", **changes):
        """-o list; a change to None leaves an option out."""
        options = {"cert": CERTS[user + ".crt"], "key": CERTS[user + ".key"],
                   "ca": CERTS["servers-ca.crt"], "port": server.port,
                   "version": "9p2000"}
        options.update(changes)
        items = ["%s=%s" % (k, v) for k, v in options.items() if v is not None]
        return ",".join(items + (["ktls"] if self.ktls else []))

    def run_helper(self, server, *flags, source="127.0.0.1:/files",
                   target="/mnt", program=(HELPER,), **options):
        return subprocess.run(
            [*program, source, target, "-o", self.options(server, **options),
             *flags], capture_output=True, text=True, timeout=60)


# ---------------------------------------------------------------------------
# everything but mount(2)
# ---------------------------------------------------------------------------

class CheckTests(HelperTestCase):
    def check(self, server=None, **options):
        result = self.run_helper(server or self.server(), "-f", **options)
        self.assertEqual(result.returncode, 0, result.stderr)
        return dict(line.split("=", 1) for line in result.stdout.splitlines())

    def refuse(self, text, server=None, **options):
        result = self.run_helper(server or self.server(), "-f", **options)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(text, result.stderr)
        self.assertEqual(result.stdout, "")

    def test_accepted(self):
        server = self.server()
        out = self.check(server)
        self.assertEqual(out["source"], "127.0.0.1:/files")
        self.assertEqual(out["ms_flags_str"], "nosuid,nodev")
        data = out["fsdata"].split(",")
        # What the kernel is told by default: only this user may use it.
        self.assertEqual(data[0], "trans=fd")
        for item in ("cache=none", "msize=65536", "uname=" + ME,
                     "aname=/files", "access=%d" % os.getuid(),
                     "version=9p2000"):
            self.assertIn(item, data)
        self.assertTrue(server.ended.acquire(timeout=5))

    def test_names_of_the_server(self):
        self.check(source="localhost:/files")
        self.refuse("mismatch", self.server(certificate="other-server"))
        self.check(self.server(certificate="other-server"),
                   servername="other.example")
        self.refuse("mismatch", servername="other.example")

    def test_ipv6(self):
        try:
            server = self.server(address="::1")
        except OSError:
            self.skipTest("no IPv6 here")
        self.check(server, source="[::1]:/files")
        self.refuse("brackets", server, source="::1:/files")

    def test_server_not_trusted(self):
        self.refuse("certificate is not accepted", ca=CERTS["users-ca.crt"])
        self.refuse("certificate is not accepted", ca=None)
        self.refuse("cannot use authorities", ca="/nonexistent")

    def test_old_tls_refused(self):
        self.refuse("TLS handshake",
                    self.server(version=ssl.TLSVersion.TLSv1_2))

    def test_user_not_trusted(self):
        self.refuse("the server does not let us in", user="foreign")

    def test_refused_by_9p(self):
        self.refuse("refuses user 'root2'", uname="root2", access="any")
        self.refuse("this is not your certificate", uname="root2", access="any")
        self.refuse("no such tree", source="127.0.0.1:/secret")
        self.refuse("no such tree", source="127.0.0.1")

    def test_user_of_certificate(self):
        out = self.check(user="guest", access="any")
        self.assertIn("uname=9p-guest", out["fsdata"].split(","))
        self.refuse("no user '9p-guest' here", user="guest")
        self.refuse("use the option uname=", user="nameless")
        self.refuse("use the option uname=", user="two")
        self.refuse("does not name one user", user="two", access="any")

    def test_options(self):
        self.refuse("cert= and key= are needed", key=None)
        self.refuse("invalid port", port="70000")
        self.refuse("invalid msize", msize="100")
        self.refuse("aname is a part of the source", aname="/x")
        self.refuse("has a comma", source="127.0.0.1:/a,access=any")
        self.assertIn("msize=4096", self.check(msize="4096")["fsdata"])

    def test_keys(self):
        server = self.server()
        self.refuse("cannot use key", server, key="/nonexistent")
        self.refuse("cannot use certificate", server, cert="/dev/null")
        self.refuse("cannot use key", server, key=CERTS["guest.key"])
        bad = CERTS["public.key"]
        shutil.copyfile(CERTS["user.key"], bad)
        os.chmod(bad, 0o644)
        self.refuse("accessible to everybody", server, key=bad)
        locked = CERTS["locked.key"]
        CERTS.openssl("ec", "-in", CERTS["user.key"], "-aes256",
                      "-passout", "pass:x", "-out", locked)
        os.chmod(locked, 0o600)
        self.refuse("without a passphrase", server, key=locked)
        # Not even with a terminal to ask on: it would hang.
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        result = subprocess.run(
            ["setsid", "--ctty", HELPER, "127.0.0.1:/files", "/mnt", "-f",
             "-o", self.options(server, key=locked)],
            stdin=slave, capture_output=True, text=True, timeout=10)
        self.assertIn("without a passphrase", result.stderr)

    def test_no_server(self):
        server = self.server()
        server.close()
        self.refuse("Connection refused", server)
        self.refuse("cannot find host", server, source="nowhere.invalid:/files")

    def test_not_9p(self):
        class Web(Session):
            def serve_forever(self):
                self.t.read_exact(4)
                self.t.write_all(b"HTTP/1.1 400 Bad Request\r\n\r\n")
        self.refuse("does not speak 9P", self.server(session=Web))

    @unittest.skipUnless(os.environ.get("SLOW_TESTS"), "SLOW_TESTS not set")
    def test_silent_server(self):
        with socket.create_server(("127.0.0.1", 0)) as listener:
            server = type("Silent", (), {"port": listener.getsockname()[1]})
            begin = time.monotonic()
            self.refuse("does not answer", server)
            self.assertLess(time.monotonic() - begin, 40)

    @unittest.skipIf(os.geteuid() == 0, "needs an ordinary user")
    def test_mount_needs_root(self):
        server = self.server()
        with tempfile.TemporaryDirectory() as target:
            result = self.run_helper(server, target=target)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Only root can mount", result.stderr)
        # The relay had started already, and must not stay.
        self.assertTrue(server.ended.acquire(timeout=5))


# ---------------------------------------------------------------------------
# mounts
# ---------------------------------------------------------------------------

def relays(source):
    """Processes that serve a mount."""
    found = []
    for pid in filter(str.isdigit, os.listdir("/proc")):
        try:
            with open("/proc/%s/cmdline" % pid, "rb") as f:
                arguments = f.read().split(b"\0")
        except OSError:
            continue
        if (arguments[0].endswith(b"mount.9ps") and
                source.encode() in arguments):
            found.append(int(pid))
    return found


def wait_until(condition, seconds=10):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if condition():
            return True
        time.sleep(0.05)
    return False


def as_user(uid, *command):
    return subprocess.run(
        ["setpriv", "--reuid", str(uid), "--regid", str(uid),
         "--clear-groups", *command],
        capture_output=True, text=True, timeout=20)


class MountTestCase(HelperTestCase):
    @classmethod
    def setUpClass(cls):
        if os.geteuid() != 0:
            raise unittest.SkipTest("requires root to mount")
        modules = ["9p", "9pnet_fd"] + (["tls"] if cls.ktls else [])
        subprocess.run(["modprobe", "-a", *modules], check=False)
        if not ninep_supported():
            raise unittest.SkipTest("kernel has no 9P support")
        if cls.ktls and not os.path.exists("/proc/net/tls_stat"):
            raise unittest.SkipTest("kernel has no TLS support")

    def mountpoint(self):
        path = tempfile.mkdtemp(prefix="9ps-mnt-")
        self.addCleanup(os.rmdir, path)
        return path

    def mount(self, server, *flags, **options):
        target = self.mountpoint()
        result = self.run_helper(server, *flags, target=target, **options)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.addCleanup(lambda: is_mounted(target) and subprocess.run(
            ["umount", "-l", target], check=False))
        self.assertTrue(is_mounted(target))
        self.assertEqual(len(relays("127.0.0.1:/files")),
                         0 if self.ktls else 1)
        return target

    def unmount(self, target):
        subprocess.run(["umount", target], check=True, timeout=20)
        self.assertFalse(is_mounted(target))
        self.assertTrue(wait_until(lambda: not relays("127.0.0.1:/files")),
                        "the relay stays")


class MountTests(MountTestCase):
    def test_files(self):
        server = self.server()
        target = self.mount(server)
        self.assertEqual(set(os.listdir(target)), {"hello", "ctl", "info"})
        with open(target + "/hello", "rb") as f:
            self.assertEqual(f.read(), HELLO_CONTENT)
        with open(target + "/ctl", "w", encoding="ascii") as f:
            f.write("armed\n")
        with open(target + "/ctl", encoding="ascii") as f:
            self.assertEqual(f.read().rstrip("\n"), "armed")
        self.unmount(target)
        self.assertTrue(server.ended.acquire(timeout=5),
                        "the connection stays open")

    def test_only_its_user(self):
        """Who can use the mount is that user on the server."""
        target = self.mount(self.server())
        result = as_user(NOBODY.pw_uid, "cat", target + "/hello")
        self.assertNotEqual(result.returncode, 0, "others can read")
        self.unmount(target)

        target = self.mount(self.server(), user="guest", access="any")
        result = as_user(NOBODY.pw_uid, "cat", target + "/hello")
        self.assertEqual(result.stdout.encode(), HELLO_CONTENT, result.stderr)
        self.unmount(target)

    def test_mounts_of_several_users(self):
        first = self.mount(self.server())
        self.unmount(first)
        targets = []
        server = self.server()
        for user in ("user", "guest"):
            target = self.mountpoint()
            result = self.run_helper(server, target=target, user=user,
                                     access="any")
            self.assertEqual(result.returncode, 0, result.stderr)
            targets.append(target)
        for target in targets:
            with open(target + "/hello", "rb") as f:
                self.assertEqual(f.read(), HELLO_CONTENT)
        for target in targets:
            subprocess.run(["umount", target], check=True, timeout=20)
        self.assertTrue(wait_until(lambda: not relays("127.0.0.1:/files")))

    def test_server_goes_away(self):
        server = self.server()
        target = self.mount(server)
        server.close()
        begin = time.monotonic()
        with self.assertRaises(OSError):
            os.listdir(target)
        self.assertLess(time.monotonic() - begin, 10)
        self.unmount(target)

    def test_failed_mount_leaves_nothing(self):
        server = self.server()
        result = self.run_helper(server, target="/nonexistent")
        self.assertEqual(result.returncode, 1)
        self.assertIn("'/nonexistent' does not exist", result.stderr)
        self.assertTrue(server.ended.acquire(timeout=5))
        self.assertTrue(wait_until(lambda: not relays("127.0.0.1:/files")))

    def test_other_namespace(self):
        other = subprocess.Popen(["unshare", "-m", "sleep", "60"])
        self.addCleanup(other.wait)
        self.addCleanup(other.kill)
        ours = os.readlink("/proc/self/ns/mnt")
        self.assertTrue(wait_until(lambda: os.readlink(
            "/proc/%d/ns/mnt" % other.pid) != ours))
        target = self.mountpoint()
        result = self.run_helper(self.server(), "-N", str(other.pid),
                                 target=target)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(is_mounted(target))
        with open("/proc/%d/mounts" % other.pid, encoding="utf-8") as f:
            self.assertIn(target, f.read())

    def test_through_mount(self):
        """mount(8) finds the helper after 'make install'."""
        if not os.path.exists("/sbin/mount.9ps"):
            self.skipTest("mount.9ps is not installed")
        server = self.server()
        target = self.mountpoint()
        result = self.run_helper(server, target=target,
                                 program=("mount", "-t", "9ps", "-v"))
        self.assertEqual(result.returncode, 0, result.stderr)
        with open(target + "/hello", "rb") as f:
            self.assertEqual(f.read(), HELLO_CONTENT)
        self.unmount(target)

    def test_relay_has_no_privileges(self):
        if self.ktls:
            self.skipTest("there is no relay")
        target = self.mount(self.server())
        (relay,) = relays("127.0.0.1:/files")
        with open("/proc/%d/status" % relay, encoding="ascii") as f:
            status = dict(line.rstrip("\n").split(":\t", 1) for line in f
                          if ":\t" in line)
        self.assertEqual(status["Uid"].split(), [str(NOBODY.pw_uid)] * 4)
        self.assertEqual(status["Gid"].split(), [str(NOBODY.pw_gid)] * 4)
        self.assertEqual(status["Groups"].strip(), "")
        self.assertEqual(int(status["CapPrm"], 16), 0)
        self.assertEqual(int(status["CapEff"], 16), 0)
        self.assertEqual(status["NoNewPrivs"], "1")
        self.assertNotEqual(status["VmLck"].split()[0], "0")
        # The two ends, /dev/null three times, and the system log if any.
        self.assertLessEqual(len(os.listdir("/proc/%d/fd" % relay)), 6)
        self.assertEqual(os.readlink("/proc/%d/cwd" % relay), "/")
        self.unmount(target)

    def test_relay_killed(self):
        if self.ktls:
            self.skipTest("there is no relay")
        target = self.mount(self.server())
        os.kill(relays("127.0.0.1:/files")[0], signal.SIGKILL)
        with self.assertRaises(OSError):
            os.listdir(target)
        self.unmount(target)


class KtlsTests(MountTests):
    ktls = True


# ---------------------------------------------------------------------------
# load
# ---------------------------------------------------------------------------

@unittest.skipUnless(os.environ.get("APSIO_TLS_9P"), "APSIO_TLS_9P not set")
class ApsioTests(MountTestCase):
    """Many requests at once, large files, and the extensions of Linux."""

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        if not ordinary_accounts():
            raise unittest.SkipTest("needs an account that is not of the system")
        (cls.account,) = ordinary_accounts()

    def start(self):
        # Not /tmp: the server can not serve the overlay of tests/vm.
        keys = tempfile.mkdtemp(prefix="9ps-apsio-", dir="/run")
        self.addCleanup(shutil.rmtree, keys)
        for name in ("server.crt", "server.key", "users-ca.crt"):
            shutil.copy(CERTS[name], keys)
        self.data = keys + "/data"
        os.mkdir(self.data)
        for name in ("", "/server.key", "/data"):
            os.chown(keys + name, self.account.pw_uid, self.account.pw_gid)
        with socket.create_server(("127.0.0.1", 0)) as s:
            port = s.getsockname()[1]
        log = open(keys + "/log", "wb")
        self.addCleanup(log.close)
        process = subprocess.Popen(
            [os.environ["APSIO_TLS_9P"], "tls:127.0.0.1:%d" % port, keys,
             "example.org", self.data], stdout=log, stderr=log,
            user=self.account.pw_uid, group=self.account.pw_gid,
            extra_groups=[])
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)

        def listens():
            with socket.socket() as s:
                return s.connect_ex(("127.0.0.1", port)) == 0
        self.assertTrue(wait_until(listens), "the server does not start")
        return type("Apsio", (), {"port": port})

    def load(self, target):
        """Files written and read by several processes at once."""
        script = """
            set -e; cd "$1"
            for n in 1 2 3 4; do (
                mkdir $n; cp "$2" $n/big; sha256sum < $n/big > $n/sum
                i=0; while [ $i -lt 50 ]; do echo $n $i > $n/f$i
                i=$((i+1)); done
            ) & pids="$pids $!"; done
            for p in $pids; do wait $p; done
            cat */sum | sort -u | wc -l; cat */f* | wc -l"""
        source = self.data + "/../source"
        content = os.urandom(1 << 20) * 48
        with open(source, "wb") as f:
            f.write(content)
        result = subprocess.run(["sh", "-c", script, "sh", target, source],
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.split(), ["1", "200"])
        with open(self.data + "/4/big", "rb") as f:
            self.assertEqual(hashlib.sha256(f.read()).digest(),
                             hashlib.sha256(content).digest())

    def test_root_is_refused(self):
        result = self.run_helper(self.start(), target=self.mountpoint(),
                                 version=None)
        self.assertEqual(result.returncode, 1)
        self.assertIn("refuses user 'root'", result.stderr)

    def test_load(self):
        for ktls in (False, True):
            with self.subTest(ktls=ktls):
                if ktls and not os.path.exists("/proc/net/tls_stat"):
                    self.skipTest("kernel has no TLS support")
                self.ktls = ktls
                target = self.mount(self.start(), user="account",
                                    version=None, access="any")
                self.load(target)
                os.rename(target + "/1/f1", target + "/2/moved")
                os.symlink("moved", target + "/2/link")
                self.assertEqual(os.readlink(target + "/2/link"), "moved")
                self.unmount(target)


if __name__ == "__main__":
    unittest.main(verbosity=2)
