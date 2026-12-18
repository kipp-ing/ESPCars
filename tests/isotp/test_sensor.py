"""S3: sensor schema acceptance, defaults and metadata from the production schema."""

import pytest

from esphome import config_validation as cv

from .common import setup_c6


def test_sensor_requires_at_least_one_counter(set_core_config):
    from esphome.components.isotp.sensor import CONFIG_SCHEMA

    setup_c6(set_core_config)
    with pytest.raises(
        cv.Invalid,
        match="Must contain at least one of messages_sent, messages_received, transfers_failed, sends_refused, deliveries_inline, errors_inline, frames_ignored",
    ):
        CONFIG_SCHEMA({"isotp_id": "transport"})


@pytest.mark.parametrize(
    "counter",
    [
        "messages_sent",
        "messages_received",
        "transfers_failed",
        "sends_refused",
        "frames_ignored",
    ],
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


def test_sensor_codegen_attaches_only_configured_counters(set_core_config):
    import esphome.codegen as cg
    from esphome.components.isotp.sensor import CONFIG_SCHEMA, to_code
    from esphome.core import CORE

    setup_c6(set_core_config)
    config = CONFIG_SCHEMA(
        {
            "id": "diagnostics",
            "isotp_id": "transport",
            "messages_sent": {"id": "sent", "name": "Sent"},
            "sends_refused": {"id": "refused", "name": "Refused"},
            "frames_ignored": {"id": "ignored", "name": "Ignored"},
        }
    )
    CORE.register_variable(config["isotp_id"], cg.MockObj("transport", "->"))
    CORE.component_ids.add("diagnostics")
    CORE.add_job(to_code, config)
    CORE.flush_tasks()
    generated = "\n".join(str(statement) for statement in CORE.main_statements)
    assert "diagnostics->set_parent(transport);" in generated
    assert "diagnostics->set_messages_sent_sensor(sent);" in generated
    assert "diagnostics->set_frames_ignored_sensor(ignored);" in generated
    assert "diagnostics->set_sends_refused_sensor(refused);" in generated
    assert "set_messages_received_sensor" not in generated
    assert "set_transfers_failed_sensor" not in generated
