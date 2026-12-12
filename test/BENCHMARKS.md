# Scale test results

Recorded from `./build/scale_tests <functions> <calls_each>`, built with
`-std=c++17 -O2`. The run phase calls every function in the table
`calls_each` times and checks every output, so these timings cover verified
work, not just dispatch.

Machine: Apple M4 Pro, macOS 26.5.2, Apple clang 17.0.0.

## Functions: add, call, delete

| functions | calls each | total calls | add (ms) | ns/add | run (ms) | ns/call | delete (ms) | checksum |
|---|---|---|---|---|---|---|---|---|
| 10 000 | 10 | 100 000 | 1.094 | 109.4 | 0.260 | 2.6 | 0.137 | 2250225000 |
| 1 000 000 | 10 | 10 000 000 | 110.317 | 110.3 | 28.245 | 2.8 | 15.432 | 22500022500000 |
| 1 000 000 | 1 000 | 1 000 000 000 | 110.412 | 110.4 | 2635.293 | 2.6 | 15.043 | 249750249750000000 |

All runs PASS: every call returned Ok with the expected output, and the table
was empty after deleting every cookie.

## Pipeline: rule lookup

One flow table holding N rules, each an exact match on a distinct value, then
one walk per rule. Lookup is a linear scan in priority order, and installation
is a sorted insert into a vector, so both are linear in the table size and the
total is quadratic.

| rules | install (ms) | ns/rule | walk (ms) | ns/walk | wall clock |
|---|---|---|---|---|---|
| 100 | 0.0 | - | 0.007 | 67.5 | instant |
| 1 000 | 0.2 | 196 | 0.176 | 175.8 | instant |
| 10 000 | 16.7 | 1 675 | 16.7 | 1 667 | instant |
| 40 000 | 265 | 6 616 | 293 | 7 333 | 0.6 s |
| 50 000 | 448 | 8 964 | 474 | 9 478 | 1.0 s |
| 100 000 | 1 750 | 17 501 | 1 934 | 19 342 | 3.7 s |
| 200 000 | 7 094 | 35 472 | 8 220 | 41 101 | 15.4 s |
| 1 000 000 | 179 059 | 179 059 | 239 623 | 239 623 | 7 min |

Every doubling of the rule count costs about 4x in total time, which is what a
linear scan driven once per rule has to do. The 1 000 000 row was run as
`scale_tests 10000 100 1000000` and took just under seven minutes.

## Pipeline: depth

A chain of 32 tables, each handing its result to the next, one wildcard rule
per table, so every walk pays the full hop count.

| tables | walks | walk (ms) | ns/walk | ns/hop |
|---|---|---|---|---|
| 32 | 100 000 | 55.5 | 554.7 | 17.3 |

A hop costs about 17 ns when the table it lands in holds a single rule: the
function call plus the lookup plus recording the hop. Depth is cheap. Table
width is what hurts.

## Cache and revalidation

The same wide table, now behind the path cache. A cold lookup walks in full and
stores the path; a warm one is a hash lookup. Both are checked to return the
same answer. The revalidation column is one rule change with 10 000 cached
entries that all went through the table that changed, so it is the worst case
for a single sweep: every entry is re-walked.

| rules | cached entries | cold ns | warm ns | speedup | revalidate ns/entry |
|---|---|---|---|---|---|
| 1 000 | 1 000 | 233.9 | 4.9 | 48x | 193 |
| 10 000 | 10 000 | 1 674 | 5.4 | 310x | 1 774 |
| 40 000 | 10 000 | 7 469 | 6.7 | 1 110x | 7 456 |

A cache hit costs about 5 ns and does not grow with the table, because it never
touches a table. The wider the tables, the more a hit is worth: 48x at a
thousand rules, over a thousand times at forty thousand.

Revalidating one entry costs about what one cold lookup costs, since it is the
same full walk. That sets the real price of the OnChange policy: a rule change
costs one walk per cached entry that touched the changed table. With 10 000
entries over a 40 000-rule table a single rule change costs 75 ms. Entries that
did not touch the table are skipped and cost nothing, which is why the path is
stored per entry.

## Traffic with reuse

The phase that shows what a cache is for. 10 000 distinct inputs, each arriving
`reuse` times, interleaved so the traffic reads as a stream rather than a sorted
sweep. The same traffic is then replayed with the cache switched off, and the
two totals compared. Both passes check every output.

| rules | reuse | lookups | hit rate | cache on | cache off | speedup |
|---|---|---|---|---|---|---|
| 10 000 | 1 | 10 000 | 0% | 17.0 ms | 17.0 ms | 1.0x |
| 10 000 | 2 | 20 000 | 50% | 17.2 ms | 33.7 ms | 2.0x |
| 10 000 | 10 | 100 000 | 90% | 17.7 ms | 169.8 ms | 9.6x |
| 10 000 | 100 | 1 000 000 | 99% | 22.9 ms | 1 692.6 ms | 74x |
| 40 000 | 10 | 100 000 | 90% | 74.8 ms | 739.4 ms | 9.9x |
| 40 000 | 100 | 1 000 000 | 99% | 80.9 ms | 7 405.4 ms | 91.5x |

