# PCRE2 integration

NeoCore embeds the 8-bit library from [PCRE2 10.50](https://github.com/PCRE2Project/pcre2/releases/tag/pcre2-10.50).
The SHA-256 of `pcre2-10.50.tar.bz2` is
`7fab184d17d8f24f52deb4eb3782af7484541913cbc75295c5d292b1cf9e1a1d`.

The bundled C sources and headers come from the release's `src` directory.
Copy `pcre2.h.generic` to `pcre2.h` and `pcre2_chartables.c.dist` to
`pcre2_chartables.c`. For `config.h`, copy `config.h.generic` and define
`HAVE_STDINT_H`, `SUPPORT_PCRE2_8` and `SUPPORT_UNICODE` to `1`.
JIT stays disabled. Apply the [local table correction](#local-table-correction-for-imp-141)
below and keep all other upstream sources unmodified.

[NeoRegexVendor.c](../../NeoSource/NeoRegexVendor.c) includes the required C99
translation units. C++11 hosts compiling source directly must compile that
file as C and link it alongside `NeoSource/*.cpp`. CMake and the Windows
static-library project already do so.

[NeoRegexSymbols.h](../../NeoSource/NeoRegexSymbols.h) is shared by the C
implementation and the C++ adapter. It renames the final 8-bit C symbols to
`neocore_pcre2_...` and the internal functions and data to
`neocore_pcre2_private_...`. Include the four UTF-8 tables without a width
suffix when updating the mappings. After a vendor update, run
`neocore_vendor_link` and `neocore_vendor_symbols` to check that a host can
link its own PCRE2 and no original names remain in NeoCore's archives.

Version 10.50 [corrects the optimization of adjacent negated Unicode properties](https://github.com/PCRE2Project/pcre2/pull/1112).
Other combinations still lose matches in 10.50. For example, `\p{Xan}+\P{L&}`
must match `a1` and `\R+\s` must match two line feeds.

[NeoRegex.cpp](../../NeoSource/NeoRegex.cpp) sets `PCRE2_NO_AUTO_POSSESS`
when preparing patterns with Unicode property escapes (`\p` or `\P`), escapes
under `(*UCP)`, or a mix of `\s` or `\S` with `\h`, `\v` or `\R`. This option
applies to the entire compiled pattern. Explicit possessive quantifiers
and atomic groups keep their usual behavior. The existing work and memory
limits apply even when a pattern needs more backtracking.

## Local table correction for IMP-141

In [pcre2_auto_possess.c](pcre2_auto_possess.c), NeoCore changes two
`autoposstab` entries from 1 to 0. The row is the repeated item and the
column is the next item. The affected pairs are `OP_ANY` followed by
`OP_ANYNL` and the reverse. With LF as the default newline, both `.`
(or `\N`) and `\R` can match a carriage return. The repeat must be able
to give it back. The table correction preserves other optimizations in
the same pattern, including `a+` before `b` in `^a+b.+\R$`.

When upgrading PCRE2, check whether upstream handles the overlap in both
orders before reapplying these two changes. Run the [built-in contract
tests](../../Tests/neocore_builtin_contracts.cpp) against the new release.
They check matching, search and replacement on six line breaks and use a
low match limit to catch unnecessary backtracking in the prefix. Evaluate
the separate `PCRE2_NO_AUTO_POSSESS` workaround with and without that
option before removing it.

See [LICENCE.md](LICENCE.md) for the complete BSD-3-Clause WITH PCRE2-exception terms.
