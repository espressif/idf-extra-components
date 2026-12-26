# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Unlicense OR CC0-1.0
"""Network test of the multi-partition example. It needs a board on a network, so it runs by hand.

The test makes releases with esp-suit (../../tools) from the example's own app binary, serves them
from this machine over HTTP, and types each manifest URL on the device console:

  1. app, f1 and cfg: the app is already installed, so only f1 and cfg are fetched, f1 is written
     in place, cfg is copied into place, and the data release is live;
  2. the same release again: up to date, nothing is fetched;
  3. f1 alone with a higher sequence number: live at once;
  4. the first release again: its sequence number is now below the floor and it is refused.

Run it:
  SUIT_OTA_TEST=1 SUIT_OTA_TEST_WIFI="<ssid> <password>" pytest --target esp32c5   (Wi-Fi)
  SUIT_OTA_TEST=1 pytest --target esp32p4                                          (Ethernet)
"""
import contextlib
import functools
import http.server
import json
import os
import shutil
import socket
import subprocess
import sys
import threading

import pytest
from pytest_embedded import Dut

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, '..', '..', 'tools', 'esp_suit.py')
KEY = os.path.join(HERE, 'main', 'keys', 'manifest_key.pem')
RELEASE = os.path.join(HERE, 'release')


def esp_suit(*args: str) -> None:
    subprocess.check_call([sys.executable, TOOL, *args])


def make_release(work: str, target: str, name: str, seq: int, components: list) -> None:
    """components: (target name, payload file, skip_if_installed). Writes <name>.suit next to the payloads."""
    spec = {'sequence_number': seq, 'vendor': 'espressif.com', 'class': 'suit-ota-example',
            'components': [], 'signing': {'keys': [KEY]}}
    for pair, path, skip in components:
        shutil.copyfile(path, os.path.join(work, f'{pair}.bin'))
        spec['components'].append({'id': [target, pair], 'file': f'{pair}.bin',
                                   'uri': f'{pair}.bin', 'skip_if_installed': skip})
    spec_path = os.path.join(work, f'{name}.json')
    with open(spec_path, 'w') as f:
        json.dump(spec, f, indent=2)
    esp_suit('create', spec_path)
    esp_suit('verify', os.path.join(work, f'{name}.suit'), '--key', KEY,
             '--vendor', 'espressif.com', '--class', 'suit-ota-example')


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args) -> None:
        pass


@contextlib.contextmanager
def serve(directory: str):
    server = http.server.ThreadingHTTPServer(('0.0.0.0', 0), functools.partial(QuietHandler, directory=directory))
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield server.server_address[1]
    finally:
        server.shutdown()


def host_ip_towards(ip: str) -> str:
    """The address of this machine on the interface that reaches ip."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect((ip, 80))
        return s.getsockname()[0]


@pytest.mark.skipif(not os.environ.get('SUIT_OTA_TEST'),
                    reason='needs a board on a network, which this CI does not have: set SUIT_OTA_TEST=1')
@pytest.mark.skipif(not os.path.exists(TOOL), reason='needs the esp-suit tool in esp_suit_ota/tools')
@pytest.mark.generic
@pytest.mark.parametrize('target', ['esp32c5', 'esp32p4'], indirect=['target'])
@pytest.mark.parametrize('config', ['default'], indirect=['config'])
def test_suit_ota_example(dut: Dut, tmp_path) -> None:
    work = str(tmp_path)
    chip = dut.target
    app = os.path.join(dut.app.binary_path, 'suit_ota_example.bin')
    make_release(work, chip, 'release', 2001, [('app', app, True),
                                               ('f1', os.path.join(RELEASE, 'f1_v2.bin'), True),
                                               ('cfg', os.path.join(RELEASE, 'cfg_v1.bin'), True)])
    make_release(work, chip, 'partial_release', 2003, [('f1', os.path.join(RELEASE, 'f1_v1.bin'), False)])

    # a first boot: no installed release, blank data partitions
    for part in ('nvs', 'f1_live', 'cfg', 'cfg_stage'):
        dut.serial.erase_partition(part)
    dut.serial.hard_reset()

    if chip != 'esp32p4':
        wifi = os.environ.get('SUIT_OTA_TEST_WIFI')
        if not wifi:
            pytest.skip('set SUIT_OTA_TEST_WIFI="<ssid> <password>" for a Wi-Fi target')
        dut.expect('Please input ssid password', timeout=30)
        dut.write(wifi)
    ip = dut.expect(r'IPv4 address: (\d+\.\d+\.\d+\.\d+)[^\d]', timeout=60).group(1).decode()
    host = host_ip_towards(ip)

    with serve(work) as port:
        url = f'http://{host}:{port}'
        dut.expect('Enter the manifest URL', timeout=30)
        dut.write(f'{url}/release.suit')
        dut.expect(f'{chip}/app already installed', timeout=60)
        dut.expect(f'{chip}/f1 staged and verified', timeout=120)
        dut.expect(f'{chip}/cfg staged and verified', timeout=60)
        dut.expect('copying cfg_stage to cfg', timeout=30)
        dut.expect('release 2001 activated', timeout=30)
        dut.expect('RESULT: data release is live', timeout=30)

        dut.expect('Enter the manifest URL', timeout=30)
        dut.write(f'{url}/release.suit')
        dut.expect('RESULT: up to date', timeout=60)

        dut.expect('Enter the manifest URL', timeout=30)
        dut.write(f'{url}/partial_release.suit')
        dut.expect(f'{chip}/f1 staged and verified', timeout=120)
        dut.expect('release 2003 activated', timeout=30)
        dut.expect('RESULT: data release is live', timeout=30)

        dut.expect('Enter the manifest URL', timeout=30)
        dut.write(f'{url}/release.suit')
        dut.expect('RESULT: failed: ESP_ERR_SUIT_OTA_SEQUENCE', timeout=60)
