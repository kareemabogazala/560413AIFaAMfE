# Scale test results

Recorded from `./build/scale_tests <functions> <calls_each>`, built with
`-std=c++17 -O2`. The run phase calls every function in the table
`calls_each` times and checks every output, so these timings cover verified
work, not just dispatch.

Machine: Apple M4 Pro, macOS 26.5.2, Apple clang 17.0.0.

| functions | calls each | total calls | add (ms) | ns/add | run (ms) | ns/call | delete (ms) | checksum |
|---|---|---|---|---|---|---|---|---|
| 10 000 | 10 | 100 000 | 1.094 | 109.4 | 0.260 | 2.6 | 0.137 | 2250225000 |
| 1 000 000 | 10 | 10 000 000 | 110.317 | 110.3 | 28.245 | 2.8 | 15.432 | 22500022500000 |
| 1 000 000 | 1 000 | 1 000 000 000 | 110.412 | 110.4 | 2635.293 | 2.6 | 15.043 | 249750249750000000 |

All runs PASS: every call returned Ok with the expected output, and the table
was empty after deleting every cookie.

## What the numbers say

A call costs about **2.6 ns** and that figure does not move between 100 000
and 1 000 000 000 calls, so lookup plus dispatch is flat in the size of the
table. A billion checked calls run in 2.6 s.

An add costs about **110 ns**, roughly 40x a call, and it is also flat in
table size. The cost is allocation, three per add: the std::function closure,
the name string, and the hash map node. That is fine for a table built once
and called many times. It is the number to watch if the simulator ever
installs functions on the hot path.

Delete is about 15 ns per entry.

Checksums are deterministic and are listed so a later change that quietly
alters the computed outputs shows up as a different number.
