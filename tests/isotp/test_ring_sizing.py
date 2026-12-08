"""V5: the can_gateway port's observation ring must hold a whole granted block.

This rule lives in FINAL_VALIDATE_SCHEMA rather than CONFIG_SCHEMA because it needs the
can_gateway port's config, not just the isotp block. It is worth testing carefully: the failure
it prevents is silently dropped consecutive frames, which surfaces much later as an intermittent
N_Cr timeout with nothing obvious pointing back at the ring.
"""

from __future__ import annotations

import pytest

import esphome.config_validation as cv
import esphome.final_validate as fv


def _full_config(observe_queue_depth: int) -> dict:
    """A minimal stand-in for the resolved full config, with one can_gateway port."""
    return {
        "can_gateway": {
            "id": "diag",
            "ports": [
                {
                    "id": "diag_bus",
                    "rx_pin": "GPIO3",
                    "tx_pin": "GPIO2",
                    "bit_rate": 500000,
                    "observe_queue_depth": observe_queue_depth,
                }
            ],
        }
    }


def _run_final_validate(isotp_config: dict, observe_queue_depth: int):
    """Invoke the component's final validation with a populated full-config context."""
    from esphome.components.isotp import _final_validate

    token = fv.full_config.set(_full_config(observe_queue_depth))
    try:
        return _final_validate(isotp_config)
    finally:
        fv.full_config.reset(token)


def _isotp_config(block_size: int) -> dict:
    return {"port_id": "diag_bus", "block_size": block_size}


# block_size + BLOCK_SIZE_RING_MARGIN (4) is the requirement, so block_size 8 needs depth 12.
@pytest.mark.parametrize(
    ("block_size", "depth"),
    [
        (8, 12),  # exactly the requirement
        (8, 32),  # the can_gateway default, comfortably above
        (1, 5),  # smallest legal block
        (28, 32),  # largest block the default ring can carry
    ],
)
def test_ring_depth_sufficient_accepted(block_size: int, depth: int) -> None:
    config = _isotp_config(block_size)
    assert _run_final_validate(config, depth) is config


@pytest.mark.parametrize(
    ("block_size", "depth"),
    [
        (8, 11),  # one short of the requirement
        (16, 12),
        (29, 32),  # one past what the default ring can carry
        (255, 32),  # a large block against a default port
    ],
)
def test_ring_depth_insufficient_rejected(block_size: int, depth: int) -> None:
    with pytest.raises(cv.Invalid, match="observe_queue_depth"):
        _run_final_validate(_isotp_config(block_size), depth)


def test_rejection_names_both_numbers() -> None:
    """The message has to be actionable: it should say what the ring is and what it needs."""
    with pytest.raises(cv.Invalid) as excinfo:
        _run_final_validate(_isotp_config(16), 12)
    message = str(excinfo.value)
    assert "16" in message  # the block size the user asked for
    assert "20" in message  # what the ring must therefore be
    assert "12" in message  # what it currently is


def test_missing_gateway_config_is_not_an_error() -> None:
    """An unexpected config shape is can_gateway's to report, not ours to crash on."""
    from esphome.components.isotp import _final_validate

    token = fv.full_config.set({})
    try:
        config = _isotp_config(8)
        assert _final_validate(config) is config
    finally:
        fv.full_config.reset(token)


def test_unknown_port_id_is_not_an_error() -> None:
    """port_id already resolved at schema time, so a miss here means a shape we do not model."""
    config = {"port_id": "some_other_bus", "block_size": 8}
    assert _run_final_validate(config, 32) is config


def _run_shared_port(instances: list[dict], observe_queue_depth: int, config: dict):
    """Final-validate `config` with every entry of `instances` in the full config's isotp list."""
    from esphome.components.isotp import _final_validate

    full = _full_config(observe_queue_depth)
    full["isotp"] = instances
    token = fv.full_config.set(full)
    try:
        return _final_validate(config)
    finally:
        fv.full_config.reset(token)


def _named(name: str, block_size: int, port_id: str = "diag_bus") -> dict:
    return {"id": name, "port_id": port_id, "block_size": block_size}


def test_v5_blocks_sum_over_instances_on_one_port() -> None:
    """#183 D9: two instances that each fit alone overflow the ring together."""
    first, second = _named("ecu_a", 8), _named("ecu_b", 8)
    for config in (first, second):
        with pytest.raises(cv.Invalid) as excinfo:
            _run_shared_port([first, second], 12, config)
        message = str(excinfo.value)
        assert "ecu_a 8" in message and "ecu_b 8" in message  # names every instance
        assert "at least 20 (it is 12)" in message
        assert excinfo.value.path == ["block_size"]


def test_v5_summed_blocks_at_the_boundary_accepted() -> None:
    first, second = _named("ecu_a", 8), _named("ecu_b", 8)
    for config in (first, second):
        assert _run_shared_port([first, second], 20, config) is config


def test_v5_instances_on_another_port_do_not_count() -> None:
    mine, other = _named("ecu_a", 8), _named("ecu_b", 64, port_id="other_bus")
    assert _run_shared_port([mine, other], 12, mine) is mine


def test_v5_four_instances_need_the_sum_plus_margin() -> None:
    """The compile fixture's shape: blocks 8, 16, 8 and 8 on one port need 44."""
    instances = [_named("e", 8), _named("b", 16), _named("f", 8), _named("x", 8)]
    with pytest.raises(cv.Invalid, match=r"\(e 8 \+ b 16 \+ f 8 \+ x 8\).*at least 44"):
        _run_shared_port(instances, 32, instances[1])
    assert _run_shared_port(instances, 44, instances[1]) is instances[1]


def test_v5_a_copy_of_the_instance_is_not_counted_twice() -> None:
    """Instances are matched by id, so an equal copy of this config is the same instance."""
    first, second = _named("ecu_a", 8), _named("ecu_b", 8)
    copy = dict(first)
    assert _run_shared_port([first, second], 20, copy) is copy


def test_v5_over_the_ring_ceiling_says_to_lower_or_split() -> None:
    """Five blocks of 32 need 164, past can_gateway's 128: raising the depth cannot help."""
    instances = [_named(f"e{i}", 32) for i in range(5)]
    with pytest.raises(cv.Invalid) as excinfo:
        _run_shared_port(instances, 128, instances[0])
    message = str(excinfo.value)
    assert "at least 164 (it is 128)" in message
    assert "cannot exceed 128" in message
    assert "split the instances across ports" in message
    assert "Raise 'observe_queue_depth'" not in message


def test_v5_within_the_ceiling_says_to_raise_the_depth() -> None:
    instances = [_named("ecu_a", 8), _named("ecu_b", 8)]
    with pytest.raises(
        cv.Invalid, match="Raise 'observe_queue_depth' on the port"
    ) as excinfo:
        _run_shared_port(instances, 12, instances[0])
    assert "cannot exceed" not in str(excinfo.value)


def test_v5_ceiling_matches_can_gateway() -> None:
    from esphome.components.can_gateway import PORT_SCHEMA
    from esphome.components.isotp import OBSERVE_QUEUE_DEPTH_MAX

    schema = PORT_SCHEMA.validators[0].schema
    depth = next(v for k, v in schema.items() if str(k) == "observe_queue_depth")
    assert depth.validators[-1].max == OBSERVE_QUEUE_DEPTH_MAX
