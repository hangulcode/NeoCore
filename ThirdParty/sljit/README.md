# SLJIT

Upstream [zherczeg/sljit](https://github.com/zherczeg/sljit/tree/763ae05ee8d75f6ba15aca28273fca5ffb5a31b1)
at commit 763ae05ee8d75f6ba15aca28273fca5ffb5a31b1. See LICENSE.

This is the unmodified subset used by the optional x86-64 and AArch64
code generator. Keep the four headers, sljitLir.c, sljitUtils.c,
sljitSerialize.c, sljitNativeX86_common.c, sljitNativeX86_64.c and
sljitNativeARM_64.c together on update. The wrapper in NeoSource/Jit
disables the built-in executable allocator and supplies the cache buffer.
No other CPU backends or regular-expression sources are included.
