#!/usr/bin/env python3
"""io_uring stage 0: epoll against ring variants of probe.cpp on the machine running it.

Usage: run.py <probe binary> [summary.md]
All the servers stay up, idle but one, on the same CPU; the rounds alternate the modes, so that the drift of a shared
runner cancels out in the per-round ratios to epoll. The capacity is the inverse of the CPU per request: requests/s only
measure the server when its CPU is busy, which wrk does not reach on churn.
"""
import os
import re
import resource
import socket
import statistics
import subprocess
import sys
import time

PROBE = sys.argv[1]
SUMMARY = sys.argv[2] if len(sys.argv) > 2 else os.devnull
SERVER_CPU = os.environ.get("PROBE_SERVER_CPU", "0")


def siblings(cpu):
    """The CPUs of the physical core of 'cpu', itself included."""
    with open(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list") as file:
        ranges = [part.split("-") for part in file.read().strip().split(",")]
    return {idx for first, *last in ranges for idx in range(int(first), int(last[0] if last else first) + 1)}


# On the core of the server, wrk sleeps and is woken up by the server all the time: batching the reads then gains 15%,
# for the load generator only (measured 2026-12-24). By default, two CPUs of other cores.
SERVER_CORE = siblings(SERVER_CPU)
LOAD_CPUS = os.environ.get("PROBE_LOAD_CPUS",
                           ",".join([str(cpu) for cpu in range(os.cpu_count()) if cpu not in SERVER_CORE][:2]))
SHARED_CORE = any(int(cpu) in SERVER_CORE for cpu in LOAD_CPUS.split(","))
ROUNDS = int(os.environ.get("PROBE_ROUNDS", "7"))
DURATION = int(os.environ.get("PROBE_DURATION", "2"))
WORK_NS = int(os.environ.get("PROBE_WORK_NS", "0"))
MODES = os.environ.get("PROBE_MODES", "epoll,uring,uring-acc4,uring-mrecv,uring-send").split(",")
PORT = 18400
LUA = "probe-close.lua"
KEEP_ALIVE_100, CHURN_100, KEEP_ALIVE_8 = "keep-alive, 100", "churn, 100", "keep-alive, 8"
SCENARIOS = {KEEP_ALIVE_100: (100, False), CHURN_100: (100, True), KEEP_ALIVE_8: (8, False)}
if "PROBE_SCENARIOS" in os.environ:
    SCENARIOS = {name: SCENARIOS[name] for name in os.environ["PROBE_SCENARIOS"].split(";")}


def start(mode, port):
    proc = subprocess.Popen(["taskset", "-c", SERVER_CPU, PROBE, mode, str(port), str(WORK_NS)])
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.5).close()
            return proc
        except OSError:
            if proc.poll() is not None:
                break
            time.sleep(0.05)
    print(f"{mode}: not started", flush=True)
    return None


def cpu_ns(pid):
    with open(f"/proc/{pid}/schedstat") as file:
        return int(file.read().split()[0])


def load(proc, port, connections, churn):
    """Requests/s, server CPU ns per request, busy share of the server CPU, sleeps of wrk per request, errors."""
    command = ["taskset", "-c", LOAD_CPUS, "wrk", "-t2", "-c", str(connections), "-d", f"{DURATION}s"]
    if churn:
        command += ["-s", LUA]
    sleeps = resource.getrusage(resource.RUSAGE_CHILDREN).ru_nvcsw
    before, start_time = cpu_ns(proc.pid), time.monotonic()
    out = subprocess.run(command + [f"http://127.0.0.1:{port}/ping"], capture_output=True, text=True).stdout
    used, elapsed = cpu_ns(proc.pid) - before, time.monotonic() - start_time
    sleeps = resource.getrusage(resource.RUSAGE_CHILDREN).ru_nvcsw - sleeps
    requests = int(re.search(r"(\d+) requests in", out).group(1))
    errors = re.search(r"Non-2xx.*|Socket errors.*", out)
    return float(re.search(r"Requests/sec:\s+([\d.]+)", out).group(1)), used / requests, used / (elapsed * 1e9), \
        sleeps / requests, errors.group(0) if errors else ""


def main():
    with open(LUA, "w") as file:
        file.write('wrk.headers["Connection"] = "close"\n')
    servers = {}
    for idx, mode in enumerate(MODES):
        if proc := start(mode, PORT + idx):
            servers[mode] = (proc, PORT + idx)
    lscpu = subprocess.run(["lscpu"], capture_output=True, text=True, env={**os.environ, "LC_ALL": "C"}).stdout
    model = re.search(r"Model name:\s+(.*)", lscpu).group(1)
    lines = [f"## {model}, kernel {os.uname().release}", "",
             f"Server on CPU {SERVER_CPU}, wrk -t2 on {LOAD_CPUS}, {ROUNDS} alternating rounds of {DURATION} s, "
             f"{WORK_NS} ns of emulated work per request. Ratios: median of the per-round ratios (min, max)."
             + (" **wrk shares the core of the server: not a measure of the server.**" if SHARED_CORE else ""), "",
             "| Scenario | Mode | Requests/s | vs epoll | CPU per request | capacity vs epoll | Server CPU busy | wrk sleeps per request |",
             "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |"]
    verdict = {}
    try:
        for scenario, (connections, churn) in SCENARIOS.items():
            results = {mode: [] for mode in servers}
            for round_idx in range(ROUNDS):
                order = list(servers) if round_idx % 2 == 0 else list(servers)[::-1]
                for mode in order:
                    proc, port = servers[mode]
                    results[mode].append(load(proc, port, connections, churn))
                    if results[mode][-1][4]:
                        print(f"{scenario} {mode}: {results[mode][-1][4]}", flush=True)
            for mode, runs in results.items():
                rps = [100 * (run[0] / ref[0] - 1) for run, ref in zip(runs, results["epoll"])]
                cpu = [100 * (ref[1] / run[1] - 1) for run, ref in zip(runs, results["epoll"])]
                verdict[scenario, mode] = statistics.median(cpu)
                lines.append(f"| {scenario} | {mode} | {statistics.median(run[0] for run in runs):,.0f} | "
                             f"{statistics.median(rps):+.1f}% ({min(rps):+.1f}, {max(rps):+.1f}) | "
                             f"{statistics.median(run[1] for run in runs):,.0f} ns | {statistics.median(cpu):+.1f}% ({min(cpu):+.1f}, {max(cpu):+.1f}) | "
                             f"{100 * statistics.median(run[2] for run in runs):.0f}% | "
                             f"{statistics.median(run[3] for run in runs):.3f} |")
    finally:
        for proc, _ in servers.values():
            proc.terminate()
            proc.wait()
    if len(SCENARIOS) == 3 and "uring" in servers and not SHARED_CORE:
        keep_alive, churn, few = (verdict[name, "uring"] for name in (KEEP_ALIVE_100, CHURN_100, KEEP_ALIVE_8))
        go = (keep_alive >= 8 or churn >= 12) and few >= -2
        lines += ["", f"Gate on the capacity, requests per second of server CPU (keep-alive >= +8% or churn >= +12%, 8 connections "
                  f">= -2%): **{'go' if go else 'stop'}**"]
    print("\n".join(lines), flush=True)
    with open(SUMMARY, "a") as summary:
        summary.write("\n".join(lines) + "\n\n")


if __name__ == "__main__":
    main()
