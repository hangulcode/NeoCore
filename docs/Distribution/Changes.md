# Runtime changes

## JIT preparation timing

The console now reports `prepare_ms` in `--stats`. Native hosts can read `JitStats::prepareNanoseconds`. The initial successful preparation is recorded per program. The console still defaults to JIT off. See [usage](Runtime.md).
