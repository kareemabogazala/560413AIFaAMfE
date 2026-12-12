"""Python client for the flow-table simulator.

The simulator is a C++ binary. This module is the only thing that knows that:
it takes a configuration as a dict, hands it to the binary as JSON on stdin,
and gives back the result as a dict. Anything above this line -- a test, an
MCP server, an agent -- works in Python and never sees a subprocess.

    import simulator
    result = simulator.run({"workload": {"keyspace": 100, "lookups": 10000}})
    print(result["traffic"]["hit_rate"])

The simulator is deterministic: the same configuration gives the same counts
every time. Only the timing fields vary, and `strip_timing` removes them when
two runs are to be compared exactly.
"""

from __future__ import annotations

import copy
import json
import os
import pathlib
import subprocess
from typing import Any, Dict, Optional

__all__ = [
    "SimulatorError",
    "binary_path",
    "build",
    "default_config",
    "run",
    "strip_timing",
    "TIMING_FIELDS",
]

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_BINARY = REPO_ROOT / "build" / "table_demo"

# Fields that measure how fast this machine was, rather than what the simulator
# did. Everything else is reproducible.
TIMING_FIELDS = (
    ("wall_ms",),
    ("control_plane", "install_ms"),
    ("traffic", "throughput_per_second"),
    ("traffic", "ns_per_lookup"),
    ("latency", "p50_ns"),
    ("latency", "p95_ns"),
    ("latency", "p99_ns"),
    ("latency", "max_ns"),
    ("revalidation", "sweep_ms"),
)


class SimulatorError(RuntimeError):
    """The simulator could not be run, or refused the configuration."""


def binary_path() -> pathlib.Path:
    """Where the simulator binary is. Override with FT_SIMULATOR."""
    env = os.environ.get("FT_SIMULATOR")
    return pathlib.Path(env) if env else DEFAULT_BINARY


def build(timeout: float = 300.0) -> pathlib.Path:
    """Builds the simulator if it is not there. Returns its path."""
    path = binary_path()
    if path.exists():
        return path
    proc = subprocess.run(
        ["make", str(pathlib.Path("build") / path.name)],
        cwd=REPO_ROOT,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if proc.returncode != 0 or not path.exists():
        raise SimulatorError(f"could not build the simulator:\n{proc.stderr}")
    return path


def default_config() -> Dict[str, Any]:
    """A small, fast configuration to start from."""
    return {
        "workload": {"seed": 1, "keyspace": 100, "lookups": 10000},
        "system": {
            "rules": 100,
            "tables": 1,
            "latency_sample_every": 64,
            "latency_sample_batch": 16,
            "memory_budget_bytes": 0,
        },
        "tuning": {
            "cache_capacity": 1024,
            "policy": "onchange",
            "interval_ms": 20,
            "bundle_size": 1,
            "churn_changes": 0,
            "churn_bundles": 1,
        },
    }


def run(
    config: Dict[str, Any],
    *,
    binary: Optional[os.PathLike] = None,
    timeout: float = 600.0,
    check: bool = True,
) -> Dict[str, Any]:
    """Runs one experiment and returns its summary.

    `config` may be nested under workload/system/tuning or flat; anything left
    out takes its default, and the summary echoes back the configuration that
    was actually used.

    With `check` (the default), a configuration the simulator refuses raises
    SimulatorError. With check=False the refusal comes back as a result whose
    "ok" is False, which is what a search loop wants: a rejected proposal is
    information, not a crash.
    """
    path = pathlib.Path(binary) if binary is not None else binary_path()
    if not path.exists():
        raise SimulatorError(
            f"no simulator binary at {path}. Run `make` in {REPO_ROOT}, "
            "or set FT_SIMULATOR."
        )

    payload = json.dumps(config)
    try:
        proc = subprocess.run(
            [str(path), "--run", "-"],
            input=payload,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
    except subprocess.TimeoutExpired as exc:
        raise SimulatorError(f"the simulator did not finish within {timeout}s") from exc

    if not proc.stdout.strip():
        raise SimulatorError(
            f"the simulator printed nothing (exit {proc.returncode}): {proc.stderr}"
        )
    try:
        result = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise SimulatorError(
            f"the simulator printed something that is not JSON: {proc.stdout[:400]}"
        ) from exc

    if check and not result.get("ok", False):
        raise SimulatorError(result.get("error", "the simulator refused the configuration"))
    return result


def strip_timing(result: Dict[str, Any]) -> Dict[str, Any]:
    """A copy with the machine-dependent fields removed, for exact comparison."""
    out = copy.deepcopy(result)
    for field in TIMING_FIELDS:
        node = out
        for key in field[:-1]:
            node = node.get(key) if isinstance(node, dict) else None
            if node is None:
                break
        if isinstance(node, dict):
            node.pop(field[-1], None)
    return out
