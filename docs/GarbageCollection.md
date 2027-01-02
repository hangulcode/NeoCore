# VM garbage collection

After all script updates, call the collector **once per shared runtime per
frame**. Use `CollectGarbage()` or the frame-reporting variant below. At a loading boundary, release scene handles and call
`CollectGarbage(true)`. The same public method works on a C++ `Runtime`,
a C++ `Program` and a Unity `Program`.

[Job workers](Jobs.md#worker-memory-and-collection) collect their private
runtimes automatically. Calling the owner program's collector, even with
`force = true`, only reaches its own runtime. A worker publishes its result
before collecting, so process-wide `GetAllocationStats()` may still include
objects from that job when `pool.run` returns. The worker drains outstanding
cycles and releases empty pages when it becomes idle. The pool can stay open.

## How to run one frame

A call runs synchronously on the VM owner thread. First it advances cyclic
reference collection and deferred destruction. Then it returns eligible empty
pool pages, including pages emptied by the first phase. It checks the pools
even when there are no candidate objects. Large graphs resume on subsequent
calls. Under sustained allocation pressure, the VM can also finish pending
work at an [execution boundary](#emergency-collection).

The C++ example uses a [shared runtime](../Samples/neocore/minigame/main.cpp).
A standalone `Program` exposes the same methods. Choose a single place after
all instance updates. More instances may create more work, but they should
not trigger additional collection calls.

```cpp
void ConfigureScene(NeoCore::Runtime& runtime)
{
    runtime.SetDeferredDestruction(true);
    runtime.SetEmptyPageHoldSeconds(5.0f);
    runtime.SetTrimPagesPerCall(4);
}

void EndFrame(NeoCore::Runtime& runtime)
{
    runtime.CollectGarbage();
}

void FinishScene(NeoCore::Runtime& runtime)
{
    runtime.CollectGarbage(true);
}
```

Call `ConfigureScene` once. Call `EndFrame` once per frame. Run `FinishScene`
after dropping host subscriptions, retained values and instances that the scene
no longer needs. Live handles in other programs on the same VM remain owners.
A forced call can take appreciable time. Reserve it for a loading screen,
shutdown or an explicit memory pressure response.

| Call or setting | Default | Meaning |
| --- | --- | --- |
| `CollectGarbage(force)` | `false` | Advance the graph and destruction queues, then check empty pages. Passing `true` drains pending object work, returns all empty pages and drops oversized idle traversal storage. |
| `CollectGarbageForFrame(availableMicros)` | 0 in C++ | Use in place of the ordinary call when the host knows the time available for collection. The VM can spend the remaining time on additional deferred releases. |
| `SetDeferredDestruction(enabled)` | `false` | Opt into delaying the last release of ordinary lists, records with owned fields, cells, maps, sets and closures. Disabling it affects future releases. Call `CollectGarbage(true)` to finish the current backlog. |
| `SetEmptyPageHoldSeconds(seconds)` | 5 | Start counting at the first ordinary trim that observes the empty page. A nonpositive value makes it immediately eligible. Positive infinity disables ordinary page returns. |
| `SetTrimPagesPerCall(pages)` | 4 | Share this many page returns among the pools in one ordinary trim. Nonpositive values remove the page count cap. |

The boolean argument selects forced cleanup. In C++, passing an integer such
as `CollectGarbage(1024)` converts it to true. Remove any calls that set a
fixed work allowance. Scheduling is automatic and shared by the runtime.

## Collection under memory pressure

Each VM keeps room for 16 traversal entries in the VM itself. An object
can need two entries during classification. Larger scans reuse a heap buffer.
If the buffer cannot grow, the collector restores the uncommitted scan,
including any candidate it just removed from the queue. It retries with at
most half as many roots and at most half the current entry capacity.
When splitting a batch, the collector puts the selected roots back at the
front of their queues in their original order. The smaller scan starts with
the oldest candidates, even when the same live objects reenter the queue
every frame.

Ordinary calls can process several smaller batches within the existing root
and work limits. Failed attempts still consume work. After 16 successfully
classified batches, the collector tries the normal batch size again. It does
so in the same call while root and work allowances remain. A batch that
spans frames counts once, when classification finishes. If the sixteenth
batch started in a previous frame, its roots were charged to that frame.
The frame that finishes it can use its remaining allowances to collect
cycles farther back in the queue. Draining the queue also clears the limit.
Failed attempts and separate single-root coroutine or async scans do not count.

Forced and emergency collection also resume normal batches within the same
call. This avoids repeatedly visiting a shared live graph after memory
becomes available. If the buffer still cannot grow, the collector reduces
the batch size again. Returning empty pool pages requires no extra allocation.

One root can reach a graph larger than the available buffer. If the collector
still cannot classify it, `CollectGarbage()`, `CollectGarbage(true)` and
`CollectGarbageForFrame()` can throw `std::bad_alloc` in C++. The unfinished
root moves to the back of its queue so other candidates can make progress
on the next call. Previously completed batches stay collected. Release
host memory before trying again. A host with a reserve can use this pattern
at a scene boundary (include `<new>`).

```cpp
bool TryFinishScene(NeoCore::Runtime& runtime)
{
    try {
        runtime.CollectGarbage(true);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}
```

On failure, release the reserve and retry once. If space is still unavailable,
defer collection until memory is available. Repeating the same call in a tight
loop cannot make an indivisible graph fit. Automatic emergency collection at
a script boundary leaves the result of the script intact on allocation failure.

## Adaptive release

The VM tracks the remaining work to finish queued containers and visit their
owned slots. A list of references costs one visit per element plus completion.
A partial visit leaves the unvisited slots in the estimate. When an object
finishes exactly at a slice boundary the VM also counts its completion, so a
slice can report one more unit than its allowance.

The first ordinary call allows 1,024 release units. The VM keeps the last
16 calls, including frames with no arrivals. It estimates arrivals from
completed work plus the change in remaining work. For example, 60 simulation
ticks at 200 frames per second leave 140 frames to help catch up. At 30 frames
per second, two ticks can arrive together. Call the collector on both busy and
quiet frames.

- The target is 120% of incoming work **per release opportunity**, rounded
  up with a floor of 256 units. Divide the total arrivals in the window by
  the number of calls that released work or finished with an empty queue.
  During startup only recorded calls count. A call that leaves work waiting
  without releasing anything contributes arrivals but no opportunity.
  If all calls are blocked, the allowance stays unchanged.
- For example, 16,000 units arriving in 16 frames with eight release
  opportunities give a target of 2,400 units per opportunity. If all 16
  frames were available, including idle frames, the target would be 1,200.
  After the first 16 frames, the allowance can fall by up to 10% per empty
  finish. A shrinking backlog keeps its allowance.
- Two consecutive releases with a nondecreasing backlog double the allowance.
  Another check compares outstanding work across four release opportunities
  to catch periodic bursts. Continued pressure at the initial ceiling of
  65,536 doubles that ceiling too. Growth saturates at the largest value
  the 32-bit unsigned release counters can represent. The ceiling falls as
  the queue clears.
- A suspended graph can block ordinary releases. A blocked call does not
  count as a failed release attempt. Explicit forced cleanup drains work
  and resets the controller for a new scene.

With no time hint the release loop reads no clock. A positive hint is the
host's available time in microseconds at entry. The VM runs the base batch,
checks elapsed time on a monotonic clock, then checks again between extra
batches of 256 units. Extra batches can spend up to one more base allowance.
A zero hint or expired time skips the extra batches. The base work, the
last batch and the separate page trim can run past the hint.

In C++, `CollectGarbageForFrame()` returns `FrameCollectionStats`. Read
`budget`, `nextBudget` and `ceiling` for the deferred release controller. The
`processedUnits` count includes `extraUnits`. The `pendingUnits` field
counts the remaining deferred work. Graph visits and page returns have
their own counters in `GetCollectionStats()`.

## Emergency collection

Continue to call one ordinary collector per shared runtime per frame. The VM
samples the trend after each call, including calls on idle frames. It first
checks whether more objects remain allocated on this VM than at the previous
sample. This includes lists, records, cells, maps, sets, closures, coroutines,
requests, arrays and strings. Objects awaiting release still count. Pool
capacity and objects in other runtimes do not count.

When the object count rises, the VM checks each queue independently.

- **Deferred destruction.** Remaining work must increase and exceed the
  next ordinary release allowance. This check also runs while a long
  traversal prevents releases.
- **Cycle detection.** After a call that spent work on the graph, outstanding
  roots must increase and the waiting queue must exceed the next root batch.
  Roots already held by a paused traversal count toward the growth trend
  only. They have already been selected for processing.

Two consecutive samples must meet these conditions for the **same queue**.
When the outermost execution returns to the host, the VM checks that the
object count has risen again and the same queue has grown further beyond
its allowance. This includes suspension, resume and cancellation. Calls
nested inside a native callback must unwind first, even when they run a
different instance. A large queue by itself, allocations balanced by
releases, and a script call that adds no pressure do not trigger a full
collection.

If growth continues, one synchronous **unlimited** pass drains all pending
cycle work and deferred destruction, including work created during cleanup.
It also returns eligible empty storage using the forced trim path. Live
references and requests still owned by their transport remain valid.
The frame time hint and ordinary page count do not limit this pass. A long
script defers the check until it returns or suspends. The extra work can
lengthen that call. There is no background thread or collection inside an
allocation. Omitting frame calls also stops trend sampling.

Private [job runtimes](Jobs.md#worker-memory-and-collection) schedule their
own cleanup after publishing results.

An emergency can happen at most once between ordinary frame calls across
the whole runtime. It preserves the learned allowances. The next ordinary
sample includes the queues drained early so the controller can learn the
arrival rate. A sample with early releases counts as one release opportunity
even if the ordinary call also releases work. The frame report counts only
work done by the ordinary call.
A successful explicit `CollectGarbage(true)` resets the history. Automatic
emergency collection also retries smaller batches when the traversal buffer
cannot grow. If a single graph still cannot fit, it leaves that graph queued
for a later attempt and preserves the script result.

## Two sample frame loops

[Basic mode](../Samples/neocore/minigame/main.cpp) calls `CollectGarbage()`
once after updating or resuming all three instances. [Motion mode](../Samples/neocore/minigame/replay.cpp)
collects once after both bodies and sums the returned work count.

```cpp
const auto work = runtime->CollectGarbageForFrame();
releasedUnits += work.processedUnits;
```

Both run the same adaptive controller. The motion script advances by a
fixed simulation step. It has no wall-clock deadline, so it passes no time
hint. On a paced renderer, supply only the measured time remaining in the
current frame. The result counts deferred release units, not objects, graph
visits or returned pages. A motion run that only changes vectors can report
zero units. The [CLI regression](../Tests/neocore_minigame_cli_regression.py)
replaces a list 1,600 times per body in each of the first two frames. The
remaining 118 frames allow the queue to drain. The test compares the first,
peak and final frame allowances. It requires an increase under pressure,
a later decrease and zero queued release units before forced cleanup.

At unload, detach callbacks first, then destroy instances and release the
program before the final forced collection. A program factory may be released
earlier when instances retain its implementation. Check `HasPendingWork()`
afterwards. A live reference can keep a list out of the queue entirely, so the
isolated motion test also checks `GetObjectStats().lists.Outstanding()`.
A runtime shared with other live scenes may still have outstanding lists.

When the runtime itself is destroyed, it releases its suspended coroutine frames,
including self-references and cycles between coroutines. Teardown releases the
strings and requests owned by those frames and returns their execution slots
without a final `CollectGarbage(true)`. If multiple VMs use the same execution
context pool, each VM returns its own slots. Coroutines in another VM can resume
with their saved state intact. Returned slots can stay in a pool page for reuse
until the page is trimmed or the pool is destroyed.

## Migrating existing hosts

Replace the former pair `CollectCycles(force)` and `TrimMemory(force)` with
one `CollectGarbage(force)`. Both phases are private. Calling the new method
twice can spend two frame allowances. The C++ and C# method returns `void`.
Rebuild C++ hosts with the updated headers and library.

| Previous use | Current API |
| --- | --- |
| Process one frame | `runtime.CollectGarbage()` |
| Finish outstanding work during scene unload | `runtime.CollectGarbage(true)` |
| Check remaining object work | C++ `runtime.GetCollectionStats().HasPendingWork()` or Unity `program.HasPendingCollection` |
| Inspect the last page return | C++ `runtime.GetCollectionStats().lastTrimmedBytes` |
| Count roots across several calls | Subtract two C++ snapshots of `candidates` |
| Drive collection from C | `NcProgramCollectGarbage(program, force)` in [ABI 5](../Unity/NeoCore/README.md#scheduling-vm-collection-with-abi-5) |

### HTTP request cleanup

HTTP completions belong to the instance that submitted them. Dropping an
instance discards its completed requests. Later responses go to a separate
queue for the VM thread. Each discarded response costs one collection unit.
`CollectGarbage(true)` drains the ready responses without waiting for network
I/O or invoking script callbacks. Live instances keep their own callbacks
until they call `wait()` or `system.async_poll()`. The host should continue
regular collection after a scene change because responses may arrive later.

HTTP submission, dispatch, waiting and collection also check queued deadlines.
An expired request leaves the send queue and enters its owner's completion
queue, or the orphan queue if the owner is gone. A collection step checks
up to its work budget of expired entries. Forced collection can reclaim
expired orphans even while the HTTP thread is blocked on another transfer.
Collection never invokes script callbacks or cancels an active send.

A request can capture its own handle in its callback. Dispatch and disposal
both release the stored callback before dropping the queue's reference to
the request. A running callback owns its closure until it returns. A retained
handle keeps the same `wait()` result after dispatch (`true` for a transport
result, `false` for queue expiration). The queue releases the handle and
its captures.

At runtime shutdown the VM cancels the active transfer and skips queued
requests, including any request already taken from the queue but awaiting
transport registration. After joining the HTTP thread, the VM releases
these requests and any unclaimed completions on the VM thread without
calling script code. The process-wide `GetAllocationStats().asyncs` count
continues to include requests belonging to other live runtimes.

### Pending work and page trimming

`HasPendingWork()` only covers object work. A previously emptied page can
become eligible later when its hold time expires. Keep calling the collector
every frame even when that predicate is false. Avoid draining the backlog in
a frame loop. If deferred destruction is enabled, a host that stops calling
the collector can retain ordinary objects and resources reachable through
them. Keep the default release policy for resources that need immediate
cleanup at the last reference.

The runtime stores the hold time in signed 64-bit milliseconds. For example,
`runtime.SetEmptyPageHoldSeconds(30.0f * 86400.0f)` keeps empty pages for
30 days. Finite values above the storage limit saturate at the maximum.
Passing NaN leaves the previous setting unchanged.

To keep empty pages available for reuse until a forced trim, pass
`std::numeric_limits<float>::infinity()` in C++ or `float.PositiveInfinity`
in C#. Object collection continues, so the pool may retain more memory.
Set a finite hold time to resume ordinary page returns. Both
`CollectGarbage(true)` and [emergency collection](#emergency-collection)
can still return empty pages, regardless of the hold time.

Each pool keeps a table of pointers to page headers. When the table fills,
the pool doubles its capacity up to the slot or container limit. Only the
pointer table grows in advance. The pool allocates page data on demand.
Growing the table leaves existing objects and page headers in place.

Trimming releases empty page data and links the detached headers through
their existing pointers. Returning a page does not grow a free-slot table.
A pool that reaches the same page count again can reuse those slots without
growing the pointer table. The retained headers and pointer table
are excluded from both `poolBytes` and `lastTrimmedBytes`.

Ordinary collection leaves execution stacks available for reuse. Forced
collection returns empty execution context pages and releases the stack
buffers of idle contexts on partially occupied pages. It never trims the
stack of a running or suspended context. `lastTrimmedBytes` counts the
pages returned. The separately allocated stack buffers contribute to
`GetAllocationStats().poolBytes`. See [suspension and lifetime](Embedding.md#suspension-and-lifetime).

## Avoiding unnecessary traversal

Source compilation and validated image loading derive the same acyclic
classification from the type registry. Host-created values and JSON use
the same rule. A map of records containing lists of numbers cannot form
a reference cycle. The collector can skip it even inside a list or a
record. Recursive types, functions with possible captures, coroutines
and unknown layouts keep the conservative traversal path. Reads of lists,
records and maps with an acyclic layout skip the global path lookup.

The VM counts direct global references to maps, lists, records, closures,
coroutines and requests. It also remembers paths observed while reading a
record field, a list element or a map value. For example, if `game` is a
global record, `game.units.len()` establishes that the record owns the list.
Dropping the temporary list reference does not make the collector walk all
rows, even if a row can hold a callback. A local alias or function argument
can carry the same list. Further reads, including `foreach` over
`root.kids`, can extend the path to deeper children.

A write to a record with a known path to a global can establish a path
through the destination field. Consider a game that swaps two buffers
at the end of each frame.

```c
list<Unit> saved = game.current;
game.current = game.next;
game.next = saved;
```

The first write leaves both fields pointing to the same list. The VM
remembers that list through `current`. Overwriting `next` then leaves
the new path intact and records the saved list through `next`. The frame
collector can skip both lists without the script reading either field
again. Clearing the last link still allows the collector to reclaim a
detached cycle.

When a whole record enters a global, a reachable record field, a list
or a map with a known global path, the VM checks the record's immediate
reference fields that may participate in cycles. It does not descend into
nested records or scan collection contents. Inserting a row with only null
references into a list or map requires no path entry for that row.

An unread child can still be visited. A known live object is skipped as
a candidate or a previously unseen child. Its outgoing references
still keep its children alive. Previously visited edges in a paused traversal
retain their normal accounting.

If a frame reads `game.units` and then removes a shot from `game.shots`,
the collector can still skip the units. A write drops the recorded link
only for the child that lost its reference through that parent. Dropping
the last direct global reference also breaks paths through that object.
Neither operation walks the subtree. A subsequent check follows the
recorded parents up to a global or a broken link. Checks that share an
ancestor can reuse either outcome. Removing a leaf that has never served
as a recorded parent keeps every other cached check valid.

For example, after a script walks a chain in `queue`, it can prepend a
node with `queue = [Node(5, queue)]`. The old head loses its direct global
owner before the VM observes the new link to it. During frame collection,
the first check that encounters the break records it along the path.
Subsequent checks stop at the recorded failure. Checking the whole chain
then takes linear work while the paths stay unchanged. The same rule
applies when the script moves the chain to a local and walks it there.

A broken path means the collector must still consider the object for
cycle detection. It does not prove that the object is unreachable.
When a read reconnects a parent or the parent becomes a direct global,
the VM discards any cached failures that could hide the restored path.
It can reuse the existing links below that parent.

Consider a chain of nodes below a global. Each node has a list of effects
and each effect has children. After a read of those children, replacing
the effects list breaks paths through the old list. The node itself
remains reachable if its path was verified just before the change. The VM
keeps that result and confirms more ancestors as later reads need them.

When the old list releases an effect, the effect's recorded parent slot
already has a different generation. The VM retires the effect's slot
without discarding the node's check a second time. This also works when
another list has already reused the old slot. A walk that replaces each
node's effects can therefore reuse nearby checks on later passes. Detached
cycles remain eligible for collection.

The VM carries one verified ancestor across a change. Alternating edits
on two independent deep chains can still require repeated walks back to
their respective roots.

The VM records one path per observed object. If an object has several
owners, removing the recorded one can cause extra traversal until a read
establishes another path. The [path table](TypedStorage.md) holds no
references and cannot delay destruction. Deferred destruction and
validation of captured functions still inspect the necessary values.

| Operation | Lifetime effect |
| --- | --- |
| `record.field = null`, `m.clear()` or `items.resize(0)` | Keep the container and release detached children. Their cycles can become candidates. |
| `m.remove(k)` or `m[k] = null` | Release the old value. Only removal deletes the key. |
| `m = null`, `m = {}` or `items = []` | Drop one direct owner of the old object. A replacement starts with its own ownership. |
| A second global refers to the same object | The object remains directly owned until the last global releases it. |
| Host write, reset or instance destruction | Account for each affected slot. Other instances and retained host values keep their references. |

## What a slice does

1. Each candidate is a link in its own type's queue. A decrease that leaves a
   positive reference count registers a possible cycle. Empty containers and
   objects that have never stored a container child skip registration.
   A temporary copy passed to `coroutine.resume` or `coroutine.status` can
   skip registration when the [caller still owns the same task](TypedStorage.md).
   An existing ticket stays queued.
   An ordinary call selects up to the largest of 16 roots, 2% of the queue
   and 120% of [estimated arrivals](#6-resumable-graph-traversal), rounding
   up and subject to the remaining traversal allowance.
   When both groups have candidates, ordinary containers and native roots
   (coroutines and asynchronous requests) take turns starting a batch.
   Each group rotates through its own queues. If the native queues empty
   with both root slots and traversal work left, ordinary roots use the
   remainder in the same call. A suspended pass or sweep resumes before a
   new batch starts.
2. Gray traversal counts incoming edges from the visited graph. It scans an
   object once and counts repeated references individually. For instance,
   two slots pointing at the same child count as two incoming edges.
3. A native root or an object whose reference count differs from its internal
   incoming count seeds black traversal. This traversal keeps all descendants
   of those objects alive. Fully examined live collection tickets can retire.
4. Between calls, graph entries are borrowed. Before a visited object loses a
   potentially counted internal edge or its storage can return to a pool, the
   collector cancels the scan, clears marks and restores selected candidates.
   Only a slot in the worker's globals or current execution stack qualifies
   for the external-alias shortcut. The same instructions also write record
   fields, list elements, closure captures and shared cells. These slots can
   hold edges that the scan already counted. Moving a list to a different
   owner can leave its reference count unchanged while removing such an
   edge. The scan must discard the old count before classifying the list.
   A decrement that leaves a positive reference count is also safe when no
   incoming edge has been counted for that object. If the scan can continue,
   a visited object that loses a reference between slices keeps its ticket
   for another pass even if it is subsequently marked black. A new edge
   added after the scan visited its source can hide the loss of the last
   external owner from the current count. The same applies during the gray
   scan to an object it has not visited yet. The count can miss an edge that
   was skipped through a global path and then lost that path.
   A changed version on a partially scanned container invalidates the slot
   index after a rehash or reorder. The collector checks reference counts
   again before committing the white group. The same recovery path handles
   failed work-list growth.
5. The final check and acquisition of one temporary reference per unreachable
   object happen together. From this point the group is committed. The
   collector clears outgoing edges in slices while every member is pinned.
   Releasing an edge to a surviving object can create a fresh candidate.
   After **all** internal edges are gone, a second series of slices drops the
   temporary references and returns the objects. Reversing this order could
   leave an unprocessed member pointing at recycled storage.
6. Ordinary zero-count values normally drain an allocation-free destruction
   stack immediately. Opting in places eligible containers in an allocation-free
   FIFO queue so newer arrivals cannot indefinitely postpone older entries.
   The collector stores the current parent and slot separately so
   that newly detached children cannot overwrite the parent's progress.
   A typed record whose layout has no owned fields returns synchronously
   on its last release, even with deferred destruction enabled. The same
   rule covers inline records and records with a separate payload buffer.
   A string field requires release even when the string is currently null.
   Completed graph work and pending destruction take turns when both are
   available. Children detached by a cycle sweep can also enter this queue.
   VM shutdown finishes committed groups and drains this queue before freeing
   pool storage. A suspended scan can instead discard its temporary marks.

The allowance is a **work estimate**. Each selected root, object visit, seed
check, potential record edge, list slot, hash bucket, closure capture and
release position consumes work. The final slot can finish its object in the
same unit. A bucket can own both a key and a value. A list holding a plain
record still takes work to visit. Releasing its last reference also returns
the record during that visit, without scheduling a second queue entry.
The number of objects destroyed in a call can therefore exceed the work
allowance. Slot types, destructors and allocator behavior change the duration
of each unit.

There is no strict millisecond ceiling. Final group validation, pinning and
mark cleanup, invalidation and native cleanup can scale with the graph.
During ordinary collection each native root starts a separate synchronous
pass. Its traversal and sweep count against the work allowance. Another
native root can start in the same batch only if both work and root slots
remain. For example, a batch with 16 root slots that finishes its only
coroutine can select up to 15 ordinary roots with the remaining work. If
the coroutine uses all the work, ordinary roots wait for the next call.
The ordinary pass can pause and resume even when it follows a native pass.

When an ordinary collection first encounters a coroutine in a native graph,
it looks up the owning worker by ID. Only that worker's current, main,
registered and waiting contexts need to be checked. The search through
waiting parents is bounded by the resume depth. If the owner has been
destroyed or reset, normal reachability checks still apply to the coroutine.
Forced collection keeps the existing batch scan of all workers.

A sliced walk encountering a native child queues it as a root and
treats references from that child as external. Its own pass follows the
complete reachable graph, including any cycle crossing the boundary.
A large graph reachable from the native root can still cost a full
synchronous walk. Allocating or growing traversal storage can also cost
more than ordinary visits.
Repeated restarts on a changing graph increase the next traversal allowance.
Finishing a large pass in one call can still be expensive, even if every
object is live. If `restarts` keeps climbing while a backlog persists, use
a quiet scheduling point or a forced pass outside gameplay.
One ordinary trim can timestamp multiple newly empty pages before releasing
up to the page allowance.

## Reading the counters

`GetCollectionStats()` snapshots one VM. Use differences of cumulative fields
across a frame. The process-wide allocation totals have a different scope.

| Field | Interpretation |
| --- | --- |
| `candidates` | Newly popped roots reported by completed slices. Resuming a pass does not count its roots again. |
| `objects` and `slots` | Gray visits and traversal positions. Retries can visit the same object again. Slot counts cover graph inspection, excluding sweep and destruction. |
| `restarts` | Invalidated scans, including allocation rollback. |
| `unreachable` | Objects committed for cycle reclamation. Some can still be pinned while a sweep is in progress. |
| `destroyed` | Cumulative container destruction operations through the collector and destruction queues. Scalar releases and pool page returns have separate lifetimes. |
| `pendingCandidates` | Roots currently waiting in the intrusive queues. |
| `inProgress` | An unfinished graph pass or completed requests awaiting disposal after their owner was dropped. |
| `pendingDestruction` | Queued zero-count containers plus a partially processed parent. |
| `emergencyCollections` | Completed automatic full collections since VM creation. Explicit forced calls do not increment it. |
| `lastTrimmedBytes` | Empty pool page bytes returned by the latest trim, including an emergency trim. Zero on an idle trim. Excludes object payloads and traversal storage. |
| `scratchBytes` | Heap capacity in bytes of the traversal buffer and global path table. Excludes the 16 entries inside the VM and pool counters. |

### Object counts by kind

C++ hosts can read `Runtime::GetObjectStats()` or `Program::GetObjectStats()`
on the VM owner thread. Both return a snapshot of the same shared VM.
Each `ObjectCounts` entry reports cumulative `created` and `destroyed` counts
since VM creation, including reuse of a pool entry for a new object.
`Outstanding()` is their difference. It includes objects still in use,
objects awaiting destruction and objects that a cycle pass has yet to release.
`pendingDestruction` counts zero-reference objects on the deferred queue,
including a parent paused partway through releasing its fields. Sum this
field across kinds to recover `GetCollectionStats().pendingDestruction`.

| Entry | Objects counted |
| --- | --- |
| `plainRecords` | Typed records with no owned fields, including vector and quaternion fields |
| `ownedRecords` | Typed records with any owned field, including strings, collections and nested structs |
| `lists` | Ordinary lists with a fixed element layout |
| `cells` | Cells for captured variables |
| `maps`, `sets`, `closures` | Other containers eligible for deferred destruction |
| `arrays`, `strings`, `nativeFunctions` | Arrays, string objects and native function or property objects |
| `coroutines`, `modules`, `asyncs` | Coroutines, VM workers and asynchronous requests |

For a per-frame count, subtract the previous snapshot's cumulative fields.
Read pending and outstanding counts directly. For example, given a
`NeoCore::Runtime& runtime` and a saved `NeoCore::ObjectStats previous`,

```cpp
const auto now = runtime.GetObjectStats();
const auto created = now.plainRecords.created - previous.plainRecords.created;
const auto released = now.plainRecords.destroyed - previous.plainRecords.destroyed;
const auto queuedLists = now.lists.pendingDestruction;
previous = now;
```

A record held by a queued list still has a reference. It contributes to
the record's outstanding count while only the list contributes to the
pending count. Returning an object to a pool and returning an empty page
to the operating system are separate events.

## Examples and checks

- [Console cycle graph](../Samples/neocore/scripts/cycle.nc) leaves its last
  ring detached. [The console host](../Samples/neocore/main.cpp) simulates
  frames and checks for completion.
- [Pool diagnostics](../Samples/neocore/ConsoleDiagnostics.h) build a cyclic
  graph and then a separate acyclic record list. `neocore --pooltrim-check`
  verifies that both take multiple steps and covers page return independently.
- The [mini game](../Samples/neocore/minigame/main.cpp) and
  [motion replay](../Samples/neocore/minigame/replay.cpp) use one runtime
  per scene and update several instances before collecting.
- [Unity demo](../Unity/com.neocore.unity/Samples~/Basic/NeoCoreDemo.cs)
  configures its program in `Boot`, calls `CollectGarbage()` in `Step` and
  forces cleanup after disposing its instance in `Teardown`.
- [GC regressions](../Tests/neocore_gc.cpp) exercise allocation failure,
  nested ownership, candidate deduplication, mutation while paused, forced
  resumption, wide collections, image layouts and shutdown during a sweep.

## Measurement method

The measurements below cover the seven implementation stages before
the public API consolidation. Fixed budget values in these historical results
describe those builds. Use [adaptive release](#adaptive-release) for current
scheduling. The focused driver exercises individual VM
phases to isolate their cost. Host examples use the combined call.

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
retrying a smaller group or propagating the exception. The destruction stack reuses links in detached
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
Callable fields and closure captures remain traceable. Source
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
values. Scratch space is separate from pool bytes. Forced trimming can
return the unused tail of the global path table even when a global object
survives. It retains slots referenced by unchecked links and does not move
live slots. Forced trimming also releases
idle traversal buffers larger than 64 KiB. The current API reports pool
bytes separately through `lastTrimmedBytes`. The destruction stack already uses object links.

A 5,001-object cyclic graph verifies counters and buffer reuse followed by
release on forced trim. Runtime and program statistics agree. Release CTest
passed 96/96.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| live | 75.80 (74.80–76.70) | 76.60 (75.90–77.30) | overlap |
| dead | 324.80 (321.00–331.50) | 328.20 (321.10–332.00) | overlap |
| record | 62.20 (60.80–62.70) | 60.70 (57.50–62.90) | overlap |

## 6. Resumable graph traversal

Both ordinary collection APIs share a graph controller per VM. It adjusts
two quantities independently of deferred release and page trimming.

- **Root count.** Before each call, compare the waiting roots, including
  those held by a suspended pass, with the total remaining after the last
  call. Count positive growth as arrivals. This avoids counting roots
  returned by a cancelled scan twice. If deferred destruction takes the
  turn while candidates are waiting, carry that call's arrivals into the
  next graph sample. Still record the remaining roots after each call so
  the next sample counts only new arrivals. An idle call with no arrivals
  contributes a zero sample.
  Move the estimate 1/16 of the way toward each sample, rounding the change
  up in magnitude. The next batch uses the largest of 16, 2% of queued roots
  and 120% of estimated arrivals per graph turn, rounded up.
  For example, at 200 new roots per frame with alternating release and
  graph turns, the estimate converges to 400 roots per graph turn. The
  arrival target then allows 480 roots, subject to the traversal allowance.
  A frame that only releases objects still does no graph traversal.
- **Traversal work.** Start at 1,024 units. Each root selection, object visit,
  seed check, list element, potential record edge, capture or hash bucket
  costs one unit. Save the phase, object and slot across calls. After doing
  graph work, double the allowance if an unrestricted pass remains unfinished
  or restarts during the call. Retrying smaller batches after an allocation
  failure does not by itself increase the allowance. Using the entire
  allowance with roots still waiting also triggers an increase.
  Growth saturates at `SIZE_MAX - 1` because `SIZE_MAX` denotes forced work.
  Completing a pass preserves the learned allowance. When no roots or pass
  remain and at least 20% was unused, reduce it by 10% toward 1,024.

An explicit forced collection resets both estimates. An emergency preserves
them. Neither scheduling path guarantees the duration of a frame.

A suspended pass owns no raw object lifetimes. Removing a potentially counted
edge or detaching the object cancels the pass before reuse. A changed structural
version invalidates a partially scanned container. The collector counts incoming
edges and rechecks real counts before committing the white group. A new external
owner can therefore keep it alive. Frequent mutation can cause restarts.

If the script changes a counted edge on each frame, each unfinished walk
has already increased the next traversal allowance. Cancelling the walk
restores its candidates and keeps that larger allowance. This lets a
fixed graph eventually fit in one call, which can make that call more
expensive. Restarts alone do not trigger an [emergency collection](#emergency-collection).
Continued growth of allocations and the same overloaded queue can still
trigger an unlimited pass at the next safe return to the host.
`CollectGarbage(true)` completes all pending work without a budget.

For precise queue state use `GetCollectionStats().HasPendingWork()`.
A unit budget cannot guarantee a frame duration. Final validation and pinning
are atomic. Only a pass rooted at a coroutine or async object needs synchronous
native classification. A sliced pass queues such children separately.

The historical driver requested 1,024 units. This reduces the longest calls at the cost
of some total time. Release CTest passed 96/96. The 28 functional samples,
debug checks, 24 compiler errors, nine untimed benchmarks, pool diagnostics,
C bridge and managed smoke passed. The C# demo ran against test stubs using
PowerShell Roslyn. The Unity Editor and .NET SDK were unavailable. Those runs used ABI 4. Current Unity bindings require ABI 5.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| live | 77.00 (76.10–78.70) | 86.20 (84.70–86.80) | higher |
| live_peak | 29.00 (28.10–30.90) | 10.60 (10.30–11.00) | lower |
| dead | 323.70 (313.00–329.30) | 347.90 (338.60–360.80) | higher |
| dead_peak | 323.70 (313.00–329.30) | 218.40 (209.10–230.20) | lower |
| record | 61.50 (57.90–62.10) | 63.50 (56.20–64.80) | overlap |
| record_peak | 36.40 (32.90–36.90) | 12.30 (10.50–12.50) | lower |

## 7. Releasing edges and deferred destruction

With 1,024 work units, the benchmark now spreads removal of internal references
and final destruction across calls. The wide case opts into deferred ordinary
destruction. The other cases use the default synchronous last release.
The changing total time shows the cost of saving progress and processing
separate queues. The peak rows measure the longest call of each selected
sample, excluding any unrelated host work.

Release and Debug CTest each passed 96/96. Focused checks include an interrupted
retry, a new external owner, rehash during a scan, suspended sweeps, forced
cleanup, VM destruction while paused, partially drained list and hash storage,
and live values shared with unreachable cycles. The console cycle sample
completed in 33 calls. The untimed pool diagnostic used 17 calls for 513
unreachable objects and 24 calls to release a 2,048-record list at 256 units.
These are sample-specific observations. The 28 offline samples, debug checks,
24 compiler errors, nine benchmark checks, C host, managed wrapper and sample
step and teardown passed on Windows. A Linux x64 cross-compile covered the
changed translation units, samples, tests and C99 smoke. Linux execution and
Unity Editor or Play Mode verification remain untested.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| dead | 347.10 (344.60–369.90) | 392.60 (390.60–394.90) | higher |
| dead_peak | 218.20 (216.10–231.20) | 116.70 (115.70–119.60) | lower |
| wide | 550.00 (466.20–596.40) | 783.00 (733.20–846.90) | higher |
| wide_peak | 549.90 (466.10–596.40) | 17.00 (15.40–27.40) | lower |
| live | 87.60 (86.60–89.00) | 85.80 (84.40–86.40) | lower |
| live_peak | 11.60 (11.00–12.20) | 11.40 (10.50–11.50) | overlap |

## Full series comparison

This is a separate alternating run of the original `b45cb16` libraries
and the final driver settings described above. Live-graph deduplication
dominates the repeated ring cases. The total cost of the detached ring rose
by 12.9% and wide destruction rose by 7.9%. Their longest calls decreased by
64.8% and 97.7%, respectively. These are focused workloads on one Windows
machine. They do not predict a game's frame rate.

| Case | Previous µs | Current µs | Ranges |
| --- | --- | --- | --- |
| live | 4338.00 (4259.00–4390.30) | 85.60 (84.90–86.90) | lower |
| live_peak | 32.90 (32.00–36.80) | 11.50 (11.00–11.80) | lower |
| record | 13436.60 (13240.20–13446.40) | 64.20 (62.90–67.30) | lower |
| record_peak | 130.70 (120.10–136.60) | 12.50 (11.50–13.00) | lower |
| dead | 365.50 (356.50–388.60) | 412.80 (395.00–424.60) | higher |
| dead_peak | 365.40 (356.50–388.50) | 128.60 (116.30–132.90) | lower |
| empty | 2766.30 (2503.50–2950.90) | 0.10 (0.00–0.20) | lower |
| wide | 784.50 (753.70–804.10) | 846.10 (818.80–882.80) | higher |
| wide_peak | 784.50 (753.70–804.10) | 18.20 (17.10–21.50) | lower |

The [standard eight cases](../Samples/bench/bench.nc) ran separately with
`Tools/bench/measure.py` on the Intel Core Ultra 7 255HX. Each run used one
warmup round and five alternating rounds, Release, HTTP off, IPO off, and no
debug metadata. All checksums matched. The sum of medians was 538 ms before
and 537 ms after. All eight ranges overlap. The natural Clang Fast dispatch
offsets were +16 and +32 bytes within a cache line, verified from the loop
load and back edge in the disassembly. The standard suite provides no clear
evidence of an overall speed change.

| Case | Before ms (range) | After ms (range) | Checksum |
| --- | --- | --- | --- |
| loop_sum | 119 (118–120) | 120 (120–121) | 12497500 |
| float_math | 159 (159–159) | 159 (159–160) | 21666 |
| func_call | 91 (90–94) | 91 (91–92) | 12502500 |
| fib_recursive | 60 (58–62) | 59 (58–62) | 2178309 |
| array_rw | 24 (24–24) | 24 (24–24) | 25493856 |
| map_str | 25 (25–26) | 25 (25–25) | 90000 |
| string_ops | 30 (29–30) | 30 (29–30) | 438890 |
| particles | 30 (29–30) | 29 (29–30) | 10461222 |

## Lifetime and scheduling checks

Each comparison below uses the preceding implementation and one change, Windows
x64 LLVM-MinGW Clang, C++11, Release -O3, IPO off, no debug metadata. Each process
warms up once and reports the best of five trials. After a warmup round the two
executables alternate order for five rounds. Values are medians in microseconds
with the full range. Overlapping ranges are inconclusive. Natural Fast dispatch
offsets come from the interpreter loop disassembly. Placement can affect timings.

### Suspended frames after unloading a program

On first resume a coroutine retains its compiled program. This keeps the saved
slot types and call windows available even when a deferred record outlives its
worker. Completion or pool return releases that reference after frame cleanup.
Main contexts borrow their worker's program. The GC regression drops ten programs
with suspended coroutines, forcing collection after each drop. Both list and
coroutine counts return to baseline each time.

For timing, keep the program alive in both versions so both have valid metadata.
Creating and running 500 instances with two yields, dropping each and forcing
collection took 850.0 (819.2–877.3) before and 846.1 (824.9–851.8) after.
Both destroyed 1,500 containers with zero lists left. Offsets +16 and +32.
The ranges overlap.

### Reads during a pass

With the default budget, 120 calls reading a 10,000-row global by argument,
each followed by one ordinary collection, restarted the scan 119 times before
and zero times after. Including a final forced drain took 618.3 (613.2–619.4)
and 507.4 (492.8–513.9). Both returned 1,200,000 rows in aggregate and
reclaimed the two disconnected cycle members. Offsets +16 and +32.
A separate 64-unit regression requires reclamation during ongoing reads and
checks a last external release after black seeding.

### Deferred queue fairness

At a budget of 16, enqueue a parent holding a live child, then add 16 empty
lists before each of 1,000 ordinary calls. The child lost the parent's
reference in the first call with FIFO. With the former stack the reference
remained until arrivals stopped. The test also checks allocation-free enqueue.
Across 16,002 destructions including a final drain, the direct VM driver took
374.9 (371.0–380.6) before and 383.7 (376.1–390.0) after. The ranges overlap.
No bytecode executed. The synchronous destruction stack still drains depth first.

### Mixed ordinary and native roots

A 65,536-row list and an independent suspended coroutine previously consumed
131,076 traversal slots in the first call. At the former default 8,192-unit budget the
first call now visits 8,190 slots. Across all calls both versions visit 131,076
slots. Timing only the first ordinary call gave 567.9 (531.4–582.0) before and
32.6 (31.9–38.4) after. Offsets +48 and +32. This measures the distribution of
work across frames. The tests also cover an asynchronous child reached from a
list and subsequent forced collection of the child's cycle.

The [GC regressions](../Tests/neocore_gc.cpp) check that repeated status
queries and resumes of a suspended task retaining 2,048 rows visit no
additional graph objects or slots. They also drop the original owner during
execution and collect a self-cycle after the task yields. A mixed workload
creates ten coroutine cycles and ten list/closure cycles per frame for
500 frames, then drains both queues without forcing collection. A separate
test drains 32 list cycles and 32 request cycles in four ordinary calls.
The captured-task regression resumes a coroutine held directly by a closure
or in a captured list while creating 100 unreachable closure cycles each
frame. It checks that the cycles do not accumulate after warmup. Request
tests also cover exhausting either allowance before ordinary work can start.

## Combined regression and benchmark results

The eight follow-up changes cover frame lifetime, safe alias release, FIFO
cleanup, native scheduling, [Unity teardown](Unity.md#basic-demo-teardown-check)
and [JSON construction and ownership](JSON.md#decoder-cleanup-measurements).
A separate mixed-cycle check ran 40 iterations with budgets from 1 through 9,
alternating immediate and deferred release. Each suspended coroutine retained
a list of records referring back to the coroutine. Ordinary calls drained all
120 members, and the list and coroutine counts returned to baseline.

The Windows Debug and Release builds each passed 96 CTest cases, including
the debugger, editor protocols and Unity C bridge. Each console passed the
28 functional samples with and without debug metadata, the compiler error
suite, checksum checks and pool trimming checks. The managed checks used
platform stubs. The changed VM, runtime, JSON and test sources also compiled
as C++11 objects for x86-64 Linux.

The [standard suite](Benchmarking.md) compared the final code with
`196bb4f` on Windows x64, Release -O3, IPO and console HTTP off, with no
debug metadata. Both Fast loops start at +48 in their cache lines, verified
from the instruction load and loop back edges. One warmup round preceded
five alternating rounds. All checksums matched. The sum of medians changed
from 536 to 534 ms. All ranges overlap, so no general speedup is established.

| Case | Original ms (range) | Revised ms (range) | Checksum |
| --- | --- | --- | --- |
| loop_sum | 119 (119–120) | 120 (119–120) | 12497500 |
| float_math | 159 (157–159) | 158 (156–159) | 21666 |
| func_call | 91 (90–100) | 90 (88–91) | 12502500 |
| fib_recursive | 60 (58–63) | 59 (57–59) | 2178309 |
| array_rw | 23 (23–26) | 24 (24–24) | 25493856 |
| map_str | 25 (25–25) | 25 (25–25) | 90000 |
| string_ops | 30 (29–30) | 29 (29–30) | 438890 |
| particles | 29 (29–30) | 29 (29–30) | 10461222 |
