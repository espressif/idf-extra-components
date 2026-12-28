# SPDX-FileCopyrightText: 2022-2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Unlicense OR CC0-1.0

import pytest
from pytest_embedded import Dut


@pytest.mark.generic
@pytest.mark.parametrize(
    'port, flash_port',
    [pytest.param('/dev/ttyUSB0', '/dev/ttyUSB0', id='ttyUSB')],
    indirect=True,
)
@pytest.mark.parametrize('target', ['esp32', 'esp32c3', 'esp32s3', 'esp32s31'], indirect=['target'])
def test_coremark(dut: Dut) -> None:
    dut.expect_exact("Running coremark...")
    dut.expect_exact("Correct operation validated", timeout=60)
