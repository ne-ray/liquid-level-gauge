"""Render the actual Home Assistant template with PyYAML and Jinja2."""

from itertools import product
from pathlib import Path

import yaml
from jinja2 import Environment, StrictUndefined


def test_tank_template():
    path = Path(__file__).resolve().parents[1] / "home-assistant" / "tank.yaml"
    [block] = yaml.safe_load(path.read_text(encoding="utf-8"))
    [sensor] = block["sensor"]
    config = block["variables"]
    assert (config["low_when"], config["high_when"]) == ("on", "off")
    env = Environment(undefined=StrictUndefined)
    availability = env.from_string(sensor["availability"])
    state = env.from_string(sensor["state"])

    def render(lower, upper, **overrides):
        readings = {config["lower_contact"]: lower, config["upper_contact"]: upper}
        context = {
            **config,
            **overrides,
            "states": readings.get,
            "is_state": lambda name, value: readings[name] == value,
        }
        if availability.render(context).strip() != "True":
            return "unavailable"
        return state.render(context).strip()

    # Columns: open/open, open/closed, closed/open, closed/closed.
    modes = {
        ("on", "off"): ["high", "normal", "fault", "low"],
        ("off", "on"): ["low", "fault", "normal", "high"],
        ("on", "on"): ["normal", "high", "low", "fault"],
        ("off", "off"): ["fault", "low", "high", "normal"],
    }
    for (low, high), expected in modes.items():
        actual = [
            render(a, b, low_when=low, high_when=high)
            for a, b in product(("off", "on"), repeat=2)
        ]
        assert actual == expected, (low, high, actual)

    for missing in ("unknown", "unavailable"):
        for other in ("off", "on", "unknown", "unavailable"):
            assert render(missing, other) == render(other, missing) == "unavailable"
    assert render("off", "on", low_when=True) == "unavailable"
    assert render("off", "on", high_when=False) == "unavailable"


if __name__ == "__main__":
    test_tank_template()
    print("Home Assistant template tests passed")
