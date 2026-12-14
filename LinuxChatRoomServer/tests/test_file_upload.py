#!/usr/bin/env python3
"""Run file-transfer integration tests against an isolated Redis and server."""

import pathlib
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest

SOURCE = pathlib.Path(__file__).resolve().parents[1]
VERSION = 3
LOGIN, CHAT, REGISTER, SELF = 0x08, 0x10, 0x20, 0x28
CREATE, CHUNK, FINISH, CANCEL = 0x19, 0x1A, 0x1B, 0x1C
DOWNLOAD, DOWNLOAD_CHUNK, DOWNLOAD_FINISH = 0x1D, 0x1E, 0x1F
STREAM_CREATE = 0x30


def available_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def frame(kind, body=b""):
    return struct.pack(">IHB", len(body), VERSION, kind) + body


def field(value):
    return struct.pack(">H", len(value)) + value


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        part = sock.recv(size - len(data))
        if not part:
            raise AssertionError("Connection closed before full response")
        data.extend(part)
    return bytes(data)


def read_frame(sock):
    length, version, kind = struct.unpack(">IHB", read_exact(sock, 7))
    if version != VERSION:
        raise AssertionError(version)
    return kind, read_exact(sock, length)


def response(sock, expected_type):
    kind, body = read_frame(sock)
    if kind != expected_type:
        raise AssertionError((kind, expected_type))
    return body


def upload_result(sock, expected_type):
    return transfer_result(response(sock, expected_type))


def transfer_result(body):
    if len(body) < 27:
        raise AssertionError("Short upload result")
    success, file_id, transfer_id, offset, size = struct.unpack(">BQQQH", body[:27])
    if len(body) != 27 + size:
        raise AssertionError("Invalid upload result length")
    return success, file_id, transfer_id, offset, body[27:].decode("utf-8")


def download_info(sock):
    body = response(sock, DOWNLOAD)
    if len(body) < 37:
        raise AssertionError("Short download response")
    ok, file_id, transfer_id, size, offset, name_size = struct.unpack(">BQQQQH", body[:35])
    name_end = 35 + name_size
    if len(body) < name_end + 2:
        raise AssertionError("Invalid download file name length")
    error_size = struct.unpack(">H", body[name_end:name_end + 2])[0]
    if len(body) != name_end + 2 + error_size:
        raise AssertionError("Invalid download error length")
    return (ok, file_id, transfer_id, size, offset, body[35:name_end].decode("utf-8"),
            body[name_end + 2:].decode("utf-8"))


def wait_for(port, process):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError("Process exited during startup")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("Process did not start")


class UploadIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("g++", "redis-server", "redis-cli"):
            if not shutil.which(tool):
                raise unittest.SkipTest("Missing tool: " + tool)
        cls.temp = tempfile.TemporaryDirectory(prefix="chat-upload-test-")
        cls.root = pathlib.Path(cls.temp.name)
        cls.redis_port = available_port()
        cls.server_port = available_port()
        while cls.server_port == cls.redis_port:
            cls.server_port = available_port()
        for name in ("main.cpp", "HandleClientMessage.cpp", "HandleClientMessage.h",
                     "SendServerMessage.cpp", "SendServerMessage.h"):
            data = (SOURCE / name).read_bytes()
            if name == "HandleClientMessage.cpp":
                old = b'"127.0.0.1", 6379'
                if old not in data:
                    raise RuntimeError("Could not substitute isolated Redis port")
                data = data.replace(old, ('"127.0.0.1", %d' % cls.redis_port).encode())
            (cls.root / name).write_bytes(data)
        cls.binary = cls.root / "server"
        subprocess.run(["g++", "-std=c++11", str(cls.root / "main.cpp"),
                        str(cls.root / "HandleClientMessage.cpp"), str(cls.root / "SendServerMessage.cpp"),
                        "-lhiredis", "-lsodium", "-o", str(cls.binary)], check=True)
        cls.redis = subprocess.Popen(["redis-server", "--bind", "127.0.0.1", "--port", str(cls.redis_port),
                                      "--save", "", "--appendonly", "no", "--dir", str(cls.root)],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        cls.server = None
        try:
            wait_for(cls.redis_port, cls.redis)
            cls.server = subprocess.Popen([str(cls.binary), str(cls.server_port)], cwd=cls.root,
                                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            wait_for(cls.server_port, cls.server)
            for account in (b"alice", b"bob"):
                with cls.connect() as sock:
                    sock.sendall(frame(REGISTER, field(account) + field(b"password123") + field(account)))
                    if response(sock, REGISTER) != b"\x01":
                        raise AssertionError("Could not register test user")
        except BaseException:
            cls.tearDownClass()
            raise

    @classmethod
    def tearDownClass(cls):
        for process in (getattr(cls, "server", None), getattr(cls, "redis", None)):
            if process is not None and process.poll() is None:
                process.terminate()
                process.wait(timeout=5)
        if hasattr(cls, "temp"):
            cls.temp.cleanup()

    @classmethod
    def connect(cls):
        return socket.create_connection(("127.0.0.1", cls.server_port), timeout=3)

    def login(self, account):
        sock = self.connect()
        sock.sendall(frame(LOGIN, field(account) + field(b"password123")))
        self.assertEqual(response(sock, LOGIN), b"\x01")
        self.addCleanup(sock.close)
        return sock

    def redis_value(self, *args):
        return subprocess.check_output(["redis-cli", "-h", "127.0.0.1", "-p", str(self.redis_port),
                                        "--raw", *args]).rstrip(b"\n")

    def create(self, sock, name, size):
        sock.sendall(frame(CREATE, struct.pack(">IQ", 1, size) + field(name)))
        return upload_result(sock, CREATE)

    def stream_create(self, sock, name, size):
        sock.sendall(frame(STREAM_CREATE, struct.pack(">IQ", 1, size) + field(name)))
        body = response(sock, STREAM_CREATE)
        if len(body) < 37:
            raise AssertionError("Short stream response")
        ok, file_id, transfer_id, port = struct.unpack(">BQQH", body[:19])
        token = body[19:35]
        error_size = struct.unpack(">H", body[35:37])[0]
        if len(body) != 37 + error_size:
            raise AssertionError("Invalid stream response length")
        return ok, file_id, transfer_id, port, token, body[37:].decode("utf-8")

    def stream_socket(self, stream):
        sock = socket.create_connection(("127.0.0.1", stream[3]), timeout=3)
        self.addCleanup(sock.close)
        return sock

    def test_stream_upload_and_chat(self):
        alice, bob = self.login(b"alice"), self.login(b"bob")
        content = bytes(range(256)) * 5000
        created = self.stream_create(alice, b"stream.bin", len(content))
        self.assertEqual(created[0], 1, created[-1])
        self.assertNotEqual(created[3], 0)
        data = self.stream_socket(created)
        header = struct.pack(">Q", created[2]) + created[4]
        data.sendall(header[:5])
        data.sendall(header[5:] + content[:12345])
        text = b"chat while streaming"
        alice.sendall(frame(CHAT, struct.pack(">II", 1, len(text)) + text))
        self.assertTrue(response(bob, CHAT).endswith(text))
        data.sendall(content[12345:])
        alice.settimeout(0.2)
        with self.assertRaises(socket.timeout):
            alice.recv(1)
        alice.settimeout(3)
        data.shutdown(socket.SHUT_WR)
        self.assertEqual(upload_result(alice, FINISH)[:4], (1, created[1], created[2], len(content)))
        self.assertEqual((self.root / "filedata" / str(created[1])).read_bytes(), content)
        self.assertEqual(self.redis_value("HGET", "chat:file:%d" % created[1], "status"), b"available")

    def test_stream_invalid_token_and_replay(self):
        alice = self.login(b"alice")
        created = self.stream_create(alice, b"token.bin", 2)
        wrong = self.stream_socket(created)
        wrong.sendall(struct.pack(">Q", created[2]) + bytes(16))
        self.assertEqual(wrong.recv(1), b"")
        data = self.stream_socket(created)
        data.sendall(struct.pack(">Q", created[2]) + created[4] + b"ab")
        replay = self.stream_socket(created)
        replay.sendall(struct.pack(">Q", created[2]) + created[4])
        self.assertEqual(replay.recv(1), b"")
        data.shutdown(socket.SHUT_WR)
        self.assertEqual(upload_result(alice, FINISH)[:4], (1, created[1], created[2], 2))

    def test_stream_requires_login_and_supports_fixed_data_port(self):
        with self.connect() as sock:
            self.assertEqual(self.stream_create(sock, b"unauthenticated", 0)[0], 0)
        control_port = available_port()
        data_port = available_port()
        while data_port in (control_port, self.server_port, self.redis_port):
            data_port = available_port()
        process = subprocess.Popen([str(self.binary), str(control_port), str(data_port)], cwd=self.root,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_for(control_port, process)
            with socket.create_connection(("127.0.0.1", control_port), timeout=3) as sock:
                sock.sendall(frame(LOGIN, field(b"alice") + field(b"password123")))
                self.assertEqual(response(sock, LOGIN), b"\x01")
                created = self.stream_create(sock, b"fixed-port", 0)
                self.assertEqual(created[0], 1)
                self.assertEqual(created[3], data_port)
                with socket.create_connection(("127.0.0.1", data_port), timeout=3) as data:
                    data.sendall(struct.pack(">Q", created[2]) + created[4])
                    data.shutdown(socket.SHUT_WR)
                    self.assertEqual(upload_result(sock, FINISH)[:4], (1, created[1], created[2], 0))
        finally:
            process.terminate()
            process.wait(timeout=5)

    def test_stream_empty_short_and_excess(self):
        alice = self.login(b"alice")
        for size, content, succeeds in ((0, b"", True), (4, b"ab", False), (2, b"abc", False)):
            with self.subTest(size=size, content=content):
                created = self.stream_create(alice, b"x.bin", size)
                self.assertEqual(created[0], 1)
                data = self.stream_socket(created)
                data.sendall(struct.pack(">Q", created[2]) + created[4] + content)
                data.shutdown(socket.SHUT_WR)
                outcome = upload_result(alice, FINISH)
                self.assertEqual(outcome[0], int(succeeds), outcome)
                if succeeds:
                    self.assertEqual((self.root / "filedata" / str(created[1])).read_bytes(), content)
                else:
                    self.assertFalse((self.root / "filedata" / str(created[1])).exists())

    def test_stream_cancel_and_control_disconnect(self):
        alice = self.login(b"alice")
        created = self.stream_create(alice, b"cancel.bin", 10)
        data = self.stream_socket(created)
        data.sendall(struct.pack(">Q", created[2]) + created[4] + b"ab")
        alice.sendall(frame(CANCEL, struct.pack(">Q", created[2])))
        self.assertEqual(upload_result(alice, CANCEL)[0], 1)
        self.assertFalse((self.root / "filedata" / (str(created[1]) + ".part")).exists())
        created = self.stream_create(alice, b"disconnect.bin", 10)
        data = self.stream_socket(created)
        data.sendall(struct.pack(">Q", created[2]) + created[4] + b"ab")
        alice.close()
        deadline = time.monotonic() + 4
        path = self.root / "filedata" / (str(created[1]) + ".part")
        while path.exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertFalse(path.exists())

    def publish(self, content, name="下载测试.bin"):
        alice = self.login(b"alice")
        created = self.create(alice, name.encode(), len(content))
        self.assertEqual(created[0], 1)
        for offset in range(0, len(content), 65536):
            alice.sendall(frame(CHUNK, struct.pack(">QQ", created[2], offset) + content[offset:offset + 65536]))
            self.assertEqual(upload_result(alice, CHUNK)[0], 1)
        alice.sendall(frame(FINISH, struct.pack(">Q", created[2])))
        self.assertEqual(upload_result(alice, FINISH)[0], 1)
        return created[1], created[2]

    def seed_large_file(self, size=16 * 1024 * 1024):
        # Sparse public test data exercises streaming without uploading a large fixture.
        file_id = 500001
        path = self.root / "filedata" / str(file_id)
        with path.open("wb") as stream:
            stream.truncate(size)
        self.redis_value("HSET", "chat:file:%d" % file_id, "fileId", str(file_id),
                         "owner", "alice", "room", "1", "name", "large.bin", "size", str(size),
                         "status", "available")
        return file_id, path

    def collect_download(self, sock, info):
        self.assertEqual(info[0], 1, info[-1])
        expected = info[4]
        chunks = bytearray()
        while True:
            kind, body = read_frame(sock)
            if kind == DOWNLOAD_FINISH:
                self.assertEqual(transfer_result(body), (1, info[1], info[2], info[3], ""))
                self.assertEqual(expected, info[3])
                return bytes(chunks)
            self.assertEqual(kind, DOWNLOAD_CHUNK)
            self.assertGreater(len(body), 16)
            self.assertLessEqual(len(body), 16 + 65536)
            self.assertEqual(struct.unpack(">QQ", body[:16]), (info[2], expected))
            chunks.extend(body[16:])
            expected += len(body) - 16

    def assert_file_closed(self, path):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            opened = False
            for descriptor in pathlib.Path("/proc/%d/fd" % self.server.pid).iterdir():
                try:
                    opened = opened or descriptor.readlink() == path
                except FileNotFoundError:
                    pass
            if not opened:
                return
            time.sleep(0.02)
        self.fail("Download file descriptor was not released")

    def test_download_roundtrip_room_sharing_and_resume(self):
        content = bytes(range(256)) * 300
        file_id, upload_id = self.publish(content)
        bob = self.login(b"bob")
        for offset in (0, 12345, len(content)):
            with self.subTest(offset=offset):
                bob.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, offset)))
                info = download_info(bob)
                self.assertEqual(info[:2], (1, file_id))
                self.assertNotIn(info[2], (0, file_id, upload_id))
                self.assertEqual(info[3:], (len(content), offset, "下载测试.bin", ""))
                self.assertEqual(self.collect_download(bob, info), content[offset:])
        self.assertEqual(self.redis_value("HGET", "chat:file:%d" % file_id, "status"), b"available")
        self.assertEqual(self.redis_value("HGET", "chat:transfer:%d" % upload_id, "status"), b"completed")
        self.assert_file_closed(self.root / "filedata" / str(file_id))

    def test_download_empty_file_and_request_fragmentation(self):
        file_id, _ = self.publish(b"")
        bob = self.login(b"bob")
        packet = frame(DOWNLOAD, struct.pack(">QQ", file_id, 0))
        bob.sendall(packet[:12])
        bob.settimeout(0.1)
        with self.assertRaises(socket.timeout):
            bob.recv(1)
        bob.settimeout(3)
        bob.sendall(packet[12:])
        self.assertEqual(self.collect_download(bob, download_info(bob)), b"")

    def test_download_access_metadata_and_disk_validation(self):
        file_id, _ = self.publish(b"payload")
        with self.connect() as unauthenticated:
            unauthenticated.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)))
            self.assertEqual(download_info(unauthenticated)[0], 0)
        bob = self.login(b"bob")
        for identifier, offset in ((0, 0), (2**64 - 1, 0), (file_id, 8)):
            bob.sendall(frame(DOWNLOAD, struct.pack(">QQ", identifier, offset)))
            self.assertEqual(download_info(bob)[0], 0)
        key = "chat:file:%d" % file_id
        for name, invalid, restored in (("room", "2", "1"), ("status", "uploading", "available"),
                                        ("size", "bad", "7"), ("fileId", "0", str(file_id))):
            self.redis_value("HSET", key, name, invalid)
            bob.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)))
            self.assertEqual(download_info(bob)[0], 0)
            self.redis_value("HSET", key, name, restored)
        path = self.root / "filedata" / str(file_id)
        path.unlink()
        bob.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)))
        self.assertEqual(download_info(bob)[0], 0)
        path.symlink_to("/etc/hosts")
        bob.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)))
        self.assertEqual(download_info(bob)[0], 0)
        path.unlink()
        import os
        os.mkfifo(path)
        bob.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)))
        self.assertEqual(download_info(bob)[0], 0)
        bob.sendall(frame(SELF))
        self.assertEqual(response(bob, SELF)[0], 1)

    def test_download_streaming_above_queue_limit_and_chat(self):
        file_id, path = self.seed_large_file(5 * 1024 * 1024 + 123)
        bob, alice, listener = self.login(b"bob"), self.login(b"alice"), self.login(b"alice")
        bob.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)))
        info = download_info(bob)
        time.sleep(0.1)
        text = b"chat during download"
        alice.sendall(frame(CHAT, struct.pack(">II", 1, len(text)) + text))
        self.assertTrue(response(listener, CHAT).endswith(text))
        # The downloading connection can receive ordinary chat between file frames.
        expected = 0
        saw_chat = False
        while True:
            kind, body = read_frame(bob)
            if kind == CHAT:
                saw_chat = body.endswith(text)
            elif kind == DOWNLOAD_CHUNK:
                self.assertEqual(struct.unpack(">QQ", body[:16]), (info[2], expected))
                self.assertEqual(body[16:], b"\x00" * (len(body) - 16))
                expected += len(body) - 16
            else:
                self.assertEqual(kind, DOWNLOAD_FINISH)
                self.assertEqual(transfer_result(body)[:4], (1, file_id, info[2], info[3]))
                break
        self.assertEqual(expected, info[3])
        self.assertTrue(saw_chat)
        self.assert_file_closed(path)

    def test_download_cancel_and_disconnect_release_file(self):
        file_id, path = self.seed_large_file()
        alice, bob = self.login(b"alice"), self.login(b"bob")
        alice.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)))
        info = download_info(alice)
        bob.sendall(frame(CANCEL, struct.pack(">Q", info[2])))
        self.assertEqual(upload_result(bob, CANCEL)[0], 0)
        alice.sendall(frame(CANCEL, struct.pack(">Q", info[2])))
        while True:
            kind, body = read_frame(alice)
            if kind == CANCEL:
                self.assertEqual(transfer_result(body)[:3], (1, file_id, info[2]))
                break
            self.assertEqual(kind, DOWNLOAD_CHUNK)
        self.assert_file_closed(path)
        alice.sendall(frame(SELF))
        self.assertEqual(response(alice, SELF)[0], 1)
        bob.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)))
        self.assertEqual(download_info(bob)[0], 1)
        bob.close()
        self.assert_file_closed(path)
        self.assertTrue(path.exists())
        self.assertEqual(self.redis_value("HGET", "chat:file:%d" % file_id, "status"), b"available")

    def test_download_changed_file_reports_failure_and_rejects_second_task(self):
        file_id, path = self.seed_large_file()
        bob = self.login(b"bob")
        request = frame(DOWNLOAD, struct.pack(">QQ", file_id, 0))
        bob.sendall(request + request)
        info = download_info(bob)
        # At most one prepared chunk can precede the second request's rejection.
        while True:
            kind, body = read_frame(bob)
            if kind == DOWNLOAD:
                self.assertEqual(body[0], 0)
                break
            self.assertEqual(kind, DOWNLOAD_CHUNK)
        path.write_bytes(b"")
        while True:
            kind, body = read_frame(bob)
            if kind == DOWNLOAD_FINISH:
                outcome = transfer_result(body)
                self.assertEqual(outcome[:3], (0, file_id, info[2]))
                self.assertTrue(outcome[4])
                break
            self.assertEqual(kind, DOWNLOAD_CHUNK)
        self.assert_file_closed(path)

    def test_download_relogin_releases_task(self):
        file_id, path = self.seed_large_file()
        alice = self.login(b"alice")
        alice.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, 0)) +
                      frame(LOGIN, field(b"bob") + field(b"password123")))
        self.assertEqual(download_info(alice)[0], 1)
        while True:
            kind, body = read_frame(alice)
            if kind == LOGIN:
                self.assertEqual(body, b"\x01")
                break
            self.assertEqual(kind, DOWNLOAD_CHUNK)
        self.assert_file_closed(path)
        alice.sendall(frame(DOWNLOAD, struct.pack(">QQ", file_id, path.stat().st_size)))
        self.assertEqual(self.collect_download(alice, download_info(alice)), b"")

    def test_protocol_v3_fragmented_header_and_coalesced_frames(self):
        packet = frame(SELF)
        for split in range(1, 7):
            with self.subTest(split=split), self.connect() as sock:
                sock.sendall(packet[:split])
                sock.settimeout(0.1)
                with self.assertRaises(socket.timeout):
                    sock.recv(1)
                sock.settimeout(3)
                sock.sendall(packet[split:] + packet)
                self.assertEqual(response(sock, SELF), b"\x00")
                self.assertEqual(response(sock, SELF), b"\x00")

    def test_protocol_v3_partial_login_body_and_profile(self):
        with self.connect() as sock:
            packet = frame(LOGIN, field(b"alice") + field(b"password123"))
            sock.sendall(packet[:9])
            sock.settimeout(0.1)
            with self.assertRaises(socket.timeout):
                sock.recv(1)
            sock.settimeout(3)
            sock.sendall(packet[9:] + frame(SELF))
            self.assertEqual(response(sock, LOGIN), b"\x01")
            profile = b"\x01" + struct.pack(">I", 1) + field(b"alice") + field(b"alice")
            self.assertEqual(response(sock, SELF), profile)

    def test_protocol_v3_rejects_unsupported_versions(self):
        packets = [struct.pack(">IHB", 0, version, SELF) for version in (2, 4)]
        # An actual v2 frame has an eight-byte header and the old message type.
        packets.append(struct.pack(">IHH", 0, 2, 5))
        for packet in packets:
            with self.subTest(packet=packet.hex()), self.connect() as sock:
                sock.sendall(packet)
                self.assertEqual(sock.recv(1), b"")

    def test_protocol_v3_rejects_unknown_categories_and_operations(self):
        # Unknown categories/operations, malformed download requests, and server-only messages.
        for kind in (0x00, 0x30, 0xF8, 0x09, 0x11, 0x21, 0x29, 0x18, 0x1D, 0x1E, 0x1F):
            with self.subTest(kind=kind), self.connect() as sock:
                sock.sendall(frame(kind))
                self.assertEqual(sock.recv(1), b"")

    def test_upload_retry_complete_and_access_control(self):
        alice, bob = self.login(b"alice"), self.login(b"bob")
        name = "测试.bin".encode()
        content = bytes(range(256)) * 300
        ok, file_id, transfer_id, offset, error = self.create(alice, name, len(content))
        self.assertEqual((ok, offset, error), (1, 0, ""))
        self.assertNotEqual(file_id, 0)
        self.assertNotEqual(transfer_id, 0)
        temp_file = self.root / "filedata" / (str(file_id) + ".part")
        self.assertTrue(temp_file.exists())
        body = struct.pack(">QQ", transfer_id, 0) + content[:65536]
        bob.sendall(frame(CHUNK, body))
        self.assertEqual(upload_result(bob, CHUNK)[0], 0)
        alice.sendall(frame(FINISH, struct.pack(">Q", transfer_id)))
        self.assertEqual(upload_result(alice, FINISH)[0], 0)
        packet = frame(CHUNK, body)
        alice.sendall(packet[:5])
        alice.sendall(packet[5:])
        self.assertEqual(upload_result(alice, CHUNK)[:4], (1, file_id, transfer_id, 65536))
        alice.sendall(packet)
        self.assertEqual(upload_result(alice, CHUNK)[:4], (1, file_id, transfer_id, 65536))
        alice.sendall(frame(CHUNK, struct.pack(">QQ", transfer_id, 0) + b"x" * 65536))
        self.assertEqual(upload_result(alice, CHUNK)[0], 0)
        self.redis_value("HSET", "chat:transfer:%d" % transfer_id, "nextOffset", "0")
        alice.sendall(packet)
        self.assertEqual(upload_result(alice, CHUNK)[:4], (1, file_id, transfer_id, 65536))
        alice.sendall(frame(CHUNK, struct.pack(">QQ", transfer_id, 65537) + b"x"))
        self.assertEqual(upload_result(alice, CHUNK)[0], 0)
        alice.sendall(frame(CHUNK, struct.pack(">QQ", transfer_id, 65536) + content[65536:]))
        self.assertEqual(upload_result(alice, CHUNK)[:4], (1, file_id, transfer_id, len(content)))
        alice.sendall(frame(FINISH, struct.pack(">Q", transfer_id)))
        self.assertEqual(upload_result(alice, FINISH)[:4], (1, file_id, transfer_id, len(content)))
        self.assertEqual((self.root / "filedata" / str(file_id)).read_bytes(), content)
        self.assertFalse(temp_file.exists())
        self.assertEqual(self.redis_value("HGET", "chat:file:%d" % file_id, "status"), b"available")
        alice.sendall(frame(FINISH, struct.pack(">Q", transfer_id)))
        self.assertEqual(upload_result(alice, FINISH)[0], 1)
        alice.sendall(frame(CANCEL, struct.pack(">Q", transfer_id)))
        self.assertEqual(upload_result(alice, CANCEL)[0], 0)

    def test_cancel_and_distinct_identifiers(self):
        alice, bob = self.login(b"alice"), self.login(b"bob")
        a = self.create(alice, b"same.txt", 4)
        b = self.create(bob, b"same.txt", 4)
        self.assertEqual((a[0], b[0]), (1, 1))
        self.assertNotEqual(a[1], b[1])
        self.assertNotEqual(a[2], b[2])
        bob.sendall(frame(CANCEL, struct.pack(">Q", a[2])))
        self.assertEqual(upload_result(bob, CANCEL)[0], 0)
        alice.sendall(frame(CHUNK, struct.pack(">QQ", a[2], 0) + b"ab"))
        self.assertEqual(upload_result(alice, CHUNK)[:4], (1, a[1], a[2], 2))
        alice.sendall(frame(CANCEL, struct.pack(">Q", a[2])))
        self.assertEqual(upload_result(alice, CANCEL)[0], 1)
        self.assertFalse((self.root / "filedata" / (str(a[1]) + ".part")).exists())
        self.assertEqual(self.redis_value("EXISTS", "chat:file:%d" % a[1]), b"0")
        self.assertEqual(self.redis_value("EXISTS", "chat:transfer:%d" % a[2]), b"0")
        bob.sendall(frame(CANCEL, struct.pack(">Q", b[2])))
        self.assertEqual(upload_result(bob, CANCEL)[0], 1)

    def test_validation_zero_length_and_unauthenticated(self):
        with self.connect() as sock:
            sock.sendall(frame(CREATE, struct.pack(">IQ", 1, 0) + field(b"x")))
            self.assertEqual(upload_result(sock, CREATE)[0], 0)
        alice = self.login(b"alice")
        for name in (b"", b"../bad", b"bad\\name", b"\xff", b"a" * 256):
            self.assertEqual(self.create(alice, name, 1)[0], 0)
        ok, file_id, transfer_id, offset, _ = self.create(alice, b"empty", 0)
        self.assertEqual((ok, offset), (1, 0))
        alice.sendall(frame(FINISH, struct.pack(">Q", transfer_id)))
        self.assertEqual(upload_result(alice, FINISH)[0], 1)
        self.assertEqual((self.root / "filedata" / str(file_id)).read_bytes(), b"")

    def test_chat_still_works_during_upload(self):
        alice, bob = self.login(b"alice"), self.login(b"bob")
        upload = self.create(alice, b"chat.txt", 4)
        self.assertEqual(upload[0], 1)
        text = "传输期间聊天".encode()
        alice.sendall(frame(CHAT, struct.pack(">II", 1, len(text)) + text))
        body = struct.pack(">I", 1) + field(b"alice") + field(b"alice") + struct.pack(">I", len(text)) + text
        self.assertEqual(response(bob, CHAT), body)
        alice.sendall(frame(CANCEL, struct.pack(">Q", upload[2])))
        self.assertEqual(upload_result(alice, CANCEL)[0], 1)

    def test_publish_never_overwrites_existing_file(self):
        alice = self.login(b"alice")
        created = self.create(alice, b"collision.txt", 1)
        self.assertEqual(created[0], 1)
        final_path = self.root / "filedata" / str(created[1])
        final_path.write_bytes(b"existing")
        alice.sendall(frame(CHUNK, struct.pack(">QQ", created[2], 0) + b"x"))
        self.assertEqual(upload_result(alice, CHUNK)[0], 1)
        alice.sendall(frame(FINISH, struct.pack(">Q", created[2])))
        self.assertEqual(upload_result(alice, FINISH)[0], 0)
        self.assertEqual(final_path.read_bytes(), b"existing")
        alice.sendall(frame(CANCEL, struct.pack(">Q", created[2])))
        self.assertEqual(upload_result(alice, CANCEL)[0], 1)
        self.assertEqual(final_path.read_bytes(), b"existing")

    def test_invalid_filename_length_closes_connection(self):
        alice = self.login(b"alice")
        alice.sendall(frame(CREATE, struct.pack(">IQH", 1, 1, 2) + b"a"))
        self.assertEqual(alice.recv(1), b"")

    def test_z_redis_unavailable(self):
        alice = self.login(b"alice")
        self.redis.terminate()
        self.redis.wait(timeout=5)
        result = self.create(alice, b"offline.txt", 1)
        self.assertEqual(result[0], 0)
        self.assertIn("Redis", result[4])
        alice.sendall(frame(DOWNLOAD, struct.pack(">QQ", 1, 0)))
        info = download_info(alice)
        self.assertEqual(info[0], 0)
        self.assertIn("Redis", info[-1])


if __name__ == "__main__":
    unittest.main(verbosity=2)
