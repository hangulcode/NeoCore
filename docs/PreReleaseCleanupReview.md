# Pre-release compatibility and complexity cleanup review

Status: review and proposed removals only. No runtime behavior has been changed by this commit.

## Project policy
NeoCore has not been released. Do not preserve compatibility with old compiled images or obsolete debugger request shapes solely for legacy users. Keep correctness, supported-platform behavior, and current DAP/LSP interoperability. Do not remove performance optimizations without benchmarks.

## Remove (implementation + tests + documentation)
1. **Compiled image 0168 fallback (NC-048 follow-up).** Current image format is 0169. Reject 0168 images rather than maintaining a legacy writable-capture interpretation. Remove the `NEO_VER_0168` compatibility path and any loader branch that accepts 0168. Update README and StaticTyping docs; replace legacy-load tests with explicit rejection tests. Preserve correct closure capture semantics for current images.
2. **Legacy DAP `setBreakpoints.lines` support (NC-051).** Accept only the current `breakpoints` array. Remove the legacy request parser, associated regression coverage that expects acceptance, and outdated documentation. Preserve normal DAP error handling and current breakpoint behavior.

## Simplify only after checking semantics and test coverage
3. **Runtime call-stack diagnostic formatting (NC-045 follow-ups).** Recent changes add whole-frame budgeting, middle-frame omission counts, and inner/outer frame preservation. Review whether a smaller bounded formatter can retain the essential error reason, location, UTF-8 integrity, and a clear truncation indicator. Do not weaken memory-safety bounds or discard structured stack frames.
4. **Closure capture synchronization (NC-048).** Review the extra writable-capture metadata, mutable slot layout, and box-version checks for measurable value. Keep reentrant/recursive/coroutine correctness and retain optimizations when benchmarks justify them; remove legacy image handling separately.
5. **Editor recovery/Hover (NC-013).** A recent commit consolidated parser recovery flags into `EditorHover` mode. Check for remaining duplicate recovery paths, but retain useful hover behavior on incomplete documents.

## Keep
- NC-028 signed backward-branch offset fix for 32-bit targets.
- NC-059 iterative logical-expression rendering to avoid native stack exhaustion.
- Current Windows/Linux filesystem case semantics and non-ASCII paths.
- Current DAP/LSP standards-compliant behavior.
- Bounded error formatting and correctness fixes in math, JSON, and strings.

## Acceptance criteria for follow-up code cleanup
- No acceptance of pre-0169 bytecode images; current 0169 image round-trips pass.
- DAP current breakpoint requests pass; obsolete `lines` shape is not silently accepted.
- Existing closure reentrancy, coroutine, callback, and GC tests pass.
- Release suites pass on Windows x86/x64 and Ubuntu x64; run targeted debug regressions.
- Document any binary-size, memory, or runtime performance change before removing optimizations.

References: `docs/ScriptStabilityFindings.md` (NC-013, NC-028, NC-045, NC-048, NC-051, NC-059); commits `fd2d312`, `dd7061e`, `30aba93`, `d87e23f`.
