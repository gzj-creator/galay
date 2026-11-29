#!/usr/bin/env python3
"""Run DPDK/Linux TCP interop and a bounded echo soak in a private network namespace."""

import argparse
import ctypes
import filecmp
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import tempfile
import time

PR_SET_PDEATHSIG = 1
_LIBC = ctypes.CDLL(None, use_errno=True)
_PRCTL = getattr(_LIBC, "prctl", None)
if _PRCTL is not None:
    _PRCTL.argtypes = [ctypes.c_int, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong]
    _PRCTL.restype = ctypes.c_int


def set_parent_death_signal(parent):
    if _PRCTL is None:
        os.write(2, b"prctl(PR_SET_PDEATHSIG) unavailable\n")
        os._exit(1)
    if _PRCTL(PR_SET_PDEATHSIG, signal.SIGTERM, 0, 0, 0) != 0:
        err = ctypes.get_errno()
        os.write(2, f"prctl(PR_SET_PDEATHSIG) failed: {os.strerror(err)}\n".encode())
        os._exit(1)
    if os.getppid() != parent:
        os._exit(1)


def wait_ready(server, ready):
    deadline = time.monotonic() + 5
    while server.poll() is None and time.monotonic() < deadline:
        if ready():
            return
        time.sleep(0.05)
    raise RuntimeError("server did not become ready")


