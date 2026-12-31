# SLJIT

Upstream [zherczeg/sljit](https://github.com/zherczeg/sljit/tree/763ae05ee8d75f6ba15aca28273fca5ffb5a31b1)
at commit 763ae05ee8d75f6ba15aca28273fca5ffb5a31b1. See LICENSE.

This subset is used by the optional x86-64 and AArch64
code generator. Keep the four headers, sljitLir.c, sljitUtils.c,
sljitSerialize.c, sljitNativeX86_common.c, sljitNativeX86_64.c and
sljitNativeARM_64.c together on update. The wrapper in NeoSource/Jit
disables the built-in executable allocator and supplies the cache buffer.
No other CPU backends or regular-expression sources are included.

## Local Windows x64 integration

The only local vendor changes are the `NEOCORE_WIN64_UNWIND` hooks in
`sljitNativeX86_64.c`. Keep them in sync with the actual instructions
emitted by `sljit_emit_enter` when updating SLJIT. The [NeoCore wrapper](../../NeoSource/Jit/NeoSljit.c)
uses the compiler's `user_data` for one prologue per code buffer. Record
each push, stack subtraction and XMM save at its ending offset. C1 uses
small fixed frames. The wrapper rejects the multi-step stack probe loop
for allocations above 16 KiB and prologues that exceed the encoding limits.
Check [Windows unwind tests](../../docs/Jit.md#windows-x64-exception-handling)
after changing the x64 backend.
