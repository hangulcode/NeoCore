# Parallel script jobs

Use `import jobs;` to run CPU work on background threads in an embedded application or the standalone console. Run the [sample](../Samples/neocore/scripts/jobs.nc) with `neocore --run jobs`. Its [worker module](../Samples/neocore/scripts/jobs_worker.nc) adds a bias to each input and returns the results in submission order. The regression test blocks inside two worker exports until both threads are present.

The console loads `jobs_worker.nc` beside `jobs.nc` by default. With
`--lib-path Lib`, it loads the worker and all its imports from `Lib` alone
under the [single-path rule](StaticTyping.md#script-modules).
A missing or unreadable worker fails the call immediately.

## Logging from workers

A job can call the process-wide print and error handlers on its worker
thread. Several jobs and the host can invoke them concurrently. Register
the handlers before starting work. Stop all producers before replacing
or clearing the handlers. Copy any text you need after the callback.

```cpp
#include "NeoCore.h"
#include <mutex>
#include <string>
#include <vector>

std::mutex logMutex;
std::vector<std::string> logLines;

void CaptureLine(const char* text)
{
    std::lock_guard<std::mutex> lock(logMutex);
    logLines.emplace_back(text);
}

void InstallLog()
{
    NeoCore::SetLogHandler(CaptureLine, CaptureLine);
}
```

Protect readers with the same mutex. To update a UI, swap the pending
lines into a local vector under the lock and display them after releasing
it. The same threading rule applies to `NcSetLogHandler` and
`NeoCore.Unity.Diagnostics.SetLogSink`.

A breakpoint in the main script leaves jobs submitted with `post` or
`post32` running. In `neocore --dap`, their `print` calls still produce
`output` events while the script is paused. The adapter closes the pools
before it reports termination or acknowledges a disconnect.

## Run a batch

```csharp
import jobs;

JobPool pool = jobs.open("jobs_worker", 4);
array<float> a = array<float>(1);
array<float> b = array<float>(1);
a[0] = 10.0;
b[0] = 20.0;
list<array<float>> inputs = [a, b];
list<JobResult> results = pool.run("Compute", inputs);
for (int i in 0, results.len())
{
    JobResult r = results[i];
    if (r.ok) print(r.floats[0]);
    else print(r.error);
}
pool.close();
```

Each input array is one job for the named export. Up to the configured number of workers execute concurrently. By default the calling thread waits for every item to finish. The returned list has exactly one result per input in its original position, even when a later item finishes first. An empty list returns immediately. A null input list or null item is a caller error detected before dispatch.

Each `JobResult` contains `bool ok`, `string error`, `array<float> floats` and `array<int> ints`. Success carries the worker outputs and an empty error string. A failed item carries the error and empty arrays. Other items still run. Batch results go directly to the caller. Asynchronous jobs posted on the same pool retain their IDs and remain available through `take` or `take32`.

Pass a third argument to limit the wait for the whole batch, e.g. `pool.run("Compute", inputs, 10)` for ten seconds or `0.25` for a quarter second. Omitting it or passing `-1` removes the batch timeout. The host time limit still applies. Zero returns a timeout result for every input without scheduling work. Other negative values, NaN and infinity are errors.

The batch deadline starts before the inputs are copied and includes queue time.
When the host sets [`ExecutionLimits::timeoutMs`](Embedding.md#suspension-and-lifetime),
`pool.run` uses the earlier of the batch deadline and the current host slice
deadline. For example, if a 10 ms slice has used 3 ms, a batch can wait up to
7 ms. A batch timeout of `0.002` seconds shortens that wait to 2 ms.
An expired slice leaves no time to schedule work. With no deadline from
either side, the wait is unbounded. An instruction budget alone sets no time
limit.

After storing the results, the VM checks the host deadline before the next
instruction. If the slice has expired, the host receives `Suspended`.
`Resume` continues with those results and never resubmits the batch. Use
`post` and `take` for work that should continue across slices.

Results published before the deadline keep their values or their original errors. Each unfinished input has `ok == false`, `error == "job timed out"` and empty output arrays. Queued items in that batch are removed. Active items are signalled to stop and their worker VMs are discarded before reuse. The caller receives the results without waiting for worker cleanup. A blocking native call can occupy a worker until it returns. The pool stays open and independent submissions keep running. Copying large inputs or building the result list can add time to the call.

Use `run` when the next step needs the batch results. All outputs remain in memory until the batch returns. Use `post` and `take` when a frame can use partial results. For large read-only data reused across jobs, `broadcast` can initialize each worker once. Individual inputs can then contain a range or an ID.

## Script interface

| Call | Behavior |
| --- | --- |
| `jobs.open(string module, int maxWorkers = 0) -> JobPool` | Resolve an import name using the entry program's module loader. Compile the worker and its imports into one image per pool. Zero uses the executor's concurrency. Positive limits are capped at that concurrency. |
| `pool.workers() -> int` | Return the pool's concurrency limit. |
| `pool.broadcast(string name, array<float> input)` | Set an initializer for subsequent submissions. Each worker applies it before processing its next applicable job. Broadcasting the same name replaces the old initializer for future submissions. |
| `pool.run(string name, list<array<float>> inputs, float timeoutSeconds = -1.0) -> list<JobResult>` | Run a synchronous batch and return regular-width results in input order. |
| `pool.post(string name, array<float> input) -> int` | Copy the input, enqueue a job, and return its positive ID. |
| `pool.post32(string name, array<float> input) -> int` | Enqueue a job with compact integer output. |
| `pool.take(array<float> floats, array<int> ints, array<int> info) -> int` | Poll for the oldest completed regular job. |
| `pool.take32(array<float> floats, array32<int> ints, array<int> info) -> int` | Poll for compact results using the same protocol. |
| `pool.error() -> string` | Read the error from the last consumed result. Consuming a successful result clears it. |
| `pool.pending() -> int` | Count queued jobs, jobs currently executing and completed results awaiting consumption. |
| `pool.clear()` | Discard queued jobs and results. Already executing jobs finish and their results are discarded. The setup and worker globals persist. |
| `pool.close()` | Discard queued work and unread results, signal running workers to stop, and wait for their VMs to be released. Closing again is safe. Resetting or destroying the owning instance also closes its pools. |

After `post` or `post32`, the owner can call `close()` while workers are busy. Worker VMs check for closure at script entry and periodically during execution, including top-level code, broadcast initializers and script callbacks. Even an infinite script loop can be stopped. A worker inside a native operation can only observe the request when execution returns to script. `close()` waits through that operation and cleanup. With `run`, the calling script can only issue its next command after the batch returns.

An initializer exports `void Setup(array<float> input)`. A regular worker exports `void Work(array<float> input, array<float> floats, array<int> ints)`. For `post32`, declare the third parameter as `array32<int>`. The worker sizes and fills the two empty output arrays. The caller may immediately change or reuse its input after posting. Results may arrive in any job-ID order.

Use a separate `array<int>(3)` for `info`. A poll returns zero when no result of that width is ready. Otherwise `info[0]` is 1 for success or 0 for failure, and `info[1]` and `info[2]` hold the required output lengths. A negative ID means the result is still queued. Resize the output arrays and retry. A positive ID consumes the result. On failure read `pool.error()` before consuming another result. Check both the ID and the success flag.

## Worker memory and collection

Each worker reuses a private runtime. It collects its own cycles after
publishing the result, with the pool mutex released. A completed batch can
therefore return while the last worker is still collecting. A queued job
may wait for that worker to finish cleanup. The timeout of a completed
item is settled before collection starts.

- With more jobs waiting, the worker takes one ordinary collection step.
  It counts pending candidates, pending destruction and one unit for a pass
  in progress. If the previous step left work and the count grows, the
  worker drains the remaining cycles and retains pool pages for reuse.
- When the queue empties, the worker finishes outstanding collection and
  returns empty pages. This also applies if another worker, a timeout or
  `clear()` empties the queue during a collection step.
- The worker keeps its globals and the data installed by `broadcast` across
  collection. [Acyclic types and known paths from globals](GarbageCollection.md#avoiding-unnecessary-traversal)
  keep a temporary reference to a shared table from triggering a complete
  walk of the table after each read. Private worker VMs use the post-result
  cleanup above, so the host frame emergency check cannot run inside a job.
  A failed or interrupted job still discards its worker VM.
  The next VM applies the applicable initializers again.

`pending()` counts an unread posted result once. Cleanup itself adds no
pending item. `close()` waits for workers in cleanup before releasing their
VMs. [Worker tests](../Tests/neocore_jobs.cpp) check collection under a
continuous queue and at idle, the lifetime of setup data, result delivery,
and closing immediately after a batch.

## Script calls from job callbacks

A host callback can use the [usual reentry rules](Embedding.md) to call a
script on the calling thread. If the callback calls the same instance and
the nested call is refused or fails, the outer call reports the first
error even if the callback reports success. A call to a missing export is one
example of a [refused call](Embedding.md#suspension-and-lifetime).

- During `jobs.open`, this applies to the executor's concurrency query, the
  module loader and the cache key callback for imports. Loading stops and
  the script receives no pool handle.
- During `post`, `post32` or `run`, a failure in the executor's `Post`
  callback cancels the work added by that call. Earlier submissions stay
  queued. A worker callback already accepted by the executor can still run.

The host can handle a failure in a different instance. After a failed call
the original instance can accept another call.

The pool holds its mutex during `IJobExecutor::Post`. Avoid calling back
into operations that lock the submitting pool, including `pending()`.

## Worker compile definitions

`jobs.open` compiles the worker module and its imports when the pool opens.
For an entry program built with `Compile`, these compilations use the same
`CompileOptions::defines` or `CompileOptions::symbols` as the entry program.

For a saved entry image, pass the worker's `moduleLoader` and definitions to
`LoadImage`. The entry code keeps the values resolved by `CompileImage`.
The image does not supply a definition table for future workers, and
`LoadImage` does not compare the two sets of definitions.

Suppose the entry program and a module imported by the worker both use
`RATE`. The entry image was built with `RATE = 3` and the loader can find
the worker and its imports.

| `RATE` passed to `LoadImage` | Entry value | Result when the pool opens |
| --- | --- | --- |
| `3` | 3 | Worker uses 3 |
| `9` | 3 | Worker uses 9 |
| Omitted | 3 | Worker compilation fails with an unknown variable |
| Invalid integer literal | 3 | Worker compilation rejects the definition |

In all four cases loading the entry image succeeds. Worker compilation errors
surface at `jobs.open`, before any jobs can be submitted. To change a shared
value for both programs, rebuild the entry image and pass the same definitions
when loading it. Include any [predefined enums](Embedding.md#reusing-constants-and-enum-types)
or constants used only by the worker or its imports.

## Embedding and migration

On [WebAssembly without pthreads](Embedding.md#webassembly-with-emscripten),
`jobs.open` with the default executor reports `jobs.open requires thread support`
before loading the worker module. This applies even with one worker. A host
that supplies `RuntimeOptions::jobExecutor` still uses that executor and must
meet its scheduling contract. The owning program still needs a module loader.

Instances share a default executor. Each instance retains it from its first
use until reset or destruction. The shared registry holds a weak reference.
Its mutex is used when acquiring the executor for an instance. Posting work
and executing script instructions do not acquire that registry mutex.

Each pool keeps a weak reference to the executor. It takes a strong reference
while submitting work and, on Windows, while checking the default worker
threads during shutdown. A worker can still be returning from its callback
after `close()` releases the worker VMs. Releasing the last pool reference on
that worker cannot make it join its own thread.

At reset or destruction the owning instance stops its pools, discards queued
work and waits for active workers to finish cleanup. Only then does it release
the executor. The last owner joins the default worker threads. This order
holds even if a global host first opens a pool in `main()`. A later instance
can start a new team. A host-supplied executor retains its existing lifetime
contract.

On Windows, a DLL's global destructors can run after the operating system
has terminated the worker threads at process exit. The default executor
keeps its threads until shutdown. If Windows confirms that every registered
worker has exited, the pool skips the wait for completion signals those
workers can no longer send. A live worker, an empty thread list or an
unknown thread state keeps the normal shutdown path. While waiting, the
pool rechecks the threads every 100 ms. A slow host callback still has to
return before the pool can release its VM.

Before unloading a DLL with `FreeLibrary`, release its instances and let
all worker callbacks finish outside `DllMain`.

1. Set `CompileOptions::moduleLoader` when compiling or loading the entry program. The callback and its captures must remain usable during later calls to `jobs.open`. It resolves the worker and imports on the calling thread. Each worker lazily loads the image in a separate runtime and initializes its own globals before running top-level code. Opening the same module in a second pool compiles a second image.
2. For headless use, the default executor shares a lazily created team of OS threads across pools. To reuse an engine scheduler, pass a shared `IJobExecutor` via `CompileOptions::jobExecutor` at `Runtime::Create`. Its `Concurrency()` returns a positive limit. Its `Post` enqueues the callback on a background thread and returns immediately. If submission fails, throw before accepting the callback. The runtime retains your executor. Keep any external scheduler it uses alive through teardown.
3. Make worker exports self-contained. Pass numeric data through the job arrays and supply [worker compile definitions](#worker-compile-definitions) through the program options. Host bindings and a nested jobs loader are unavailable. Each worker owns its globals, including any cached initializer data. A failed job discards that worker's VM. Jobs must finish synchronously. An export that suspends through `sleep` or a pending HTTP `wait()` fails with `worker export suspended`. Using `yield;` outside a script coroutine fails with `yield is not allowed outside a coroutine`. If a process log hook is installed, it can be invoked concurrently from worker scripts.
4. When migrating from a host job service, replace the integer pool ID with a `JobPool` and call its methods on that handle. Keep the existing host service during migration. Before removing it, exercise both output widths, buffer resizing, initializer updates, failure reporting and scene teardown with jobs in flight. An engine scheduler used for other background work can remain the executor.
