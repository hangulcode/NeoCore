# Pre-release compatibility and complexity cleanup review

Status: image compatibility and breakpoint handling are settled. The remaining items are review proposals.

## Project policy
NeoCore has not been released. Scripts can be recompiled when the bytecode format changes. Keep correctness, supported-platform behavior, and current DAP/LSP interoperability. Do not remove performance optimizations without benchmarks.

## Compatibility decisions
1. **Compiled images (NC-048 follow-up).** The loader accepts backend bytecode version `0185` only. Recompile scripts cached as `0184` or earlier. Test the slot layout of mixed scalar and reference captures in a current image and rejection of the older version separately.
2. **DAP breakpoints (NC-051).** Keep `setBreakpoints.lines` for clients that send line numbers. When both fields are present, `breakpoints` takes precedence, including an empty array that clears the source's breakpoints.

## Simplify only after checking semantics and test coverage
3. **Runtime call-stack diagnostic formatting (NC-045 follow-ups).** Preserve the reason, location, UTF-8 integrity and structured frames. A bounded rendering keeps the innermost frame whenever it fits, with the actual omitted count and the entry frame as space permits.
4. **Closure capture synchronization (NC-048).** Review the writable-capture metadata, mutable slot layout, and box-version checks for measurable value. Keep reentrant/recursive/coroutine correctness and retain optimizations when benchmarks justify them.
5. **Editor recovery/Hover (NC-013).** A recent commit consolidated parser recovery flags into `EditorHover` mode. Check for remaining duplicate recovery paths, but retain useful hover behavior on incomplete documents.

## Keep
- NC-028 signed backward-branch offset fix for 32-bit targets.
- NC-059 iterative logical-expression rendering to avoid native stack exhaustion.
- Current Windows/Linux filesystem case semantics and non-ASCII paths.
- Current DAP/LSP standards-compliant behavior.
- Bounded error formatting and correctness fixes in math, JSON, and strings.

## Acceptance criteria for follow-up code cleanup
- The loader rejects pre-0185 bytecode images and round-trips current 0185 images.
- DAP requests with `breakpoints` and with `lines` both pass, and changing one source preserves other sources' breakpoints.
- Existing closure reentrancy, coroutine, callback, and GC tests pass.
- Release suites pass on Windows x86/x64 and Ubuntu x64; run targeted debug regressions.
- Document any binary-size, memory, or runtime performance change before removing optimizations.

References: `docs/ScriptStabilityFindings.md` at revision `a0579bd` (NC-013, NC-028, NC-045, NC-048, NC-051, NC-059); commits `fd2d312`, `dd7061e`, `30aba93`, `d87e23f`.
