# SPDX-FileCopyrightText: 2022 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: CC0-1.0
import pytest
from pytest_embedded_idf.dut import IdfDut


@pytest.mark.esp32c6
@pytest.mark.generic
def test_water_level_boot(dut: IdfDut) -> None:
    """Check that the board reports its initial measurement before commissioning."""
    dut.expect(rb'Water level: (low|normal|high|fault), alarm contact mode [1-4]', timeout=20)
