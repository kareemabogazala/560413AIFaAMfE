"""Tests for the simulator's machine interface.

These are the tests CI runs: a known configuration in, an asserted result out.
They call the C++ binary through the Python client and nothing else -- no
model, no network, no secrets.
"""

from __future__ import annotations

import pathlib
import sys

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "python"))

import simulator  # noqa: E402


@pytest.fixture(scope="session", autouse=True)
def built():
    """Build the simulator once before anything runs."""
    return simulator.build()


def config(**overrides):
    """The default configuration, with sections merged over it."""
    cfg = simulator.default_config()
    for section, values in overrides.items():
        cfg.setdefault(section, {}).update(values)
    return cfg


# --- the contract -----------------------------------------------------------


def test_runs_and_reports():
    result = simulator.run(config())
    assert result["ok"] is True
    assert result["traffic"]["lookups"] == 10000
    assert result["traffic"]["failed"] == 0
    assert result["consistency_violations"] == 0


def test_same_config_gives_the_same_numbers():
    """Determinism: criterion 3. Only the timing fields may move."""
    cfg = config(workload={"seed": 7, "keyspace": 50, "lookups": 20000})
    first = simulator.strip_timing(simulator.run(cfg))
    second = simulator.strip_timing(simulator.run(cfg))
    assert first == second


def test_a_different_seed_gives_different_traffic():
    a = simulator.run(config(workload={"seed": 1, "keyspace": 1000, "lookups": 2000}))
    b = simulator.run(config(workload={"seed": 2, "keyspace": 1000, "lookups": 2000}))
    assert a["checksum"] != b["checksum"]


def test_hit_and_miss_counts_are_exactly_predictable():
    """Ten keys over a thousand lookups: ten misses, and the rest hits."""
    result = simulator.run(
        config(
            workload={"keyspace": 10, "lookups": 1000},
            tuning={"cache_capacity": 100},
        )
    )
    traffic = result["traffic"]
    assert traffic["misses"] == 10
    assert traffic["hits"] == 990
    assert traffic["hit_rate"] == pytest.approx(0.99)
    assert result["cache"]["entries"] == 10
    assert result["cache"]["evictions"] == 0


def test_without_a_cache_every_lookup_walks():
    result = simulator.run(
        config(workload={"keyspace": 10, "lookups": 500}, tuning={"cache_capacity": 0})
    )
    assert result["traffic"]["hits"] == 0
    assert result["traffic"]["misses"] == 500
    assert result["cache"]["entries"] == 0


def test_a_small_cache_evicts():
    result = simulator.run(
        config(workload={"keyspace": 100, "lookups": 5000}, tuning={"cache_capacity": 10})
    )
    assert result["cache"]["entries"] == 10
    assert result["cache"]["evictions"] > 0
    assert result["traffic"]["hit_rate"] < 0.5


# --- the knobs an agent would turn -------------------------------------------


def test_bundling_reduces_revalidation_work():
    """The control-plane claim: a bundle costs one sweep, not one per change."""
    one_at_a_time = simulator.run(
        config(
            system={"rules": 200},
            workload={"keyspace": 50, "lookups": 2000},
            tuning={"bundle_size": 1, "policy": "onchange"},
        )
    )
    bundled = simulator.run(
        config(
            system={"rules": 200},
            workload={"keyspace": 50, "lookups": 2000},
            tuning={"bundle_size": 100, "policy": "onchange"},
        )
    )
    assert bundled["revalidation"]["sweeps"] < one_at_a_time["revalidation"]["sweeps"]
    # Both installed the same rules and answered the same traffic.
    assert (
        bundled["control_plane"]["rules_total"]
        == one_at_a_time["control_plane"]["rules_total"]
    )
    assert bundled["traffic"]["lookups"] == one_at_a_time["traffic"]["lookups"]


def test_churn_makes_the_revalidator_repair_entries():
    result = simulator.run(
        config(
            workload={"keyspace": 100, "lookups": 20000},
            tuning={"churn_changes": 50, "churn_bundles": 10, "policy": "onchange"},
        )
    )
    assert result["control_plane"]["churn_changes_applied"] == 50
    assert result["revalidation"]["repaired"] > 0
    # Repaired or not, the cache must never disagree with the pipeline.
    assert result["consistency_violations"] == 0


def test_the_background_policy_coalesces_marks():
    result = simulator.run(
        config(
            system={"rules": 300},
            workload={"keyspace": 50, "lookups": 5000},
            tuning={
                "policy": "background",
                "interval_ms": 1000,
                "bundle_size": 50,
                "churn_changes": 20,
                "churn_bundles": 4,
            },
        )
    )
    reval = result["revalidation"]
    assert reval["marks"] > 0
    assert reval["coalesced"] > 0
    assert result["consistency_violations"] == 0


def test_more_rules_cost_more_per_lookup():
    """Lookup is a scan, so a wider table is a slower miss."""
    narrow = simulator.run(
        config(system={"rules": 50}, workload={"keyspace": 200, "lookups": 200},
               tuning={"cache_capacity": 0})
    )
    wide = simulator.run(
        config(system={"rules": 5000}, workload={"keyspace": 200, "lookups": 200},
               tuning={"cache_capacity": 0})
    )
    assert wide["latency"]["p50_ns"] > narrow["latency"]["p50_ns"]


def test_pipeline_depth_is_reported():
    result = simulator.run(config(system={"rules": 30, "tables": 4}))
    assert result["control_plane"]["tables"] == 4
    assert result["traffic"]["failed"] == 0


# --- budgets and refusals -----------------------------------------------------


def test_memory_budget_violation_is_reported_not_hidden():
    result = simulator.run(
        config(system={"rules": 1000, "memory_budget_bytes": 1000},
               workload={"lookups": 100})
    )
    memory = result["memory"]
    assert memory["budget_bytes"] == 1000
    assert memory["total_bytes"] > 1000
    assert memory["budget_exceeded"] is True


def test_a_budget_that_is_met_is_not_flagged():
    result = simulator.run(
        config(system={"rules": 10, "memory_budget_bytes": 10_000_000},
               workload={"lookups": 100})
    )
    assert result["memory"]["budget_exceeded"] is False


@pytest.mark.parametrize(
    "bad, expected",
    [
        ({"tuning": {"policy": "sometimes"}}, "policy"),
        ({"system": {"tables": 0}}, "tables"),
        ({"system": {"tables": 99}}, "tables"),
        ({"workload": {"keyspace": 0}}, "keyspace"),
        ({"workload": {"lookups": -5}}, "lookups"),
        ({"tuning": {"cache_capacity": "big"}}, "cache_capacity"),
    ],
)
def test_bad_configurations_are_refused_with_a_reason(bad, expected):
    cfg = config(**bad)
    result = simulator.run(cfg, check=False)
    assert result["ok"] is False
    assert expected in result["error"]


def test_check_raises_on_a_refused_configuration():
    with pytest.raises(simulator.SimulatorError):
        simulator.run(config(tuning={"policy": "sometimes"}))


def test_malformed_json_is_refused():
    import subprocess

    proc = subprocess.run(
        [str(simulator.binary_path()), "--run", "-"],
        input="{not json",
        capture_output=True,
        text=True,
    )
    assert proc.returncode == 1
    import json

    result = json.loads(proc.stdout)
    assert result["ok"] is False
    assert "parse" in result["error"]


def test_the_config_is_echoed_back():
    """An agent needs to know what it actually ran, defaults included."""
    result = simulator.run(config(workload={"keyspace": 42}))
    assert result["config"]["workload"]["keyspace"] == 42
    assert result["config"]["tuning"]["policy"] == "onchange"
