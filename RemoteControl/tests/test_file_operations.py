"""Integration checks against the built local RemoteControl server."""
import importlib.util
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import threading
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("file_client", ROOT / "tools" / "file_client.py")
client = importlib.util.module_from_spec(spec)
spec.loader.exec_module(client)
SERVER = ROOT / "RemoteControl" / "x64" / "Debug" / "RemoteControl.exe"


class FileOperations(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not SERVER.is_file():
            raise RuntimeError("Build Debug x64 first: " + str(SERVER))
        with socket.socket() as probe:
            if probe.connect_ex((client.HOST, client.PORT)) == 0:
                raise RuntimeError("Test port 9527 is already in use")
        cls.process = subprocess.Popen([str(SERVER)], cwd=str(SERVER.parent),
                                       creationflags=subprocess.CREATE_NO_WINDOW)
        for _ in range(100):
            if cls.process.poll() is not None:
                raise RuntimeError("Server exited before listening")
            with socket.socket() as probe:
                if probe.connect_ex((client.HOST, client.PORT)) == 0:
                    return
            time.sleep(0.05)
        cls.process.terminate()
        raise RuntimeError("Server did not start")

    @classmethod
    def tearDownClass(cls):
        cls.process.terminate()
        cls.process.wait(timeout=10)

    def test_download_binary_sizes_and_unicode_path(self):
        with tempfile.TemporaryDirectory(prefix="测试文件") as folder:
            root = Path(folder)
            for size in (0, 1, 1024, 65536, 131089):
                with self.subTest(size=size):
                    data = os.urandom(size)
                    source = root / ("原始{}.bin".format(size))
                    target = root / ("下载{}.bin".format(size))
                    source.write_bytes(data)
                    client.download_file(str(source), str(target))
                    self.assertEqual(data, target.read_bytes())

    def test_missing_and_directory_errors_keep_destination(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            target = root / "destination.bin"
            target.write_bytes(b"keep")
            with self.assertRaises(OSError):
                client.download_file(str(root / "missing"), str(target))
            self.assertEqual(b"keep", target.read_bytes())
            with self.assertRaises(OSError):
                client.download_file(str(root), str(target))
            with self.assertRaises(OSError):
                client.open_file(str(root / "missing"))
            with self.assertRaises(OSError):
                client.open_file(str(root))

    def test_open_file_success(self):
        with tempfile.TemporaryDirectory(prefix="打开测试") as folder:
            root = Path(folder)
            script = root / "launch.cmd"
            marker = root / "opened.marker"
            script.write_text('@echo off\r\necho opened>"%~dp0opened.marker"\r\n', encoding="ascii")
            client.open_file(str(script))
            for _ in range(100):
                if marker.exists():
                    break
                time.sleep(0.05)
            self.assertTrue(marker.exists(), "the launched test file did not run")

    def test_rejects_non_loopback_interface(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            try:
                probe.connect(("192.0.2.1", 80))
                address = probe.getsockname()[0]
            except OSError:
                self.skipTest("no non-loopback interface")
        if address.startswith("127.") or address == "0.0.0.0":
            self.skipTest("no non-loopback interface")
        with socket.socket() as probe:
            probe.settimeout(2)
            self.assertNotEqual(0, probe.connect_ex((address, client.PORT)))


class InterruptedDownload(unittest.TestCase):
    def test_partial_transfer_preserves_existing_destination(self):
        client_socket, server_socket = socket.socketpair()
        def serve_partial():
            with server_socket:
                server_socket.recv(4096)
                client.send_packet(server_socket, 4, b'{"ok":true,"size":"20"}')
                client.send_packet(server_socket, 4, b'partial')
        worker = threading.Thread(target=serve_partial)
        worker.start()
        try:
            with tempfile.TemporaryDirectory() as folder:
                target = Path(folder) / "destination"
                target.write_bytes(b"original")
                with mock.patch.object(client.socket, "create_connection", return_value=client_socket):
                    with self.assertRaises(ConnectionError):
                        client.download_file("remote", str(target))
                self.assertEqual(b"original", target.read_bytes())
                self.assertEqual([target], list(Path(folder).iterdir()))
        finally:
            worker.join(timeout=5)


if __name__ == "__main__":
    unittest.main(verbosity=2)
