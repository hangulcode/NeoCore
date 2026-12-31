#include "NeoJitCodeCache.h"
#include "NeoSljit.h"
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace {

using NeoCore::Jit::CodeCache;
using Compiler = std::unique_ptr<sljit_compiler, decltype(&sljit_free_compiler)>;
using Add = sljit_sw (*)(sljit_sw, sljit_sw);
using Sub = double (*)(double, double);
using Sum = sljit_sw (*)(sljit_sw);
static_assert(sizeof(sljit_sw) == 8 && sizeof(sljit_f64) == 8, "64-bit operands required");

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return false; \
} } while (0)

bool IsReadExecute(const void* address)
{
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info;
    return VirtualQuery(address, &info, sizeof(info)) == sizeof(info) &&
           info.State == MEM_COMMIT && info.Protect == PAGE_EXECUTE_READ;
#else
    FILE* file = std::fopen("/proc/self/maps", "r");
    if (!file) return false;
    const std::uintptr_t ptr = reinterpret_cast<std::uintptr_t>(address);
    char line[512];
    bool rx = false;
    while (std::fgets(line, sizeof(line), file))
    {
        unsigned long start, end;
        char flags[5];
        if (std::sscanf(line, "%lx-%lx %4s", &start, &end, flags) == 3 &&
            start <= ptr && ptr < end)
        {
            rx = std::strncmp(flags, "r-x", 3) == 0;
            break;
        }
    }
    std::fclose(file);
    return rx;
#endif
}

bool EmitAdd(CodeCache& cache, std::uint32_t id)
{
    Compiler c(sljit_create_compiler(nullptr), sljit_free_compiler);
    CHECK(c);
    CHECK(sljit_emit_enter(c.get(), 0, SLJIT_ARGS2(W, W_R, W_R), 2, 0, 0) == SLJIT_SUCCESS);
    CHECK(sljit_emit_op2(c.get(), SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_R1, 0) == SLJIT_SUCCESS);
    CHECK(sljit_emit_return(c.get(), SLJIT_MOV, SLJIT_R0, 0) == SLJIT_SUCCESS);
    return cache.Emit(id, c.get());
}

bool EmitSub(CodeCache& cache, std::uint32_t id)
{
    Compiler c(sljit_create_compiler(nullptr), sljit_free_compiler);
    CHECK(c);
    CHECK(sljit_emit_enter(c.get(), 0, SLJIT_ARGS2(F64, F64, F64), SLJIT_ENTER_FLOAT(2), 0, 0) == SLJIT_SUCCESS);
    CHECK(sljit_emit_fop2(c.get(), SLJIT_SUB_F64, SLJIT_FR0, 0, SLJIT_FR0, 0, SLJIT_FR1, 0) == SLJIT_SUCCESS);
    CHECK(sljit_emit_return(c.get(), SLJIT_MOV_F64, SLJIT_FR0, 0) == SLJIT_SUCCESS);
    return cache.Emit(id, c.get());
}

// n이 양수인 동안 n을 누적하고 감소시킨다. 앞뒤 분기와 음수 비교를 함께 검사한다.
bool EmitSum(CodeCache& cache, std::uint32_t id)
{
    Compiler c(sljit_create_compiler(nullptr), sljit_free_compiler);
    CHECK(c);
    CHECK(sljit_emit_enter(c.get(), 0, SLJIT_ARGS1(W, W_R), 2, 0, 0) == SLJIT_SUCCESS);
    CHECK(sljit_emit_op1(c.get(), SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, 0) == SLJIT_SUCCESS);
    sljit_label* loop = sljit_emit_label(c.get());
    sljit_jump* done = sljit_emit_cmp(c.get(), SLJIT_SIG_LESS_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
    CHECK(loop && done);
    CHECK(sljit_emit_op2(c.get(), SLJIT_ADD, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_R0, 0) == SLJIT_SUCCESS);
    CHECK(sljit_emit_op2(c.get(), SLJIT_SUB, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, 1) == SLJIT_SUCCESS);
    sljit_jump* back = sljit_emit_jump(c.get(), SLJIT_JUMP);
    sljit_label* exit = sljit_emit_label(c.get());
    CHECK(back && exit);
    sljit_set_label(back, loop);
    sljit_set_label(done, exit);
    CHECK(sljit_emit_return(c.get(), SLJIT_MOV, SLJIT_R1, 0) == SLJIT_SUCCESS);
    return cache.Emit(id, c.get());
}

bool CheckOversizedFunction(CodeCache& cache)
{
    Compiler c(sljit_create_compiler(nullptr), sljit_free_compiler);
    CHECK(c);
    CHECK(sljit_emit_enter(c.get(), 0, SLJIT_ARGS2(W, W_R, W_R), 2, 0, 0) == SLJIT_SUCCESS);
    for (std::size_t i = 0; i < cache.PageSize(); ++i)
    {
        CHECK(sljit_emit_op2(c.get(), SLJIT_ADD, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_R1, 0) == SLJIT_SUCCESS);
    }
    CHECK(sljit_emit_return(c.get(), SLJIT_MOV, SLJIT_R0, 0) == SLJIT_SUCCESS);
    CHECK(!cache.Emit(70000, c.get()));
    CHECK(sljit_get_compiler_error(c.get()) == SLJIT_ERR_EX_ALLOC_FAILED);
    return true;
}

#ifdef NEOCORE_WIN64_UNWIND
bool CheckFunctionTables()
{
    DWORD64 base = 0, pc = 0;
    {
        CodeCache cache(1024 * 1024);
        CHECK(cache.Begin(1) && EmitAdd(cache, 7) && EmitAdd(cache, 8));
        Compiler c(sljit_create_compiler(nullptr), sljit_free_compiler);
        CHECK(c && sljit_emit_enter(c.get(), 0, SLJIT_ARGS0V(), 1, 0, 512) == SLJIT_SUCCESS);
        CHECK(sljit_emit_return_void(c.get()) == SLJIT_SUCCESS);
        CHECK(cache.Append(9, c.get()) && cache.Publish());
        pc = reinterpret_cast<DWORD64>(cache.Find(7));
        const auto a = RtlLookupFunctionEntry(pc, &base, nullptr);
        CHECK(a && base + a->BeginAddress == pc && !(a->UnwindData & 3));
        DWORD64 shared = 0;
        const auto b = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(cache.Find(8)), &shared, nullptr);
        CHECK(b && shared == base && a->EndAddress <= b->BeginAddress && b->UnwindData == a->UnwindData);
        const auto large = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(cache.Find(9)), &shared, nullptr);
        CHECK(large && shared == base && large->UnwindData != a->UnwindData);
        const auto* info = reinterpret_cast<const unsigned char*>(base + large->UnwindData);
        CHECK(info[0] == 1 && info[2] == 2 && info[5] == 1); // UWOP_ALLOC_LARGE
        CHECK(large->EndAddress <= reinterpret_cast<DWORD64>(a) - base);
        CHECK(IsReadExecute(a) && IsReadExecute(info));
    }
    // 블록 해제 후 OS가 이전 주소를 계속 조회하면 안 된다.
    CHECK(!RtlLookupFunctionEntry(pc, &base, nullptr));
    return true;
}
#endif

