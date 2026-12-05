import errno
import os
from contextlib import ExitStack
import resource
import select
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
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

    args = ["bin/calderadb", "--data-dir", str(directory), "--port", str(port),
            "--sync-policy=always", *extra]
    if env is None:
        args.append("--allow-unauthenticated")
    return subprocess.Popen(
        args,
        env=TEST_ENV if env is None else env,
        stdout=subprocess.DEVNULL,
        preexec_fn=limit_file_size if file_limit is not None else None,
    )


def maintenance(directory, command):
    return subprocess.run(
        ["bin/calderadb", "--data-dir", str(directory), command],
        env=TEST_ENV, stdout=subprocess.DEVNULL, timeout=5,
    ).returncode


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

    assert start(data, port).wait(timeout=5) == 1
    assert not data.exists()
    data.mkdir()  # A mountpoint without the mounted store.
    assert start(data, port).wait(timeout=5) == 1
    assert maintenance(data, "--compact") == 1
    assert not list(data.iterdir())
    assert maintenance(data, "--init") == 0
    assert maintenance(data, "--init") == 1
    assert start(data, port, env=TEST_ENV).wait(timeout=5) == 1
    data.chmod(0o770)
    assert start(data, port).wait(timeout=5) == 1
    data.chmod(0o750)
    for filename in ("data.flux", "index.flux"):
        path = data / filename
        assert path.stat().st_mode & 0o777 == 0o600
        path.chmod(0o644)
        assert start(data, port).wait(timeout=5) == 1
        path.chmod(0o600)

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
            client.sendall(b"SET hot first\nCAS hot wrong rejected\nCAS hot first latest\n"
                           b"SET kept second\nSET gone value\nDEL gone\n")
            assert [replies.readline() for _ in range(6)] == [
                b"+OK\r\n", b"-MISMATCH\r\n", b"+OK\r\n", b"+OK\r\n", b"+OK\r\n", b"+OK\r\n"
            ]
            server.kill()
            server.wait(timeout=5)

        assert maintenance(data, "--compact") == 0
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

        original = log.read_bytes()
        for offset in (0, 8, 12, 24, 28):
            damaged = bytearray(original)
            damaged[offset] ^= 0x80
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
    assert maintenance(data, "--init") == 0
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
        while not snapshot.exists() or snapshot.stat().st_size <= 8:
            assert time.monotonic() < deadline, "replica did not receive data"
            time.sleep(0.05)
        server.terminate()
        assert server.wait(timeout=5) == 0
        assert start(replica, port).wait(timeout=5) == 1
        assert start(replica, port, env=TEST_ENV, extra=("--promote",)).wait(timeout=5) == 1
        assert not (replica / "promoted").exists()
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


