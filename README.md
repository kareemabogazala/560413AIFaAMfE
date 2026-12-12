# Flow-table simulator

A deterministic simulator of an OVS-like forwarding path, built as the ground
for an agentic loop: a language model proposes a configuration, the simulator
runs it and reports measurements, the model reads them and proposes the next
one.

## What it models

| Layer | What it is |
|---|---|
| Function table | Functions with a cookie and a pointer, added and deleted at runtime. The work a rule performs. |
| Registry | Compiled-in function kinds built from external rows, so the set of functions is data, not code. |
| Flow tables and pipeline | Rules matching an input with a value and a mask, by priority. A rule runs its function and either outputs the result or hands it to another table. Walks are capped at 32 hops. |
| Path cache | Whole pipeline paths, keyed by input and start table, bounded and LRU. A hit skips every table. |
| Revalidator | Keeps the cache honest when rules change: inline, manual, or on a background thread that coalesces a burst of changes into one pass. |
| Controller | The control plane. Rules go in through a handle, in bundles applied all-or-nothing and costing one revalidation pass each. |
| Traffic | Reproducible lookups from a seed, optionally from several threads, to run while rules change underneath. |

## Building and testing

```sh
make            # the binary and all test binaries
make test       # every C++ test, then the scale benchmark
make run        # the interactive command loop, with the example data loaded
```

Python tests, which drive the binary through its JSON interface:

```sh
python3 -m venv .venv && .venv/bin/pip install pytest
.venv/bin/pytest tests/
```

## The machine interface

One configuration in, one JSON summary out:

```sh
./build/table_demo --run config/example.json
echo '{"workload":{"keyspace":100,"lookups":10000}}' | ./build/table_demo --run -
```

or from Python:

```python
import simulator
result = simulator.run({"workload": {"keyspace": 100, "lookups": 10000},
                        "tuning": {"cache_capacity": 512, "bundle_size": 50}})
print(result["traffic"]["hit_rate"], result["latency"]["p95_ns"])
```

The configuration has three groups: **workload** (seed, keyspace, lookups),
**system** (rules, tables, memory budget), and **tuning** (cache capacity,
revalidation policy and interval, bundle size, churn). Anything left out takes
its default, and the summary echoes back what actually ran.

The same configuration gives the same counts every time; only timing fields
move. `simulator.strip_timing` removes those when two runs are compared.

Every result carries `consistency_violations`: each cached entry re-checked
against a full pipeline walk. Anything above zero means the result is not to be
trusted, whatever its throughput says.

## The interactive loop

`make run` gives a command prompt: `add`, `del`, `run` for functions; `rule`,
`rules`, `walk` for the pipeline; `lookup`, `cache`, `policy`, `revalidate` for
the cache; `bundle open|add|commit|discard`, `controller` and `traffic` for the
control plane. `help` lists them all.

## Measurements

`test/BENCHMARKS.md` records what each layer costs: a function call at 2.6 ns,
a pipeline walk from 67 ns to 240 us depending on table width, a cache hit at
about 5 ns whatever the table holds, and what a rule change costs under each
revalidation policy.
