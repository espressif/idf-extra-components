# SPDX-FileCopyrightText: 2023-2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Unlicense OR CC0-1.0
import os
import sys
import unittest

import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.host_test
@pytest.mark.parametrize('config', ['erase_check', 'no_erase_check'], indirect=True)
@idf_parametrize('target', ['linux'], indirect=['target'])
def test_spiffs_linux(dut: Dut) -> None:
    dut.expect_unity_test_output(timeout=5)


# spiffsgen.py has no app of its own; its unit tests run here so the CI pipeline picks them up.
@pytest.mark.host_test
@pytest.mark.parametrize('config', ['erase_check'], indirect=True)
@idf_parametrize('target', ['linux'], indirect=['target'])
def test_spiffsgen_host(dut: Dut) -> None:
    test_dir = os.path.join(os.path.dirname(__file__), '..', 'test_spiffsgen')
    sys.path.insert(0, test_dir)
    try:
        import test_spiffsgen
    finally:
        sys.path.remove(test_dir)
    suite = unittest.defaultTestLoader.loadTestsFromModule(test_spiffsgen)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    assert result.wasSuccessful()
