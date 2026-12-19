# VM garbage collection

Reference counts release ordinary values. The host calls `CollectCycles` to find
unreachable groups and `TrimMemory` to return empty pool pages. Neither call starts
a background thread. Use one VM owner thread. Programs sharing a runtime share
these queues.

## Measurement method

The [GC driver](../Tests/neocore_gc_bench.cpp) is an opt-in target
(`cmake --build <build> --target neocore_gc_bench`). These Windows x64 runs used
Clang 23.1.8, C++11, Release -O3, IPO off and the same static libraries as the
console. The driver calls VM methods directly, without bytecode dispatch.
Each comparison pairs a stage with its immediate predecessor, starting at
`b45cb16`. After a warmup round, five alternating rounds checked the workload
counts, graph contents and final live list count. Each process warms up each
case and keeps the fastest of five samples. Tables show medians and min–max
ranges in microseconds. Overlap leaves the direction unresolved.

- live drains a retained ring of 1,024 lists four times.
- record drains a retained ring of 1,024 records with 64 fields twice.
- dead releases an unrooted 8,192-list ring through the collector.
- empty checks a cleared 262,144-bucket map twelve times.
- wide drops a parent holding 32,768 leaf lists and drains pending work.
- A peak row gives the longest individual call in that sample. Totals exclude
  setup, verification and pool trimming. Clock overhead matters on very short calls.

## 1. Allocation failure recovery

Graph classification records each object before changing its color. Failure
restores native roots, scratch counts, colors and popped candidates before
propagating the exception. The destruction stack reuses links in detached
objects and needs no growing vector. The first object drains directly.
The regression injects allocation failures across the traversal and checks
that a subsequent forced pass reclaims every list. It also forbids allocation
while releasing a wide list. Release CTest passed 96/96.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| dead | 345.00 (338.90–368.00) | 343.10 (337.90–353.60) | overlap |
| wide | 673.60 (590.50–740.70) | 421.70 (386.60–594.50) | overlap |
| live | 4258.40 (4129.30–4280.80) | 4150.10 (4000.50–4192.80) | overlap |

## 2. Deduplicating live candidates

After a successful walk, unlink fully visited live collections and closures
before releasing unreachable edges. A subsequent decrease can immediately
queue them again. Coroutines and asynchronous roots keep their existing
transitions. Regression coverage includes a retained ring, its final release
and a dead object pointing at a survivor. Release CTest passed 96/96.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| live | 4147.30 (4142.00–4202.30) | 85.10 (84.70–90.50) | lower |
| record | 12822.30 (12724.20–13049.90) | 221.20 (215.80–224.20) | lower |
| dead | 339.00 (334.60–345.30) | 347.00 (343.00–356.10) | overlap |

## 3. Empty collections

Clearing a list, map or set or removing its last item clears the child flag
and unlinks old tickets. Subsequent insertions arm the flag again. Empty hash
tables also skip the bucket walk. The cleared-map sample fell below the
resolution of the individual calls in some rounds. Zero is a timer reading,
not a claim of zero cost. Release CTest passed 96/96 including self-links,
removal, clearing and reuse.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| empty | 2502.30 (2446.70–2582.50) | 0.00 (0.00–0.30) | lower |
| live | 84.90 (84.00–85.70) | 86.00 (84.00–86.30) | overlap |

## 4. Type-directed traversal

Record layouts hold a separate index list for potential cycle edges. Ownership
cleanup still visits all owned fields. Fixed maps skip scalar columns and
lists of records or other lists can scan their untagged pointers directly.
Tagged storage, callable fields and closure captures remain traceable. Source
and image regressions construct a record holding both a list and a callback
capturing that list. Release CTest passed 96/96.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| record | 219.10 (216.80–226.00) | 60.70 (59.40–63.70) | lower |
| live | 86.10 (85.30–96.50) | 76.80 (75.20–77.80) | lower |
| dead | 348.20 (337.00–359.50) | 337.90 (314.90–348.10) | overlap |

## 5. Work storage and telemetry

`Runtime::GetCollectionStats()` and `Program::GetCollectionStats()` return a
per-VM snapshot. `candidates` counts processed roots, `objects` counts gray
objects, `slots` counts examined traversal positions (one per hash bucket)
and `unreachable` counts white objects. These are cumulative, so subtract two
snapshots to study a frame. `pendingCandidates` and `scratchBytes` are current
values. Scratch space is separate from pool bytes. Forced trimming releases
idle traversal buffers larger than 64 KiB. Its return value still counts pool
pages in bytes. The destruction stack already uses object links.

A 5,001-object cyclic graph verifies counters and buffer reuse followed by
release on forced trim. Runtime and program statistics agree. Release CTest
passed 96/96.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| live | 75.80 (74.80–76.70) | 76.60 (75.90–77.30) | overlap |
| dead | 324.80 (321.00–331.50) | 328.20 (321.10–332.00) | overlap |
| record | 62.20 (60.80–62.70) | 60.70 (57.50–62.90) | overlap |

## 6. Resumable graph traversal

The existing `CollectCycles(false)` selects up to the larger of 16 roots or
2% rounded up. It also spends at most 8,192 traversal units by default, saving
the graph phase, object and slot between calls. A root selection, object visit,
seed check, list element, potential record edge, capture or hash bucket costs
one unit. `SetCollectionBudget(n)` changes the per-VM allowance. A nonpositive
value removes the traversal cap while retaining root selection. The pool page
budget remains independent.

A suspended pass owns no raw object lifetimes. Decreasing a visited reference
or detaching the object cancels the pass before reuse. A changed structural
version invalidates a partially scanned container. The collector counts incoming
edges and rechecks real counts before committing the white group. A new external
owner can therefore keep it alive. Frequent mutation can cause restarts.
`CollectCycles(true)` completes all pending work without a budget.

The return value counts newly selected roots, with a minimum of one for a
continuation so existing drain loops continue to work. Zero means idle or
reentrant. For precise queue state use `GetCollectionStats().HasPendingWork()`.
A unit budget cannot guarantee a frame duration. Final validation and pinning
are atomic. A walk reaching coroutine or async state finishes in the same
call to keep native root classification consistent.

The driver now requests 1,024 units. This reduces the longest calls at the cost
of some total time. Release CTest passed 96/96. The 28 functional samples,
debug checks, 24 compiler errors, nine untimed benchmarks, pool diagnostics,
C bridge and managed smoke passed. The C# demo ran against test stubs using
PowerShell Roslyn. The Unity Editor and .NET SDK were unavailable. The new
Unity bindings require a matching ABI 3 plugin.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| live | 77.00 (76.10–78.70) | 86.20 (84.70–86.80) | higher |
| live_peak | 29.00 (28.10–30.90) | 10.60 (10.30–11.00) | lower |
| dead | 323.70 (313.00–329.30) | 347.90 (338.60–360.80) | higher |
| dead_peak | 323.70 (313.00–329.30) | 218.40 (209.10–230.20) | lower |
| record | 61.50 (57.90–62.10) | 63.50 (56.20–64.80) | overlap |
| record_peak | 36.40 (32.90–36.90) | 12.30 (10.50–12.50) | lower |
