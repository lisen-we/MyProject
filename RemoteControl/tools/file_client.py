"""Local-only client for the RemoteControl file protocol."""
import argparse
import json
import os
from pathlib import Path
import socket
import struct
import tempfile

HOST, PORT = "127.0.0.1", 9527
MAX_DATA = 1024 * 1024


def send_packet(sock, command, payload):
    if len(payload) > MAX_DATA:
        raise ValueError("packet is too large")
    packet = struct.pack(">HIH", 0xFFFE, len(payload), command) + payload
    sock.sendall(packet + struct.pack(">H", sum(packet) & 0xFFFF))


def read_exact(sock, length):
    chunks = []
    while length:
        part = sock.recv(length)
        if not part:
            raise ConnectionError("connection closed before the response completed")
        chunks.append(part)
        length -= len(part)
    return b"".join(chunks)


def receive_packet(sock, expected_command):
    header = read_exact(sock, 8)
    magic, size, command = struct.unpack(">HIH", header)
    if magic != 0xFFFE or command != expected_command or size > MAX_DATA:
        raise ValueError("invalid response packet")
    body = read_exact(sock, size)
    checksum, = struct.unpack(">H", read_exact(sock, 2))
    if checksum != (sum(header) + sum(body)) & 0xFFFF:
        raise ValueError("invalid response checksum")
    return body


def request_status(sock, command, path):
    send_packet(sock, command, path.encode("utf-8"))
    status = json.loads(receive_packet(sock, command).decode("utf-8"))
    if status.get("ok") is not True:
        raise OSError("server rejected request: Windows error {}".format(status.get("error", "unknown")))
    return status


def open_file(path):
    with socket.create_connection((HOST, PORT), timeout=15) as sock:
        request_status(sock, 3, path)


def download_file(remote_path, destination):
    destination = Path(destination).absolute()
    temporary = None
    try:
        with socket.create_connection((HOST, PORT), timeout=15) as sock:
            status = request_status(sock, 4, remote_path)
            size_text = status.get("size")
            if not isinstance(size_text, str) or not size_text.isascii() or not size_text.isdigit():
                raise ValueError("invalid file size")
            size = int(size_text)
            with tempfile.NamedTemporaryFile(mode="wb", dir=destination.parent, delete=False) as out:
                temporary = out.name
                received = 0
                while True:
                    chunk = receive_packet(sock, 4)
                    if not chunk:
                        if received != size:
                            raise ConnectionError("file transfer ended before the declared size")
                        break
                    received += len(chunk)
                    if received > size:
                        raise ValueError("file transfer exceeded the declared size")
                    out.write(chunk)
        os.replace(temporary, destination)
        temporary = None
    finally:
        if temporary is not None:
            os.unlink(temporary)


def main():
    parser = argparse.ArgumentParser(description="Open or download a file from the local test server")
    subparsers = parser.add_subparsers(dest="action", required=True)
    open_parser = subparsers.add_parser("open")
    open_parser.add_argument("remote_path")
    download_parser = subparsers.add_parser("download")
    download_parser.add_argument("remote_path")
    download_parser.add_argument("destination")
    args = parser.parse_args()
    if args.action == "open":
        open_file(args.remote_path)
        print("File open request accepted")
    else:
        download_file(args.remote_path, args.destination)
        print("Download complete:", args.destination)


if __name__ == "__main__":
    main()
