#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Two-board boot-window test using native Input events and USB DATA endpoints.

Install the button fixture on both boards and configure matching keys and opposite
roles and confirm the fixture first. This exercises native longpress processing, not GPIO electrical input.
"""
import argparse
import json
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tests/app/support'))
from two_boards import both, duplex, observe, port, reboot
from zlrs_smp import request


def status(identity):
    return request(port(identity), 67, timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--leader', required=True)
    parser.add_argument('--follower', required=True)
    parser.add_argument('--out-dir', type=Path, required=True)
    args = parser.parse_args()
    identities = (args.leader, args.follower)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    result = {}
    try:
        both(identities, reboot)
        boot = both(identities, status)
        result['boot'] = boot
        early_at = max(item['uptime_ms'] for item in boot.values()) + 1000
        assert early_at + 1800 < 29000, boot
        both(identities, lambda identity: request(port(identity), 67,
             {'at_ms': early_at, 'hold_ms': 1200}, timeout=5))
        deadline = time.monotonic() + 20
        while True:
            early = both(identities, status)
            if all(item['holds'] == 1 and item['state'] == 4 for item in early.values()):
                break
            assert time.monotonic() < deadline, early
            time.sleep(.15)
        result['early_pairing'] = early
        print('Early native Input longpress: paired and connected', flush=True)
        both(identities, lambda identity: request(port(identity), 67,
             {'at_ms': 29500, 'hold_ms': 1500}, timeout=5))
        while True:
            boundary = both(identities, status)
            if min(item['uptime_ms'] for item in boundary.values()) >= 31500:
                break
            time.sleep(.2)
        assert all(not item['allowed'] and item['holds'] == 1 and item['state'] == 4
                   for item in boundary.values()), boundary
        result['crossing_deadline'] = boundary
        print('Hold crossing 30 seconds ignored; link remains connected', flush=True)
        both(identities, lambda identity: request(port(identity), 67,
             {'at_ms': status(identity)['uptime_ms'] + 300, 'hold_ms': 1800}, timeout=5))
        result['data'] = duplex(identities, 131072, read_timeout=30, write_timeout=20)
        time.sleep(2)
        late = both(identities, status)
        assert all(not item['allowed'] and item['holds'] == 1 and item['state'] == 4
                   for item in late.values()), late
        result['after_deadline'] = late
        result['link'] = both(identities, lambda identity: observe(identity)['status'])
        assert all(item['flags'] & 7 == 7 for item in result['link'].values())
        result['passed'] = True
        print('Late hold ignored; bidirectional DATA verified', flush=True)
    finally:
        (args.out_dir / 'button-result.json').write_text(json.dumps(result, indent=2,
             default=lambda value: value.hex() if isinstance(value, bytes) else str(value)) + '\n')


if __name__ == '__main__':
    main()
