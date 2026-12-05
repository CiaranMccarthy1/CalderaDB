import socket
import subprocess
import tempfile
import time
from pathlib import Path


def measure(port, commands):
    samples = []
    with socket.create_connection(("127.0.0.1", port), timeout=10) as client:
        with client.makefile("rb") as responses:
            start = time.perf_counter()
            for command in commands:
                sent = time.perf_counter()
                client.sendall(command)
                assert responses.readline().startswith(b"+")
                samples.append(time.perf_counter() - sent)
            elapsed = time.perf_counter() - start
    samples.sort()
    return (f"{len(samples) / elapsed:,.0f} ops/s, "
            f"p95 {samples[int(len(samples) * .95)] * 1000:.3f} ms, "
            f"p99 {samples[int(len(samples) * .99)] * 1000:.3f} ms")


def start(args, port):
    start_time = time.perf_counter()
    process = subprocess.Popen(args, env={}, stdout=subprocess.DEVNULL)
    while process.poll() is None and time.perf_counter() - start_time < 10:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return process, time.perf_counter() - start_time
        except ConnectionRefusedError:
            time.sleep(.005)
    process.kill()
    process.wait()
    raise RuntimeError("server did not become ready")


for policy in ("always", "everysec"):
    with tempfile.TemporaryDirectory() as directory, socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()
        args = ["bin/calderadb", "--data-dir", directory, "--port", str(port),
                "--hot-capacity", "1", "--sync-policy", policy]
        subprocess.run([*args, "--init"], env={}, check=True, stdout=subprocess.DEVNULL)
        args.append("--allow-unauthenticated")
        process, _ = start(args, port)
        try:
            payload = b"x" * 1024
            print(policy, "SET", measure(port, (
                f"SET key{i} ".encode() + payload + b"\n" for i in range(3000))))
            print(policy, "GET", measure(port, (
                f"GET key{i}\n".encode() for i in range(3000))))
        finally:
            process.terminate()
            process.wait(timeout=5)
        process, elapsed = start(args, port)
        try:
            print(policy, f"restart {elapsed * 1000:.1f} ms, "
                  f"log {(Path(directory) / 'data.flux').stat().st_size:,} bytes")
        finally:
            process.terminate()
            process.wait(timeout=5)
