#!/usr/bin/env python3
"""The companion against an instance that is only this script."""

import argparse
from pathlib import Path
import socket
import struct
import subprocess
import threading
import unittest

HEADER = struct.Struct("<4sHHQI")


def text(value):
    return bytes([len(value)]) + value.encode()


def answer(listener, replies):
    connection, _ = listener.accept()
    with connection:
        connection.settimeout(10)
        for command, body in replies:
            header = b""
            while len(header) < HEADER.size:
                header += connection.recv(HEADER.size - len(header))
            magic, version, _, _, _ = HEADER.unpack(header)
            connection.sendall(HEADER.pack(magic, version, command, 7, len(body)) + body)


class companion_cli(unittest.TestCase):
    companion = None

    def test_list_prints_why_it_was_refused(self):
        listener = socket.socket()
        self.addCleanup(listener.close)
        for port in range(55839, 55829, -1):
            try:
                listener.bind(("127.0.0.1", port))
                break
            except OSError:
                continue
        listener.listen(1)
        listener.settimeout(10)
        port = listener.getsockname()[1]
        hello = text("product") + text("puid") + text("eaid") + text("name")
        hello += (7).to_bytes(8, "little") + b"\0"
        replies = [(1, hello), (0, text("nonce mismatch"))]
        server = threading.Thread(target=answer, args=(listener, replies))
        server.start()
        result = subprocess.run([str(self.companion), "list", str(port)], check=False,
                                capture_output=True, text=True, timeout=20)
        server.join()
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr, "list failed on port %d: nonce mismatch\n" % port)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--companion", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    companion_cli.companion = args.companion.resolve()
    unittest.main(argv=[__file__, *remaining])
