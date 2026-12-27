# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
#
# SPDX-License-Identifier: Unlicense OR CC0-1.0

import zlib
from pathlib import Path

import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize

PNG_SIGNATURE = b'\x89PNG\r\n\x1a\n'
PNG_HEADER_LENGTH = 13
PNG_RGBA8 = 6
PNG_FILTER_NONE = 0
PNG_FILTER_SUB = 1
PNG_FILTER_UP = 2
PNG_FILTER_AVERAGE = 3
PNG_FILTER_PAETH = 4
PNG_CHANNELS = 4

PATTERN_FILES = (
    'pattern_rgb16.png',
    'pattern_rgb16_be.png',
    'pattern_rgb24.png',
    'pattern_bgr24.png',
    'pattern_bgra32.png',
)

BLACK = (0x00, 0x00, 0x00)
RED = (0xff, 0x00, 0x00)
GREEN = (0x00, 0xff, 0x00)
BLUE = (0x00, 0x00, 0xff)
YELLOW = (0xff, 0xff, 0x00)
CYAN = (0x00, 0xff, 0xff)
MAGENTA = (0xff, 0x00, 0xff)
WHITE = (0xff, 0xff, 0xff)


def _paeth(left: int, above: int, upper_left: int) -> int:
    estimate = left + above - upper_left
    distances = abs(estimate - left), abs(estimate - above), abs(estimate - upper_left)
    return (left, above, upper_left)[distances.index(min(distances))]


def _read_png_rgba(path: Path) -> tuple[int, int, bytes]:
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


def _expected_pattern_rgba() -> bytes:
    pixels = [[BLACK for _ in range(4)] for _ in range(4)]
    pixels[0][0] = BLUE
    expected_rows = (
        (CYAN, MAGENTA),
        (GREEN, BLUE),
        (MAGENTA, WHITE),
    )
    for y, row in enumerate(expected_rows, start=1):
        for x, color in enumerate(row, start=2):
            pixels[y][x] = color
    return b''.join(bytes((*color, 0xff)) for row in pixels for color in row)


@pytest.fixture(autouse=True)
def output_dir(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    monkeypatch.setenv('ESP_LCD_SIM_TEST_OUTPUT_DIR', str(tmp_path))


@pytest.mark.host_test
@idf_parametrize('target', ['linux'], indirect=['target'])
def test_esp_lcd_sim_host(dut: Dut, tmp_path: Path) -> None:
    dut.run_all_single_board_cases()

    assert {path.name for path in tmp_path.iterdir()} == set(PATTERN_FILES)

    expected_pattern = _expected_pattern_rgba()
    for filename in PATTERN_FILES:
        width, height, pixels = _read_png_rgba(tmp_path / filename)
        assert (width, height) == (4, 4), filename
        assert pixels == expected_pattern, f'{filename} pixel content mismatch'
