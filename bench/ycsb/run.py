"""Run the CalderaDB YCSB benchmark from the repository root."""
import argparse
import os
from pathlib import Path
import socket
import statistics
import subprocess as sp
import tempfile
import time
from collections import defaultdict

parser = argparse.ArgumentParser()
parser.add_argument("--smoke", action="store_true")
smoke = parser.parse_args().smoke
lib = Path("build/ycsb-lib")
if not (lib / "core-0.17.0.jar").is_file():
    sp.run(["mvn", "-q", "-f", "bench/ycsb/pom.xml", "dependency:copy-dependencies",
            f"-DoutputDirectory={lib.resolve()}"], check=True)
output = Path("build/ycsb-results") / str(time.time_ns())
output.mkdir(parents=True)
classpath = os.pathsep.join(map(str, [output, *sorted(lib.glob("*.jar"))]))
sp.run(["javac", "-cp", classpath, "-d", output, "bench/ycsb/CalderaClient.java"], check=True)
java = ["java", "-cp", classpath]
records = 100 if smoke else 100000
rates = defaultdict(list)


def phase(workload, threads, trial, port, name, count):
    prefix = output / f"{workload}-{threads}-{trial}-{name}"
    props = Path(f"bench/ycsb/workloads/workload{workload}").read_text()
    props += (f"\nfieldcount=1\nfieldlength=1024\nrecordcount={records}\noperationcount={count}\n"
              f"caldera.port={port}\nmeasurementtype=hdrhistogram\n")
    prefix.with_suffix(".properties").write_text(props)
    cmd = java + ["site.ycsb.Client", "-load" if name == "load" else "-t", "-db", "caldera.CalderaClient",
                  "-threads", str(threads), "-P", prefix.with_suffix(".properties")]
    with prefix.with_suffix(".txt").open("w") as log:
        sp.run(cmd, stdout=log, check=True)
    successes = 0
    throughput = None
    for line in prefix.with_suffix(".txt").read_text().splitlines():
        parts = line.split(", ")
        if len(parts) != 3:
            continue
        op, metric, value = parts
        if metric.startswith("Return="):
            if metric != "Return=OK" and int(value):
                raise RuntimeError(line)
            successes += int(value)
        if metric == "Throughput(ops/sec)":
            throughput = float(value)
        if name != "warmup" and metric in ("95thPercentileLatency(us)", "99thPercentileLatency(us)"):
            print(prefix.name, op, metric, value)
    if successes != count or throughput is None:
        raise RuntimeError(f"Incomplete trial: {prefix}")
    if name != "warmup":
        rates[workload, threads, name].append(throughput)


def trial_run(workload, threads, trial):
    with tempfile.TemporaryDirectory() as directory:
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        args = ["bin/calderadb", "--data-dir", directory, "--port", str(port),
                "--hot-capacity", "256", "--sync-policy", "everysec"]
        sp.run(args + ["--init"], check=True)
        args.append("--allow-unauthenticated")
        with (output / "servers.log").open("a") as log:
            print(args, file=log, flush=True)
            process = sp.Popen(args, stdout=log, stderr=log)
            try:
                for _ in range(200):
                    if process.poll() is not None:
                        raise RuntimeError("CalderaDB exited during startup")
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=1):
                            break
                    except ConnectionRefusedError:
                        time.sleep(.05)
                else:
                    raise RuntimeError("startup timeout")
                sp.run(java + ["caldera.CalderaClient", str(port)], check=True)
                for name, count in (("load", records), ("warmup", records // 10), ("run", records)):
                    phase(workload, threads, trial, port, name, count)
            finally:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except sp.TimeoutExpired:
                    process.kill()
                    process.wait()


with (output / "versions.txt").open("w") as versions:
    for command in (["git", "rev-parse", "HEAD"], ["java", "-version"], ["uname", "-a"]):
        sp.run(command, stdout=versions, stderr=versions, check=True)
    print("YCSB 0.17.0", file=versions)
for workload in "abc":
    for threads in ([1] if smoke else [1, 8]):
        for trial in range(1 if smoke else 3):
            trial_run(workload, threads, trial)
for group, values in rates.items():
    print(*group, "median ops/sec", statistics.median(values))
print("Raw results:", output)