The speedup tracks the hit rate, not the table size. At reuse 1 the cache is
worth nothing, because nothing is reused: 10 000 lookups, 10 000 misses, and
the two totals are within measurement noise of each other. At reuse 10 the
traffic is 90 percent hits and runs about 10x faster. At reuse 100 it is 99
percent hits and runs 74x to 92x faster.

That ceiling is just arithmetic: with a hit rate h the cached cost is
(1 - h) walks plus h hits, and since a hit is hundreds of times cheaper than a
walk, the speedup is close to 1 / (1 - h). 90 percent gives 10x, 99 percent
gives 100x. The table width changes what a walk costs, not the ratio.

Note the cache-on column barely moves as the traffic grows tenfold: 17.7 ms for
100 000 lookups and 22.9 ms for 1 000 000. The misses are the whole cost, and
there are always exactly 10 000 of them. Everything after that is nearly free.

## What a rule change costs: inline against background

The control-plane side of the trade. 100 rule changes to one table, with 1 000
cached entries that all walked through it, over a table of 10 000 rules.

| policy | 100 changes | per change | deferred work |
|---|---|---|---|
| onchange | 179.5 ms | 1 794.6 us | none |
| background | 0.7 ms | 7.0 us | one pass, 1.9 ms, 1 000 entries |

Inline revalidation makes a rule change cost one full walk per affected cached
entry, so installing a rule costs about as much as a thousand lookups. The
background thread raises a flag instead: 7 us per change, and the 100 flags
collapse into a single pending mark, so the whole burst is paid once at 1.9 ms.
That is 179 ms of work against 2.6 ms for the same end state, a factor of about
69, and it comes entirely from coalescing 100 sweeps into 1.

What it costs is freshness. Between a change and the next pass, a lookup can be
served the old answer. The interval is the knob: shorter means less staleness
and more sweeping, longer means the reverse.

Making the datapath thread-safe cost about 2 ns on the hit path, since every
lookup now takes a mutex: a hit went from 5.4 ns to 7.6 ns, and the 99 percent
reuse case from 74x to 71x. Worth it for a background sweeper, and small next
to the hundreds of nanoseconds a walk costs.

## Control plane: bundled against one at a time

The same 1 000 rules installed two ways while two traffic threads run lookups
against the datapath, under the background policy. The data plane ends up
identical; what differs is how much revalidation the control plane asks for.

| how | wall clock | per rule | revalidation marks |
|---|---|---|---|
| one rule per bundle | 3.052 ms | 3.1 us | 1 001 |
| bundles of 100 | 0.774 ms | 0.8 us | 10 |

A bundle raises one mark per table it touches, not one per change, so 1 000
rules in bundles of 100 ask for 10 marks instead of 1 001. Under the inline
policy the same shape appears as sweeps: 100 changes in a bundle cost one
sweep, the same 100 one at a time cost 100.

No lookup went unanswered during either run. That is the atomicity property,
not an accident of timing: a bundle that deletes the only matching rule and
installs its replacement is applied under one lock, so a reader sees the state
before or the state after. Applying the same two changes separately makes
readers see the gap -- a copy of the controller that does exactly that fails
the test with 2 786 observed holes.

## A limitation worth stating

Datapath uses one mutex, and std::mutex is not fair. Under four reader threads
in a tight lookup loop, a rule change can wait a long time to acquire it. At
-O2 this does not show, but the same tests built with the address sanitizer,
which lengthens every critical section, were still running after twenty-two
minutes at 99 percent CPU, making progress but starved. Real OVS avoids this
with RCU on the read side rather than a lock. Nothing here is wrong, but the
control plane's latency under heavy traffic is bounded by the data plane's
appetite for the lock, and that is a known cost of this design rather than a
measured one.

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

A pipeline walk is far more expensive than the work it performs. At 10 000
rules a walk costs 1 667 ns against 2.6 ns for a bare function call, so about
640 calls' worth of classification per unit of work; at 1 000 000 rules a
single walk costs 240 us, roughly 92 000 calls' worth. The classification, not
the computation, is the expense. That is the argument for caching the path.

A million rules in one table is past what the design is for. Real OVS keeps
tens of thousands of rules per table, splits matching across tables, and uses a
tuple-space classifier rather than a scan precisely so lookup does not grow
like this. The row is here as a ceiling, not as a target.

Checksums are deterministic and are listed so a later change that quietly
alters the computed outputs shows up as a different number.
