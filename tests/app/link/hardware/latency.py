#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Paired boards, default firmware. Run with --leader-port COM4 --follower-port COM8 --clock-port COM3.

Report host RTT at idle and reverse one-way latency while transferring a verified
stream. Both include USB and host scheduling. Only bulk goodput uses board uptime.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import math
from pathlib import Path
import random
import statistics
import sys
import time

import serial
from test_data import DEFAULT_BAUD, positive_int, resolve_port

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tools"))
from zlrs_mgmt import CMD_STATUS, ManagementClient


def probe(source, sink, sequence, echo=False):
    packet = sequence.to_bytes(4, "little") * 4
    start = time.monotonic_ns()
    for _ in range(2 if echo else 1):
        if source.write(packet) != len(packet) or sink.read(len(packet)) != packet:
            raise IOError(f"probe {sequence} lost or corrupted")
        source, sink = sink, source
    return (time.monotonic_ns() - start) / 1e6


def summary(samples):
    if not samples:
        raise ValueError("no complete probes during transfer")
    return {"n": len(samples), "median_ms": statistics.median(samples),
            "p95_ms": sorted(samples)[math.ceil(0.95 * len(samples)) - 1],
            "max_ms": max(samples)}


def measure(sender, receiver, payload, client):
    rtt = []
    for i in range(100):
        rtt.append(probe(sender, receiver, i, echo=True))
        time.sleep(0.004 + (i % 13) * 0.001)

    reverse = []
    with ThreadPoolExecutor(2) as pool:
        start_ms = client.request(CMD_STATUS)["uptime_ms"]
        data = pool.submit(receiver.read, len(payload))
        write = pool.submit(sender.write, payload)
        while not data.done():
            # Keep the offered probe rate at 50 Hz across firmware versions.
            deadline = time.monotonic() + 0.020
            elapsed = probe(receiver, sender, len(reverse))
            if data.done():
                break
            reverse.append(elapsed)
            time.sleep(max(0, deadline - time.monotonic()))
        duration = client.request(CMD_STATUS)["uptime_ms"] - start_ms
        if duration <= 0 or write.result() != len(payload) or data.result() != payload:
            raise IOError("clock reset, incomplete transfer or payload mismatch")
    time.sleep(0.25)
    if sender.in_waiting or receiver.in_waiting:
        raise IOError("unexpected bytes after transfer")
    return {"idle_rtt": summary(rtt), "reverse_under_load": summary(reverse),
            "bulk_bytes": len(payload), "device_ms": duration,
            "bulk_Bps": len(payload) * 1000 / duration}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--leader-port", required=True, type=resolve_port)
    parser.add_argument("--follower-port", required=True, type=resolve_port)
    parser.add_argument("--clock-port", required=True, help="either management port (if02)")
    parser.add_argument("--rounds", type=positive_int, default=1)
    args = parser.parse_args()
    if len({args.leader_port, args.follower_port, args.clock_port}) != 3:
        parser.error("use three distinct serial ports")

    with serial.Serial(args.leader_port, DEFAULT_BAUD, timeout=15, write_timeout=15) as leader, \
            serial.Serial(args.follower_port, DEFAULT_BAUD, timeout=15, write_timeout=15) as follower, \
            ManagementClient(args.clock_port, timeout=4) as client:
        time.sleep(0.35)
        if leader.in_waiting or follower.in_waiting:
            raise IOError("data ports must be idle")
        rng = random.Random(341)
        for i in range(args.rounds):
            for name, tx, rx in (("leader", leader, follower), ("follower", follower, leader)):
                result = measure(tx, rx, rng.randbytes(128 * 1024), client)
                print(json.dumps({"round": i + 1, "bulk_sender": name, **result}), flush=True)


if __name__ == "__main__":
    main()