with tempfile.TemporaryDirectory() as tmp:
    directory = Path(tmp)
    data = directory / "data"
    backups = directory / "backups"
    backups.mkdir()
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    assert maintenance(data, "--init") == 0
    env = dict(TEST_ENV, CALDERADB_CLIENT_TOKEN="test-client",
               CALDERADB_ADMIN_TOKEN="test-admin", CALDERADB_BACKUP_DIR=str(backups))
    server = start(data, port, env=env)
    try:
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"AUTH test-client\nBACKUP denied\nAUTH test-admin\n"
                           b"SET marker first\nBACKUP 20261205T221500Z\n"
                           b"DEL marker\nBACKUP 20261205T221600Z\n"
                           b"BACKUP 20261205T221500Z\nBACKUP ../outside\nBACKUP index\n")
            assert [replies.readline() for _ in range(10)] == [
                b"+OK\r\n", b"-ERR admin access required\r\n", b"+OK\r\n",
                b"+OK\r\n", b"+OK\r\n", b"+OK\r\n", b"+OK\r\n",
                b"-ERR backup already exists\r\n", b"-ERR maintenance failed\r\n",
                b"-ERR maintenance failed\r\n",
            ]
    finally:
        server.terminate()
        assert server.wait(timeout=5) == 0

    assert sorted(path.name for path in backups.glob("*.flux")) == [
        "20261205T221500Z.flux", "20261205T221600Z.flux", "index.flux",
    ]
    assert not (directory / "outside.flux").exists()
    for name, value in (("20261205T221500Z", b"+first\r\n"), ("20261205T221600Z", b"-NOT_FOUND\r\n")):
        restored = directory / name
        restored.mkdir()
        copy = restored / "data.flux"
        shutil.copy2(backups / (name + ".flux"), copy)
        original = copy.read_bytes()
        copy.chmod(0o400)
        verify = ["bin/calderadb", "--verify-backup", str(copy)]
        subprocess.run(verify, env=TEST_ENV, stdout=subprocess.DEVNULL, check=True, timeout=5)
        assert copy.read_bytes() == original
        assert not (restored / "index.flux").exists()
        copy.chmod(0o600)
        server = start(restored, port)
        try:
            with connect(server, port) as client, client.makefile("rb") as replies:
                client.sendall(b"GET marker\n")
                assert replies.readline() == value
        finally:
            server.terminate()
            assert server.wait(timeout=5) == 0

    damaged = directory / "damaged.flux"
    original = (backups / "20261205T221500Z.flux").read_bytes()
    damaged.write_bytes(original[:-1])
    damaged.chmod(0o400)
    result = subprocess.run(["bin/calderadb", "--verify-backup", str(damaged)],
                            env=TEST_ENV, stdout=subprocess.DEVNULL, timeout=5)
    assert result.returncode == 1
    assert damaged.read_bytes() == original[:-1]
    assert not (directory / "index.flux").exists()

print("Named backup, verification and restore checks passed")


def legacy_record(key, length, payload, checksum):
    return struct.pack("=I", len(key)) + key + struct.pack("=I", length) + payload + struct.pack("=Q", checksum)


with tempfile.TemporaryDirectory() as tmp:
    data = Path(tmp)
    log = data / "data.flux"
    checksum_x = 0x5C80C09683041123
    deadline = bytes.fromhex("0100000000000001")
    legacy = (legacy_record(b"live", 1, b"x", checksum_x) +
              legacy_record(b"live", 0xFFFFFFFE, deadline, 0xCFC78B5026837F8A) +
              legacy_record(b"gone", 1, b"x", checksum_x) +
              legacy_record(b"gone", 0xFFFFFFFF, b"", 0))
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]

    log.write_bytes(legacy[:-1])
    log.chmod(0o600)
    assert maintenance(data, "--migrate") == 1
    assert log.read_bytes() == legacy[:-1]
    log.write_bytes(legacy)
    assert start(data, port).wait(timeout=5) == 1
    assert log.read_bytes() == legacy
    assert maintenance(data, "--migrate") == 0
    migrated = log.read_bytes()
    assert migrated.startswith(b"CALDERA2")
    expiration_offset = 8 + 24 + len(b"live") + 1
    assert struct.unpack_from("=II", migrated, expiration_offset) == (4, 0xFFFFFFFE)
    assert migrated[expiration_offset + 20:expiration_offset + 28] == deadline
    assert maintenance(data, "--migrate") == 0
    assert log.read_bytes() == migrated
    server = start(data, port)
    try:
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"GET live\nGET gone\n")
            assert replies.readline() == b"+x\r\n"
            assert replies.readline() == b"-NOT_FOUND\r\n"
    finally:
        server.terminate()
        assert server.wait(timeout=5) == 0

print("TCP initialization, migration, and recovery integrity checks passed")


