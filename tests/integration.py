"""Exercise the WebSocket server through a msgserv v1 peer backed by a test database."""

import contextlib
import json
import os
import select
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError
        data.extend(chunk)
    return bytes(data)


def ipc_read(sock):
    size, message = struct.unpack("<II", read_exact(sock, 8))
    return message, read_exact(sock, size)


def ipc_frame(message, body):
    return struct.pack("<II", len(body), message) + body


def text(value):
    encoded = value.encode()
    return struct.pack("<H", len(encoded)) + encoded


def take_text(data):
    size, = struct.unpack_from("<H", data)
    return data[2:2 + size].decode(), data[2 + size:]


class Store(threading.Thread):
    def __init__(self, directory):
        super().__init__(daemon=True)
        self.path = str(directory / "msgserv.sock")
        self.database = directory / "game.db"
        self.waiting = threading.Event()
        self.release = threading.Event()
        self.stop_requested = threading.Event()
        self.failure = None
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(self.path)
        self.listener.listen()
        self.listener.settimeout(0.1)
        with contextlib.closing(sqlite3.connect(self.database)) as db, db:
            db.executescript(
                "CREATE TABLE sessions (id TEXT PRIMARY KEY, invite TEXT, revision INTEGER);"
                "INSERT INTO sessions VALUES ('game-1', 'first', 0), ('game-2', 'second', 128);"
                "CREATE TABLE markers (session TEXT, id TEXT, kind TEXT, x INTEGER, y INTEGER,"
                " PRIMARY KEY (session, id));"
            )
            db.executemany("INSERT INTO markers VALUES ('game-2', ?, ?, 1, 2)",
                           ((f"M{i:03}" + "я" * 30, "語" * 21) for i in range(128)))

    def run(self):
        try:
            while not self.stop_requested.is_set():
                try:
                    sock, _ = self.listener.accept()
                except socket.timeout:
                    continue
                with sock:
                    try:
                        self.connection(sock)
                    except (EOFError, BrokenPipeError, ConnectionResetError):
                        pass
        except Exception as error:
            self.failure = error

    def connection(self, sock):
        message, bind = ipc_read(sock)
        assert message == 1 and bind == b"\x01\x00" + text("netbro-test") + text("test-secret")
        bind_reply = ipc_frame(2, struct.pack("<I", 0) + text("netbro-test") + struct.pack("<Q", 31))
        sock.sendall(bind_reply[:3])
        time.sleep(0.01)
        sock.sendall(bind_reply[3:])

        correlation = 100
        while True:
            message, request = ipc_read(sock)
            assert message == 9 and request[:3] == b"\x01\x00\x01"
            target, remaining = take_text(request[3:])
            method, remaining = take_text(remaining)
            length, = struct.unpack_from("<I", remaining)
            assert target == "storage-test" and length == len(remaining[4:])
            payload = json.loads(remaining[4:])
            assert "request_id" not in payload
            correlation += 1
            marker_id = payload.get("marker", {}).get("marker_id")
            if marker_id == "unavailable":
                sock.sendall(ipc_frame(10, struct.pack("<I", 1)))
                continue

            ack = ipc_frame(10, struct.pack("<IQ", 0, correlation))
            if marker_id == "wait":
                sock.sendall(ack)
                self.waiting.set()
                assert self.release.wait(2)
                ack = b""

            status, reply = self.apply(method, payload)
            if marker_id == "lost":
                assert status == 0
                sock.sendall(ack)
                return

            encoded = json.dumps(reply, ensure_ascii=False).encode()
            result = struct.pack("<QIII", correlation, 0, status, len(encoded)) + encoded
            frame = ack + ipc_frame(22, result)
            if len(frame) > 4096:
                sock.sendall(frame[:1024])
                time.sleep(0.01)
                frame = frame[1024:]
            sock.sendall(frame)

    def apply(self, method, payload):
        def error(code):
            return 1, {"type": "error", "code": code}

        if time.clock_gettime_ns(time.CLOCK_MONOTONIC) // 1_000_000 >= payload["expires_at_ms"]:
            return error("backend_unavailable")

        with contextlib.closing(sqlite3.connect(self.database)) as db, db:
            if method == "netbro.join":
                assert set(payload) == {"invite", "expires_at_ms"}
                result = db.execute("SELECT id, revision FROM sessions WHERE invite = ?",
                                    (payload["invite"],)).fetchone()
                if result is None:
                    return error("invalid_invite")
                session, revision = result
                rows = db.execute("SELECT id, kind, x, y FROM markers WHERE session = ? ORDER BY id",
                                  (session,))
                markers = [dict(zip(("marker_id", "kind", "x", "y"), row)) for row in rows]
                return 0, {"type": "snapshot", "session_id": session, "revision": revision,
                           "field": {"width": 20, "height": 20}, "markers": markers}

            session = payload["session_id"]
            if method == "netbro.upsert_marker":
                marker = payload["marker"]
                if marker["marker_id"] == "reject":
                    return error("storage_error")
                if not (0 <= marker["x"] < 20 and 0 <= marker["y"] < 20):
                    return error("invalid_message")
                db.execute("INSERT OR REPLACE INTO markers VALUES (?, ?, ?, ?, ?)",
                           (session, marker["marker_id"], marker["kind"], marker["x"], marker["y"]))
                result = {"type": "marker_upserted", "marker": marker}
            else:
                assert method == "netbro.delete_marker"
                marker_id = payload["marker_id"]
                if db.execute("DELETE FROM markers WHERE session = ? AND id = ?",
                              (session, marker_id)).rowcount == 0:
                    return error("marker_not_found")
                result = {"type": "marker_deleted", "marker_id": marker_id}

            db.execute("UPDATE sessions SET revision = revision + 1 WHERE id = ?", (session,))
            revision, = db.execute("SELECT revision FROM sessions WHERE id = ?", (session,)).fetchone()
            return 0, dict(result, session_id=session, revision=revision)


