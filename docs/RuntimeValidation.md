# Runtime validation

CTest includes 16 scene lifecycles, the adaptive GC drain check and, when
Python 3 is available, 100 generated gameplay cases. Use the longer checks below for a
release candidate. Keep the source revision and compiler options fixed
between runs. The examples assume the build directories are on the executable
search path. Substitute the actual executable paths when using two builds.

## Mini game lifetime checks

```sh
ctest --test-dir Build/neocore -C Release -R '^neocore_(minigame|host_regression|gc$)' --output-on-failure
```

The [mini game](../Samples/neocore/minigame/README.md) checks inherited
properties and events, a derived method, incompatible target IDs and a stale
handle across suspension. The motion test verifies both bodies over 120
updates and forces cleanup after removing callbacks and instances. With
Python available, the CLI test also creates two bursts of list replacements
and checks that ordinary frames drain the resulting work before shutdown. These short checks complement
the longer endurance tests below.

## Keep a runtime active

```sh
neocore_endurance --soak-seconds 86400
```

One shared runtime hosts 16 independent instances. Each frame exercises
typed JSON round trips, a local closure, a coroutine that yields and resumes,
a cyclic list of records and periodic host suspension. The host checks every
result against an integer calculation. It leaves at least 16,667 microseconds
between frame starts. Gaps of two seconds or longer are logged and excluded
from the active duration. Keep the machine awake. Restarting starts a new run.

The test enables deferred destruction. The runtime adjusts the release
allowance automatically on each ordinary call to `CollectGarbage()`.
It forces cleanup at the first frame, every 3,600 frames and at the end.
Each checkpoint compares live allocation counts and buffer bytes with the
first checkpoint. Pool capacity and idle string bytes are logged separately.
The process must exit successfully with `PASS` after releasing all instances
and the runtime. A partial log does not establish a completed run.

Check `pendingDestruction` and `pendingCandidates` separately from process
memory. Forced checkpoints verify eventual reclamation. Use the drain check
below to see whether ordinary calls can clear the backlog once the actors
stop creating work. See [Garbage collection](GarbageCollection.md).

## Check whether the GC backlog drains

```sh
neocore_endurance --drain-max-calls 30000
```

The argument limits the number of idle collection calls. It must be positive.
The runtime controls how much work each call does. The previous
`--drain-budget` option was removed along with the fixed work allowance.

The test runs 16 actors for 4,800 frames without pacing. It forces collection
after the first frame to establish a baseline. After frame 4,800 the actors
stay alive but stop generating work. The test calls ordinary `CollectGarbage()`
until the queues empty or the call limit is reached. It fails if any work
remains or live allocations differ from the baseline. The output records
the limit as `max_idle_calls` and the actual call count as `idle_calls`.

## Recreate scenes

```sh
neocore_endurance --scenes 100000
```

Each scene owns a player and an NPC using the same compiled program.
Both suspend with a live coroutine and a cyclic scene graph. The NPC either
finishes, is cancelled, is reset or is destroyed while suspended. The test
verifies that its ID disappears, the player still returns the expected score
and the scene can be collected. It checks the first scene, every thousandth
scene and the final scene after forced collection. The cleanup checks include
the runtime's live object counts and the final return of pool storage.

## Generate and replay script cases

```sh
python Tests/random_gameplay_regression.py neocore --seed 20261219 --cases 10000
```

The generator builds typed functions from bounded integer expressions and
random combinations of collections, closures, struct copies, JSON and
coroutines. Python calculates each expected score independently. Each case
uses its own seed derived from the run seed and the case index. Reproduce a
failure with the reported `--seed`, `--first` and `--cases`. Keep the original
batch to reproduce any interaction between functions, then narrow it to a
single case. The generator covers valid inputs from a limited grammar.

## Exercise a game and compare builds

Run the game's headless scenarios with a fixed copy of the game inputs,
host declarations and seeds. Check the exit codes and per-scenario assertions.
Keep host output separate from versioned assets. The bundled
[mini game](../Samples/neocore/minigame/README.md) also covers host event
dispatch, object identity and scene cleanup.

```sh
python Tests/random_gameplay_regression.py path/to/release/neocore --debug-console path/to/debug/neocore --seed 20261219 --cases 10000
```

This runs the same inputs on both executables with script debug information
off and on. Every output line must match the reference model in all four
modes. Repeat the scene and game checks in Debug. Compare gameplay results
separately from elapsed-time fields. Run the full CTest suite in both builds
after any fixes.

## Observations on 2026-12-19

Windows x64 Release and Debug used NeoCore runtime revision `1da41cd`.
These results describe the specific workloads above. They cannot estimate
the probability of defects across games.

- The shortened Release run reached 345,600 frames and 5,529,600 checked
  actor updates in 2 h 20 min 30 s of active time. All 97 checkpoints matched
  the live baseline. Pool storage after forced collection stayed at 869,632
  bytes. The run was stopped early and did not complete the 24-hour target.
  Separate short runs in both builds verified normal shutdown and pool return.
- Both builds completed 100,000 scenes with 200,000 instances each, including
  cancellation, reset and destruction during suspension.
- All 10,000 generated cases for seed `20261219` matched the integer model
  in each of the four execution modes.
- Five application entry checks and six headless scenarios passed in both
  builds. All 23 lines of scenario output matched after excluding the eight
  elapsed-time fields. These checks exercised terrain, pressure, vegetation,
  a spherical grid, save/load and weather. They did not exercise rendering.
- CTest passed all 99 tests in each configuration.

Both builds used the fixed work allowance available in revision `1da41cd`.
The following measurements predate adaptive collection and describe that
revision only.

| Budget | Pending destruction | Pending candidates | Ordinary calls to drain |
| ---: | ---: | ---: | ---: |
| 256 | 175,399 | 12,542 | 2,387 |
| 1,024 | 0 | 3,070 | 115 |
| 8,192 | 0 | 3,070 | 115 |

All three workloads returned to their live baselines. For this workload,
256 units per frame allowed destruction work to accumulate during play.
