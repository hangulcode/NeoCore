# Native code generation smoke test

The optional `neocore_jit` library and `neocore_jit_smoke` executable exercise
[SLJIT](../ThirdParty/sljit/README.md) independently of VM dispatch. The VM
still interprets scripts. The existing program image, bytecode and host API
are unchanged. The test requires permission to execute locally generated code.

## Windows x64 and Linux x86-64

Use an x64 toolchain from the repository root.

```sh
cmake -S . -B Build/jit -DNEOCORE_BUILD_JIT_TESTS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build Build/jit --config Release --target neocore_jit_smoke
ctest --test-dir Build/jit -C Release -R "^neocore_jit_smoke$" -V
```

## Android arm64-v8a

Use an Android NDK, Ninja and one connected ARM64 Android device or emulator.
The commands below use a POSIX shell and an NDK root in `ANDROID_NDK_ROOT`.

```sh
cmake -S . -B Build/jit-android -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static \
  -DCMAKE_BUILD_TYPE=Release -DNEOCORE_BUILD_JIT_TESTS=ON
cmake --build Build/jit-android --target neocore_jit_smoke
adb shell getprop ro.product.cpu.abi
adb push Build/jit-android/neocore_jit_smoke /data/local/tmp/neocore_jit_smoke
adb shell 'chmod 700 /data/local/tmp/neocore_jit_smoke && /data/local/tmp/neocore_jit_smoke'
```

The executable prints the CPU and runtime page size, checks generated code
and exits with status 0 on success. The expected results include
`int64=4294967293 f64=4.125 loop=5000050000`. Desktop CI runs the test.
Android CI builds the executable and checks its architecture and segment
alignment. Run it on both 4 KiB and 16 KiB page systems to test both at runtime.
A shell run covers the native binary. Test the packaged app separately under
its own process policy when integrating the engine.

## Cache lifetime and failure handling

- Give each loaded program its own `CodeCache` and synchronize cache access
  externally. Keep the cache alive until every caller of its functions exits.
- `Begin(bytes)` rounds the requested block up to the runtime page size.
  The limit covers mapped code pages. SLJIT compiler storage and the sparse
  function index are separate. Multiple functions can share one block.
- `Emit` generates into a writable buffer owned by the cache. It rejects
  duplicate 32-bit function IDs and oversized functions. The caller owns the
  compiler and can free it after emission.
- `Publish` converts the block to read-execute and synchronizes the instruction
  cache before `Find` exposes any address. Published pages stay immutable.
  A failed permission change discards only the pending block.
- Call `Discard` to abandon a batch. A failed lookup leaves the caller free
  to interpret the function. This stage has no tier switching or eviction.
