# Runtime changes

## Cycle collection between frames

Fixed a leak when a script creates a cycle after the collector has visited an object and then drops its last external reference between collection steps. The collector can now revisit that object on a later pass. The fix applies to interpreter and JIT runtimes. Existing scripts and hosts need no changes.

## JIT preparation timing

The console now reports `prepare_ms` in `--stats`. Native hosts can read `JitStats::prepareNanoseconds`. The initial successful preparation is recorded per program. The console still defaults to JIT off. See [usage](Runtime.md).