with tempfile.TemporaryDirectory() as tmp:
    data = Path(tmp) / "data"
    config = Path(tmp) / "limits.conf"
    config.write_text("disk_budget_mb=4\nindex_budget_mb=1\nmax_connections=32\n")
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    assert maintenance(data, "--init") == 0
    server = start(data, port, extra=("--config", str(config)))
    header = b"BSET big 1048576\n"
    payload = b"x" * 1048576
    try:
        with ExitStack() as stack:
            clients = [stack.enter_context(connect(server, port)) for _ in range(16)]
            for client in clients:
                client.sendall(header)
            ready, _, _ = select.select(clients, [], [], 5)
            assert ready
            with ready[0].makefile("rb") as replies:
                assert replies.readline() == b"-ERR upload capacity reached\r\n"

            for client in clients:
                try:
                    client.shutdown(socket.SHUT_WR)
                except OSError:
                    pass
                with client.makefile("rb") as replies:
                    assert replies.read() in (b"", b"-ERR upload capacity reached\r\n")

        with connect(server, port) as client, client.makefile("rb") as replies:
            for _ in range(3):
                client.sendall(header + payload)
                assert replies.readline() == b"+OK\r\n"
            client.sendall(b"BSET other 1048576\n" + payload + b"READY\nSTATS\n")
            assert replies.readline() == b"-ERR disk capacity reached\r\n"
            assert replies.readline() == b"+READY\r\n"
            assert b"index_bytes:" in replies.readline()
    finally:
        server.terminate()
        assert server.wait(timeout=5) == 0

print("TCP disk and upload capacity checks passed")


def expect_closed(read):
    try:
        assert read(1) == b""
    except ConnectionResetError:
        pass


def authenticate(client):
    client.sendall(b"AUTH deadline-token\n")
    with client.makefile("rb") as replies:
        assert replies.readline() == b"+OK\r\n"


with tempfile.TemporaryDirectory() as tmp:
    data = Path(tmp) / "data"
    config = Path(tmp) / "timeouts.conf"
    config.write_text("max_connections=1\nauth_timeout_ms=800\nframe_timeout_ms=900\n"
                      "idle_timeout_ms=1800\nreply_timeout_ms=400\n")
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    assert maintenance(data, "--init") == 0
    env = dict(TEST_ENV, CALDERADB_CLIENT_TOKEN="deadline-token")
    server = start(data, port, env=env, extra=("--config", str(config)))
    try:
        with connect(server, port) as client, client.makefile("rb") as replies:
            client.sendall(b"PING\n")
            assert replies.readline() == b"-ERR authentication required\r\n"
            with connect(server, port) as extra, extra.makefile("rb") as overload:
                assert overload.readline() == b"-ERR server busy\r\n"
                expect_closed(overload.read)
            time.sleep(0.3)
            client.sendall(b"AUTH wrong\n")
            assert replies.readline() == b"-ERR authentication failed\r\n"
            client.settimeout(0.65)
            expect_closed(replies.read)

        with connect(server, port) as client:
            authenticate(client)
            client.settimeout(2.5)
            expect_closed(client.recv)

        with connect(server, port) as client:
            authenticate(client)
            client.sendall(b"PI")
            time.sleep(0.4)
            client.sendall(b"N")
            client.settimeout(0.75)
            expect_closed(client.recv)

        with connect(server, port) as client:
            authenticate(client)
            client.sendall(b"BSET partial ")
            time.sleep(0.4)
            client.sendall(b"4\nab")
            client.settimeout(0.75)
            expect_closed(client.recv)

        with connect(server, port) as client, client.makefile("rb") as replies:
            authenticate(client)
            client.sendall(b"BGET partial\nBSET bulk 1048576\n" + b"x" * 1048576)
            assert replies.readline() == b"-NOT_FOUND\r\n"
            assert replies.readline() == b"+OK\r\n"

        for header in (
            b"BSET " + b"k" * 4096 + b" 0\n",
            b"BSET key \x00\n",
            b"BSET\x00 key 0\n",
            b"BSET\n",
            b"BSET\tkey 0\n",
            b"BSET key invalid\n",
        ):
            with connect(server, port) as client, client.makefile("rb") as replies:
                authenticate(client)
                client.sendall(header + b"PING\n")
                assert replies.readline() == b"-ERR invalid or unauthorized binary frame\r\n"
                client.settimeout(0.65)
                expect_closed(replies.read)

        with socket.socket() as stalled:
            stalled.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
            stalled.settimeout(2)
            stalled.connect(("127.0.0.1", port))
            authenticate(stalled)
            stalled.sendall(b"BGET bulk\n" * 8)
            with stalled.makefile("rb") as replies:
                assert replies.readline() == b"$1048576\r\n"

            end = time.monotonic() + 1.4
            while time.monotonic() < end:
                with connect(server, port) as client:
                    readable, _, _ = select.select([client], [], [], 0.05)
                    if not readable:
                        authenticate(client)
                        break
                    with client.makefile("rb") as replies:
                        assert replies.readline() == b"-ERR server busy\r\n"
                    time.sleep(0.025)
            else:
                raise AssertionError("reply timeout did not release stalled client slot")
    finally:
        server.terminate()
        assert server.wait(timeout=5) == 0

