import os
import resource
import shutil
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path


TEST_ENV = {key: value for key, value in os.environ.items() if key not in {
    "CALDERADB_CLIENT_TOKEN", "CALDERADB_ADMIN_TOKEN",
    "CALDERADB_BACKUP_DIR", "CALDERADB_REPLICA_DIR",
}}


def start(directory, port, file_limit=None, env=None, extra=()):
    def limit_file_size():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (file_limit, file_limit))

    return subprocess.Popen(
        ["bin/calderadb", "--data-dir", str(directory), "--port", str(port),
         "--sync-policy=always", *extra],
        env=TEST_ENV if env is None else env,
        stdout=subprocess.DEVNULL,
        preexec_fn=limit_file_size if file_limit is not None else None,
    )


def connect(process, port):
    deadline = time.monotonic() + 5
    while process.poll() is None and time.monotonic() < deadline:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=2)
        except ConnectionRefusedError:
            time.sleep(0.02)
    raise AssertionError("server did not start")


with tempfile.TemporaryDirectory() as tmp:
    data = Path(tmp) / "data"
    backup = Path(tmp) / "backup"
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]

    server = start(data, port)
    try:
        with connect(server, port) as client, client.makefile("rb") as replies:
            with socket.socket() as probe:
                probe.bind(("127.0.0.1", 0))
                duplicate_port = probe.getsockname()[1]
            duplicate = start(data, duplicate_port)
            assert duplicate.wait(timeout=5) == 1
            client.sendall(b"PI")
            client.sendall(b"NG\r\n" + b"x" * 4096 + b"PING\nREADY\n")
            assert replies.readline() == b"+PONG\r\n"
            assert replies.readline() == b"-ERR invalid request\r\n"
            assert replies.readline() == b"+READY\r\n"
            client.sendall(b"SET hot first\nCAS hot wrong rejected\nCAS hot first latest\nSET gone value\nDEL gone\n")
            assert [replies.readline() for _ in range(5)] == [
                b"+OK\r\n", b"-MISMATCH\r\n", b"+OK\r\n", b"+OK\r\n", b"+OK\r\n"
            ]
            server.kill()
            server.wait(timeout=5)

        subprocess.run(["bin/calderadb", "--compact", "--data-dir", str(data)],
                       check=True, stdout=subprocess.DEVNULL)
        server = start(data, port)
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"GET hot\nGET gone\n")
            assert replies.readline() == b"+latest\r\n"
            assert replies.readline() == b"-NOT_FOUND\r\n"
            server.terminate()
            assert server.wait(timeout=5) == 0

        shutil.copytree(data, backup)
        server = start(backup, port)
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"GET hot\nGET gone\n")
            assert replies.readline() == b"+latest\r\n"
            assert replies.readline() == b"-NOT_FOUND\r\n"
        server.terminate()
        assert server.wait(timeout=5) == 0

        log = backup / "data.flux"
        server = start(backup, port, file_limit=log.stat().st_size + 8)
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"SET hot lost\nREADY\nGET hot\n")
            assert replies.readline() == b"-ERR internal error\r\n"
            assert replies.readline() == b"-ERR storage unhealthy\r\n"
            assert replies.readline() == b"+latest\r\n"
        server.terminate()
        assert server.wait(timeout=5) == 0
        assert log.read_bytes() == (data / "data.flux").read_bytes()

        damaged = bytearray(log.read_bytes())
        damaged[11] ^= 1
        log.write_bytes(damaged)
        server = start(backup, port)
        assert server.wait(timeout=5) == 1
        assert log.read_bytes() == damaged
    finally:
        if server.poll() is None:
            server.terminate()
            assert server.wait(timeout=5) == 0

print("TCP durability, framing, locking, compaction, shutdown, restore and failure checks passed")


