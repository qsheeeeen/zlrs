# SPDX-License-Identifier: Apache-2.0
"""USB operations shared by the two-board power and button tests."""

from concurrent.futures import ThreadPoolExecutor
import hashlib
from pathlib import Path
import random
import time

import zlrs_mgmt as mgmt
from zlrs_update import wait_for_by_id
from smpclient.requests.os_management import ResetWrite


def port(identity, interface='02'):
    return f'/dev/serial/by-id/usb-zlrs_ZLRS_{identity}-if{interface}'


def both(identities, function):
    with ThreadPoolExecutor(2) as pool:
        return dict(zip(identities, pool.map(function, identities)))


def observe(identity):
    with mgmt.ManagementClient(port(identity), timeout=5) as client:
        return client.request(mgmt.CMD_STATUS)


def reboot(identity):
    with mgmt.ManagementClient(port(identity), timeout=5) as client:
        client._request(ResetWrite(boot_mode=0))
    deadline = time.monotonic() + 10
    while Path(port(identity)).exists() and time.monotonic() < deadline:
        time.sleep(.05)
    assert not Path(port(identity)).exists(), 'USB never detached'
    assert wait_for_by_id('ZLRS', 60, exclude='MCUBOOT', serial=identity, exact_serial=True)


def duplex(identities, size, paced=False, *, read_timeout=180, write_timeout=180):
    import serial
    payloads = [random.Random(seed).randbytes(size) for seed in (317, 641)]
    started = time.monotonic()

    def receive(device):
        data = bytearray()
        deadline = time.monotonic() + read_timeout
        while len(data) < size and time.monotonic() < deadline:
            data.extend(device.read(size - len(data)))
        return bytes(data)

    def transmit(device, data):
        if not paced:
            return device.write(data)
        count = 0
        for offset in range(0, len(data), 128):
            count += device.write(data[offset:offset + 128])
            time.sleep(.1)
        return count

    with serial.Serial(port(identities[0], '00'), 115200, timeout=.1, write_timeout=write_timeout) as first, \
         serial.Serial(port(identities[1], '00'), 115200, timeout=.1, write_timeout=write_timeout) as second:
        first.reset_input_buffer()
        second.reset_input_buffer()
        with ThreadPoolExecutor(4) as pool:
            rx_first = pool.submit(receive, first)
            rx_second = pool.submit(receive, second)
            tx_first = pool.submit(transmit, first, payloads[0])
            tx_second = pool.submit(transmit, second, payloads[1])
            assert tx_first.result() == size and tx_second.result() == size
            assert rx_first.result() == payloads[1], 'Follower -> Leader DATA differs'
            assert rx_second.result() == payloads[0], 'Leader -> Follower DATA differs'
    return {'bytes_each_direction': size, 'seconds': time.monotonic() - started,
            'sha256': [hashlib.sha256(data).hexdigest() for data in payloads]}
