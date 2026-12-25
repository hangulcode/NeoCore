# PCRE2 integration

NeoCore embeds the 8-bit library from [PCRE2 10.50](https://github.com/PCRE2Project/pcre2/releases/tag/pcre2-10.50).
The SHA-256 of `pcre2-10.50.tar.bz2` is
`7fab184d17d8f24f52deb4eb3782af7484541913cbc75295c5d292b1cf9e1a1d`.

The bundled C sources and headers come from the release's `src` directory.
Copy `pcre2.h.generic` to `pcre2.h` and `pcre2_chartables.c.dist` to
`pcre2_chartables.c`. For `config.h`, copy `config.h.generic` and define
`HAVE_STDINT_H`, `SUPPORT_PCRE2_8` and `SUPPORT_UNICODE` to `1`.
JIT stays disabled. Keep the other upstream files unmodified.

[NeoRegexVendor.c](../../NeoSource/NeoRegexVendor.c) includes the required C99
translation units. C++11 hosts compiling source directly must compile that
file as C and link it alongside `NeoSource/*.cpp`. CMake and the Windows
static-library project already do so.

Version 10.50 [corrects the optimization of adjacent negated Unicode properties](https://github.com/PCRE2Project/pcre2/pull/1112).
Other combinations still lose matches in 10.50. For example, `\p{Xan}+\P{L&}`
must match `a1` and `\R+\s` must match two line feeds.

[NeoRegex.cpp](../../NeoSource/NeoRegex.cpp) sets `PCRE2_NO_AUTO_POSSESS`
when preparing patterns with Unicode property escapes (`\p` or `\P`), escapes
under `(*UCP)`, or a mix of `\s` or `\S` with `\h`, `\v` or `\R`. The decision
applies to the entire compiled pattern. Other patterns keep the default
optimization. Explicit possessive quantifiers and atomic groups still work.
The existing work and memory limits apply even when a pattern needs more
backtracking.

When upgrading PCRE2, run the [built-in contract tests](../../Tests/neocore_builtin_contracts.cpp)
with and without this option before removing the workaround. They cover
matching, search, replacement, Unicode escapes and a low match limit on
an ordinary ASCII pattern.

See [LICENCE.md](LICENCE.md) for the complete BSD-3-Clause WITH PCRE2-exception terms.
