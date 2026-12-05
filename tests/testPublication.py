import os
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path


if sys.platform != "linux":
    print("Publication fault injection fixtures require Linux")
    sys.exit(0)

BASE_ENV = {key: value for key, value in os.environ.items() if key not in {
    "CALDERADB_BACKUP_DIR", "CALDERADB_REPLICA_DIR", "CALDERADB_CLIENT_TOKEN",
    "CALDERADB_ADMIN_TOKEN", "LD_PRELOAD",
}}
BASE_ENV["CALDERADB_ADMIN_TOKEN"] = "publication-test"
PHASES = (
    ("before-file-sync", False),
    ("after-file-sync", False),
    ("before-publish", False),
    ("after-publish", True),
    ("before-dir-sync", True),
    ("after-dir-sync", True),
)


def cli(*args, env=BASE_ENV):
    return subprocess.run(["bin/calderadb", *args], env=env, stdout=subprocess.DEVNULL,
                          timeout=5).returncode


def fault_env(library, target, phase, **settings):
    asan = ":".join(filter(None, (BASE_ENV.get("ASAN_OPTIONS"), "verify_asan_link_order=0")))
    return dict(BASE_ENV, LD_PRELOAD=str(library), ASAN_OPTIONS=asan,
                CALDERADB_TEST_PHASE=phase, CALDERADB_TEST_TARGET=str(target), **settings)


def server_process(data, port, env):
    return subprocess.Popen(
        ["bin/calderadb", "--data-dir", str(data), "--port", str(port), "--sync-policy=always"],
        env=env, stdout=subprocess.DEVNULL,
    )


def unused_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


@contextmanager
def session(data, env=BASE_ENV):
    port = unused_port()
    server = server_process(data, port, env)
    try:
        deadline = time.monotonic() + 5
        while server.poll() is None and time.monotonic() < deadline:
            try:
                client = socket.create_connection(("127.0.0.1", port), timeout=3)
                break
            except ConnectionRefusedError:
                time.sleep(0.01)
        else:
            raise AssertionError("server did not start")
        with client, client.makefile("rb") as replies:
            client.sendall(b"AUTH publication-test\n")
            assert replies.readline() == b"+OK\r\n"
            yield server, client, replies
    finally:
        if server.poll() is None:
            server.terminate()
            try:
                assert server.wait(timeout=5) == 0
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait(timeout=5)
                raise


def restore(source, directory):
    directory.mkdir()
    shutil.copy2(source, directory / "data.flux")
    return directory


def check_keys(directory, value=b"+latest\r\n"):
    with session(directory) as (_, client, replies):
        client.sendall(b"GET retained\nGET gone\n")
        assert replies.readline() == value
        assert replies.readline() == b"-NOT_FOUND\r\n"


def await_replica(primary, replica, expected):
    with session(primary, dict(BASE_ENV, CALDERADB_REPLICA_DIR=str(replica))):
        target = replica / "data.flux"
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if target.exists() and target.read_bytes() == expected:
                return
            time.sleep(0.01)
        raise AssertionError("replica did not publish the expected generation")


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    library = root / "publication_fault.so"
    subprocess.run(
        [*shlex.split(os.environ.get("CC") or "cc"), "-Wall", "-Wextra", "-Werror",
         "-shared", "-fPIC", "tests/fixtures/publication_fault.c", "-o", str(library), "-ldl"],
        check=True, timeout=10,
    )
    primary = root / "primary"
    assert cli("--data-dir", str(primary), "--init") == 0
    with session(primary) as (_, client, replies):
        client.sendall(b"SET retained old\nSET gone was-here\nSET retained latest\nDEL gone\n")
        assert [replies.readline() for _ in range(4)] == [b"+OK\r\n"] * 4
    log = primary / "data.flux"
    old_log = log.read_bytes()
    reference = restore(log, root / "reference")
    assert cli("--data-dir", str(reference), "--compact") == 0
    compact_log = (reference / "data.flux").read_bytes()
    assert len(compact_log) < len(old_log)

    for phase, published in (*PHASES, ("fail-dir-sync", True)):
        case = restore(log, root / ("compact-" + phase))
        target = case / "data.flux"
        fault = fault_env(library, target, phase)
        status = cli("--data-dir", str(case), "--compact", env=fault)
        assert status == (1 if phase == "fail-dir-sync" else -signal.SIGKILL), phase
        assert target.read_bytes() == (compact_log if published else old_log), phase
        check_keys(case)
        assert cli("--data-dir", str(case), "--compact") == 0
        assert target.read_bytes() == compact_log, phase

    for phase, published in (*PHASES, ("fail-dir-sync", True)):
        backups = root / ("backup-" + phase)
        backups.mkdir()
        previous = backups / "previous.flux"
        shutil.copy2(log, previous)
        target = backups / "current.flux"
        fault = fault_env(library, target, phase, CALDERADB_BACKUP_DIR=str(backups))
        with session(primary, fault) as (server, client, replies):
            client.sendall(b"BACKUP current\n")
            if phase == "fail-dir-sync":
                assert replies.readline() == b"-ERR maintenance failed\r\n"
                client.sendall(b"BACKUP current\nBACKUP after-error\n")
                assert replies.readline() == b"-ERR backup already exists\r\n"
                assert replies.readline() == b"+OK\r\n"
            else:
                assert server.wait(timeout=5) == -signal.SIGKILL, phase
        assert previous.read_bytes() == old_log, phase
        assert target.exists() == published, phase
        if published:
            assert target.read_bytes() == compact_log, phase
            check_keys(restore(target, root / ("restore-" + phase)))
        with session(primary, dict(BASE_ENV, CALDERADB_BACKUP_DIR=str(backups))) as (_, client, replies):
            client.sendall(b"BACKUP current\nBACKUP retry\n")
            assert replies.readline() == (b"-ERR backup already exists\r\n" if published else b"+OK\r\n")
            assert replies.readline() == b"+OK\r\n"
        assert target.read_bytes() == (backups / "retry.flux").read_bytes() == compact_log
        assert log.read_bytes() == old_log

    standby = root / "standby"
    standby.mkdir()
    await_replica(primary, standby, compact_log)
    with session(primary) as (_, client, replies):
        client.sendall(b"SET retained replicated\n")
        assert replies.readline() == b"+OK\r\n"
    reference = restore(log, root / "new-reference")
    assert cli("--data-dir", str(reference), "--compact") == 0
    latest = (reference / "data.flux").read_bytes()

    for phase, published in (("before-publish", False), ("before-dir-sync", True)):
        replica = root / ("replica-" + phase)
        shutil.copytree(standby, replica)
        target = replica / "data.flux"
        fault = fault_env(library, target, phase, CALDERADB_REPLICA_DIR=str(replica))
        server = server_process(primary, unused_port(), fault)
        try:
            assert server.wait(timeout=5) == -signal.SIGKILL, phase
        finally:
            if server.poll() is None:
                server.kill()
                server.wait(timeout=5)
        assert target.read_bytes() == (latest if published else compact_log), phase
        check_keys(restore(target, root / ("recovered-replica-" + phase)),
                   b"+replicated\r\n" if published else b"+latest\r\n")
        await_replica(primary, replica, latest)

print("Compaction, backup and replica publication fault checks passed")
