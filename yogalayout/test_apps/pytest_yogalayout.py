# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Unlicense OR CC0-1.0

import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@pytest.mark.parametrize(
    'port, flash_port',
    [pytest.param('/dev/ttyUSB0', '/dev/ttyUSB0', id='ttyUSB')],
    indirect=True,
)
@pytest.mark.parametrize('config', ['noexceptions', 'exceptions'], indirect=True)
@idf_parametrize('target', ['esp32', 'esp32s3', 'esp32s31'], indirect=['target'])
def test_yogalayout_on_chip(dut: Dut) -> None:
    dut.run_all_single_board_cases()
