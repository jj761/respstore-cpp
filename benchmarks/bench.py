#!/usr/bin/env python3
"""Throughput benchmark: respstore against redis-server on the same machine.

Runs redis-benchmark (SET, GET, INCR, LPUSH, ZADD; 50 clients; 64-byte
values; keys drawn at random from 100,000 so that every write does real work)
at pipeline depth 1 and 16, for each AOF fsync policy, against both servers,
repeats each case and reports the median requests per second. Runs alternate
between the two servers (respstore, Redis, respstore, ...) so that machine
drift affects both equally. Writes a Markdown table (with machine details) to
stdout or --out.

Both servers run with their append-only log enabled and the same fsync
policy, and with snapshotting off, so they do comparable work per write.

usage: benchmarks/bench.py [--respstore build/respstore] [--requests N]
                      [--runs 3] [--policies no,everysec,always] [--out FILE]
"""
import argparse
import csv
import io
import os
import platform
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time

TESTS = ["SET", "GET", "INCR", "LPUSH", "ZADD"]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_port(port, proc, timeout=10):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            raise RuntimeError("server exited early")
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("server did not open port %d" % port)


def start_server(kind, binary, policy, workdir):
    port = free_port()
    if kind == "respstore":
        cmd = [binary, "--port", str(port), "--dir", workdir, "--appendfsync", policy]
    else:
        cmd = ["redis-server", "--port", str(port), "--dir", workdir, "--save", "",
               "--appendonly", "yes", "--appendfsync", policy]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_port(port, proc)
    return proc, port


def run_benchmark(port, requests, pipeline):
    out = subprocess.run(
        ["redis-benchmark", "-p", str(port), "-c", "50", "-n", str(requests), "-d", "64",
         "-r", "100000", "-P", str(pipeline), "-t", ",".join(t.lower() for t in TESTS), "--csv"],
        check=True, capture_output=True, text=True).stdout
    rps = {}
    for row in csv.reader(io.StringIO(out)):
        if not row or row[0] == "test":
            continue
        name = row[0].split()[0].upper()  # "LPUSH" or "LPUSH (needs ...)"
        if name in TESTS:
            rps[name] = float(row[1])
    return rps


def machine_info():
    lines = []
    try:
        model = [l.split(":", 1)[1].strip() for l in open("/proc/cpuinfo") if l.startswith("model name")]
        lines.append("CPU: %s, %d logical cores" % (model[0], len(model)))
    except OSError:
        lines.append("CPU: %s" % platform.processor())
    kernel = platform.release()
    wsl = "microsoft" in kernel.lower()
    lines.append("Kernel: %s%s" % (kernel, " (WSL2)" if wsl else ""))
    try:
        ver = subprocess.run(["redis-server", "--version"], capture_output=True, text=True).stdout.split()
        lines.append("Redis: %s" % next(w for w in ver if w.startswith("v=")).split("=")[1])
    except Exception:
        pass
    return lines


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--respstore", default="build/respstore")
    ap.add_argument("--requests", type=int, default=200000)
    ap.add_argument("--always-requests", type=int, default=20000,
                    help="requests per test with appendfsync always (fsync-bound, much slower)")
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--policies", default="no,everysec,always")
    ap.add_argument("--pipelines", default="1,16")
    ap.add_argument("--out")
    args = ap.parse_args()

    if shutil.which("redis-benchmark") is None or shutil.which("redis-server") is None:
        sys.exit("redis-server and redis-benchmark are required")
    binary = os.path.abspath(args.respstore)

    results = {}  # (policy, pipeline, server) -> {test: median rps}
    for policy in args.policies.split(","):
        requests = args.always_requests if policy == "always" else args.requests
        for pipeline in (int(p) for p in args.pipelines.split(",")):
            samples = {kind: {t: [] for t in TESTS} for kind in ("respstore", "redis")}
            for run in range(args.runs):
                for kind in ("respstore", "redis"):
                    workdir = tempfile.mkdtemp(prefix="respstore_bench_")
                    proc, port = start_server(kind, binary, policy, workdir)
                    try:
                        for t, v in run_benchmark(port, requests, pipeline).items():
                            samples[kind][t].append(v)
                    finally:
                        proc.kill()
                        proc.wait()
                        shutil.rmtree(workdir, ignore_errors=True)
            for kind in ("respstore", "redis"):
                med = {t: statistics.median(v) for t, v in samples[kind].items() if v}
                results[(policy, pipeline, kind)] = med
                print("%-8s P=%-2d %-9s %s" % (policy, pipeline, kind,
                                               " ".join("%s=%.0f" % (t, med.get(t, 0)) for t in TESTS)),
                      file=sys.stderr, flush=True)

    out = []
    out.append("Machine: " + "; ".join(machine_info()))
    out.append("")
    out.append("redis-benchmark, 50 clients, 64-byte values, random keys (-r 100000), median of %d interleaved runs. "
               "Requests per test: %d (%d with appendfsync always). Values are requests per second; "
               "the ratio column is respstore / Redis." % (args.runs, args.requests, args.always_requests))
    out.append("")
    out.append("| fsync | pipeline | command | respstore | Redis | ratio |")
    out.append("|---|---|---|---:|---:|---:|")
    for policy in args.policies.split(","):
        for pipeline in (int(p) for p in args.pipelines.split(",")):
            ours = results[(policy, pipeline, "respstore")]
            theirs = results[(policy, pipeline, "redis")]
            for t in TESTS:
                if t in ours and t in theirs:
                    out.append("| %s | %d | %s | %.0f | %.0f | %.2f |" % (
                        policy, pipeline, t, ours[t], theirs[t], ours[t] / theirs[t]))
    text = "\n".join(out) + "\n"
    if args.out:
        open(args.out, "w").write(text)
    print(text)


if __name__ == "__main__":
    main()
