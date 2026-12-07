"""S3: sensor schema acceptance, defaults and metadata from the production schema."""

import pytest

from esphome import config_validation as cv

from .common import setup_c6


def test_sensor_requires_at_least_one_counter(set_core_config):
    from esphome.components.isotp.sensor import CONFIG_SCHEMA

    setup_c6(set_core_config)
    with pytest.raises(
        cv.Invalid,
        match="Must contain at least one of messages_sent, messages_received, transfers_failed, frames_ignored",
    ):
        CONFIG_SCHEMA({"isotp_id": "transport"})


@pytest.mark.parametrize(
    "counter",
    ["messages_sent", "messages_received", "transfers_failed", "frames_ignored"],
)
def test_sensor_counter_defaults_and_metadata(set_core_config, counter):
    from esphome.components.isotp.sensor import CONFIG_SCHEMA

    setup_c6(set_core_config)
    config = CONFIG_SCHEMA(
        {"isotp_id": "transport", counter: {"name": "Synthetic counter"}}
    )
    assert config["update_interval"].total_milliseconds == 60000
    assert config[counter]["accuracy_decimals"] == 0
    assert config[counter]["state_class"] == "total_increasing"
    assert config[counter]["entity_category"] == "diagnostic"