class WebSocket:
    def __init__(self, sock):
        self.sock = sock
        sock.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
                     b"Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                     b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")
        response = bytearray()
        while not response.endswith(b"\r\n\r\n"):
            response.extend(read_exact(sock, 1))
        assert response.startswith(b"HTTP/1.1 101 "), response

    def send(self, opcode, data):
        mask = b"\x11\x22\x33\x44"
        length = len(data)
        header = bytes((0x80 | opcode, 0x80 | min(length, 126)))
        if length >= 126:
            header += struct.pack("!H", length)
        self.sock.sendall(header + mask + bytes(value ^ mask[i % 4] for i, value in enumerate(data)))

    def read(self):
        opcode, size = read_exact(self.sock, 2)
        assert opcode & 0x80 and not size & 0x80
        if size in (126, 127):
            size, = struct.unpack("!H" if size == 126 else "!Q",
                                  read_exact(self.sock, 2 if size == 126 else 8))
        return opcode & 0x0F, read_exact(self.sock, size)

    def json(self):
        opcode, payload = self.read()
        assert opcode == 1, (opcode, payload)
        return json.loads(payload)

    def command(self, name, request_id, **kwargs):
        self.send(1, json.dumps(dict(kwargs, type=name, request_id=request_id)).encode())

    def upsert(self, marker_id):
        self.command("upsert_marker", marker_id,
                     marker={"marker_id": marker_id, "kind": 'метка"', "x": 1, "y": 2},
                     session_id="untrusted-client-input")

    def snapshot(self, request_id, revision, invite="first"):
        self.command("join", request_id, invite=invite)
        event = self.json()
        assert event["type"] == "snapshot" and event["revision"] == revision, event
        assert event["request_id"] == request_id, event
        return event

    def error(self, request_id, code):
        assert self.json() == {"type": "error", "request_id": request_id, "code": code}

    def quiet(self):
        assert not select.select([self.sock], [], [], 0.06)[0]


def connect(stack, port):
    deadline = time.monotonic() + 5
    while True:
        try:
            return WebSocket(stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=5)))
        except ConnectionRefusedError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.01)


def run_server(stack, binary, port, store):
    env = dict(os.environ, PUNOS_MSG_SECRET="test-secret", NETBRO_APP_ID="netbro-test")
    server = stack.enter_context(subprocess.Popen(
        [binary, "127.0.0.1", str(port), store.path, "storage-test"], env=env,
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
    ))
    stack.callback(stop, server)
    return server


def stop(server):
    if server.poll() is None:
        server.terminate()
        server.wait(timeout=5)


def scenario(binary, store):
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    with contextlib.ExitStack() as stack:
        server = run_server(stack, binary, port, store)
        a, b, outsider = (connect(stack, port) for _ in range(3))
        b.upsert("before-join")
        b.error("before-join", "not_joined")
        a.command("join", "bad", invite="unknown")
        a.error("bad", "invalid_invite")
        assert a.snapshot("a", 0)["markers"] == []
        assert b.snapshot("b", 0)["markers"] == []
        assert len(outsider.snapshot("large", 128, "second")["markers"]) == 128
        a.command("join", "switch", invite="second")
        a.error("switch", "already_joined")

        a.upsert("wait")
        assert store.waiting.wait(2)
        a.upsert("next")
        a.quiet()
        b.quiet()
        outsider.send(9, b"still responsive")
        assert outsider.read() == (10, b"still responsive")
        store.release.set()

        for revision, marker_id in enumerate(("wait", "next"), 1):
            own, peer = a.json(), b.json()
            assert own.pop("request_id") == marker_id
            assert own == peer and peer["type"] == "marker_upserted"
            assert peer["revision"] == revision and peer["marker"]["marker_id"] == marker_id
        outsider.quiet()

        a.upsert("unavailable")
        a.error("unavailable", "backend_unavailable")
        a.upsert("reject")
        a.error("reject", "storage_error")
        b.quiet()
        a.command("delete_marker", "deleted", marker_id="next")
        assert a.json()["request_id"] == "deleted"
        assert b.json() == {"type": "marker_deleted", "session_id": "game-1",
                            "revision": 3, "marker_id": "next"}

        a.upsert("lost")
        a.error("lost", "delivery_unknown")
        assert a.read() == b.read() == (8, struct.pack("!H", 1011))
        outsider.quiet()
        recovered = connect(stack, port)
        assert {m["marker_id"] for m in recovered.snapshot("rejoin", 4)["markers"]} == {"wait", "lost"}

        stop(server)
        run_server(stack, binary, port, store)
        after = connect(stack, port).snapshot("restart", 4)
        assert {m["marker_id"] for m in after["markers"]} == {"wait", "lost"}


def main():
    binary = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="netbro-", dir="/tmp") as workdir:
        store = Store(Path(workdir))
        store.start()
        try:
            scenario(binary, store)
        finally:
            store.stop_requested.set()
            store.join(timeout=5)
            store.listener.close()
            assert not store.is_alive(), "msgserv test peer did not stop"
            if store.failure is not None:
                raise store.failure
    print("NetBro IPC and WebSocket integration passed")


if __name__ == "__main__":
    main()
