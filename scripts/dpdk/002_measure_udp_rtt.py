#!/usr/bin/env python3
"""Measure open-loop UDP echo RTT with 56-byte, sequence-numbered datagrams."""

import argparse
from array import array
from collections import OrderedDict
import ipaddress
import json
import select
import socket
import struct
import time

NS_PER_SECOND = 1_000_000_000
SEQUENCE = struct.Struct("!Q")
PAYLOAD_TAIL = bytes(range(48))
PAYLOAD_SIZE = SEQUENCE.size + len(PAYLOAD_TAIL)
RECEIVE_BATCH = 64


def positive_int(text):
    value = int(text)
    if value <= 0:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return value


def percentiles_us(samples):
    ordered = sorted(samples)
    if not ordered:
        return {"p50": None, "p99": None, "p99_9": None, "max": None}
    ranks = {"p50": 500, "p99": 990, "p99_9": 999}
    values = {
        name: ordered[(len(ordered) * rank + 999) // 1000 - 1] / 1000
        for name, rank in ranks.items()
    }
    values["max"] = ordered[-1] / 1000
    return values


def measure(client, options):
    pending = OrderedDict()
    rtts = array("Q")
    send_lags = array("Q")
    admitted = missed_schedule = window_drops = send_errors = receive_errors = 0
    invalid_replies = unmatched_replies = peak_outstanding = 0
    last_send_errno = last_receive_errno = None
    sequence = 0
    drain_ns = options.drain_ms * 1_000_000
    burst_period = options.burst * NS_PER_SECOND
    now_ns = time.monotonic_ns
    start = now_ns()
    send_deadline = start + (options.count * NS_PER_SECOND + options.rate - 1) // options.rate
    send_end = send_deadline

    while sequence < options.count or pending:
        now = now_ns()
        while pending and next(iter(pending.values())) + drain_ns <= now:
            pending.popitem(last=False)

        if sequence < options.count and now >= send_deadline:
            missed_schedule += options.count - sequence
            sequence = options.count
            send_end = now
        elif sequence < options.count:
            due = ((now - start) * options.rate // burst_period) * options.burst
            if due >= sequence:
                # Keep the offered burst shape even when the scheduler wakes late.
                missed_schedule += due - sequence
                sequence = min(due + options.burst, options.count)
                scheduled = start + (due * NS_PER_SECOND + options.rate - 1) // options.rate
                for packet_id in range(due, sequence):
                    if len(pending) >= options.max_outstanding:
                        window_drops += sequence - packet_id
                        break
                    payload = SEQUENCE.pack(packet_id) + PAYLOAD_TAIL
                    sent_at = now_ns()
                    send_lags.append(sent_at - scheduled)
                    try:
                        written = client.send(payload)
                    except OSError as error:
                        send_errors += 1
                        last_send_errno = error.errno
                        continue
                    if written != PAYLOAD_SIZE:
                        send_errors += 1
                        continue
                    pending[packet_id] = sent_at
                    admitted += 1
                    peak_outstanding = max(peak_outstanding, len(pending))
                if sequence == options.count:
                    send_end = max(send_deadline, now_ns())

        for _ in range(RECEIVE_BATCH):
            try:
                payload = client.recv(PAYLOAD_SIZE + 1)
            except BlockingIOError:
                break
            except OSError as error:
                receive_errors += 1
                last_receive_errno = error.errno
                break
            received_at = now_ns()
            if len(payload) != PAYLOAD_SIZE or payload[SEQUENCE.size:] != PAYLOAD_TAIL:
                invalid_replies += 1
                continue
            (packet_id,) = SEQUENCE.unpack_from(payload)
            sent_at = pending.pop(packet_id, None)
            if sent_at is None or received_at - sent_at >= drain_ns:
                unmatched_replies += 1
                continue
            rtts.append(received_at - sent_at)

        next_event = send_deadline
        if sequence < options.count:
            next_event = start + (sequence * NS_PER_SECOND + options.rate - 1) // options.rate
        if pending:
            expiry = next(iter(pending.values())) + drain_ns
            next_event = min(next_event, expiry) if sequence < options.count else expiry
        elif sequence == options.count:
            break
        wait_ns = next_event - now_ns()
        if wait_ns > 0:
            select.select([client], [], [], wait_ns / NS_PER_SECOND)

    send_seconds = (send_end - start) / NS_PER_SECOND
    offered = len(send_lags)
    timeout_loss = admitted - len(rtts)
    return {
        "configured_pps": options.rate,
        "offered_pps": round(offered / send_seconds, 3),
        "admitted_pps": round(admitted / send_seconds, 3),
        "send_window_s": send_seconds,
        "burst": options.burst,
        "payload_bytes": PAYLOAD_SIZE,
        "drain_ms": options.drain_ms,
        "scheduled": options.count,
        "missed_schedule": missed_schedule,
        "window_drops": window_drops,
        "offered": offered,
        "admitted": admitted,
        "send_errors": send_errors,
        "last_send_errno": last_send_errno,
        "receive_errors": receive_errors,
        "last_receive_errno": last_receive_errno,
        "invalid_replies": invalid_replies,
        "unmatched_replies": unmatched_replies,
        "samples": len(rtts),
        "timeout_loss": timeout_loss,
        "timeout_loss_pct": round(100 * timeout_loss / admitted, 6) if admitted else None,
        "rtt_us": percentiles_us(rtts),
        "send_lag_us": percentiles_us(send_lags),
        "peak_outstanding": peak_outstanding,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=ipaddress.IPv4Address)
    parser.add_argument("port", type=positive_int)
    parser.add_argument("--count", type=positive_int, default=10_000, help="scheduled datagrams (default 10000)")
    parser.add_argument("--rate", type=positive_int, default=1000, help="scheduled datagrams per second (default 1000)")
    parser.add_argument("--burst", type=positive_int, default=1, help="datagrams per scheduled burst (default 1)")
    parser.add_argument("--max-outstanding", type=positive_int, default=65536,
                        help="maximum datagrams awaiting echoes (default 65536)")
    parser.add_argument("--drain-ms", type=positive_int, default=1000,
                        help="echo timeout per admitted datagram in milliseconds (default 1000)")
    options = parser.parse_args()
    if options.port > 65535 or options.count > 1 << 64 or options.rate > NS_PER_SECOND:
        parser.error("port, count or rate is out of range")

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
        try:
            client.connect((str(options.destination), options.port))
            client.setblocking(False)
            result = measure(client, options)
        except OSError as error:
            parser.exit(1, f"UDP measurement failed: {error}\n")
    print(json.dumps(result))


if __name__ == "__main__":
    main()
