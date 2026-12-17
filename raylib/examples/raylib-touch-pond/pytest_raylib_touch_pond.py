# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: CC0-1.0

import pexpect
import pytest
from pytest_embedded import Dut

FAILURE_PATTERNS = '|'.join(
    (
        r'Guru Meditation',
        r'Task watchdog got triggered',
        r'abort\(\) was called',
        r'no internal RAM',
        r'could not start the present task',
        r'renderer has no color buffer',
    )
)


@pytest.mark.generic
@pytest.mark.parametrize(
    'port, flash_port',
    [pytest.param('/dev/ttyUSB0', '/dev/ttyUSB0', id='ttyUSB')],
    indirect=True,
)
@pytest.mark.parametrize('target', ['esp32s3', 'esp32s31'], indirect=['target'])
def test_raylib_touch_pond(dut: Dut) -> None:
    dut.expect('display 320x240, software renderer, 16 bpp framebuffer', timeout=60)
    dut.expect('Software renderer initialized successfully', timeout=30)
    # Prove the render/present pipeline actually advances frames (a deadlocked
    # flush_ready semaphore lets IDLE run and would not trip the task WDT).
    dut.expect(r'rendered 60 frames \(\d+ fps\)', timeout=20)

    # Crash and platform-error patterns; matching any of them is a failure,
    # so the timeout that ends this block is the pass condition. The touch
    # controller may be absent on a display-only runner (the example degrades
    # gracefully), proving PollInputEvents() with an empty snapshot stays stable.
    with pytest.raises(pexpect.TIMEOUT):
        dut.expect(FAILURE_PATTERNS, timeout=30)
