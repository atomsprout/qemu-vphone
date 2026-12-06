#!/usr/bin/env python3
"""Guest-free TCP/QMP smoke test (standard-library Python only).

Run from the source root:
  python hw/virtio/virtio-vsock-user-smoke.py build/qemu-system-aarch64.exe

No guest CPU runs. This checks listener defaults, command parsing, concurrent
clients, the ten-second response timeout, and reset cleanup. It does not test
virtqueue traffic, stream relay, or credit handling; those require a driver.
"""

import argparse
import contextlib
import json
import os
import socket
import subprocess
import time


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def connect(port, process):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise AssertionError("QEMU exited before opening its listeners")
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=1)
            sock.settimeout(3)
            return sock
        except OSError:
            time.sleep(0.05)
    raise AssertionError("QEMU did not open its listener")


def closed_without_reply(sock, timeout=3):
    sock.settimeout(timeout)
    try:
        data = sock.recv(128)
    except ConnectionResetError:
        data = b""
    assert data == b"", f"unexpected reply: {data!r}"


class QMP:
    def __init__(self, sock):
        self.stream = sock.makefile("rwb", buffering=0)
        assert "QMP" in json.loads(self.stream.readline())
        self.command("qmp_capabilities")

    def command(self, name, **arguments):
        message = {"execute": name, "arguments": arguments, "id": name}
        self.stream.write(json.dumps(message).encode() + b"\n")
        while True:
            response = json.loads(self.stream.readline())
            if response.get("id") == name:
                assert "error" not in response, response
                return response.get("return")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qemu")
    args = parser.parse_args()
    host_port = free_port()
    qmp_port = free_port()
    while qmp_port == host_port:
        qmp_port = free_port()
    process = subprocess.Popen(
        [os.path.abspath(args.qemu), "-machine", "virt", "-S", "-m", "128M",
         "-nodefaults", "-display", "none", "-monitor", "none",
         "-serial", "none", "-qmp",
         f"tcp:127.0.0.1:{qmp_port},server=on,wait=off",
         "-device", f"virtio-vsock-user-pci,id=vsock,host-port={host_port}"],
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
    )
    try:
        with contextlib.ExitStack() as stack:
            qmp_socket = stack.enter_context(connect(qmp_port, process))
            qmp = QMP(qmp_socket)
            stack.callback(qmp.stream.close)
            path = "/machine/peripheral/vsock/virtio-backend"
            assert qmp.command("qom-get", path=path,
                               property="host-addr") == "127.0.0.1"
            assert qmp.command("qom-get", path=path, property="guest-cid") == 3
            assert qmp.command("qom-get", path=path,
                               property="host-port") == host_port
            reasons = qmp.command("query-migrate").get("blocked-reasons", [])
            assert any("virtio-vsock-user" in reason for reason in reasons)
            print("PASS listener and property defaults", flush=True)
            print("PASS migration is blocked", flush=True)

            for command in (b"BOGUS 1\n", b"CONNECT \n", b"CONNECT -1\n",
                            b"CONNECT 4294967296\n", b"CONNECT 1x\n",
                            b"CONNECT 1\x00junk\n", b"x" * 64):
                with connect(host_port, process) as sock:
                    sock.sendall(command)
                    closed_without_reply(sock)
            print("PASS malformed commands close without OK", flush=True)

            first = stack.enter_context(connect(host_port, process))
            second = stack.enter_context(connect(host_port, process))
            first.sendall(b"CON")
            first.sendall(b"NECT 1234\nstream bytes after newline")
            second.sendall(b"CONNECT 4294967295\n")
            start = time.monotonic()
            closed_without_reply(first, timeout=12)
            elapsed = time.monotonic() - start
            assert 8 <= elapsed <= 12, f"response timeout was {elapsed:.2f}s"
            closed_without_reply(second)
            print("PASS concurrent CONNECT timeout, no premature OK",
                  flush=True)

            pending = stack.enter_context(connect(host_port, process))
            pending.sendall(b"CONNECT 42\n")
            # QMP is independent of the accept watch; allow one main-loop turn.
            time.sleep(0.1)
            qmp.command("system_reset")
            closed_without_reply(pending)
            with connect(host_port, process) as sock:
                sock.sendall(b"invalid\n")
                closed_without_reply(sock)
            print("PASS reset closes streams and preserves listener", flush=True)
            qmp.command("quit")
        process.wait(timeout=5)
        assert process.returncode == 0, process.returncode
    finally:
        if process.poll() is None:
            process.terminate()
        _, stderr = process.communicate(timeout=5)
        if stderr:
            print(stderr.decode(errors="replace"), end="")


if __name__ == "__main__":
    main()
