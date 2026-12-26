# yyjson

- Version: 0.13.0, https://github.com/ibireme/yyjson/releases/tag/0.13.0
- See [LICENSE](LICENSE) for the MIT license. The hashes below identify the upstream files.
- yyjson.c SHA-256: d2d58ef0a3b2267862dc363832c4f3185fd375aea933d5d3419d1a940d6ece2e
- yyjson.h SHA-256: ef803cda5c06b8962face6dfa39c3284b3bcf3e73f4d7317664690cc779679ca
- The compiler, VM and JSON reader share one build of the portable C implementation through `NeoSource/NeoJsonVendor.cpp`.
- No SIMD-specific flags, platform SDK, dynamic library, or runtime download is required.

## Linking with a host

[NeoJsonVendor.h](../../NeoSource/NeoJsonVendor.h) renames the external yyjson
functions before including the upstream declarations. The implementation and
all NeoCore consumers, including the console tools, use this private header.
The host can use the ordinary yyjson names. When upgrading, map any new
external `yyjson_*` function to `neocore_yyjson_*` and `unsafe_yyjson_*` helpers
to `neocore_yyjson_private_*`. Run the `neocore_vendor_link` and
`neocore_vendor_symbols` tests. The latter checks the static libraries
using Python and the platform symbol tool.

## Local changes

NeoCore carries two changes to `yyjson.c` for binary64 rounding. The header
is unchanged. Check both cases when updating the vendor copy.

- In `read_num`, pass the end of the significant digits to `bigint_set_buf`.
  Extra trailing zeros must leave an exact halfway value unchanged.
- In `bigint_set_buf`, count a decimal point against the byte limit only if
  it falls inside the retained digits. A later point must not admit an extra digit.

[DecimalRounding](../../Tests/neocore_math.cpp) tests both cases through
script conversions and JSON decoding.