bool Run()
{
#ifdef NEOCORE_WIN64_UNWIND
    CHECK(CheckFunctionTables());
#endif
    CodeCache disabled(0);
    const std::size_t page = disabled.PageSize();
    std::printf("SLJIT %s, page=%zu\n", sljit_get_platform_name(), page);
    CHECK(page && !disabled.Begin(1));
    CodeCache packed(2 * page);
    CHECK(packed.ReserveFor(128) && EmitAdd(packed, 10));
    CHECK(packed.ReserveFor(128) && EmitAdd(packed, 11));
    CHECK(packed.MappedBytes() == page && !packed.Find(10));
    CHECK(packed.ReserveFor(page) && EmitAdd(packed, 12));
    CHECK(packed.Find(10) && packed.Find(11) && !packed.Find(12));
    CHECK(!packed.ReserveFor(page) && packed.Find(12) && !packed.HasPending());
    CHECK(packed.MappedBytes() == 2 * page);
    CHECK(reinterpret_cast<Add>(packed.Find(11))(3, 4) == 7);
    CodeCache cache(2 * page);
    CHECK(!cache.Begin(0) && !cache.Begin((std::numeric_limits<std::size_t>::max)()));
    CHECK(!cache.Publish() && !cache.Find(0));
    CHECK(cache.Begin(1) && !cache.Begin(1));
    CHECK(!cache.Emit(0, nullptr));
    CHECK(EmitAdd(cache, 0));
    CHECK(!cache.Find(0));
    cache.Discard();
    CHECK(!cache.Find(0) && cache.MappedBytes() == 0);

    CHECK(cache.Begin(page));
    CHECK(EmitAdd(cache, 0));
    CHECK(CheckOversizedFunction(cache));
    CHECK(EmitSub(cache, 70000));
    CHECK(!EmitAdd(cache, 0));
    CHECK(!cache.Find(0) && !cache.Find(70000));
    CHECK(cache.Publish() && !cache.Publish());
    CHECK(cache.MappedBytes() == page);
    CHECK(IsReadExecute(cache.Find(0)) && IsReadExecute(cache.Find(70000)));
    const Add add = reinterpret_cast<Add>(cache.Find(0));
    const Sub sub = reinterpret_cast<Sub>(cache.Find(70000));
    CHECK(add(4294967296LL, -3) == 4294967293LL);
    CHECK(add((std::numeric_limits<sljit_sw>::max)(), 1) == (std::numeric_limits<sljit_sw>::min)());
    CHECK(sub(5.25, 1.125) == 4.125 && sub(16777217.0, 16777216.0) == 1.0);

    CHECK(cache.Begin(page));
    CHECK(!EmitAdd(cache, 0));
    CHECK(EmitSum(cache, UINT32_MAX));
    CHECK(!cache.Find(UINT32_MAX) && cache.Find(0));
    CHECK(cache.Publish() && IsReadExecute(cache.Find(UINT32_MAX)));
    const Sum sum = reinterpret_cast<Sum>(cache.Find(UINT32_MAX));
    CHECK(sum(-1) == 0 && sum(0) == 0 && sum(100000) == 5000050000LL);
    CHECK(!cache.Begin(1) && cache.MappedBytes() == 2 * page);
    CHECK(add(20, 22) == 42 && sub(1.0, 2.0) == -1.0);
    std::printf("PASS int64=4294967293 f64=4.125 loop=5000050000 RX cache=%zu\n", cache.MappedBytes());
    return true;
}

} // namespace

int main()
{
    return Run() ? 0 : 1;
}
