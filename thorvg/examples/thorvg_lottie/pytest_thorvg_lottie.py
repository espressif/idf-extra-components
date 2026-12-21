# SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Unlicense OR CC0-1.0
import pytest
from pytest_embedded import Dut


@pytest.mark.generic
@pytest.mark.parametrize('target', ['esp32s3'], indirect=['target'])
def test_thorvg_lottie(dut: Dut) -> None:
    # LittleFS mounted and the animation partition is readable.
    dut.expect('Partition size', timeout=60)

    # The statistics line is printed only after frames have been rendered,
    # converted and submitted to the LCD (the render thread waits for the
    # LCD DMA completion semaphore), so it proves the whole pipeline runs:
    # ThorVG init -> Lottie load -> render -> color convert -> LCD transfer.
    # The LCD DMA completion comes from the SPI driver, so this also works
    # on CI runners without a physical panel attached.
    # Expect several consecutive reports to catch crashes or stalls that
    # only happen after the first frames.
    for i in range(3):
        res = dut.expect(r'playback: (\d+) fps, avg frame pipeline ([\d.]+) ms',
                         timeout=30 if i == 0 else 10)
        fps = int(res.group(1))
        pipeline_ms = float(res.group(2))
        assert fps > 0, 'no frames rendered within the last second'
        assert pipeline_ms > 0, 'per-frame pipeline time should be positive'
