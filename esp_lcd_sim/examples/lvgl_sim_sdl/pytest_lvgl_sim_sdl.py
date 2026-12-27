# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Unlicense OR CC0-1.0

"""Smoke-test the LVGL SDL example and verify its captured screenshot content."""

import zlib
from pathlib import Path

import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize

GOLDEN_NAME = 'golden_result.png'
EXPECTED_WIDTH = 240
EXPECTED_HEIGHT = 320
CLICK_X = 120
CLICK_Y = 270

PNG_SIGNATURE = b'\x89PNG\r\n\x1a\n'
PNG_HEADER_LENGTH = 13
PNG_RGBA8 = 6
PNG_FILTER_NONE = 0
PNG_FILTER_SUB = 1
PNG_FILTER_UP = 2
PNG_FILTER_AVERAGE = 3
PNG_FILTER_PAETH = 4
PNG_CHANNELS = 4
SAVED_PNG_PATTERN = r'Saved \d+x\d+ PNG image to \'(?P<path>[^\']+)\''


def _paeth(left: int, above: int, upper_left: int) -> int:
    estimate = left + above - upper_left
    distances = abs(estimate - left), abs(estimate - above), abs(estimate - upper_left)
    return (left, above, upper_left)[distances.index(min(distances))]


def _read_png_rgba(path: Path) -> tuple[int, int, bytes]:
    """Decode the 8-bit non-interlaced RGBA PNGs produced by SDL_SavePNG()."""
    png = path.read_bytes()
    if not png.startswith(PNG_SIGNATURE):
        raise ValueError(f'{path} is not a PNG file')
    chunk_length = int.from_bytes(png[8:12], 'big')
    if png[12:16] != b'IHDR' or chunk_length != PNG_HEADER_LENGTH:
        raise ValueError(f'{path} has an invalid PNG header')
    header = png[16:16 + PNG_HEADER_LENGTH]
    width = int.from_bytes(header[0:4], 'big')
    height = int.from_bytes(header[4:8], 'big')
    if header[8] != 8 or header[9] != PNG_RGBA8 or header[12] != 0:
        raise ValueError(f'{path} must be an 8-bit non-interlaced RGBA PNG')

    idat = bytearray()
    offset = 8
    while offset < len(png):
        length = int.from_bytes(png[offset:offset + 4], 'big')
        chunk_type = png[offset + 4:offset + 8]
        if chunk_type == b'IDAT':
            idat += png[offset + 8:offset + 8 + length]
        elif chunk_type == b'IEND':
            break
        offset += 12 + length

    raw = zlib.decompress(bytes(idat))
    stride = width * PNG_CHANNELS
    if len(raw) != (stride + 1) * height:
        raise ValueError(f'{path} has an unexpected amount of image data')

    pixels = bytearray(stride * height)
    previous = bytearray(stride)
    offset = 0
    for y in range(height):
        filter_type = raw[offset]
        offset += 1
        line = bytearray(raw[offset:offset + stride])
        offset += stride
        for x in range(stride):
            left = line[x - PNG_CHANNELS] if x >= PNG_CHANNELS else 0
            above = previous[x]
            upper_left = previous[x - PNG_CHANNELS] if x >= PNG_CHANNELS else 0
            if filter_type == PNG_FILTER_NONE:
                pass
            elif filter_type == PNG_FILTER_SUB:
                line[x] = (line[x] + left) & 0xFF
            elif filter_type == PNG_FILTER_UP:
                line[x] = (line[x] + above) & 0xFF
            elif filter_type == PNG_FILTER_AVERAGE:
                line[x] = (line[x] + ((left + above) >> 1)) & 0xFF
            elif filter_type == PNG_FILTER_PAETH:
                line[x] = (line[x] + _paeth(left, above, upper_left)) & 0xFF
            else:
                raise ValueError(f'{path} uses unsupported PNG filter {filter_type}')
        pixels[y * stride:(y + 1) * stride] = line
        previous = line

    return width, height, bytes(pixels)


def _first_difference(actual: bytes, expected: bytes, width: int) -> str:
    for offset, (left, right) in enumerate(zip(actual, expected)):
        if left != right:
            pixel = offset // PNG_CHANNELS
            channel = offset % PNG_CHANNELS
            return (f'pixel ({pixel % width}, {pixel // width}), '
                    f'channel {channel}: got {left}, expected {right}')
    return 'the images are equal'


def _screenshot(dut: Dut, path: Path) -> tuple[int, int, bytes]:
    dut.write(f'screenshot {path}')
    saved_path = Path(dut.expect(SAVED_PNG_PATTERN).group('path').decode())
    assert saved_path == path, f'expected {path}, application wrote {saved_path}'
    assert path.is_file(), f'the application did not write {path}'
    return _read_png_rgba(path)


@pytest.fixture(autouse=True)
def headless_video_driver(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv('SDL_VIDEO_DRIVER', 'dummy')


@pytest.mark.host_test
@idf_parametrize('target', ['linux'], indirect=['target'])
def test_lvgl_sim_sdl_example(dut: Dut, tmp_path: Path) -> None:
    dut.expect_exact('SDL sim panel created')
    dut.expect_exact('lvgl_sim>')

    before = _screenshot(dut, tmp_path / 'before.png')
    dut.write(f'touch {CLICK_X} {CLICK_Y} down')
    dut.expect(rf'injected touch \({CLICK_X}, {CLICK_Y}\) pressed')
    dut.write(f'touch {CLICK_X} {CLICK_Y} up')
    dut.expect(rf'injected touch \({CLICK_X}, {CLICK_Y}\) released')
    after = _screenshot(dut, tmp_path / 'after.png')

    dut.write('quit')
    dut.expect_exact('LVGL sim SDL example done.')

    golden = _read_png_rgba(Path(__file__).with_name(GOLDEN_NAME))
    assert before[:2] == golden[:2] == (EXPECTED_WIDTH, EXPECTED_HEIGHT)
    assert before[2] == golden[2], (
        f'initial screenshot does not match {GOLDEN_NAME}: {_first_difference(before[2], golden[2], EXPECTED_WIDTH)}'
    )
    assert after[:2] == before[:2], 'screenshot dimensions changed after touch input'
    assert after[2] != before[2], 'injected touch did not change the captured frame'
