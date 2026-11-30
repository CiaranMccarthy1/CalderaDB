import resource
import shutil
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path


def start(directory, port, file_limit=None):
    def limit_file_size():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (file_limit, file_limit))

    return subprocess.Popen(
        ["bin/calderadb", "--data-dir", str(directory), "--port", str(port),
         "--sync-policy=always"],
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
            client.sendall(b"SET hot first\nSET hot latest\nSET gone value\nDEL gone\n")
            assert [replies.readline() for _ in range(4)] == [b"+OK\r\n"] * 4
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