def round_trip(address, length, cpu):
    capacity = 256 * 1024
    data = bytearray(bytes(range(256)) * (capacity // 256))
    target = memoryview(bytearray(capacity))
    original_affinity = os.sched_getaffinity(0)
    os.sched_setaffinity(0, {cpu})
    try:
        with socket.create_connection((address, 8080), timeout=20) as client:
            start = time.monotonic()
            for offset in range(0, length, capacity):
                count = min(capacity, length - offset)
                struct.pack_into("!Q", data, 0, offset)
                sample = memoryview(data)[:count]
                client.sendall(sample)
                received = 0
                while received < count:
                    amount = client.recv_into(target[received:count])
                    if amount == 0:
                        raise RuntimeError("early EOF")
                    received += amount
                if target[:count] != sample:
                    raise RuntimeError(f"echo mismatch at byte {offset}")
            client.shutdown(socket.SHUT_WR)
            if client.recv(1):
                raise RuntimeError("trailing echo data")
            return time.monotonic() - start
    finally:
        os.sched_setaffinity(0, original_affinity)


def interop(folder, iperf, client_cpu):
    data = folder / "input.bin"
    echo = folder / "echo.bin"
    data.write_bytes(os.urandom(32 * 1024 * 1024))
    with data.open("rb") as source, echo.open("wb") as destination:
        subprocess.run(["taskset", "-c", str(client_cpu), "nc", "-N", "192.0.2.10", "8080"],
                       stdin=source, stdout=destination, check=True, timeout=30)
    if not filecmp.cmp(data, echo, shallow=False):
        raise RuntimeError("netcat round-trip file mismatch")
    print("netcat: 32 MiB echoed byte for byte", flush=True)
    response = subprocess.check_output(["curl", "-fsS", "--noproxy", "*", "--max-time", "5", "http://192.0.2.10:8081/"])
    if response != b"galay-dpdk\n":
        raise RuntimeError("HTTP response mismatch")
    print("curl: HTTP response verified", flush=True)
    with subprocess.Popen([iperf, "-s", "-B", "127.0.0.1", "-p", "5202", "-1"], stdout=subprocess.DEVNULL) as upstream:
        try:
            wait_ready(upstream, lambda: b":5202 " in subprocess.check_output(["ss", "-ltn"]))
            subprocess.run(["taskset", "-c", str(client_cpu), iperf, "-c", "192.0.2.10", "-t", "2"],
                           check=True, timeout=15)
            if upstream.wait(timeout=5) != 0:
                raise RuntimeError("iperf3 server failed")
        finally:
            if upstream.poll() is None:
                upstream.terminate()


def with_tap(args, folder, server_cpu, callback):
    log_path = folder / "tap.log"
    command = ["taskset", "-c", str(server_cpu), args.server]
    if args.pmd:
        command.append(args.pmd)
    parent = os.getpid()
    with log_path.open("w") as log, subprocess.Popen(
        command,
        stdout=log,
        stderr=subprocess.STDOUT,
        preexec_fn=lambda: set_parent_death_signal(parent),
    ) as server:
        try:
            wait_ready(server, lambda: "dpdk_tap_ready" in log_path.read_text())
            subprocess.run(["ip", "addr", "add", "192.0.2.20/24", "dev", "galay_tap"], check=True)
            subprocess.run(["ip", "link", "set", "galay_tap", "up"], check=True)
            result = callback()
            time.sleep(1)
        finally:
            if server.poll() is None:
                server.terminate()
            try:
                status = server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                status = server.wait(timeout=5)
            print(log_path.read_text().strip(), flush=True)
        if status:
            raise RuntimeError(f"TAP server returned {status}")
    line = next(line for line in log_path.read_text().splitlines() if line.startswith("echo_bytes="))
    return result, {key: int(value) for key, value in (field.split("=") for field in line.split())}


def epoll_segments():
    counters = [line.split()[1:] for line in Path("/proc/net/snmp").read_text().splitlines() if line.startswith("Tcp:")]
    tcp = dict(zip(*counters))
    return (int(tcp["InSegs"]) + int(tcp["OutSegs"])) / 2


def compare_epoll(server_path, length, server_cpu, client_cpu, folder):
    with (folder / "epoll.log").open("w") as log, subprocess.Popen(
        ["taskset", "-c", str(server_cpu), server_path, "8080", "1"], stdout=log, stderr=subprocess.STDOUT
    ) as server:
        try:
            wait_ready(server, lambda: b":8080 " in subprocess.check_output(["ss", "-ltn"]))
            before = epoll_segments()
            elapsed = round_trip("127.0.0.1", length, client_cpu)
            packets = epoll_segments() - before
            print(f"epoll bytes_per_direction={length} seconds={elapsed:.3f} "
                  f"mib_s={length / elapsed / 2**20:.2f} segments_per_second={packets / elapsed:.0f}")
        finally:
            if server.poll() is None:
                server.terminate()
            server.wait(timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server")
    parser.add_argument("--pmd", default=os.environ.get("DPDK_TAP_PMD"))
    parser.add_argument("--iperf", default=os.environ.get("DPDK_IPERF3", "iperf3"))
    parser.add_argument("--long-bytes", type=int, default=64 * 2**20)
    parser.add_argument("--epoll-server")
    args = parser.parse_args()
    if args.long_bytes <= 0:
        parser.error("--long-bytes must be positive")
    os.unshare(os.CLONE_NEWNET)
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    cpus = sorted(os.sched_getaffinity(0))
    server_cpu, client_cpu = cpus[0], cpus[min(1, len(cpus) - 1)]
    with tempfile.TemporaryDirectory(prefix="galay-dpdk-tap-") as work:
        folder = Path(work)
        with_tap(args, folder, server_cpu, lambda: interop(folder, args.iperf, client_cpu))
        elapsed, stats = with_tap(args, folder, server_cpu, lambda: round_trip("192.0.2.10", args.long_bytes, client_cpu))
        if stats["echo_bytes"] != args.long_bytes or stats["connections"] != 0 or stats["resets"] != 0:
            raise RuntimeError("stream or connection accounting mismatch")
        pps = (stats["rx_packets"] + stats["tx_packets"]) / elapsed
        print(f"dpdk bytes_per_direction={args.long_bytes} seconds={elapsed:.3f} "
              f"mib_s={args.long_bytes / elapsed / 2**20:.2f} frames_per_second={pps:.0f}")
        if args.epoll_server:
            compare_epoll(args.epoll_server, args.long_bytes, server_cpu, client_cpu, folder)


if __name__ == "__main__":
    main()