with tempfile.TemporaryDirectory() as tmp:
    data = Path(tmp) / "primary"
    backup = Path(tmp) / "backup"
    replica = Path(tmp) / "replica"
    backup.mkdir()
    replica.mkdir()
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    env = dict(TEST_ENV, CALDERADB_CLIENT_TOKEN="test-client",
               CALDERADB_ADMIN_TOKEN="test-admin",
               CALDERADB_BACKUP_DIR=str(backup),
               CALDERADB_REPLICA_DIR=str(replica))
    server = start(data, port, env=env)
    payload = b"a\x00\nb\r" * 1024
    try:
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"PING\nAUTH wrong\nAUTH test-client\nCOMPACT\r\r\n")
            assert [replies.readline() for _ in range(4)] == [
                b"-ERR authentication required\r\n", b"-ERR authentication failed\r\n",
                b"+OK\r\n", b"-ERR admin access required\r\n"
            ]
            client.sendall(f"BSET pref-a {len(payload)}\r\n".encode() + payload[:17])
            client.sendall(payload[17:] + b"BGET pref-a\n")
            assert replies.readline() == b"+OK\r\n"
            assert replies.readline() == f"${len(payload)}\r\n".encode()
            assert replies.read(len(payload)) == payload
            client.sendall(b"SET pref-b live\nSET pref-c expired\nEXPIRE pref-b 60\n"
                           b"EXPIRE pref-c 0\nGET pref-c\nSCAN 1 707265662d -\n"
                           b"SCAN 1 707265662d 707265662d61\n")
            assert [replies.readline() for _ in range(9)] == [
                b"+OK\r\n", b"+OK\r\n", b"+OK\r\n", b"+OK\r\n", b"-NOT_FOUND\r\n",
                b"+1 1\r\n", b"707265662d61\r\n", b"+1 0\r\n", b"707265662d62\r\n"
            ]
            client.sendall(b"SET short-lived transient\nEXPIRE short-lived 2\n"
                           b"AUTH test-admin\nBACKUP\nCOMPACT\nBGET pref-a\n")
            assert [replies.readline() for _ in range(5)] == [b"+OK\r\n"] * 5
            assert replies.readline() == f"${len(payload)}\r\n".encode()
            assert replies.read(len(payload)) == payload

        snapshot = replica / "data.flux"
        deadline = time.monotonic() + 10
        while not snapshot.exists() or snapshot.stat().st_size == 0:
            assert time.monotonic() < deadline, "replica did not receive data"
            time.sleep(0.05)
        server.terminate()
        assert server.wait(timeout=5) == 0
        assert start(replica, port).wait(timeout=5) == 1
        server = start(replica, port, extra=("--promote",))
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"BGET pref-a\n")
            assert replies.readline() == f"${len(payload)}\r\n".encode()
            assert replies.read(len(payload)) == payload
            client.sendall(b"GET pref-b\nGET pref-c\nSET promoted yes\n")
            assert [replies.readline() for _ in range(3)] == [
                b"+live\r\n", b"-NOT_FOUND\r\n", b"+OK\r\n"
            ]
        server.terminate()
        assert server.wait(timeout=5) == 0
        promoted_snapshot = snapshot.read_bytes()

        server = start(data, port, env=env)
        with connect(server, port) as client:
            time.sleep(1.1)
        server.terminate()
        assert server.wait(timeout=5) == 0
        assert snapshot.read_bytes() == promoted_snapshot

        server = start(backup, port)
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"BGET pref-a\n")
            assert replies.readline() == f"${len(payload)}\r\n".encode()
            assert replies.read(len(payload)) == payload
            client.sendall(b"GET pref-c\nGET short-lived\n")
            assert replies.readline() == b"-NOT_FOUND\r\n"
            assert replies.readline() == b"-NOT_FOUND\r\n"
    finally:
        if server.poll() is None:
            server.terminate()
            assert server.wait(timeout=5) == 0

print("TCP authentication, binary values, TTL, scans, online maintenance and promotion passed")
