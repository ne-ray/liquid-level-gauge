# SPDX-FileCopyrightText: 2022 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: CC0-1.0
import pytest
from pytest_embedded_idf.dut import IdfDut


@pytest.mark.esp32c6
@pytest.mark.generic
def test_water_level_boot(dut: IdfDut) -> None:
    """Each float must have a stable initial reading on the test fixture."""
    for endpoint in (b"10", b"11"):
        dut.expect(rb"Contact EP" + endpoint + rb": (closed|open)", timeout=20)