print("TCP timeout, overload, and rejected binary header checks passed")


with tempfile.TemporaryDirectory() as tmp:
    directory = Path(tmp)
    config = directory / "caldera.conf"
    fallback = directory / "fallback"
    data = directory / "store = one"
    command = ["bin/calderadb", "--data-dir", str(fallback), "--config", str(config), "--init"]
    config.write_bytes(b" \t# " + b"x" * 512 + b"\r\n\r\n"
                       b"\t data_dir = " + os.fsencode(data) + b" \t\r\n"
                       b"\t sync_policy = no" + b" " * 512)
    subprocess.run(command, env=TEST_ENV, stdout=subprocess.DEVNULL, check=True, timeout=5)
    assert (data / "data.flux").exists()
    assert not fallback.exists()

    for line, reason in (
        (b"data_dr=mistyped", b"unknown setting"),
        (b"port 9090", b"expected key=value"),
        (b"=9090", b"missing setting name"),
        (b"port=70000", b"invalid value"),
        (b"sync_policy=everysecond", b"invalid value"),
        (b"data_dir=" + b"x" * 512, b"invalid value"),
        (b"eviction_x=4294967296", b"invalid value"),
        (b"reply_timeout_ms=10\x00trailing", b"embedded NUL"),
    ):
        config.write_bytes(b"# metadata\nport=9090\n" + line + b"\n")
        result = subprocess.run(command, env=TEST_ENV, capture_output=True, timeout=5)
        assert result.returncode == 1
        assert os.fsencode(config) + b":3: " + reason in result.stderr
        assert not fallback.exists()

print("Configuration parsing and diagnostics checks passed")


if sys.platform == "linux":
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        data = directory / "data"
        assert maintenance(data, "--init") == 0
        library = directory / "fail_sync.so"
        subprocess.run(
            [*shlex.split(os.environ.get("CC") or "cc"), "-shared", "-fPIC",
             "-x", "c", "-", "-o", str(library)],
            input=b"""
#include <errno.h>
int fdatasync(int fd) {
    (void)fd;
    static int calls;
    errno = calls++ == 0 ? EINTR : EIO;
    return -1;
}
""",
            check=True, timeout=10,
        )
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        # With background and per-write sync disabled, only final shutdown calls fdatasync.
        asan = ":".join(filter(None, (TEST_ENV.get("ASAN_OPTIONS"), "verify_asan_link_order=0")))
        env = dict(TEST_ENV, LD_PRELOAD=str(library),
                   ASAN_OPTIONS=asan)
        server = subprocess.Popen(
            ["bin/calderadb", "--data-dir", str(data), "--port", str(port),
             "--sync-policy=no", "--allow-unauthenticated"],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        try:
            with connect(server, port) as client, client.makefile("rb") as replies:
                client.sendall(b"SET last-write value\n")
                assert replies.readline() == b"+OK\r\n"
            server.terminate()
            stdout, stderr = server.communicate(timeout=5)
            assert server.returncode == 1
            assert b"CalderaDB shutdown sync" in stderr
            assert os.strerror(errno.EIO).encode() in stderr  # EIO after retrying EINTR.
            assert b"Shutdown complete." not in stdout
        finally:
            if server.poll() is None:
                server.kill()
                server.communicate(timeout=5)

    print("Final-sync failure exit status check passed")
