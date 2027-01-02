#include <thread>
#include <algorithm>
#include <chrono>
#include <limits>
#include <new>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <utility>
#include "NeoVMProgram.h"
#include "NeoParser.h"
#include "NeoVMWorker.h"
#include "NeoCore.h"
#include "NeoCoreHost.h"
#include "NeoCoreCompiler.h"
#include "NeoScript.h"
#include <stdexcept>

using namespace NeoScript;

namespace NeoScript {
// 테스트만 수집의 특정 중단 지점을 선택한다. VM에 예산을 설정하거나 자동 조절 상태를 바꾸지 않는다.
struct CollectionTestAccess
{
    template<class Pool>
    static size_t PageCapacity(const Pool& pool) { return pool.m_sPageSlots.capacity(); }
    template<class Pool>
    static bool PageCountIs(const Pool& pool, size_t count)
    { return pool.m_sPages.size() == count && pool.m_sPageSlots.size() == count; }
    static const std::vector<StringInfo*>& InternSlots(const CNeoVM& vm) { return vm.m_sStringIntern; }
    static std::uint32_t PathRevision(const CNeoVM& vm) { return vm._pathRevision; }
    // 조회 자체가 검사 결과를 바꾸므로, 멀리 있는 조상을 다시 검사했는지는 표에서 직접 확인한다.
    static bool Verified(const CNeoVM& vm, const BoundaryValue& item)
    {
        const auto slot = item._lst->_globalPathSlot;
        return slot && vm._globalPaths[slot - 1].checked == vm._pathRevision;
    }
    static bool Broken(const CNeoVM& vm, const BoundaryValue& item)
    {
        const auto slot = item._lst->_globalPathSlot;
        return slot && vm._globalPaths[slot - 1].checked == vm._brokenPathRevision;
    }
    static void LastPathRevision(CNeoVM& vm) { vm._pathRevision = CNeoVM::GlobalPath::Broken - 1; }
    static void LastBrokenRevision(CNeoVM& vm) { vm._brokenPathRevision = UINT32_MAX >> 1; }
    static bool Reached(const CNeoVM& vm, const BoundaryValue& item)
    { return vm.HasGlobalPath(*item._lst); }
    static bool Slice(CNeoVM& vm, BoundaryValue owner, size_t& cursor, size_t work)
    { return vm.ReleaseSlice(owner, cursor, work); }
    static int Step(CNeoVM& vm, size_t work) { return vm.CollectStep(false, work, nullptr); }
    static size_t GraphBudget(const CNeoVM& vm) { return vm._graphPolicy.budget; }
    static unsigned RetryBatches(const CNeoVM& vm) { return vm._graphPolicy.retryBatches; }
    static bool ReleaseOpportunities()
    {
        // 매 프레임 1,000단위가 들어오지만 두 프레임에 한 번만 해제할 수 있다.
        // 첫 16회가 차기 전에도, 창을 한 바퀴 돌린 뒤에도 기회당 2,000단위가 기준이다.
        CNeoVM::ReleasePolicy alternating, idle;
        for (int i = 0; i < 32; ++i) {
            if (i % 2 == 0) {
                alternating.Observe(1000, 0);
                idle.Observe(0, 0);
            } else {
                alternating.Observe(0, 2000);
                idle.Observe(0, 2000);
            }
        }
        if (alternating.budget != 2400 || idle.budget != 1200) return false;
        for (int i = 0; i < 16; ++i) alternating.Observe(1000 * (i + 1), 0);
        if (alternating.budget != 2400) return false;
        alternating.Observe(0, 16000);
        return alternating.budget == 4800;
    }
    static bool GraphOpportunities()
    {
        CNeoVM::GraphPolicy mixed, direct;
        for (int i = 0; i < 128; ++i) {
            mixed.Observe(200, 200, 0, false, true);
            mixed.Observe(400, 0, 100, false, false);
            direct.Observe(200, 0, 100, false, false);
        }
        // 두 호출의 유입만 합산한다. 같은 후보나 이전 차례를 다시 더하지 않는다.
        if (mixed.RootLimit(0) != 480 || direct.RootLimit(0) != 240) return false;
        for (int i = 0; i < 128; ++i) mixed.Observe(200, 0, 100, false, false);
        return mixed.RootLimit(0) == direct.RootLimit(0);
    }
    static bool BudgetArithmetic()
    {
        // 수십억 개를 할당하지 않고 두 제어기의 정수 경계와 복귀 동작을 확인한다.
        CNeoVM::GraphPolicy graph;
        CNeoVM::ReleasePolicy release;
        for (int i = 0; i < 80; ++i) {
            graph.Observe(SIZE_MAX / 2 + 1, 1, 0, false, true);
            graph.Observe(SIZE_MAX / 2 + 2, 0, graph.budget, true, false);
            release.Observe(UINT32_MAX, 1);
        }
        if (graph.budget != SIZE_MAX - 1 || graph.RootLimit(SIZE_MAX) != SIZE_MAX ||
            release.budget != UINT32_MAX || release.ceiling != UINT32_MAX) return false;
        for (int i = 0; i < 1024; ++i) {
            graph.Observe(0, 0, 0, false, false);
            release.Observe(0, 0);
        }
        return graph.budget == 1024 && graph.RootLimit(0) == 16 &&
            release.budget == 256 && release.ceiling == 65536;
    }
};
}

// 지정한 한 번의 할당 또는 기준 크기 이상의 모든 할당을 거부한다.
static thread_local std::size_t rejectFrom = 0;
static thread_local int failAfter = -1;
static thread_local bool failWorker = false;
static thread_local bool failErrorState = false;
static thread_local bool failListReserve = false;
void* operator new(std::size_t bytes)
{
    if (rejectFrom && bytes >= rejectFrom) throw std::bad_alloc();
    if (failListReserve && bytes >= 16384 * sizeof(std::int64_t)) { failListReserve = false; throw std::bad_alloc(); }
    if (failWorker && bytes == sizeof(CNeoVMWorker)) { failWorker = false; throw std::bad_alloc(); }
    if (failErrorState && bytes == sizeof(CNeoVMWorker::ErrorState)) {
        failErrorState = false;
        throw std::bad_alloc();
    }
    if (failAfter == 0) { failAfter = -1; throw std::bad_alloc(); }
    if (failAfter > 0) --failAfter;
    if (void* p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept
{
    try { return ::operator new(bytes); }
    catch (...) { return nullptr; }
}
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p) noexcept { std::free(p); }
#if defined(__cpp_sized_deallocation)
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#endif

namespace {
void Check(bool value, const char* message)
{
    if (!value) { std::fprintf(stderr, "%s\n", message); std::abort(); }
}
BoundaryValue List(CNeoVM& vm)
{
    BoundaryValue v(VAR_LIST);
    v._lst = vm.ListAlloc(0, ListLayout(ListRole::Sequence, VAR_LIST));
    ++v._lst->_refCount;
    return v;
}
long long Lists(CNeoVM& vm)
{
    vm.CollectEmptyPages(true);
    return NeoCore::GetAllocationStats().lists;
}

// 시간 대신 커서가 가리키는 글자 번호와 바이트 경계를 확인한다. 세 연산 사이에서
// 같은 위치를 이어 쓰며, 같은 풀 노드를 새 문자열로 쓸 때 이전 위치는 남지 않아야 한다.
void StringPositions()
{
    CNeoVM vm;
    BoundaryValue value;
    vm.Var_SetStringA(&value, "가a😀,나");
    StringInfo* text = value._str;
    Check(text->CodePointAt(0) == 0xac00 && text->_cursorIndex == 1 && text->_cursorByte == 3,
        "codepoint saves the next UTF-8 boundary");
    Check(text->Find(",", 1) == 3 && text->_cursorIndex == 3 && text->_cursorByte == 8,
        "search saves the absolute position of the match");
    Check(text->ByteOffset(2) == 4 && text->CodePointAt(2) == 0x1f600 && text->ByteOffset(4) == 9,
        "slice and codepoint share the search position");
    Check(text->ByteOffset(0) == 0 && text->ByteOffset(5) == 12 && text->ByteOffset(1) == 3,
        "seek from both ends");
    vm.Var_Release(&value);
    vm.Var_SetStringA(&value, "x가");
    Check(value._str == text && text->_cursorIndex == 0 && text->_cursorByte == 0 &&
        text->CodePointAt(1) == 0xac00, "reused node resets both offsets");
    vm.Var_Release(&value);

    value = BoundaryValue(VAR_STRING);
    value._str = vm.StringConcatAlloc("a", 1, 1, "😀", 4, 1, true);
    ++value._str->_refCount;
    Check(value._str == text && text->_cursorIndex == 0 && text->_cursorByte == 0 &&
        text->CodePointAt(1) == 0x1f600, "concatenation resets a reused node");
    vm.Var_Release(&value);
}

void StringPoolAccounting()
{
    const auto idle = [] { return NeoCore::GetAllocationStats().stringIdleBytes; };
    const long long initial = idle();
    {
        CNeoVM vm;
        BoundaryValue text;
        vm.Var_SetStringA(&text, "abc");
        vm.Var_Release(&text);
        vm.CollectEmptyPages(true);
        Check(idle() == initial, "inline strings and unused pool nodes have no heap buffer");

        // 짧은 문자열의 저장 공간은 표준 라이브러리마다 다르다.
        const std::string payload(23, 'x');
        vm.Var_SetStringA(&text, payload);
        const size_t capacity = text._str->_str.capacity();
        const long long retained = capacity > std::string().capacity() && capacity < 32
            ? static_cast<long long>(capacity) : 0;
        vm.Var_Release(&text);
        vm.PublishAllocStats();
        Check(idle() == initial + retained, "return publishes idle buffer before trimming");
        const std::string large(4096, 'y');
        bool failed = false;
        failAfter = 0;
        try { vm.Var_SetStringA(&text, large); }
        catch (const std::bad_alloc&) { failed = true; }
        failAfter = -1;
        vm.PublishAllocStats();
        Check(failed && idle() == initial + retained, "failed allocation returns the original idle buffer");

        text = BoundaryValue(VAR_STRING);
        text._str = vm.StringConcatAlloc(payload.data(), 10, 10, payload.data() + 10, 13, 13, true);
        ++text._str->_refCount;
        vm.PublishAllocStats();
        Check(idle() == initial, "concatenation reuses the idle node");
        vm.Var_Release(&text);
        vm.Var_SetStringA(&text, std::string(1024, 'x'));
        vm.Var_Release(&text);
        vm.PublishAllocStats();
        Check(idle() == initial, "discarded large buffer is not counted");

        long long afterForce = 0;
        {
            CNeoVM peer;
            peer.Var_SetStringA(&text, payload);
            peer.Var_Release(&text);
            peer.PublishAllocStats();
            const int page = vm.m_sPool_String.m_iBlkSize;
            std::vector<BoundaryValue> values(3 * page);
            for (auto& value : values) vm.Var_SetStringA(&value, payload);
            for (auto& value : values) vm.Var_Release(&value);
            vm.PublishAllocStats();
            Check(idle() == initial + (3 * page + 1) * retained, "idle buffers add across runtimes");
            vm.SetEmptyPageHoldSeconds(0);
            vm.SetTrimPagesPerCall(1);
            Check(vm.CollectEmptyPages(false) > 0, "trim one empty string page");
            Check(idle() == initial + (2 * page + 1) * retained, "incremental trim drops only one page");
            vm.CollectEmptyPages(true);
            afterForce = idle();
            Check(afterForce >= initial + retained && afterForce <= initial + (page + 1) * retained,
                "forced trim keeps peer buffers and a partial page");
        }
        Check(idle() == afterForce - retained, "destroying one runtime preserves other idle buffers");
    }
    Check(idle() == initial, "destroying runtimes removes their idle bytes");
}

void CoroutineTeardown()
{
    std::unique_ptr<IRuntime, decltype(&DestroyRuntime)> compiler(CreateRuntime(), DestroyRuntime);
    compiler->FreezeBindings();
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(R"NC(
        import coroutine;
        import system;
        coroutine<fn()->void> first = null;
        coroutine<fn()->void> second = null;
        export int score = 7;
        void First() {
            coroutine<fn()->void> keep = second;
            string label = "scene " .. score;
            AsyncRequest request = system.async_create();
            while (keep != null) {
                yield;
                if (label == "scene 7" && request != null) score += 1;
            }
        }
        void Second() {
            coroutine<fn()->void> keep = first;
            yield;
            if (keep != null) score += 10;
        }
        export void Self() {
            first = coroutine.create(First);
            second = first;
            coroutine.resume(first);
        }
        export void Pair() {
            first = coroutine.create(First);
            second = coroutine.create(Second);
            coroutine.resume(first);
            coroutine.resume(second);
        }
        export void Step() { coroutine.resume(first); }
    )NC", checked), "compile coroutine teardown fixture");
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    std::vector<uint8_t> bytes;
    Check(compiler->CompileToBytecode(desc, bytes).ok(), "emit coroutine teardown fixture");
    std::string message;
    std::unique_ptr<CNeoVMProgram, FrameProgramRelease> program(CNeoVMProgram::Create(bytes.data(), bytes.size(), &message));
    Check(!!program, message.c_str());
    const auto call = [&](INeoVMWorker* worker, const char* name) {
        std::vector<BoundaryValue> args;
        Check(worker->ExecuteTop(program->FindFunction(name), args) == NEOEXEC_COMPLETED, name);
    };

    const auto baseline = NeoCore::GetAllocationStats();
    {
        NeoExecContextPool pool;
        NeoLoadVMParam options;
        options.execPool = &pool;
        const auto freeSlots = [&]() {
            int count = 0;
            pool._pool.ForEachFree([&](NeoExecContext&) { ++count; });
            return count;
        };
        CNeoVM peer;
        auto* survivor = peer.LoadVM(&options, program.get(), false, &message);
        Check(survivor != nullptr, message.c_str());
        call(survivor, "Self");
        const int peerSlots = freeSlots();
        int score = 7;
        for (bool pair : {false, true}) {
            const auto peerStats = NeoCore::GetAllocationStats();
            {
                CNeoVM retiring;
                auto* worker = retiring.LoadVM(&options, program.get(), false, &message);
                Check(worker != nullptr, message.c_str());
                call(worker, pair ? "Pair" : "Self");
                const auto live = NeoCore::GetAllocationStats();
                Check(live.coroutines == peerStats.coroutines + (pair ? 2 : 1) &&
                    live.asyncs == peerStats.asyncs + 1 && live.strings > peerStats.strings,
                    "suspended frames own live coroutines, a request and text");
                // 인스턴스를 먼저 닫는 경로와 VM이 남은 워커를 닫는 경로를 모두 검사한다.
                if (!pair) Check(retiring.ReleaseWorker(worker), "release instance before teardown");
            }
            Check(freeSlots() == peerSlots, "teardown returns only the retiring VM's coroutine slots");
            const auto after = NeoCore::GetAllocationStats();
            Check(after.coroutines == peerStats.coroutines && after.asyncs == peerStats.asyncs &&
                after.strings == peerStats.strings && after.modules == peerStats.modules,
                "teardown removes only the retiring VM's allocations");
            call(survivor, "Step");
            Check(survivor->GetVar("score")->_int == ++score, "resume the peer with its saved frame intact");
        }
    }
    const auto end = NeoCore::GetAllocationStats();
    Check(end.coroutines == baseline.coroutines && end.asyncs == baseline.asyncs &&
        end.strings == baseline.strings && end.modules == baseline.modules &&
        end.poolBytes == baseline.poolBytes && end.stringIdleBytes == baseline.stringIdleBytes,
        "destroying the last VM and pool restores the process allocation baseline");
}

void CloseWaitingAncestor()
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "create ancestor runtime");
    const auto baseline = NeoCore::GetAllocationStats();
    for (bool debug : {false, true}) for (bool cancel : {false, true}) {
        auto program = runtime->Compile(R"NC(
            import coroutine;
            coroutine<fn()->void> parent = null;
            int result = 0;
            void Child() {
                int score = 123;
                list<int> data = [7];
                yield;
                coroutine.close(parent);
                sleep(0);
                result = score + data[0];
            }
            void Parent() {
                coroutine<fn()->void> child = coroutine.create(Child);
                coroutine.resume(child);
                coroutine.resume(child);
                result = -1;
            }
            export int Run() {
                parent = coroutine.create(Parent);
                coroutine.resume(parent);
                return result;
            }
        )NC", error, "ancestor.nc", debug);
        Check(program && program->Call("Run").suspended(), "suspend after closing parent");
        runtime->CollectGarbage(true);
        Check(NeoCore::GetAllocationStats().coroutines == baseline.coroutines + 2,
            "child survives parent close and collection");
        if (cancel) Check(program->Cancel(error), "cancel after closing parent");
        else {
            auto result = program->Resume();
            Check(result.ok() && !result.suspended() && result.value.asInt() == 130,
                "child keeps its frame and returns to main");
        }
        program.reset();
        runtime->CollectGarbage(true);
        const auto after = NeoCore::GetAllocationStats();
        Check(after.coroutines == baseline.coroutines && after.lists == baseline.lists,
            "release all execution references on return and cancellation");
    }
}

// 지역 참조만 사라지는 시점과 전역 참조까지 사라지는 시점을 구분해서 검사한다.
void CheckOwners(NeoCore::Runtime& runtime, const NeoCore::AllocationStats& expected, const char* label)
{
    runtime.CollectGarbage(true);
    const auto live = NeoCore::GetAllocationStats();
    Check(!runtime.GetCollectionStats().HasPendingWork(), label);
    Check(live.strings == expected.strings && live.lists == expected.lists && live.maps == expected.maps &&
        live.sets == expected.sets && live.arrays == expected.arrays && live.coroutines == expected.coroutines &&
        live.closures == expected.closures && live.asyncs == expected.asyncs && live.modules == expected.modules &&
        live.bufferBytes == expected.bufferBytes, label);
}

// 변수 이름 복사, 함수의 범위 추가, 블록의 인덱스 추가에서 일어나는 할당을 차례로 실패시킨다.
// 실제 할당 순서와 횟수는 표준 라이브러리마다 다르므로 첫 성공까지 매번 새 함수로 검사한다.
void FailedDebugScopeDeclaration()
{
    for (bool nested : {false, true})
    {
        bool failedBeforeScope = false, failedAfterScope = false;
        for (int fail = 0; ; ++fail)
        {
            SFunctionInfo function;
            function._code = &function.body;
            function._pDebugData = &function.bodyLines;
            function._debugVarNames[1] = "outer";
            function._debugVarNames[2] = std::string(80, 'x');
            bool failed = false;
            {
                DebugLexicalBlock outer(function);
                if (nested) outer.Declare(1);
                function.body.Emit(SCompileOperation{});
                const std::size_t first = function._debugLocalScopes.size();
                try
                {
                    DebugLexicalBlock inner(function);
                    failAfter = fail;
                    inner.Declare(2);
                    failAfter = -1;
                    function.body.Emit(SCompileOperation{});
                }
                catch (const std::bad_alloc&) { failed = true; }
                failAfter = -1;
                Check(function._debugBlock == &outer, "restore the parent block during debug scope unwinding");
                const auto& scopes = function._debugLocalScopes;
                if (failed)
                {
                    if (scopes.size() == first) failedBeforeScope = true;
                    else
                    {
                        // 인덱스 등록에 실패한 범위는 블록 소멸자가 닫을 대상이 아니다.
                        Check(scopes.size() == first + 1 && scopes.back().endOp == 0, "ignore an unregistered debug scope");
                        failedAfterScope = true;
                    }
                }
                else
                    Check(scopes.size() == first + 1 && scopes.back().beginOp == 1 && scopes.back().endOp == 2 &&
                        scopes.back().name == function._debugVarNames[2], "close the inner scope at its last instruction");
                function.body.Emit(SCompileOperation{});
            }
            Check(!function._debugBlock, "release the outer debug block");
            if (nested)
                Check(function._debugLocalScopes.front().endOp == function.body.Count(), "close the existing outer scope");
            if (!failed) break;
        }
        Check(failedBeforeScope && failedAfterScope, "exercise both stages of debug scope registration");
    }
}

void FailedInstanceInitialization()
{
    std::unique_ptr<IRuntime, decltype(&DestroyRuntime)> runtime(CreateRuntime(), DestroyRuntime);
    Check(!!runtime, "initialize runtime");
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource("list<string> names=[\"global\"];export string Read(){return names[0];}", checked),
        "compile initialization fixture");
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    const auto program = runtime->Compile(desc);
    Check(!!program.program, "load initialization fixture");
    runtime->CollectGarbage(true);
    const auto baseline = NeoCore::GetAllocationStats();
    for (bool reset : {false, true}) {
        InstanceHandle handle;
        if (reset) {
            handle = runtime->CreateInstance(program.program);
            Check(!!handle, "create before failed reset");
        }
        // 핸들을 등록한 뒤 워커를 만들지 못해도 인스턴스가 남지 않아야 한다.
        failWorker = true;
        bool threw = false;
        try {
            if (reset) runtime->ResetInstance(handle);
            else runtime->CreateInstance(program.program);
        } catch (const std::bad_alloc&) { threw = true; }
        failWorker = false;
        Check(threw && (!reset || !runtime->ResetInstance(handle)), "failed initialization invalidates instance");
        runtime->CollectGarbage(true);
        const auto live = NeoCore::GetAllocationStats();
        Check(live.modules == baseline.modules && live.strings == baseline.strings && live.lists == baseline.lists,
            "failed initialization releases worker and initialized globals");
    }
    const auto valid = runtime->CreateInstance(program.program);
    Check(valid && runtime->ResetInstance(valid), "reuse instance handle after initialization failure");
    runtime->DestroyInstance(valid);
    runtime->DestroyProgram(program.program);
}

void LazyExecutionError()
{
    // 중단 직후 오류 저장소의 첫 할당만 실패시켜 일반적인 진단 할당과 구분한다.
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(
        "export int Fail(){int zero=0;sleep(0);return 1/zero;}"
        "export int Good(){return 42;}", error);
    Check(!!program, "compile error allocation fixture");
    auto peer = program->CreateInstance(error);
    Check(!!peer && program->Call("Fail").suspended(), "suspend before first error");
    failErrorState = true;
    const auto failure = program->Resume();
    const bool injected = !failErrorState;
    failErrorState = false;
    Check(injected && !failure.ok() && failure.error.message.find("out of memory") != std::string::npos,
        "cannot allocate the first error snapshot");
    auto result = peer->Call("Good");
    Check(result.ok() && result.value.asInt() == 42, "error allocation failure stays local");
    Check(program->Reset(error) && program->Call("Fail").suspended(), "reset after error allocation failure");
    const auto retried = program->Resume();
    Check(!retried.ok() && retried.error.message.find("division by zero") != std::string::npos &&
        !retried.error.stackTrace.empty(), "reset restores normal error capture");
}

void FailedWorkerLoadError()
{
    // 내부 생성 경로가 최상위 코드까지 실행하면 실패한 워커를 해제하기 전에 사유를 복사한다.
    std::unique_ptr<IRuntime, decltype(&DestroyRuntime)> runtime(CreateRuntime(), DestroyRuntime);
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource("int z=0;int value=1/z;", checked), "compile load error fixture");
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    const auto program = runtime->Compile(desc);
    Check(!!program.program, "load error fixture");
    std::string message;
    InstanceDesc options;
    Check(!runtime->CreateInstance(program.program, options, &message) &&
        message.find("division by zero") != std::string::npos, "preserve worker error on failed creation");
    options.runTopLevel = false;
    const auto instance = runtime->CreateInstance(program.program, options, &message);
    Check(instance && message.empty(), "later creation has no stale load error");
    runtime->DestroyInstance(instance);
    runtime->DestroyProgram(program.program);
}

void InternedKeyWraparound()
{
    CNeoVM vm;
    const auto& slots = CollectionTestAccess::InternSlots(vm);
    // 빈 표에 하나씩 넣어 시작 위치를 확인한다. 테스트에서 해시 공식을 복제하지 않는다.
    std::vector<std::string> last;
    std::string first;
    for (int i = 0; i < 4096 && (last.size() < 2 || first.empty()); ++i) {
        BoundaryValue key(VAR_STRING);
        const std::string name = "slot" + std::to_string(i);
        key._str = vm.StringIntern(name);
        ++key._str->_refCount;
        if (slots.back() == key._str) last.push_back(name);
        if (slots.front() == key._str) first = name;
        vm.Var_Release(&key);
    }
    Check(last.size() >= 2 && !first.empty(), "find keys spanning the end of the table");

    // 마지막 슬롯의 키를 빼면 0번은 제자리이고 1번만 마지막 슬롯으로 이동해야 한다.
    BoundaryValue head(VAR_STRING), middle(VAR_STRING), tail(VAR_STRING);
    head._str = vm.StringIntern(last[0]); ++head._str->_refCount;
    middle._str = vm.StringIntern(first); ++middle._str->_refCount;
    tail._str = vm.StringIntern(last[1]); ++tail._str->_refCount;
    Check(slots[1] == tail._str, "probe wraps past an occupied home");
    vm.Var_Release(&head);
    Check(!vm.StringFind(last[0]) && vm.StringFind(first) == middle._str &&
        vm.StringFind(last[1]) == tail._str && slots.back() == tail._str && !slots[1],
        "wrapped deletion preserves both reachable keys");
    vm.Var_Release(&middle);
    vm.Var_Release(&tail);
}

void InternedMapKeyOrder()
{
    CNeoVM vm;
    const auto baseline = vm.GetObjectStats().strings.Outstanding();
    auto* map = vm.TableAlloc(0, MapLayout(VAR_STRING, VAR_INT));
    auto* other = vm.SetAlloc(VAR_STRING);
    BoundaryValue key(VAR_STRING), value(NS_INT(1));
    for (int i = 0; i < 5500; ++i) {
        key._str = vm.StringIntern("npc" + std::to_string(i));
        Check(map->Insert(&key, &value), "insert string map key");
    }
    for (int i = 0; i < 1900; ++i) {
        key._str = vm.StringIntern("other" + std::to_string(i));
        Check(other->Insert(&key), "insert unrelated set key");
    }

    // keys()와 같은 순서로 지운다. 맵이 재배치되어도 남아 있는 문자열의 주소는 유효하다.
    std::vector<StringInfo*> order;
    for (auto it = map->FirstNode(); it._pTableNode; map->NextNode(it))
        order.push_back(it._pTableNode->data->key._str);
    Check(order.size() == 5500, "capture map traversal");
    const auto& slots = CollectionTestAccess::InternSlots(vm);
    const auto initial = slots.size();
    size_t removed = 0;
    while (removed < order.size() && slots.size() == initial) {
        key._str = order[removed++];
        map->Remove(&key);
    }
    Check(removed < order.size() && slots.size() < initial, "shrink while both collections are live");
    // 배열 끝에서 처음으로 이어진 구간도 센다. 시간 대신 빈 슬롯까지의 최장 거리를 제한한다.
    size_t longest = 0, run = 0;
    for (size_t i = 0; i < slots.size() * 2; ++i) {
        run = slots[i % slots.size()] ? run + 1 : 0;
        longest = std::max(longest, run);
    }
    Check(longest < slots.size() / 8, "bucket-order removal must not concentrate interned keys");
    for (size_t i = removed; i < order.size(); ++i)
        Check(vm.StringFind(order[i]->_str) == order[i], "surviving map key identity");
    map->Clear();
    for (int i = 0; i < 1900; ++i) {
        key._str = vm.StringFind("other" + std::to_string(i));
        Check(key._str && other->Find(&key), "unrelated key survives map clear");
    }
    vm.FreeTable(map);
    vm.FreeSet(other);
    Check(vm.GetObjectStats().strings.Outstanding() == baseline, "all interned keys released");
}

void FailedInternGrowth()
{
    CNeoVM vm;
    const auto baseline = vm.GetObjectStats().strings.Outstanding();
    std::vector<BoundaryValue> held(97);
    auto hold = [&](int i) {
        held[i] = BoundaryValue(VAR_STRING);
        held[i]._str = vm.StringIntern(std::to_string(i));
        ++held[i]._str->_refCount;
    };
    // 초기 64칸에서 3/4를 채운 뒤 새 버킷 확보만 실패시킨다.
    for (int i = 0; i < 48; ++i) hold(i);
    bool failed = false;
    failAfter = 0;
    try { vm.StringIntern("new"); }
    catch (const std::bad_alloc&) { failed = true; }
    failAfter = -1;
    Check(failed && vm.StringIntern("0") == held[0]._str, "failed growth preserves interned identities");
    for (int i = 48; i < 97; ++i) hold(i);
    // 256칸에서 48개로 줄어들 때 축소가 실패해도 해제는 완료해야 한다.
    for (int i = 0; i < 48; ++i) vm.Var_Release(&held[i]);
    failAfter = 0;
    vm.Var_Release(&held[48]);
    Check(failAfter == -1 && vm.StringIntern("96") == held[96]._str, "failed shrink preserves interned identities");
    for (int i = 49; i < 97; ++i) vm.Var_Release(&held[i]);
    Check(vm.GetObjectStats().strings.Outstanding() == baseline, "intern growth and shrink release all user strings");
}

void ExecutionStackPool()
{
    const auto bytes = [] { return NeoCore::GetAllocationStats().poolBytes; };
    const long long initial = bytes();
    NeoExecContextPool pool;
    auto* first = pool.Acquire();
    first->m_sVarStack[0]._int = 42;
    const long long live = bytes();
    // 두 컨텍스트가 한 페이지를 공유한다. 반납한 쪽의 버퍼만 해제해야 한다.
    auto* second = pool.Acquire();
    Check(second->m_sVarStack.size() == 128 && bytes() == live + 128 * sizeof(VarInfo),
        "an unused call stack has no allocation");
    second->m_sVarStack[127]._int = 13;
    second->m_sVarStack.GrowSlots(1024);
    Check(second->m_sVarStack[127]._int == 13 && second->m_sVarStack[1023]._int == 0 &&
        bytes() == live + 1024 * sizeof(VarInfo), "move slots, zero the tail and publish only the capacity delta");
    second->m_sVarStack[127]._int = 0;
    second->m_sCallStack.push_back();
    second->m_sCallStack.clear();
    const auto grown = bytes();
    Check(grown > live + 1024 * sizeof(VarInfo), "account for the call stack");
    pool.Release(second);
    auto* reused = pool.Acquire();
    Check(reused == second && reused->m_sVarStack.size() == 1024 && bytes() == grown,
        "reuse buffers between collections");
    pool.Release(reused);
    Check(pool.Trim(NeoPoolClock::now()) == 0 && bytes() == live && first->m_sVarStack[0]._int == 42,
        "trim only idle buffers on a partially occupied page");
    second = pool.Acquire();
    Check(second->m_sVarStack.size() == 128, "regrow a trimmed slot on demand");
    pool.Release(second);
    pool.Release(first);
    Check(pool.Trim(NeoPoolClock::now()) > 0 && bytes() == initial, "return empty execution pages");
    Check(pool.Trim(NeoPoolClock::now()) == 0 && bytes() == initial, "repeated trim is idempotent");
}

// 오류 통지 중 같은 인스턴스로 한 번만 재진입한다.
thread_local NeoCore::Program* logProgram = nullptr;
void FailInLogHandler(const char* detail)
{
    Check(logProgram && std::strstr(detail, "list index out of range"), "report the original error exactly once");
    auto* program = logProgram;
    logProgram = nullptr;
    Check(!program->Call("Inner", {NeoCore::Scalar::Int(0)}).ok(), "nested log call must fail");
}

void FailedLogReentry(const NeoCore::RuntimeOptions& options)
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error, options);
    Check(!!runtime, error.message.c_str());
    auto program = runtime->Compile(R"NC(
        export int Inner(int divisor) { return 5 / divisor; }
        export int Update(int i) {
            string note = "event-message-" .. string(i);
            list<int> values = [1,2,3];
            return values[i] + note.len();
        }
    )NC", error);
    Check(program && program->Run().ok(), error.message.c_str());
    runtime->CollectGarbage(true);
    const auto base = runtime->GetObjectStats();
    NeoCore::SetLogHandler(nullptr, FailInLogHandler);
    for (int i = 7; i < 11; ++i) {
        logProgram = program.get();
        const auto result = program->Call("Update", {NeoCore::Scalar::Int(i)});
        Check(!logProgram && !result.ok() && result.error.message.find("list index out of range") != std::string::npos,
            "keep the outer error after the log handler fails");
    }
    NeoCore::SetLogHandler(nullptr, nullptr);
    runtime->CollectGarbage(true);
    const auto end = runtime->GetObjectStats();
    Check(end.lists.Outstanding() == base.lists.Outstanding() && end.strings.Outstanding() == base.strings.Outstanding(),
        "release the failed caller's list and string on log reentry");
    Check(program->Call("Update", {NeoCore::Scalar::Int(1)}).ok(), "reuse instance after failed log reentry");
}

void NestedCallOutOfMemory(const NeoCore::RuntimeOptions& options)
{
    NeoCore::HostSchema schema;
    const auto hook = schema.AddObject("Hook");
    Check(schema.AddGlobal("hook", hook), "register nested call fixture");
    auto& types = schema.Types();
    const auto each = schema.AddMethod(hook, "Each", types.Void(), {types.FunctionOf(types.Void(), {types.Int()})});
    const auto pass = schema.AddMethod(hook, "Pass", types.Void(), {types.ListOf(types.Int())});
    NeoCore::HostBindings bindings(schema,
        [](void* data, NeoCore::TypeId, NeoCore::ObjectHandle) -> void* { return data; }, &schema);
    Check(bindings.BindGlobal("hook", NeoCore::ObjectHandle(1)), "bind nested call fixture");
    Check(bindings.Bind(each, [](NeoCore::HostCall& call) {
        return call.CallScript(call.Argument(0), {NeoCore::Scalar::Int(5)}).ok();
    }), "bind closure call");
    Check(bindings.Bind(pass, [](NeoCore::HostCall& call) {
        return call.CallScript("Fill", {call.Argument(0)}).ok();
    }), "bind list argument call");
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(bindings, error, options);
    Check(!!runtime, error.message.c_str());
    auto program = runtime->Compile(R"NC(
        export void Fill(list<int> values) { values.reserve(16384); }
        export void Captured() {
            list<int> big = [];
            hook.Each(fn(int i)->void { Fill(big); });
        }
        export void Passed() { list<int> big = []; hook.Pass(big); }
    )NC", error);
    Check(program && program->Run().ok(), error.message.c_str());
    runtime->CollectGarbage(true);
    const auto base = runtime->GetObjectStats();
    for (const char* name : {"Captured", "Passed"}) {
        Check(program->Call(name).ok(), "normal nested host call");
        for (int i = 0; i < 4; ++i) {
            failListReserve = true;
            const auto result = program->Call(name);
            Check(!failListReserve && !result.ok() && result.error.message.find("out of memory") != std::string::npos,
                "propagate nested reserve failure");
            Check(program->Reset(error) && program->Run().ok(), "reset after nested call failure");
            runtime->CollectGarbage(true);
            const auto end = runtime->GetObjectStats();
            Check(end.lists.Outstanding() == base.lists.Outstanding() &&
                end.closures.Outstanding() == base.closures.Outstanding() &&
                end.cells.Outstanding() == base.cells.Outstanding(), "release nested arguments and closure after OOM");
        }
        Check(program->Call(name).ok(), "nested call after reset");
    }
}

void FrameOwnership()
{
    NeoCore::HostSchema schema;
    const auto object = schema.AddObject("Trap");
    Check(schema.AddGlobal("trap", object), "register exception fixture");
    const auto fail = schema.AddMethod(object, "Fail", schema.Types().Int(), {schema.Types().String()});
    int calls = 0;
    NeoCore::HostBindings bindings(schema,
        [](void* data, NeoCore::TypeId, NeoCore::ObjectHandle) -> void* { return data; }, &calls);
    Check(bindings.BindGlobal("trap", NeoCore::ObjectHandle(1)), "bind exception fixture");
    Check(bindings.Bind(fail, [&calls](NeoCore::HostCall&) -> bool {
        ++calls;
        throw std::runtime_error("intentional host failure");
    }), "bind throwing callback");
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(bindings, error);
    Check(!!runtime, error.message.c_str());
    runtime->CollectGarbage(true);
    const auto baseline = NeoCore::GetAllocationStats();
    for (bool debug : {false, true}) for (bool deferred : {false, true}) {
        runtime->SetDeferredDestruction(deferred);
        auto program = runtime->Compile(R"NC(
            import system;
            import coroutine;
            struct Row { Vector3 pos; string label; list<int> values; };
            Quaternion rot = Quaternion(1,0,0,0);
            Row root = Row(Vector3(1,2,3), "root", [7]);
            list<string> names = [root.label];
            map<string,int> ids = {"root":7};
            set<string> keys = set<string>();
            keys.add(names[0]);
            array<float> data = array<float>(8);
            AsyncRequest request = system.async_create();
            string Leaf(int mode, list<int> values, string prefix) {
                Vector3 v = Vector3(1,2,3);
                Row row = Row(v, prefix .. "!", values);
                list<string> labels = [row.label];
                fn()->string read = fn()->string { return labels[0]; };
                if (mode == 0) return read();
                if (mode == 1) return prefix .. values[mode];
                if (mode == 2) return prefix .. trap.Fail(read() .. "?");
                sleep(0);
                return read();
            }
            string Middle(int mode, Row parent) {
                array<float> local = array<float>(16);
                map<string,int> copy = ids.clone();
                string result = Leaf(mode, parent.values, parent.label .. "+");
                if (copy["root"] == 7 && local.len() == 16) return result;
                return "wrong";
            }
            string Top(int mode) {
                list<Row> rows = [root];
                return Middle(mode, rows[0]);
            }
            export string Window() {
                list<string> result = names.clone();
                fn()->string read = fn()->string { return result[0] .. "!"; };
                return read();
            }
            export void Discard() { Window(); }
            export string Early() { return Top(0); }
            export string Bounds() { return Top(1); }
            export string ThrowHost() { return Top(2); }
            export string Pause() { return Top(3); }
        )NC", error, "frames.nc", debug);
        Check(!!program, error.message.c_str());
        auto instance = program->CreateInstance(error);
        Check(instance && instance->Run().ok(), "initialize owned globals");
        runtime->CollectGarbage(true);
        const auto globals = NeoCore::GetAllocationStats();
        // 호출 인자를 채우는 도중, 반환 직후, 결과를 가져온 직후까지 한 명령씩 경계를 옮긴다.
        NeoCore::ExecutionLimits limits;
        for (unsigned budget = 1; ; ++budget) {
            Check(budget < 128, "bounded window fixture");
            limits.instructionBudget = budget;
            const auto result = instance->Call("Window", {}, limits);
            Check(result.ok(), result.error.message.c_str());
            if (!result.suspended()) {
                Check(result.value.asString() == "root!", "completed window result");
                break;
            }
            Check(instance->Cancel(error), "cancel at instruction boundary");
            CheckOwners(*runtime, globals, "cancel around call window");
        }
        Check(instance->Call("Discard").ok(), "discard forwarded reference result");
        CheckOwners(*runtime, globals, "discard forwarded reference releases the call window");
        for (int i = 0; i < 2; ++i) {
            const auto early = instance->Call("Early");
            Check(early.ok() && early.value.asString() == "root+!", "return owned value through three frames");
            CheckOwners(*runtime, globals, "early return releases only locals");
            Check(!instance->Call("Bounds").ok(), "inner bounds error");
            CheckOwners(*runtime, globals, "bounds error unwinds all frames");
            const int before = calls;
            Check(!instance->Call("ThrowHost").ok() && calls == before + 1, "host callback threw");
            CheckOwners(*runtime, globals, "throw unwinds native arguments and script frames");
            Check(instance->Call("Pause").suspended(), "suspend nested calls");
            runtime->CollectGarbage(true);
            Check(NeoCore::GetAllocationStats().lists > globals.lists, "suspended frames are live");
            Check(instance->Cancel(error), "cancel nested calls");
            CheckOwners(*runtime, globals, "cancel releases only locals");
        }
        Check(instance->Call("Pause").suspended() && instance->Reset(error), "reset suspended instance");
        Check(instance->Run().ok(), "initialize after reset");
        CheckOwners(*runtime, globals, "reset replaces globals exactly once");
        Check(instance->Call("Pause").suspended(), "suspend before teardown");
        program.reset();
        instance.reset();
        CheckOwners(*runtime, baseline, "destroy suspended instance and globals");
    }
}

// 결과를 받지 않는 호출문도 참조 결과를 바로 놓고, 두 칸짜리 결과 뒤의 인자를 제자리에 전달해야 한다.
void DiscardedResults()
{
    NeoCore::HostSchema schema;
    const auto object = schema.AddObject("Maker");
    Check(schema.AddGlobal("maker", object), "register result fixture");
    const auto name = schema.AddMethod(object, "Name", schema.Types().String(), {schema.Types().String()});
    const auto place = schema.AddMethod(object, "Place", schema.Types().Vector3(),
        {schema.Types().String(), schema.Types().Vector3(), schema.Types().Int()});
    int placed = 0;
    NeoCore::HostBindings bindings(schema,
        [](void* data, NeoCore::TypeId, NeoCore::ObjectHandle) -> void* { return data; }, &placed);
    Check(bindings.BindGlobal("maker", NeoCore::ObjectHandle(1)), "bind result fixture");
    Check(bindings.Bind(name, [](NeoCore::HostCall& call) -> bool {
        call.ReturnString(call.String(0) + " from host");
        return true;
    }), "bind string result");
    Check(bindings.Bind(place, [&placed](NeoCore::HostCall& call) -> bool {
        const auto value = call.Vector3(1);
        if (call.String(0) == "at 5" && value.x == 1 && value.y == 2 && value.z == 3 && call.Int(2) == 4) ++placed;
        call.ReturnVector3(value);
        return true;
    }), "bind vector result");
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(bindings, error);
    Check(!!runtime, error.message.c_str());
    // 이름마다 한 종류의 호출문만 두어 어느 호출이 결과를 남겼는지 바로 알 수 있게 한다.
    const char* const cases[] = {"Remove", "Pop", "Text", "Clone", "Keys", "Json", "Host", "Named", "Stale", "Closure", "Chained", "Record",
        "Lists", "Vectors"};
    for (bool debug : {false, true}) {
        auto program = runtime->Compile(R"NC(
            import math;
            import system;
            import coroutine;
            struct Row { string label; list<int> values; Vector3 pos; };
            float seen = 0.0;
            string Label(int i) { return "label " .. i; }
            fn(int)->string Capture(int i) { list<int> held = [i]; return fn(int k)->string { return "held " .. held[0] + k; }; }
            list<string> Labels(int i) { return [Label(i), Label(i + 1)]; }
            Row Make(int i) { return Row(Label(i), [i], Vector3(1,2,3)); }
            Vector2 Two(string text, Vector3 v, int k) { if (text == "at 5") seen += v.x + v.y * 10 + v.z * 100 + k * 1000; return Vector2(1,2); }
            Vector3 Three(string text, Vector3 v, int k) { if (text == "at 5") seen += v.x + v.y * 10 + v.z * 100 + k * 1000; return v; }
            Vector4 Four(string text, Vector3 v, int k) { if (text == "at 5") seen += v.x + v.y * 10 + v.z * 100 + k * 1000; return Vector4(1,2,3,4); }
            Quaternion Turn(string text, Vector3 v, int k) { if (text == "at 5") seen += v.x + v.y * 10 + v.z * 100 + k * 1000; return Quaternion(1,0,0,0); }
            string Slow(string text) { sleep(0); return text .. "!"; }
            int Fill(int k) { int a = k + 1; int b = a + 1; int c = b + 1; int d = c + 1; int e = d + 1; int f = e + 1; return a + b + c + d + e + f; }

            export void Remove() { list<string> a = Labels(5); a.remove(0); }
            export void Pop() { list<string> a = Labels(5); a.pop(); }
            export void Text() { string s = Label(5); s.upper(); s.sub(0, 3); s.split(" "); }
            export void Clone() { list<string> a = Labels(5); a.clone(); set<string> b = set<string>(a); b.clone(); }
            export void Keys() { map<string,string> m = {}; m[Label(5)] = Label(6); m.keys(); m.values(); }
            export void Json() { list<int> a = [5]; system.jsonEncode(a); system.jsonDecode<list<string>>("[\"a\",\"b\"]"); }
            export void Host() { maker.Name(Label(5)); }
            export void Named() { fn(int)->string f = Label; f(5); }
            // 앞 호출이 호출 창 자리에 남긴 값을 결과로 오인해 놓으면 안 된다.
            export void Stale() { Fill(1234567); Named(); }
            export void Closure() { fn(int)->string f = Capture(5); f(6); }
            export void Chained() { Capture(5)(6); }
            export void Record() { fn(int)->Row f = Make; f(5); }
            export void Lists() { fn(int)->list<string> f = Labels; f(5); }
            export float Vectors() {
                seen = 0.0;
                int i = 5;
                fn(string,Vector3,int)->Vector2 two = Two; two("at " .. i, Vector3(1,2,3), 4);
                fn(string,Vector3,int)->Vector3 three = Three; three("at " .. i, Vector3(1,2,3), 4);
                fn(string,Vector3,int)->Vector4 four = Four; four("at " .. i, Vector3(1,2,3), 4);
                fn(string,Vector3,int)->Quaternion turn = Turn; turn("at " .. i, Vector3(1,2,3), 4);
                maker.Place("at " .. i, Vector3(1,2,3), 4);
                return seen;
            }
            export void Pause() { fn(string)->string f = Slow; f(Label(5)); }
            export void All() {
                Remove(); Pop(); Text(); Clone(); Keys(); Json(); Host(); Named(); Stale(); Closure(); Chained(); Record(); Lists(); Vectors();
            }
        )NC", error, "discard.nc", debug);
        Check(!!program, error.message.c_str());
        auto instance = program->CreateInstance(error);
        Check(instance && instance->Run().ok(), "initialize discard fixture");
        runtime->CollectGarbage(true);
        const auto globals = NeoCore::GetAllocationStats();
        for (const char* entry : cases) {
            const auto result = instance->Call(entry);
            Check(result.ok() && !result.suspended(), entry);
            CheckOwners(*runtime, globals, entry);
        }
        placed = 0;
        const auto vectors = instance->Call("Vectors");
        Check(vectors.ok() && vectors.value.asFloat() == 4 * 4321.0 && placed == 1, "arguments before a discarded vector result");
        Check(instance->Call("Pause").suspended() && instance->Cancel(error), "cancel a discarded function value call");
        CheckOwners(*runtime, globals, "cancelled discard releases arguments and result");
        // 인자 준비, 호출, 반환의 각 명령 경계에서 멈춰도 결과를 두 번 놓거나 남기지 않는다.
        NeoCore::ExecutionLimits limits;
        for (unsigned budget = 1; ; ++budget) {
            Check(budget < 1024, "bounded discard fixture");
            limits.instructionBudget = budget;
            const auto result = instance->Call("All", {}, limits);
            Check(result.ok(), result.error.message.c_str());
            if (!result.suspended()) break;
            Check(instance->Cancel(error), "cancel around a discarded result");
            CheckOwners(*runtime, globals, "cancel around a discarded result");
        }
        CheckOwners(*runtime, globals, "completed discard fixture");
    }
}

void DeferredCoroutineFrames()
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "create coroutine runtime");
    runtime->SetDeferredDestruction(true);
    const auto baseline = NeoCore::GetAllocationStats();
    for (int i = 0; i < 10; ++i) {
        auto program = runtime->Compile(R"NC(
            import coroutine;
            struct Row { coroutine<fn()->void> job; };
            void Work() { list<int> owned = [23,54]; yield; yield; print(owned.len()); }
            Row row = Row(coroutine.create(Work));
            coroutine.resume(row.job);
            coroutine.resume(row.job);
        )NC", error);
        Check(program && program->Run().ok(), "suspend with owned frame slots");
        runtime->CollectGarbage(true);
        program.reset();
        Check(runtime->GetCollectionStats().pendingDestruction != 0, "deferred coroutine owner");
        runtime->CollectGarbage(true);
        const auto after = NeoCore::GetAllocationStats();
        Check(after.lists == baseline.lists && after.coroutines == baseline.coroutines &&
            !runtime->GetCollectionStats().HasPendingWork(), "release frames after program teardown");
    }
}

void ReadDuringPass()
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "read runtime");
    auto program = runtime->Compile(R"NC(
        struct Row { int id; list<Row> children; };
        struct Node { int id; list<Node> links; };
        list<list<Row>> groups = [[]];
        export int Setup() {
            list<Row> live = groups[0];
            for (int i in 0,2048) live.append(Row(i,null));
            list<Node> dead = [];
            dead.append(Node(0,dead));
            return live.len();
        }
        int Count(list<Row> rows) { return rows.len(); }
        export int Read() { return Count(groups[0]); }
    )NC", error);
    Check(program && program->Run().ok() && program->Call("Setup").ok(), "setup read graph");
    for (int i = 0; i < 100; ++i) {
        const auto result = program->Call("Read");
        Check(result.ok() && result.value.asInt() == 2048, "read during pass");
        runtime->CollectGarbage();
    }
    const auto stats = runtime->GetCollectionStats();
    Check(stats.slots > 2048 && !stats.restarts && stats.unreachable == 2,
        "read aliases allow unrelated cycle to finish during a real scan");

    CNeoVM vm;
    const auto before = Lists(vm);
    auto root = List(vm);
    Check(root._lst->InsertLast(&root), "late release cycle");
    vm.QueueContainerForCycleCheck(root);
    CollectionTestAccess::Step(vm, 5);
    Check(vm.GetCollectionStats().inProgress, "paused after live seed");
    --root._lst->_refCount;
    vm.QueueContainerForCycleCheck(root, CNeoVM::ReleaseSource::WorkerSlot);
    root = BoundaryValue();
    vm.CollectCycles(true);
    Check(Lists(vm) == before, "late external drop keeps a ticket");
}

// GC가 원래 간선을 센 뒤 다른 곳에 목록을 옮긴다. 참조 수가 우연히 이전 집계와
// 같아져도 새 소유자의 목록을 회수하면 안 된다. 세 가지 저장소가 같은 해제 경로를 쓴다.
void MoveDuringPass()
{
    const std::string common = R"NC(
        struct Row { int id; list<Row> kids; };
        struct Box { list<Row> kids; };
        Box saved = Box(null);
        bool Intact() {
            return saved.kids.len() == 2048 && saved.kids[0].id == 0 && saved.kids[2047].id == 2047;
        }
    )NC";
    const char* cases[] = {
        R"NC(
            export bool Move() {
                list<Box> boxes = [Box([])];
                for (int i in 0,2048) boxes[0].kids.append(Row(i,null));
                sleep(0);
                saved.kids = boxes[0].kids;
                boxes[0].kids = null;
                sleep(0);
                return Intact();
            }
        )NC",
        R"NC(
            int Count(list<list<Row>> rows) { return rows.len(); }
            export bool Move() {
                list<list<Row>> holder = [[]];
                int n = Count(holder);
                for (int i in 0,2048) holder[0].append(Row(i,null));
                sleep(0);
                saved.kids = holder[0];
                holder[0] = null;
                sleep(0);
                return n == 1 && Intact();
            }
        )NC",
        R"NC(
            fn()->void Make() {
                list<Row> rows = [];
                for (int i in 0,2048) rows.append(Row(i,null));
                return fn()->void { saved.kids = rows; rows = null; };
            }
            void Borrow(fn()->void move) {}
            export bool Move() {
                fn()->void move = Make();
                Borrow(move);
                sleep(0);
                move();
                sleep(0);
                return Intact();
            }
        )NC"
    };
    for (const auto script : cases) {
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile(common + script, error);
        Check(!!program, error.message.c_str());
        Check(program->Run().ok(), "initialize saved list owner");
        program->CollectGarbage(true);
        Check(program->Call("Move").suspended(), "pause before changing a counted edge");
        program->CollectGarbage();
        const auto before = program->GetCollectionStats();
        Check(before.inProgress, "pause while walking the old owner");
        Check(program->Resume().suspended(), "move the list and release its previous edge");
        for (int i = 0; i < 64 && program->GetCollectionStats().HasPendingWork(); ++i)
            program->CollectGarbageForFrame();
        const auto after = program->GetCollectionStats();
        const auto result = program->Resume();
        Check(result.ok() && result.value.asBool(), "a moved list must keep its live rows");
        Check(after.restarts > before.restarts && !after.HasPendingWork(), "discard stale edges and finish");
    }
}

// 매번 같은 간선을 바꿔도 작업량을 늘려 일반 탐색을 끝내야 한다.
// 다른 순환까지 계속 쌓이면 안전 지점에서 긴급 회수가 그 잔량을 비운다.
void RepeatedEdgeChanges()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(R"NC(
        struct Row { int id; list<Row> kids; };
        struct Box { list<Row> kids; };
        fn()->int Build() {
            list<Box> boxes = [Box([]), Box([])];
            for (int i in 0,2048) {
                boxes[0].kids.append(Row(i,null));
                boxes[1].kids.append(Row(i,null));
            }
            return fn()->int {
                list<Row> tmp = boxes[0].kids;
                boxes[0].kids = boxes[1].kids;
                boxes[1].kids = tmp;
                return boxes[0].kids.len() + boxes[1].kids.len();
            };
        }
        fn()->int swap = Build();
        void Drop() {
            list<fn()->int> items = [];
            items.append(fn()->int { return items.len(); });
        }
        export int Frame(int n) {
            for (int i in 0,n) Drop();
            return swap();
        }
    )NC", error);
    Check(!!program, error.message.c_str());
    for (bool growing : {false, true}) {
        auto instance = program->CreateInstance(error);
        Check(instance && instance->Run().ok(), "initialize changing graph");
        program->CollectGarbage(true);
        const auto start = program->GetCollectionStats();
        const auto live = program->GetObjectStats().closures.Outstanding();
        bool finished = false;
        for (int i = 0; i < 32; ++i) {
            const int n = growing ? 100 : (i == 0 ? 1 : 0);
            const auto result = instance->Call("Frame", {NeoCore::Scalar::Int(n)});
            Check(result.ok() && result.value.asInt() == 4096, "swaps preserve both lists");
            program->CollectGarbageForFrame();
            const auto stats = program->GetCollectionStats();
            if (!stats.inProgress && stats.unreachable > start.unreachable &&
                program->GetObjectStats().closures.Outstanding() == live) finished = true;
        }
        const auto end = program->GetCollectionStats();
        Check(end.restarts > start.restarts && finished, "repeated changes must not starve unrelated cycles");
        Check((end.emergencyCollections > start.emergencyCollections) == growing,
            "only sustained pressure needs emergency collection");
    }
}

void ChangedGraph()
{
    // 작은 예산으로 시작해 참조 감소와 새 외부 소유권이 서로 다른 호출에 생기게 한다.
    CNeoVM vm;
    auto a = List(vm), b = List(vm);
    Check(a._lst->InsertLast(&b) && b._lst->InsertLast(&a), "cross links");
    vm.QueueContainerForCycleCheck(a);
    CollectionTestAccess::Step(vm, 3);
    vm.Var_Release(&b);
    Check(!vm.GetCollectionStats().inProgress, "cancel touched child before reuse");
    CollectionTestAccess::Step(vm, 3);
    BoundaryValue held;
    vm.Move(&held, a._lst->At(0));
    vm.CollectCycles(true);
    Check(Lists(vm) == 2 && held._lst->At(0)->_lst == a._lst, "new external owner");
    vm.Var_Release(&a);
    vm.Var_Release(&held);
    vm.CollectCycles(true);
    Check(!Lists(vm), "late owner dropped");

}

// 독립적인 작은 순환은 할당이 계속 거부되어도 일부씩 회수할 수 있어야 한다.
void PersistentCollectionPressure(const NeoCore::RuntimeOptions& options)
{
    for (bool force : {false, true}) for (size_t limit : {1u, 1024u}) {
        NeoCore::Error error;
        auto runtime = NeoCore::Runtime::Create(error, options);
        Check(!!runtime, error.message.c_str());
        auto program = runtime->Compile(R"NC(
            void Make(int i) {
                list<fn()->int> l = [];
                l.append(fn()->int { return l.len() + i; });
            }
            export void Emit(int count) { for (int i in 0,count) Make(i); }
        )NC", error);
        Check(program && program->Run().ok(), "prepare persistent pressure");
        program->SetEmptyPageHoldSeconds(0);
        program->SetTrimPagesPerCall(4);
        runtime->CollectGarbage(true);
        const auto base = runtime->GetObjectStats();
        const int count = 256;
        Check(program->Call("Emit", {NeoCore::Scalar::Int(count)}).ok() && program->Reset(error),
            "leave detached closure cycles");
        const auto before = runtime->GetCollectionStats();
        Check(runtime->GetObjectStats().closures.Outstanding() == base.closures.Outstanding() + count,
            "all cycles start pending");
        rejectFrom = limit;
        if (force) runtime->CollectGarbage(true);
        else {
            // 작은 묶음을 반복해서 남은 예산을 사용해야 이 호출 수 안에 모두 비울 수 있다.
            for (int i = 0; i < 64 && runtime->GetCollectionStats().HasPendingWork(); ++i) {
                if (i % 2) runtime->CollectGarbageForFrame();
                else runtime->CollectGarbage(false);
            }
        }
        rejectFrom = 0;
        const auto after = runtime->GetCollectionStats();
        Check(!after.HasPendingWork() && after.restarts > before.restarts &&
            after.unreachable >= before.unreachable + 2 * count, "shrink and drain under sustained pressure");
        Check(limit != 1 || !after.scratchBytes, "no heap scratch during cold recovery");
        Check(runtime->GetObjectStats().closures.Outstanding() == base.closures.Outstanding() &&
            runtime->GetObjectStats().lists.Outstanding() == base.lists.Outstanding(), "recover lists and closures");
        if (!force && limit == 1) {
            Check(program->Run().ok() && program->Call("Emit", {NeoCore::Scalar::Int(1024)}).ok(),
                "second burst for pressure relief");
            rejectFrom = 1;
            runtime->CollectGarbage(false);
            rejectFrom = 0;
            Check(runtime->GetCollectionStats().unreachable > after.unreachable, "first bounded call makes progress");
            for (int i = 0; i < 160 && runtime->GetCollectionStats().HasPendingWork(); ++i)
                runtime->CollectGarbage(false);
            Check(!runtime->GetCollectionStats().HasPendingWork() && runtime->GetCollectionStats().scratchBytes,
                "restore ordinary batches after pressure subsides");
        }
    }
}

// 서로 다른 후보가 같은 생존 순환을 가리킨다. 작은 묶음마다 순환 전체를 다시 방문하게 된다.
void SharedCycleRecovery(bool force)
{
    CNeoVM vm;
    const int count = 128;
    std::vector<BoundaryValue> live;
    for (int i = 0; i < 2 * count; ++i) live.push_back(List(vm));
    for (int i = 0; i < count; ++i) {
        Check(live[i]._lst->InsertLast(&live[(i + 1) % count]), "link live ring");
        Check(live[count + i]._lst->InsertLast(&live[0]), "point to shared ring");
        vm.QueueContainerForCycleCheck(live[count + i]);
    }
    bool failed = false;
    rejectFrom = 1;
    try { vm.CollectCycles(true); } catch (const std::bad_alloc&) { failed = true; }
    rejectFrom = 0;
    const auto before = vm.GetCollectionStats();
    Check(failed && before.pendingCandidates == count && !before.inProgress &&
        CollectionTestAccess::RetryBatches(vm) == 16, "preserve candidates and retry limit after failed forced scan");

    if (force) vm.CollectCycles(true);
    else {
        // 첫 묶음을 여러 번 중단한 뒤 나머지를 프레임 수집으로 처리한다.
        CollectionTestAccess::Step(vm, 1);
        CollectionTestAccess::Step(vm, 1);
        Check(vm.GetCollectionStats().inProgress && CollectionTestAccess::RetryBatches(vm) == 16,
            "paused scans do not count as completed batches");
        vm.CollectForFrame(0);
        Check(CollectionTestAccess::RetryBatches(vm) == 15, "count a resumed batch exactly once");
        for (int i = 0; i < count && vm.GetCollectionStats().HasPendingWork(); ++i)
            vm.CollectForFrame(0);
    }
    const auto after = vm.GetCollectionStats();
    Check(!after.HasPendingWork() && after.unreachable == before.unreachable &&
        vm.GetObjectStats().lists.Outstanding() == 2 * count, "keep the live shared graph");
    // 16개 묶음 뒤 강제 회수는 한 번, 프레임 회수는 최소 16개 후보씩 모아 순환을 방문한다.
    const int maxScans = 16 + (force ? 1 : count / 16);
    Check(after.objects - before.objects <= static_cast<unsigned>(count * (1 + maxScans)),
        force ? "bound forced visits after pressure" : "bound frame visits after pressure");
    for (auto& value : live) vm.Var_Release(&value);
    vm.CollectCycles(true);
    Check(!vm.GetObjectStats().lists.Outstanding() && !vm.GetCollectionStats().HasPendingWork(),
        "release the shared graph after dropping owners");
}

template<size_t N>
void MakeRetryRing(CNeoVM& vm, BoundaryValue (&ring)[N])
{
    for (auto& item : ring) item = List(vm);
    for (size_t i = 0; i < N; ++i)
        Check(ring[i]._lst->InsertLast(&ring[(i + 1) % N]), "link shared ring for allocation retry");
}

void FrameRetryBatches()
{
    CNeoVM vm;
    // 내장 배열 16칸에 루트 하나와 공통 순환 7개를 두 번씩 기록할 수 있다.
    BoundaryValue ring[7];
    MakeRetryRing(vm, ring);
    BoundaryValue roots[32];
    for (auto& root : roots) {
        root = List(vm);
        Check(root._lst->InsertLast(&ring[0]), "share small ring");
        vm.QueueContainerForCycleCheck(root);
    }
    const auto budget = CollectionTestAccess::GraphBudget(vm);
    rejectFrom = 1;
    vm.CollectForFrame(0);
    rejectFrom = 0;
    const auto first = vm.GetCollectionStats();
    Check(first.restarts && first.pendingCandidates == 16 && !first.inProgress && !first.scratchBytes,
        "finish sixteen small batches in one frame within the original allowances");
    Check(!CollectionTestAccess::RetryBatches(vm), "restore normal batches within one frame");
    Check(CollectionTestAccess::GraphBudget(vm) == budget, "allocation retries alone do not grow the frame budget");
    vm.CollectForFrame(0);
    const auto second = vm.GetCollectionStats();
    Check(!second.HasPendingWork() && second.objects - first.objects == 16 + 7,
        "visit the shared ring only once in the next frame");
    for (auto& root : roots) vm.Var_Release(&root);
    for (auto& value : ring) vm.Var_Release(&value);
    vm.CollectCycles(true);
    Check(!vm.GetObjectStats().lists.Outstanding(), "release small ring");
}

// 16번째 묶음에서 같은 자식을 여러 번 가리켜 회색 또는 검은색 탐색이 다음 프레임까지 이어지게 한다.
void ResumeFinalRetryBatch(int extraEdges)
{
    CNeoVM vm;
    BoundaryValue ring[7], live[16];
    MakeRetryRing(vm, ring);
    for (auto& root : live) {
        root = List(vm);
        Check(root._lst->InsertLast(&ring[0]), "share the live ring");
        BoundaryValue alias;
        vm.Move(&alias, &root);
        vm.Var_Release(&alias);
    }
    for (int i = 0; i < extraEdges; ++i)
        Check(live[15]._lst->InsertLast(&ring[0]), "extend the sixteenth scan");
    for (int i = 0; i < 48; ++i) {
        auto dead = List(vm);
        Check(dead._lst->InsertLast(&dead), "queue a self-cycle behind the live roots");
        vm.Var_Release(&dead);
    }

    rejectFrom = 1;
    vm.CollectForFrame(0);
    rejectFrom = 0;
    const auto paused = vm.GetCollectionStats();
    const auto liveAndPending = vm.GetObjectStats().lists.Outstanding();
    Check(paused.inProgress && CollectionTestAccess::RetryBatches(vm) == 1 &&
        paused.pendingCandidates == 48 && !paused.unreachable, "pause within the final retry batch");

    vm.CollectForFrame(0);
    const auto resumed = vm.GetCollectionStats();
    Check(!resumed.inProgress && !CollectionTestAccess::RetryBatches(vm) &&
        resumed.candidates == paused.candidates + 16 && resumed.pendingCandidates == 32 &&
        resumed.unreachable == paused.unreachable + 16 && vm.GetObjectStats().lists.Outstanding() == liveAndPending - 16,
        "reclaim the following self-cycles in the frame that finishes the final retry batch");

    for (auto& root : live) vm.Var_Release(&root);
    for (auto& item : ring) vm.Var_Release(&item);
    vm.CollectCycles(true);
    Check(!vm.GetObjectStats().lists.Outstanding(), "release the remaining cycles and live ring");
}

// 한 프레임에 같은 후보가 16개씩 다시 들어오면, 실패한 묶음을 뒤에 붙일 때
// 앞의 31개는 매번 17, 8, 4, 2개짜리 실패 묶음에만 들어간다.
void FrameRetryOrder()
{
    CNeoVM vm;
    BoundaryValue ring[7], roots[46];
    MakeRetryRing(vm, ring);
    for (auto& root : roots) {
        root = List(vm);
        Check(root._lst->InsertLast(&ring[0]), "share ring on retry");
    }
    auto repeat = [&]() {
        for (int i = 30; i < 46; ++i) {
            BoundaryValue alias;
            vm.Move(&alias, &roots[i]);
            vm.Var_Release(&alias);
        }
        vm.CollectForFrame(0);
    };
    auto dead = List(vm);
    Check(dead._lst->InsertLast(&dead), "self cycle before recurring candidates");
    rejectFrom = 1;
    for (int i = 0; i < 16; ++i) repeat();
    const auto before = vm.GetCollectionStats();
    vm.Var_Release(&dead);
    for (int i = 0; i < 30; ++i) vm.QueueContainerForCycleCheck(roots[i]);
    repeat();
    const auto first = vm.GetCollectionStats();
    Check(first.restarts > before.restarts && first.unreachable == before.unreachable + 1 &&
        vm.GetObjectStats().lists.Outstanding() == 53,
        "retry the oldest cycle before recurring live candidates");
    // 후보 47개 중 16개에서 멈추면 31개가 남는다. 작업량이 남으면 루트 한도까지 이어가야 한다.
    Check(first.pendingCandidates < 31, "continue after sixteen small batches within the frame limits");
    for (int i = 0; i < 16; ++i) repeat();
    rejectFrom = 0;
    Check(!vm.GetCollectionStats().HasPendingWork() && !vm.GetCollectionStats().scratchBytes,
        "drain the original backlog without allocating");
    for (auto& root : roots) vm.Var_Release(&root);
    for (auto& item : ring) vm.Var_Release(&item);
    vm.CollectCycles(true);
    Check(!vm.GetObjectStats().lists.Outstanding(), "release recurring candidates and their shared ring");
}

// 하나로 줄여도 분류할 수 없는 루트는 뒤로 보내 다음 호출에서 작은 순환을 먼저 회수한다.
void IndivisibleRetryOrder()
{
    CNeoVM vm;
    BoundaryValue ring[9];
    MakeRetryRing(vm, ring);
    vm.QueueContainerForCycleCheck(ring[0]);
    auto dead = List(vm);
    Check(dead._lst->InsertLast(&dead), "small cycle behind large ring");
    vm.Var_Release(&dead);
    rejectFrom = 1;
    for (unsigned i = 0; i < 2; ++i) {
        bool failed = false;
        try { vm.CollectCycles(true); } catch (const std::bad_alloc&) { failed = true; }
        const auto stats = vm.GetCollectionStats();
        Check(failed && !stats.inProgress && stats.pendingCandidates == 2u - i &&
            stats.unreachable == i, "an indivisible root yields to the next candidate");
    }
    rejectFrom = 0;
    for (auto& item : ring) vm.Var_Release(&item);
    vm.CollectCycles(true);
    Check(!vm.GetObjectStats().lists.Outstanding() && !vm.GetCollectionStats().HasPendingWork(),
        "reclaim the large ring when memory returns");
}

// 맵, 목록, 맵을 꺼낸 뒤 중단한다. 마지막 맵이 중단 중에 다시 등록되어도
// 재시도는 첫 맵부터 시작하고, 다시 등록된 맵은 큐에 한 번만 남아야 한다.
void ResumedRetryOrder()
{
    CNeoVM vm;
    BoundaryValue maps[2], key(NS_INT(1));
    for (auto& value : maps) {
        value = BoundaryValue(VAR_MAP);
        value._tbl = vm.TableAlloc(4, MapLayout(VAR_INT, VAR_MAP));
        ++value._tbl->_refCount;
        Check(value._tbl->Insert(&key, &value), "link retry map");
    }
    vm.Var_Release(&maps[0]);
    vm.QueueContainerForCycleCheck(maps[1]);
    BoundaryValue ring[9];
    MakeRetryRing(vm, ring);
    vm.QueueContainerForCycleCheck(ring[0]);
    CollectionTestAccess::Step(vm, 3);
    Check(vm.GetCollectionStats().inProgress && !vm.GetCollectionStats().pendingCandidates,
        "pause after selecting mixed candidates");
    vm.QueueContainerForCycleCheck(maps[1], CNeoVM::ReleaseSource::WorkerSlot);
    rejectFrom = 1;
    bool failed = false;
    try { vm.CollectCycles(true); } catch (const std::bad_alloc&) { failed = true; }
    rejectFrom = 0;
    const auto stats = vm.GetCollectionStats();
    Check(failed && stats.unreachable == 1 && stats.pendingCandidates == 2 && !stats.inProgress &&
        vm.GetObjectStats().maps.Outstanding() == 1, "restore the original queue turn without duplicating a live map");
    vm.Var_Release(&maps[1]);
    for (auto& item : ring) vm.Var_Release(&item);
    vm.CollectCycles(true);
    Check(!vm.GetObjectStats().maps.Outstanding() && !vm.GetObjectStats().lists.Outstanding() &&
        !vm.GetCollectionStats().HasPendingWork(), "release mixed retry graph");
}

void FailedContinuation()
{
    CNeoVM vm;
    auto root = List(vm);
    Check(root._lst->InsertLast(&root), "retry self");
    for (int i = 0; i < 128; ++i) {
        auto child = List(vm);
        Check(root._lst->InsertLast(&child) && child._lst->InsertLast(&root), "retry children");
        vm.Var_Release(&child);
    }
    vm.Var_Release(&root);
    CollectionTestAccess::Step(vm, 1);
    Check(vm.GetCollectionStats().inProgress, "retry resumed");
    rejectFrom = 1;
    for (int i = 0; i < 2; ++i) {
        bool interrupted = false;
        try { vm.CollectCycles(true); } catch (const std::bad_alloc&) { interrupted = true; }
        const auto stats = vm.GetCollectionStats();
        Check(interrupted && stats.pendingCandidates && !stats.inProgress && !stats.unreachable &&
            vm.GetObjectStats().lists.Outstanding() == 129, "preserve indivisible graph");
    }
    rejectFrom = 0;
    vm.CollectCycles(true);
    Check(!Lists(vm) && !vm.GetCollectionStats().HasPendingWork(), "retry after continuation");
}

void ClosureSlices()
{
    CNeoVM vm;
    auto layout = std::make_shared<ClosureCaptureLayout>();
    const std::vector<VAR_TYPE> types = {VAR_LIST, VAR_VEC3, VAR_LIST};
    layout->cells.Build(types, types.size());
    for (auto type : types) layout->policies.push_back(PolicyOfType(type));
    layout->mayContainContainer = true;
    auto child = List(vm);
    for (bool sliced : {false, true})
    {
        BoundaryValue owner(VAR_CLOSURE);
        ClosureInfo* closure = owner._closure = vm.ClosureAlloc(0, layout);
        ++closure->_refCount;
        for (size_t i : {0, 2})
        {
            closure->Capture(i)->_lst = child._lst;
            ++child._lst->_refCount;
        }
        if (sliced)
        {
            size_t cursor = 0;
            Check(!CollectionTestAccess::Slice(vm, owner, cursor, 2) && cursor == 2 &&
                closure->CaptureCount() == 3 && closure->Capture(2)->_lst == child._lst &&
                child._lst->_refCount == 2, "partial slice keeps the remaining capture and its layout");
            Check(CollectionTestAccess::Slice(vm, owner, cursor, 1) && !cursor &&
                closure->_captures.empty() && !closure->CaptureCount() && !closure->_captureLayout &&
                child._lst->_refCount == 1, "finished slice removes capture storage and layout together");
        }
        vm.Var_Release(&owner);
        vm.CollectCycles(true);
        Check(child._lst->_refCount == 1, "each closure releases both captures exactly once");
    }
    vm.Var_Release(&child);
    vm.CollectCycles(true);
}

void DeferredOrder()
{
    CNeoVM vm;
    vm.SetDeferredDestruction(true);
    auto parent = List(vm), child = List(vm);
    Check(parent._lst->InsertLast(&child), "oldest reference");
    vm.Var_Release(&parent);
    for (int frame = 0; frame < 1000; ++frame) {
        for (int i = 0; i < 16; ++i) {
            auto next = List(vm);
            failAfter = 0;
            vm.Var_Release(&next);
            failAfter = -1;
        }
        CollectionTestAccess::Step(vm, 16);
        Check(child._lst->_refCount == 1, "new arrivals cannot starve older releases");
    }
    vm.Var_Release(&child);
    vm.CollectCycles(true);
    Check(!Lists(vm) && vm.GetCollectionStats().destroyed == 16002, "each owner destroyed once");
}

void RecordDestruction()
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(!!runtime, "record runtime");
    auto program = runtime->Compile(R"nc(
struct Small { bool active; Vector2 v; };
struct Wide { Vector3 pos; int id; Quaternion q; };
struct Owned { string name; string label; };
export int Plain() {
    int sum = 0;
    for (int i in 0, 1024) {
        Small a = Small(true, Vector2(1, 2));
        Wide b = Wide(Vector3(1, 2, 3), i, Quaternion(1, 0, 0, 0));
        if (a.active) sum += b.id;
    }
    return sum;
}
export bool References() {
    for (int i in 0, 512) {
        Owned obj = Owned("abc", "xyz");
        if (obj.name != "abc" || obj.label != "xyz") return false;
    }
    return true;
}
)nc", error, "records.nc");
    Check(!!program, error.message.c_str());
    auto instance = program->CreateInstance(error);
    Check(instance && instance->Run().ok(), "record initialization");
    runtime->CollectGarbage(true);
    runtime->SetDeferredDestruction(true);
    const auto start = runtime->GetObjectStats();
    const auto result = instance->Call("Plain");
    Check(result.ok() && result.value.asInt() == 523776, "inline and external record payloads");
    const auto plain = program->GetObjectStats().plainRecords;
    Check(plain.created - start.plainRecords.created > 1024 && !plain.pendingDestruction &&
        plain.Outstanding() == start.plainRecords.Outstanding() && !runtime->GetCollectionStats().pendingDestruction,
        "plain records return before collection even when creation exceeds the budget");
    Check(plain.destroyed == runtime->GetObjectStats().plainRecords.destroyed, "shared VM object counts");

    const auto refs = instance->Call("References");
    Check(refs.ok() && refs.value.asBool(), "record string fields");
    const auto queued = runtime->GetObjectStats().ownedRecords;
    Check(queued.pendingDestruction && queued.pendingDestruction == program->GetCollectionStats().pendingDestruction,
        "records owning strings use deferred destruction");
    const auto slice = program->CollectGarbageForFrame();
    const auto remaining = runtime->GetObjectStats().ownedRecords.pendingDestruction;
    Check(remaining && remaining < queued.pendingDestruction && slice.pendingUnits == remaining * 3 - 1,
        "partially released record remains pending with only its unfinished work");
    runtime->CollectGarbage(true);
    const auto done = program->GetObjectStats().ownedRecords;
    Check(!done.pendingDestruction && done.Outstanding() == start.ownedRecords.Outstanding() &&
        done.destroyed - queued.destroyed == queued.pendingDestruction, "owned records returned once");
}

void SharedRecordRelease()
{
    CNeoVM vm;
    vm.SetDeferredDestruction(true);
    auto fields = std::make_shared<RecordLayout>();
    fields->fields.push_back(VAR_INT);
    fields->cells = 1;
    BoundaryValue row(VAR_LIST);
    row._lst = vm.ListAlloc(1, ListLayout(fields));
    ++row._lst->_refCount;
    row._lst->At(0)->_int = 42;
    auto parent = List(vm);
    Check(parent._lst->InsertLast(&row), "keep row in deferred parent");
    vm.Var_Release(&row);
    Check(vm.GetObjectStats().plainRecords.Outstanding() == 1 && parent._lst->At(0)->_lst->At(0)->_int == 42,
        "another reference keeps a plain record alive");
    vm.Var_Release(&parent);
    Check(vm.GetObjectStats().lists.pendingDestruction == 1 && !vm.GetObjectStats().plainRecords.pendingDestruction,
        "only the outer list is pending");
    failAfter = 0;
    CollectionTestAccess::Step(vm, 1);
    Check(failAfter == 0, "last record release requires no allocation");
    failAfter = -1;
    const auto done = vm.GetObjectStats();
    Check(done.plainRecords.created == 1 && done.plainRecords.destroyed == 1 && !done.plainRecords.pendingDestruction &&
        done.lists.destroyed == 1 && !done.lists.pendingDestruction && vm.GetCollectionStats().destroyed == 2,
        "last reference from a deferred parent releases the record synchronously");

    bool rejected = false;
    try { vm.ListAlloc(2, ListLayout(fields)); }
    catch (const std::logic_error&) { rejected = true; }
    Check(rejected, "record size mismatch must not allocate an untyped list");
    BoundaryValue sequence(VAR_LIST), cell(VAR_LIST);
    sequence._lst = vm.ListAlloc(2, ListLayout(ListRole::Sequence, VAR_INT));
    cell._lst = vm.ListAlloc(1, ListLayout(ListRole::Cell, VAR_INT));
    ++sequence._lst->_refCount;
    ++cell._lst->_refCount;
    vm.Var_Release(&sequence);
    vm.Var_Release(&cell);
    const auto pending = vm.GetObjectStats();
    Check(pending.lists.pendingDestruction == 1 && pending.cells.pendingDestruction == 1 &&
        vm.GetCollectionStats().pendingDestruction == 2, "ordinary lists and cells stay deferred");
    vm.CollectCycles(true);
    const auto empty = vm.GetObjectStats();
    Check(!empty.cells.Outstanding() && !empty.lists.Outstanding() && !empty.cells.pendingDestruction &&
        !empty.lists.pendingDestruction && !vm.GetCollectionStats().HasPendingWork(), "all kinds drained");
}

void Deferred()
{
    CNeoVM vm;
    vm.SetDeferredDestruction(true);
    auto parent = List(vm);
    for (int i = 0; i < 2048; ++i) {
        auto child = List(vm);
        Check(parent._lst->InsertLast(&child), "deferred append");
        vm.Var_Release(&child);
    }
    failAfter = 0;
    vm.Var_Release(&parent);
    Check(failAfter == 0, "no deferred enqueue allocation");
    failAfter = -1;
    Check(vm.GetCollectionStats().pendingDestruction == 1 && Lists(vm) == 2049, "only parent queued");
    CollectionTestAccess::Step(vm, 32);
    Check(vm.GetCollectionStats().pendingDestruction == 33 && Lists(vm) == 2049, "parent suspended");
    int calls = 1;
    while (vm.GetCollectionStats().HasPendingWork()) {
        const auto before = vm.GetCollectionStats().destroyed;
        Check(CollectionTestAccess::Step(vm, 32) && ++calls < 512, "progress");
        Check(vm.GetCollectionStats().destroyed - before <= 32, "bounded destruction");
        if (calls % 17 == 0) vm.CollectEmptyPages(true);
    }
    Check(calls > 64 && Lists(vm) == 0, "deferred drain");

    BoundaryValue m(VAR_MAP), set(VAR_SET);
    m._tbl = vm.TableAlloc(100, MapLayout(VAR_INT, VAR_LIST)); ++m._tbl->_refCount;
    set._set = vm.SetAlloc(VAR_INT); ++set._set->_refCount;
    for (int i = 0; i < 300; ++i) {
        auto child = List(vm);
        BoundaryValue key(static_cast<NS_INT>(i));
        Check(m._tbl->Insert(&key, &child) && set._set->Insert(&key), "hash values");
        vm.Var_Release(&child);
    }
    vm.Var_Release(&m);
    CollectionTestAccess::Step(vm, 32);
    vm.Var_Release(&set);
    const auto pending = vm.GetObjectStats();
    Check(pending.maps.pendingDestruction == 1 && pending.sets.pendingDestruction == 1 &&
        pending.lists.pendingDestruction + 2 == vm.GetCollectionStats().pendingDestruction, "pending hash objects by kind");
    vm.CollectEmptyPages(true);
    vm.CollectCycles(true);
    Check(!vm.GetCollectionStats().HasPendingWork() && !Lists(vm) &&
        !NeoCore::GetAllocationStats().maps && !NeoCore::GetAllocationStats().sets, "hash drain");
    const auto done = vm.GetObjectStats();
    Check(!done.maps.Outstanding() && !done.sets.Outstanding() && !done.lists.Outstanding() &&
        !done.maps.pendingDestruction && !done.sets.pendingDestruction && !done.lists.pendingDestruction,
        "hash and list counters balance");
}

void SweepLifetime()
{
    for (int mode = 0; mode < 3; ++mode) {
        CNeoVM vm;
        auto v = List(vm);
        for (int i = 0; i < 5000; ++i) Check(v._lst->InsertLast(&v), "sweep ring");
        vm.Var_Release(&v);
        for (int i = 0; i < 1000 && !vm.GetCollectionStats().unreachable; ++i)
            CollectionTestAccess::Step(vm, 7);
        Check(vm.GetCollectionStats().unreachable == 1 && vm.GetCollectionStats().inProgress,
            "suspend white edge release");
        vm.CollectEmptyPages(true);
        vm.SetDeferredDestruction(true);
        auto root = List(vm);
        vm.Var_Release(&root);
        if (mode == 1) {
            vm.CollectCycles(true);
            Check(!Lists(vm) && !vm.GetCollectionStats().HasPendingWork(), "forced sweep");
        } else if (mode == 2) {
            int steps = 0;
            while (CollectionTestAccess::Step(vm, 7)) Check(++steps < 1000, "sweep finishes");
            Check(steps > 500 && !Lists(vm), "sweep spread across calls");
        }
    }
    Check(!NeoCore::GetAllocationStats().lists, "shutdown while paused");
}

void CoroutineCallOwners()
{
    for (bool debug : {false, true}) {
        NeoCore::Error error;
        auto runtime = NeoCore::Runtime::Create(error);
        Check(runtime && error.ok(), "coroutine ownership runtime");
        auto program = runtime->Compile(R"NC(
            import coroutine;
            struct Unit { int id; list<int> items; };
            list<Unit> world = [];
            for (int i in 0,2048) world.append(Unit(i,[i]));
            int count = 0;
            void Work() {
                list<Unit> w = world;
                while (true) { count += w.len(); yield; }
            }
            coroutine<fn()->void> job = coroutine.create(Work);
            coroutine.resume(job);
            export int Step() { coroutine.resume(job); return count; }
            export bool State() { return coroutine.status(job) == "suspended"; }

            void LocalWork(int value) { while (true) { count += value; yield; } }
            export int Local() {
                coroutine<fn(int)->void> task = coroutine.create(LocalWork);
                coroutine.resume(task, 3);
                sleep(0);
                coroutine.resume(task, 3);
                sleep(0);
                return count;
            }
            coroutine<fn()->void> owner = null;
            void ChangeOwner() {
                coroutine<fn()->void> self = owner;
                owner = null;
                sleep(0);
                yield;
                coroutine.close(self);
            }
            export void Start() { owner = coroutine.create(ChangeOwner); coroutine.resume(owner); }
        )NC", error, "owners.nc", debug);
        Check(program && program->Run().ok(), "create retained world");
        runtime->CollectGarbage(true);
        const auto live = NeoCore::GetAllocationStats();
        const auto before = runtime->GetCollectionStats();
        for (int i = 0; i < 8; ++i) {
            const auto state = program->Call("State");
            Check(state.ok() && state.value.asBool(), "suspended task status");
            runtime->CollectGarbage();
            const auto step = program->Call("Step");
            Check(step.ok() && step.value.asInt() == (i + 2) * 2048, "suspended task keeps its list");
            runtime->CollectGarbage();
        }
        const auto after = runtime->GetCollectionStats();
        Check(after.objects == before.objects && after.slots == before.slots && !after.HasPendingWork(),
            "temporary resume and status references do not rescan a retained graph");

        Check(program->Call("Local").suspended(), "keep a local task across suspension");
        runtime->CollectGarbage(true);
        const auto local = runtime->GetCollectionStats();
        Check(program->Resume().suspended(), "resume from a local with an extra argument");
        runtime->CollectGarbageForFrame(0);
        Check(runtime->GetCollectionStats().objects == local.objects, "local task keeps its caller reference");
        const auto result = program->Resume();
        Check(result.ok() && result.value.asInt() == 9 * 2048 + 6, "local task returned");
        Check(NeoCore::GetAllocationStats().coroutines == live.coroutines, "local owner released");

        // 실행 도중 원본 전역을 지운다. 수면 중 후보를 소진해도 yield 후 자기 순환을 다시 찾아야 한다.
        Check(program->Call("Start").suspended(), "drop original owner before returning to caller");
        runtime->CollectGarbage(true);
        Check(NeoCore::GetAllocationStats().coroutines == live.coroutines + 1, "running coroutine remains pinned");
        Check(program->Resume().ok(), "yield back to caller with changed source");
        runtime->CollectGarbage();
        Check(NeoCore::GetAllocationStats().coroutines == live.coroutines, "collect self cycle after owner change");
    }
}

void CoroutineRootLookup(const NeoCore::RuntimeOptions& options)
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error, options);
    Check(!!runtime, error.message.c_str());
    auto program = runtime->Compile(R"NC(
        import coroutine;
        coroutine<fn()->void> current = null;
        int remaining = 0;
        int resumed = 0;
        void Wait() {
            coroutine<fn()->void> self = current;
            current = null;
            if (remaining > 0) {
                remaining -= 1;
                current = coroutine.create(Wait);
                coroutine.resume(current);
            } else {
                sleep(0);
            }
            resumed += 1;
            yield;
            coroutine.close(self);
        }
        export int Start(int depth) {
            remaining = depth - 1;
            resumed = 0;
            current = coroutine.create(Wait);
            coroutine.resume(current);
            return resumed;
        }
    )NC", error);
    Check(program && program->Run().ok(), "compile coroutine root checks");
    auto instance = program->CreateInstance(error);
    Check(instance && instance->Run().ok(), "run a second coroutine owner");
    runtime->CollectGarbage(true);
    const auto baseline = runtime->GetObjectStats().coroutines.Outstanding();
    for (bool force : {false, true}) {
        // 실행 중인 자식과 대기 중인 부모 모두 자기 참조를 남겨 수집 후보가 된다.
        Check(instance->Call("Start", {NeoCore::Scalar::Int(8)}).suspended(), "sleep in nested coroutine");
        const auto before = runtime->GetCollectionStats();
        if (force) runtime->CollectGarbage(true);
        else runtime->CollectGarbageForFrame();
        const auto after = runtime->GetCollectionStats();
        Check(after.objects == before.objects + 8 && after.slots == before.slots &&
            runtime->GetObjectStats().coroutines.Outstanding() == baseline + 8,
            "skip the current coroutine and all waiting parents");
        const auto resumed = instance->Resume();
        Check(resumed.ok() && !resumed.suspended() && resumed.value.asInt() == 8,
            "resume all active coroutine roots");
        // Reset으로 소유 워커가 사라진 경우와 같은 워커가 남은 경우 모두 확인한다.
        if (force) Check(instance->Reset(error), "reset owner before collecting yielded coroutines");
        runtime->CollectGarbageForFrame();
        Check(runtime->GetObjectStats().coroutines.Outstanding() == baseline,
            "clear root marks and collect yielded coroutine cycles");
    }
}

// 일반 목록 하나가 해제 차례를 차지해도 순환 후보가 수십 프레임씩 밀리지 않아야 한다.
void DeferredCycleProgress(int count, bool deferred, bool dropList, bool frameApi)
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(!!runtime, error.message.c_str());
    runtime->SetDeferredDestruction(deferred);
    auto program = runtime->Compile(R"NC(
        void Make() {
            list<fn()->int> items = [];
            array<float> data = array<float>(128);
            items.append(fn()->int { return items.len() + data.len(); });
        }
        export int Frame(int count, bool dropList) {
            for (int i in 0,count) Make();
            if (dropList) {
                list<int> temp = [1];
                return temp.len();
            }
            return 0;
        }
    )NC", error);
    Check(program && program->Run().ok(), "prepare mixed deferred destruction and cycles");
    runtime->CollectGarbage(true);
    const auto base = runtime->GetObjectStats();
    const auto collect = [&]() {
        if (frameApi) runtime->CollectGarbageForFrame();
        else runtime->CollectGarbage();
    };
    const int frames = 320;
    const std::uint64_t limit = deferred && dropList ? 2u * count : 0;
    std::uint64_t warm = 0;
    for (int i = 0; i < frames; ++i) {
        const auto result = program->Call("Frame", {NeoCore::Scalar::Int(count), NeoCore::Scalar::Bool(dropList)});
        Check(result.ok() && result.value.asInt() == int(dropList), "create cycles and optional temporary list");
        collect();
        if (i == 255) warm = runtime->GetCollectionStats().emergencyCollections;
        if (i < 256) continue;
        const auto live = runtime->GetObjectStats();
        const auto stats = runtime->GetCollectionStats();
        Check(live.closures.Outstanding() <= base.closures.Outstanding() + limit &&
            live.arrays.Outstanding() <= base.arrays.Outstanding() + limit &&
            stats.pendingCandidates <= 2 * limit, "cycle backlog stays within two frames across release turns");
        Check(stats.emergencyCollections == warm, "steady cycle arrivals need no repeated emergency collection");
    }
    for (int i = 0; i < 32 && runtime->GetCollectionStats().HasPendingWork(); ++i) collect();
    const auto end = runtime->GetObjectStats();
    const std::uint64_t created = frames * count;
    Check(end.closures.created == base.closures.created + created &&
        end.arrays.created == base.arrays.created + created, "one closure and captured array per cycle");
    Check(!runtime->GetCollectionStats().HasPendingWork() &&
        end.closures.Outstanding() == base.closures.Outstanding() &&
        end.lists.Outstanding() == base.lists.Outstanding() &&
        end.arrays.Outstanding() == base.arrays.Outstanding(), "drain mixed work without forced collection");
}

void MixedRootProgress()
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "mixed root runtime");
    auto program = runtime->Compile(R"NC(
        import coroutine;
        coroutine<fn()->void> current = null;
        void Hold() {
            coroutine<fn()->void> self = current;
            yield;
            coroutine.close(self);
        }
        void Make() {
            list<fn()->int> items = [];
            items.append(fn()->int { return items.len(); });
            current = coroutine.create(Hold);
            coroutine.resume(current);
            current = null;
        }
        export void Frame() { for (int i in 0,10) Make(); }
    )NC", error);
    Check(program && program->Run().ok(), "prepare mixed cyclic roots");
    runtime->CollectGarbage(true);
    const auto baseline = NeoCore::GetAllocationStats();
    for (int i = 0; i < 500; ++i) {
        Check(program->Call("Frame").ok(), "create coroutine and closure cycles");
        runtime->CollectGarbage();
    }
    const auto live = NeoCore::GetAllocationStats();
    Check(live.closures - baseline.closures < 1200 && live.coroutines - baseline.coroutines < 1200 &&
        runtime->GetCollectionStats().pendingCandidates < 2400, "both root queues make sustained progress");
    for (int i = 0; i < 300 && runtime->GetCollectionStats().HasPendingWork(); ++i) runtime->CollectGarbage();
    const auto drained = NeoCore::GetAllocationStats();
    Check(!runtime->GetCollectionStats().HasPendingWork() && drained.closures == baseline.closures &&
        drained.coroutines == baseline.coroutines && drained.lists == baseline.lists, "drain both queues without force");
}

// 전역 변수에서 직접 읽은 코루틴은 생존이 확인되므로 캡처를 통해 재개한다.
// 작은 네이티브 탐색이 매번 일반 후보의 처리 기회를 빼앗으면 약 100프레임이 밀린다.
void CapturedCoroutineProgress()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(R"NC(
        import coroutine;
        int count = 0;
        void Task() { while (true) { count += 1; yield; } }
        fn()->void MakeRunner(bool indirect) {
            coroutine<fn()->void> task = coroutine.create(Task);
            if (indirect) {
                list<coroutine<fn()->void>> held = [task];
                return fn()->void { coroutine.resume(held[0]); };
            }
            return fn()->void { coroutine.resume(task); };
        }
        fn()->void runner = null;
        export void Start(bool indirect) { runner = MakeRunner(indirect); }
        void MakeCycle(int i) {
            list<fn()->int> items = [];
            items.append(fn()->int { return items.len() + i; });
        }
        export int Frame() {
            for (int i in 0,100) MakeCycle(i);
            runner();
            return count;
        }
    )NC", error);
    Check(!!program, error.message.c_str());
    for (bool indirect : {false, true}) {
        auto instance = program->CreateInstance(error);
        Check(instance && instance->Call("Start", {NeoCore::Scalar::Bool(indirect)}).ok(), "capture a task");
        program->CollectGarbage(true);
        const auto baseline = program->GetObjectStats().closures.Outstanding();
        for (int frame = 1; frame <= 240; ++frame) {
            const auto result = instance->Call("Frame");
            Check(result.ok() && result.value.asInt() == frame, "captured task resumes once per frame");
            program->CollectGarbage();
            if (frame >= 160)
                Check(program->GetObjectStats().closures.Outstanding() <= baseline + 100,
                    "a captured task must not leave multiple frames of closure cycles waiting");
        }
        for (int i = 0; i < 4 && program->GetCollectionStats().HasPendingWork(); ++i) program->CollectGarbage();
        Check(!program->GetCollectionStats().HasPendingWork() &&
            program->GetObjectStats().closures.Outstanding() == baseline, "idle calls finish the mixed workload");
    }
}

void QueueListCycle(CNeoVM& vm)
{
    auto list = List(vm);
    Check(list._lst->InsertLast(&list), "list self cycle beside requests");
    vm.Var_Release(&list);
}

// 대기 결과를 정한 바로 다음 순간 전송이 끝나는 순서를 스레드 타이밍에 의존하지 않고 재현한다.
void HttpBatchBoundary()
{
    CNeoVM vm;
    AsyncCompletionQueue queue;
    AsyncInfo* request = vm.AsyncAlloc();
    BoundaryValue owner(VAR_ASYNC);
    owner._async = request;
    ++request->_refCount;
    request->_deadline = HttpQueue::Clock::now();
    request->_state = ASYNC_PENDING;
    AsyncResumeInfo wait;
    vm.PrepareHttpBatch(queue, request, wait);
    Check(!wait.waiting && !wait.returnValue && wait.through == 0, "in-flight timeout fixes an empty batch");
    queue.Push(request);
    request->_state = ASYNC_COMPLETED;
    Check(!vm.Pop_AsyncInfo(queue, wait.through), "a late callback cannot accompany a false wait result");
    vm.PrepareHttpBatch(queue, request, wait);
    Check(wait.returnValue && vm.Pop_AsyncInfo(queue, wait.through) == request &&
        !vm.Pop_AsyncInfo(queue, wait.through), "a subsequent wait observes completion exactly once");
    vm.Var_Release(&owner);
}

void QueueRequestCycle(CNeoVM& vm)
{
    BoundaryValue request(VAR_ASYNC);
    request._async = vm.AsyncAlloc();
    ++request._async->_refCount;
    request._async->_cycleState._mayContainContainerChild = true;
    vm.Move(&request._async->_LockReferance, &request);
    vm.Var_Release(&request);
}

void MixedRootBudgets()
{
    for (int requests : {1, 16}) {
        CNeoVM vm;
        QueueListCycle(vm);
        vm.CollectCycles(); // 다음 묶음은 네이티브 후보부터 시작한다.
        for (int i = 0; i < requests; ++i) QueueRequestCycle(vm);
        for (int i = 0; i < 17 - requests; ++i) QueueListCycle(vm);
        const auto before = vm.GetCollectionStats();
        vm.CollectCycles();
        const auto after = vm.GetCollectionStats();
        Check(after.candidates - before.candidates == 16 && after.unreachable - before.unreachable == 16 &&
            after.pendingCandidates == 1, "native and ordinary passes share one root allowance");
        vm.CollectCycles();
        Check(!vm.GetCollectionStats().HasPendingWork(), "finish the last ordinary root");
    }
    CNeoVM vm;
    QueueListCycle(vm);
    vm.CollectCycles();
    QueueRequestCycle(vm);
    QueueListCycle(vm);
    // 네이티브 탐색 자체는 끝내되, 작업량을 다 썼으면 일반 루트를 꺼내지 않는다.
    Check(CollectionTestAccess::Step(vm, 1) == 1 && vm.GetCollectionStats().pendingCandidates == 1 &&
        vm.GetObjectStats().lists.Outstanding() == 1, "exhausted work leaves the ordinary root queued");
    vm.CollectCycles();
    Check(!vm.GetCollectionStats().HasPendingWork(), "resume ordinary work next call");
}

void AsyncRootProgress()
{
    CNeoVM vm;
    for (int i = 0; i < 32; ++i) {
        QueueListCycle(vm);
        QueueRequestCycle(vm);
    }
    // 요청이 대기 중이어도 일반 후보를 충분히 뽑고, 작은 요청 여러 개도 한 번에 회수한다.
    Check(vm.GetCollectionStats().pendingCandidates == 64, "queue lists and requests");
    for (int i = 0; i < 4; ++i) vm.CollectCycles();
    Check(vm.GetCollectionStats().unreachable == 64 && !vm.GetCollectionStats().HasPendingWork(),
        "collect full batches of both list and request cycles");
}

void NativeIsolation()
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "native runtime");
    auto program = runtime->Compile(R"NC(
        import coroutine;
        struct Row { int x; list<Row> children; };
        int Count(list<Row> xs) { return xs.len(); }
        void Work() { yield; }
        export int Prepare() {
            list<Row> live = [];
            for (int i in 0,2048) live.append(Row(i, null));
            int count = Count(live);
            coroutine<fn()->void> job = coroutine.create(Work);
            coroutine<fn()->void> alias = job;
            alias = null;
            coroutine.resume(job);
            sleep(0);
            coroutine.close(job);
            return count + live.len();
        }
    )NC", error);
    // 직접 전역이나 비순환 타입은 이제 후보가 아니다. 중단된 지역에 실제 탐색 대상 두 종류를 둔다.
    Check(program && program->Run().ok() && program->Call("Prepare").suspended(), "list with unrelated coroutine");
    Check(runtime->GetCollectionStats().pendingCandidates >= 2, "mixed roots");
    int calls = 0;
    while (runtime->GetCollectionStats().HasPendingWork()) {
        auto before = runtime->GetCollectionStats().slots;
        runtime->CollectGarbage();
        if (!calls) Check(runtime->GetCollectionStats().slots - before <= 1024, "separate native batch");
        Check(++calls < 200, "ordinary and native batches finish");
    }
    Check(calls > 1, "ordinary graph stayed sliced");
    const auto resumed = program->Resume();
    Check(resumed.ok() && resumed.value.asInt() == 4096, "live locals survive both batches");

    CNeoVM vm;
    BoundaryValue parent(VAR_LIST), request(VAR_ASYNC);
    parent._lst = vm.ListAlloc(0, ListLayout(ListRole::Sequence, VAR_ASYNC));
    ++parent._lst->_refCount;
    request._async = vm.AsyncAlloc();
    ++request._async->_refCount;
    request._async->_cycleState._mayContainContainerChild = true;
    vm.Move(&request._async->_LockReferance, &request);
    for (int i = 0; i < 128; ++i) Check(parent._lst->InsertLast(&request), "async child");
    vm.QueueContainerForCycleCheck(parent);
    CollectionTestAccess::Step(vm, 8);
    Check(vm.GetCollectionStats().slots <= 8 && vm.GetCollectionStats().inProgress &&
        vm.GetCollectionStats().pendingCandidates == 1, "nested native ticket");
    vm.Var_Release(&request);
    vm.Var_Release(&parent);
    vm.CollectCycles(true);
    Check(vm.GetCollectionStats().unreachable == 1 && !vm.GetCollectionStats().HasPendingWork(),
        "native self cycle");
}

// 매 프레임 변경되는 맵의 스캔이 기존 8,192 단위 안에 완료되지 않아도
// 관련 없는 목록과 클로저가 함께 취소되는 상태에서 벗어나야 한다.
void MutatingMapProgress()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(R"NC(
        struct Unit { int id; list<int> items; list<Unit> links; };
        list<map<int,Unit>> groups = [{}];
        for (int i in 0,1000) groups[0][i] = Unit(i,[i],null);
        int next = 1000;
        void Make(int i) {
            list<fn()->int> items = [];
            items.append(fn()->int { return items.len() + i; });
        }
        export int Frame() {
            map<int,Unit> world = groups[0];
            world[next] = Unit(next,[next],null);
            world.remove(next - 1000);
            next++;
            for (int i in 0,5) Make(i);
            return world.len();
        }
    )NC", error);
    Check(program && program->Run().ok(), "create mutable world");
    program->CollectGarbage(true);
    const auto base = program->GetObjectStats().closures.Outstanding();
    for (int i = 0; i < 200; ++i) {
        auto result = program->Call("Frame");
        Check(result.ok() && result.value.asInt() == 1000, "change map without growing it");
        if (i % 2) program->CollectGarbageForFrame(0);
        else program->CollectGarbage();
    }
    Check(program->GetObjectStats().closures.Outstanding() - base < 100,
        "changing a large map must not block unrelated cycles");
    for (int i = 0; i < 100 && program->GetCollectionStats().HasPendingWork(); ++i)
        program->CollectGarbage();
    Check(!program->GetCollectionStats().HasPendingWork() &&
        program->GetObjectStats().closures.Outstanding() == base, "mutable world drains without force");
}

// 직접 전역에서 한 단계 떨어진 맵도 타입만으로 제외해야 한다. 같은 프로그램에서
// 재귀 타입과 함수 캡처로 만든 실제 순환은 여전히 찾아야 한다.
void AcyclicCollections()
{
    const char* source = R"NC(
        struct Unit { int id; list<int> items; };
        struct World { map<int,Unit> rows; };
        World world = World({});
        list<list<Unit>> groups = [[]];
        for (int i in 0,1000) {
            world.rows[i] = Unit(i,[i]);
            groups[0].append(Unit(i,[i]));
        }
        int First(list<Unit> rows) {
            foreach (Unit u in rows) return u.id;
            return -1;
        }
        export int Frame() {
            map<int,Unit> rows = world.rows;
            list<Unit> units = groups[0];
            rows.remove(0);
            rows[0] = Unit(0,[7]);
            units.remove_swap(0);
            units.append(Unit(0,[8]));
            list<Unit> values = rows.values();
            if (First(values) < 0) return -1;
            return rows[0].items[0] + units.len();
        }
        export int Read(list<list<int>> values) { return values[0][0]; }
        struct Node { list<Node> next; };
        export void Cycles() {
            list<Node> nodes = [];
            nodes.append(Node(nodes));
            map<int,fn()->int> m = {};
            m[0] = fn()->int { return m.len(); };
        }
    )NC";
    for (bool image : {false,true}) {
        NeoCore::Error error;
        std::vector<std::uint8_t> bytes;
        if (image) Check(NeoCore::Program::CompileImage(source, bytes, error), "compile collection layouts");
        auto program = image ? NeoCore::Program::LoadImage(bytes, error) : NeoCore::Program::Compile(source, error);
        Check(program && program->Run().ok(), "initialize nested collections");
        auto input = program->ParseJson("list<list<int>>", "[[5]]", error);
        Check(error.ok(), "parse nested collection");
        program->CollectGarbage(true);
        const auto before = program->GetCollectionStats();
        for (int i = 0; i < 4; ++i) {
            auto result = program->Call("Frame");
            Check(result.ok() && result.value.asInt() == 1007, "edit nested collections");
            auto read = program->Call("Read", {input});
            Check(read.ok() && read.value.asInt() == 5, "read host collection");
            program->CollectGarbage();
        }
        const auto after = program->GetCollectionStats();
        Check(!after.HasPendingWork() && after.slots == before.slots && after.objects == before.objects,
            "nested acyclic containers require no graph traversal");
        Check(program->Call("Cycles").ok(), "create recursive collections");
        program->CollectGarbage(true);
        Check(program->GetCollectionStats().unreachable >= after.unreachable + 4,
            "recursive fields and closures stay traceable");
    }
}

void DirectGlobalOwners()
{
    const char* source = R"NC(
        export map<int,fn()->int> table = null;
        export map<int,fn()->int> alias = null;
        export list<fn()->int> items = null;
        export void Build() {
            table = {};
            items = [];
            map<int,fn()->int> m = table;
            list<fn()->int> l = items;
            fn()->int f = fn()->int { return m.len() + l.len(); };
            for (int i in 0,1024) { m[i] = f; l.append(f); }
        }
        export void Share() { table = table; alias = table; }
        export void Drop() { items = null; table = null; }
        export void Replace() { table = {}; items = []; }
        export void Clear() { table.clear(); items.clear(); }
        export int Read() { return alias[0](); }
    )NC";
    for (bool deferred : {false,true}) {
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile(source, error);
        Check(!!program, "compile ownership cases");
        auto a = program->CreateInstance(error);
        Check(a && a->Run().ok(), "initialize ownership cases");
        program->SetDeferredDestruction(deferred);
        const auto base = program->GetObjectStats();
        auto check = [&](int closures) {
            program->CollectGarbage(true);
            Check(program->GetObjectStats().closures.Outstanding() == base.closures.Outstanding() + closures,
                "last direct owner releases captured containers");
        };
        for (auto op : {"Clear", "Replace", "Drop"}) {
            Check(a->Call("Build").ok(), "publish captured map and list");
            const auto before = program->GetCollectionStats();
            check(1);
            Check(program->GetCollectionStats().slots - before.slots < 32, "skip both directly held containers");
            Check(a->Call(op).ok(), "detach captured references");
            check(0);
        }
        Check(a->Call("Build").ok() && a->Call("Share").ok() && a->Call("Drop").ok(), "retain second global");
        check(1);
        const auto read = a->Call("Read");
        Check(read.ok() && read.value.asInt() == 2048, "alias keeps the cycle live");
        Check(!a->WriteGlobal("alias", NeoCore::Scalar::Int(1)).ok(), "failed host assignment");
        {
            auto held = a->ReadGlobal("alias").value.Retain();
            Check(a->WriteGlobal("alias", NeoCore::Scalar::Null()).ok(), "host unpins last global");
            check(1);
            Check(a->WriteGlobal("table", held).ok(), "host restores a retained global");
        }
        check(1);
        Check(a->Reset(error), "reset clears direct owners");
        check(0);
        Check(a->Call("Build").ok(), "republish after reset");
        a.reset();
        check(0);
        const auto end = program->GetObjectStats();
        Check(end.maps.Outstanding() == base.maps.Outstanding() && end.lists.Outstanding() == base.lists.Outstanding(),
            "no global counts remain after instance destruction");
    }
}

// 전역에서 읽은 자식은 순환 가능한 타입이어도 이미 살아 있다. 시간 대신 실제 방문량을 검사한다.
void NestedGlobalOwners()
{
    const char* source = R"NC(
        struct Unit { int id; string name; int hp; fn()->int onHit; };
        struct Game { list<Unit> units; };
        struct Node { int id; list<Node> kids; };
        list<Unit> Rows() {
            list<Unit> rows = [];
            for (int i in 0,1024) rows.append(Unit(i,"unit",100,null));
            return rows;
        }
        Game game = Game(Rows());
        list<list<Unit>> groups = [Rows()];
        map<int,list<Unit>> byId = {1:Rows()};
        map<string,list<Unit>> byName = {"u":Rows()};
        map<int,list<Unit>> byIter = {2:Rows()};
        map<int,list<Unit>> byOut = {3:Rows()};
        map<string,list<Unit>> byText = {"units":Rows()};
        Node root = Node(0,[Node(1,[Node(2,[])])]);
        int Alive(list<Unit> rows) { return rows.len(); }
        export int Frame() {
            list<Unit> local = game.units;
            int n = local.len() + Alive(game.units) + groups[0].len();
            n += byId[1].len() + byName["u"].len();
            foreach (int id, list<Unit> rows in byIter) n += rows.len();
            list<Unit> found = null;
            if (byOut.try_get(3,out found)) n += found.len();
            byText.try_get("units",out found);
            if (!byText.try_get("absent",out found)) n += found.len();
            foreach (Node child in root.kids) n += child.kids.len();
            return n;
        }
    )NC";
    for (bool image : {false,true}) {
        NeoCore::Error error;
        std::vector<std::uint8_t> bytes;
        if (image && !NeoCore::Program::CompileImage(source, bytes, error)) Check(false, error.message.c_str());
        auto program = image ? NeoCore::Program::LoadImage(bytes, error) : NeoCore::Program::Compile(source, error);
        Check(program && program->Run().ok(), "initialize children of globals");
        program->CollectGarbage(true);
        const auto before = program->GetCollectionStats();
        for (int i = 0; i < 8; ++i) {
            auto value = program->Call("Frame");
            Check(value.ok() && value.value.asInt() == 8193, "read nested lists and recursive children");
            program->CollectGarbageForFrame();
        }
        const auto after = program->GetCollectionStats();
        Check(!after.HasPendingWork() && after.objects == before.objects && after.slots == before.slots,
            "reads through global records, maps and lists must not walk their children");
    }
}

// 교환 뒤 다시 읽으면 경로가 복구되어 결함을 숨긴다. 수집이 끝난 다음에만 결과를 읽는다.
void GlobalBufferExchange()
{
    const char* source = R"NC(
        struct Unit { int id; list<Unit> kids; };
        struct Game { Vector3 origin; list<Unit> cur; list<Unit> next; map<int,list<Unit>> left; map<int,list<Unit>> right; };
        list<Unit> Rows(int id) {
            list<Unit> rows = [];
            for (int i in 0,1024) rows.append(Unit(id+i,null));
            return rows;
        }
        Game g = Game(Vector3(1,2,3),Rows(1),Rows(2),{1:Rows(3)},{1:Rows(4)});
        struct Box { list<Unit> rows; };
        Box a = Box(Rows(5));
        Box b = Box(Rows(6));
        list<Box> boxes = [Box(Rows(7))];
        map<int,Box> byId = {1:Box(Rows(8))};
        export void Swap() {
            list<Unit> t = g.cur; g.cur = g.next; g.next = t;
            map<int,list<Unit>> m = g.left; g.left = g.right; g.right = m;
        }
        export void SwapRecords() {
            Box t = a; a = b; b = t;
            Box u = boxes[0]; boxes[0] = byId[1]; byId[1] = u;
        }
        export int Read() { return g.cur[0].id*1000 + g.next[0].id*100 + g.left[1][0].id*10 + g.right[1][0].id; }
        export int ReadRecords() { return a.rows[0].id*1000 + b.rows[0].id*100 + boxes[0].rows[0].id*10 + byId[1].rows[0].id; }
    )NC";
    for (bool image : {false,true}) {
        NeoCore::Error error;
        std::vector<std::uint8_t> bytes;
        if (image && !NeoCore::Program::CompileImage(source, bytes, error)) Check(false, error.message.c_str());
        auto program = image ? NeoCore::Program::LoadImage(bytes, error) : NeoCore::Program::Compile(source, error);
        Check(!!program, error.message.c_str());
        Check(program->Run().ok(), "initialize global buffers");
        program->CollectGarbage(true);
        const auto before = program->GetCollectionStats();
        for (int i = 0; i < 5; ++i) {
            Check(program->Call("Swap").ok(), "exchange global list and map fields");
            program->CollectGarbageForFrame();
            const auto after = program->GetCollectionStats();
            Check(!after.HasPendingWork() && after.objects == before.objects && after.slots == before.slots,
                "swapped buffers must keep their new paths without another read");
        }
        const auto result = program->Call("Read");
        Check(result.ok() && result.value.asInt() == 2143, "preserve the exchanged buffers");
        program->CollectGarbage(true);
        const auto start = program->GetCollectionStats();
        for (int i = 0; i < 3; ++i) {
            Check(program->Call("SwapRecords").ok(), "move copied records between owners");
            program->CollectGarbageForFrame();
            const auto end = program->GetCollectionStats();
            Check(!end.HasPendingWork() && end.objects == start.objects && end.slots == start.slots,
                "copied records must keep the paths of their immediate buffers");
        }
        const auto rows = program->Call("ReadRecords");
        Check(rows.ok() && rows.value.asInt() == 6587, "preserve the exchanged records");
    }
}

// 전역에서 큰 목록을 읽은 뒤 다른 간선을 끊어도 이미 확인한 경로는 살아 있다.
// 재조회로 흔적을 되살리지 않도록 매 프레임의 마지막 연산을 변경으로 둔다.
void UnrelatedGlobalChanges()
{
    const char* source = R"NC(
        struct Unit { int id; string name; int hp; fn()->int hit; list<int> bag; };
        struct Game { list<Unit> units; list<Unit> shots; map<int,Unit> live; };
        Unit Row(int i) { return Unit(i,"unit",10,null,[]); }
        Game game = Game([], [Row(1)], {1:Row(2)});
        list<Unit> other = [Row(3)];
        for (int i in 0,1024) game.units.append(Row(i));
        export int Frame(int mode) {
            list<Unit> rows = game.units;
            int n = rows.len();
            if (mode == 0) { game.shots.remove(0); game.shots.append(Row(1)); }
            if (mode == 1) { game.shots.resize(0); game.shots.append(Row(1)); }
            if (mode == 2) game.shots = [Row(1)];
            if (mode == 3) { game.live.remove(1); game.live[1] = Row(2); }
            if (mode == 4) { n += game.live[1].id - 2; game.live[1] = Row(2); }
            if (mode == 5) rows[0] = Row(0);
            if (mode == 6) { rows[0].hit = fn()->int { return n; }; rows[0].hit = null; }
            if (mode == 7) { rows.remove_swap(0); rows.append(Row(0)); }
            if (mode == 8) { n += other[0].id - 3; other = [Row(3)]; }
            return n;
        }
    )NC";
    for (bool image : {false,true}) {
        NeoCore::Error error;
        std::vector<std::uint8_t> bytes;
        if (image && !NeoCore::Program::CompileImage(source, bytes, error)) Check(false, error.message.c_str());
        auto program = image ? NeoCore::Program::LoadImage(bytes, error) : NeoCore::Program::Compile(source, error);
        Check(!!program, error.message.c_str());
        Check(program->Run().ok(), "initialize world");
        for (int mode = 0; mode <= 8; ++mode) {
            program->CollectGarbage(true);
            const auto before = program->GetCollectionStats();
            for (int frame = 0; frame < 8; ++frame) {
                auto result = program->Call("Frame", {NeoCore::Scalar::Int(mode)});
                Check(result.ok() && result.value.asInt() == 1024, "world contents after writes");
                program->CollectGarbageForFrame();
            }
            program->CollectGarbage(true);
            const auto after = program->GetCollectionStats();
            Check(after.objects - before.objects < 128 && after.slots - before.slots < 512,
                "changing one edge must not scan the unrelated world");
        }
    }
}

void TrimWorldPaths()
{
    CNeoVM vm;
    auto root = List(vm);
    root._lst->_globalOwners = 1;
    for (int round = 0; round < 2; ++round)
    {
        for (int i = 0; i < 4096; ++i)
        {
            auto unit = List(vm);
            Check(root._lst->InsertLast(&unit), "add an observed row");
            vm.ObserveGlobalChild(*root._lst, root._lst->DataAt(i), StoragePolicy::List);
            vm.Var_Release(&unit);
        }
        const auto allocated = vm.GetCollectionStats().scratchBytes;
        Check(allocated >= 4096 * 16, "account for path table capacity");
        root._lst->Resize(0);
        vm.CollectCycles(true);
        vm.CollectEmptyPages(true);
        Check(root._lst->_globalPathSlot && vm.GetCollectionStats().scratchBytes < 1024,
            "a surviving global must not retain the old world table");
    }
    root._lst->_globalOwners = 0;
    vm.GlobalOwnerChanged(*root._lst);
    vm.Var_Release(&root);
    vm.CollectEmptyPages(true);
    Check(!vm.GetCollectionStats().scratchBytes, "release the final path table");
}

void SkipAcyclicGlobalPaths()
{
    CNeoVM vm;
    auto root = List(vm);
    root._lst->_globalOwners = 1;
    ListLayout numbers(ListRole::Sequence, VAR_INT);
    MapLayout lookup(VAR_INT, VAR_INT);
    numbers.acyclic = lookup.acyclic = true;
    BoundaryValue list(VAR_LIST), map(VAR_MAP);
    list._lst = vm.ListAlloc(0, numbers);
    map._tbl = vm.TableAlloc(0, lookup);
    ++list._lst->_refCount;
    ++map._tbl->_refCount;
    vm.ObserveGlobalChild(*root._lst, std::addressof(list), StoragePolicy::List);
    vm.ObserveGlobalChild(*root._lst, std::addressof(map), StoragePolicy::Map);
    Check(!root._lst->_globalPathSlot && !list._lst->_globalPathSlot && !map._tbl->_globalPathSlot,
        "acyclic reads require no path table");

    // 참조 필드가 모두 비어 있으면 행 수에 비례해 경로 표가 커지지 않아야 한다.
    auto fields = std::make_shared<RecordLayout>();
    fields->fields = {VAR_LIST};
    fields->cells = 1;
    fields->owned = fields->cycleFields = {0};
    BoundaryValue row(VAR_LIST);
    row._lst = vm.ListAlloc(1, ListLayout(fields));
    ++row._lst->_refCount;
    Check(root._lst->InsertLast(&row) && !root._lst->_globalPathSlot && !row._lst->_globalPathSlot,
        "storing a row with only null references requires no path table");
    vm.Var_Release(&row);
    root._lst->_globalOwners = 0;
    vm.Var_Release(&list);
    vm.Var_Release(&map);
    vm.Var_Release(&root);
}

// 연결 목록을 한 칸씩 이동하며 말단 필드를 교체해도 앞선 경로를 매번 다시 검사하지 않는다.
void GlobalLeafEdits()
{
    CNeoVM vm;
    auto root = List(vm);
    root._lst->_globalOwners = 1;
    auto* parent = root._lst;
    const auto revision = CollectionTestAccess::PathRevision(vm);
    for (int i = 0; i < 512; ++i)
    {
        auto leaf = List(vm), next = List(vm);
        Check(parent->InsertLast(&leaf) && parent->InsertLast(&next), "append path and leaf");
        vm.ObserveGlobalChild(*parent, parent->DataAt(0), StoragePolicy::List);
        Check(CollectionTestAccess::Reached(vm, leaf), "observe a leaf before replacement");
        Check(parent->Remove(0) && !CollectionTestAccess::Reached(vm, leaf), "detach just the leaf");
        vm.Var_Release(&leaf);
        vm.ObserveGlobalChild(*parent, parent->DataAt(0), StoragePolicy::List);
        Check(CollectionTestAccess::PathRevision(vm) == revision && CollectionTestAccess::Reached(vm, next),
            "leaf edits must preserve checked ancestors");
        parent = next._lst;
        vm.Var_Release(&next);
    }
    root._lst->_globalOwners = 0;
    vm.GlobalOwnerChanged(*root._lst);
    vm.Var_Release(&root);
    vm.CollectCycles(true);
    Check(!Lists(vm), "release chain after leaf edits");
}

// 읽은 자식이 있는 가지를 바꾼 뒤 가까운 조상을 조회해도 매번 전역까지 올라가면 안 된다.
void GlobalBranchEdits()
{
    CNeoVM vm;
    std::vector<BoundaryValue> chain(256);
    chain[0] = List(vm);
    chain[0]._lst->_globalOwners = 1;
    auto append = [&](BoundaryValue& parent, BoundaryValue& child) {
        Check(parent._lst->InsertLast(&child), "append observed branch");
        vm.ObserveGlobalChild(*parent._lst, parent._lst->DataAt(parent._lst->GetCount() - 1), StoragePolicy::List);
    };
    for (size_t i = 1; i < chain.size(); ++i) {
        chain[i] = List(vm);
        append(chain[i - 1], chain[i]);
    }

    auto branch = List(vm), inner = List(vm);
    Check(branch._lst->InsertLast(&inner), "add a nested item to the branch");
    for (size_t gap : {1u, 4u, 13u}) {
        for (size_t i = 64; i + 1 < chain.size(); ++i) {
            append(chain[i], branch);
            vm.ObserveGlobalChild(*branch._lst, branch._lst->DataAt(0), StoragePolicy::List);
            Check(CollectionTestAccess::Reached(vm, inner), "observe the branch before detaching it");
            Check(chain[i]._lst->Remove(1), "remove a non-leaf branch");
            Check(CollectionTestAccess::Reached(vm, chain[i - gap]) &&
                !CollectionTestAccess::Verified(vm, chain[1]), "nearby checks must not revisit the root");
            Check(!CollectionTestAccess::Reached(vm, inner), "the detached subtree loses its path");
        }
    }

    // 재순회 중 이전에 읽은 목록을 교체하는 상황이다. 목록을 떼고 그 안의 행을
    // 해제할 때, 목록 슬롯이 비었거나 이미 다른 객체가 재사용한 경우를 모두 검사한다.
    for (bool reuse : {false, true}) {
        auto rows = List(vm), row = List(vm), sub = List(vm);
        append(chain[200], rows);
        append(rows, row);
        append(row, sub);
        const auto oldSlot = rows._lst->_globalPathSlot;
        const auto rowSlot = row._lst->_globalPathSlot;
        vm.Var_Release(&row);
        const auto before = CollectionTestAccess::PathRevision(vm);
        Check(chain[200]._lst->Remove(1), "detach the observed list before releasing its rows");
        const auto revision = CollectionTestAccess::PathRevision(vm);
        Check(revision == before + 1 && !CollectionTestAccess::Reached(vm, sub),
            "the first detach invalidates the whole old subtree");
        if (reuse) {
            append(chain[200], branch);
            Check(branch._lst->_globalPathSlot == oldSlot, "reuse the detached list slot");
        }
        vm.Var_Release(&rows);
        Check(CollectionTestAccess::PathRevision(vm) == revision && CollectionTestAccess::Verified(vm, chain[200]),
            "releasing a row whose parent is gone must preserve the verified ancestor");
        Check(CollectionTestAccess::Reached(vm, chain[196]) && !CollectionTestAccess::Verified(vm, chain[1]),
            "releasing the nested row must not restart the walk at the root");
        auto leaf = List(vm);
        append(chain[200], leaf);
        Check(leaf._lst->_globalPathSlot == rowSlot && !CollectionTestAccess::Reached(vm, sub),
            "the retired row slot must not revive its old child");
        Check(chain[200]._lst->Remove(reuse ? 2 : 1) && CollectionTestAccess::PathRevision(vm) == revision,
            "the reused leaf must not inherit the retired row's parent flag");
        if (reuse) Check(chain[200]._lst->Remove(1), "remove the replacement branch");
        vm.Var_Release(&leaf);
        vm.Var_Release(&sub);
    }

    // 1차로 끊긴 경로의 중간 가지를 다시 제거해도 그 부모가 전역 경로를 되찾아서는 안 된다.
    Check(chain[0]._lst->Remove(0) && chain[200]._lst->Remove(0), "cut the chain twice");
    Check(!CollectionTestAccess::Reached(vm, chain[200]) && !CollectionTestAccess::Reached(vm, chain[190]) &&
        !CollectionTestAccess::Reached(vm, chain.back()), "a second cut cannot restore a detached ancestor");
    chain[0]._lst->_globalOwners = 0;
    vm.GlobalOwnerChanged(*chain[0]._lst);
    for (auto& item : chain) vm.Var_Release(&item);
    vm.Var_Release(&branch);
    vm.Var_Release(&inner);
    vm.CollectCycles(true);
    Check(!Lists(vm), "release split chain and nested branches");
}

// 전역에서 떨어진 가지를 순서대로 읽을 때 한 칸 앞에서 확인한 실패를 재사용해야 한다.
void BrokenGlobalPaths()
{
    for (bool direct : {false, true}) for (bool wrap : {false, true}) {
        CNeoVM vm;
        std::vector<BoundaryValue> chain(512);
        auto append = [&](BoundaryValue& parent, BoundaryValue& child) {
            Check(parent._lst->InsertLast(&child), "link observed chain");
            vm.ObserveGlobalChild(*parent._lst, parent._lst->DataAt(parent._lst->GetCount() - 1), StoragePolicy::List);
        };
        chain[0] = List(vm);
        chain[0]._lst->_globalOwners = 1;
        for (size_t i = 1; i < chain.size(); ++i) {
            chain[i] = List(vm);
            append(chain[i - 1], chain[i]);
        }
        // 절단한 자식은 슬롯을 잃지만 그 아래부터는 끊어진 부모 링크가 남는다.
        const size_t cut = 384, first = cut + 2;
        const auto oldSlot = chain[cut + 1]._lst->_globalPathSlot;
        if (wrap) CollectionTestAccess::LastPathRevision(vm);
        Check(chain[cut]._lst->Remove(0), "cut observed chain");
        auto other = List(vm);
        append(chain[cut], other);
        Check(other._lst->_globalPathSlot == oldSlot, "reuse slot above broken path");

        // 부모를 한 칸 검사할 때마다 살아 있는 쪽의 확인된 조상은 최대 두 칸 이동한다.
        // 실패를 재사용하지 않으면 126개를 읽는 사이에 384칸을 넘어 루트까지 도달한다.
        for (size_t i = first; i < chain.size(); ++i)
            Check(!CollectionTestAccess::Reached(vm, chain[i]), "detached path through recycled slot");
        if (!wrap) Check(!CollectionTestAccess::Verified(vm, chain[1]), "repeated failures retraced the entire chain");
        Check(CollectionTestAccess::Broken(vm, chain.back()) && CollectionTestAccess::Verified(vm, other),
            "cache failure without marking the reused slot");
        if (wrap) {
            // 끝 노드에는 첫 실패 번호를 남겨 두어 번호가 순환할 때의 충돌을 검사한다.
            CollectionTestAccess::LastBrokenRevision(vm);
            Check(!CollectionTestAccess::Reached(vm, chain[first]), "record the last failure revision");
        }
        const auto revision = CollectionTestAccess::PathRevision(vm);
        if (direct) {
            chain[first]._lst->_globalOwners = 1;
            vm.GlobalOwnerChanged(*chain[first]._lst);
        } else append(chain[cut], chain[first]);
        Check(CollectionTestAccess::PathRevision(vm) == revision && CollectionTestAccess::Verified(vm, other),
            "restoring a path preserves unrelated successful checks");
        Check(CollectionTestAccess::Reached(vm, chain.back()), "restore descendants without reading intermediate links");

        Check(chain.back()._lst->InsertLast(&chain[first]), "close the reattached cycle");
        if (direct) {
            chain[first]._lst->_globalOwners = 0;
            vm.GlobalOwnerChanged(*chain[first]._lst);
        } else Check(chain[cut]._lst->Remove(1), "detach the cycle again");
        Check(!CollectionTestAccess::Reached(vm, chain.back()) && CollectionTestAccess::Broken(vm, chain[first + 1]),
            "a deep failed lookup marks every link down to the break");
        chain[0]._lst->_globalOwners = 0;
        vm.GlobalOwnerChanged(*chain[0]._lst);
        for (auto& item : chain) vm.Var_Release(&item);
        vm.Var_Release(&other);
        vm.CollectCycles(true);
        Check(!Lists(vm), "collect the detached cycle after path restoration");
    }
}

// 중간 부모를 잃은 자식은 그 슬롯이 다른 전역 경로에 재사용돼도 살아나지 않는다.
void GlobalPathReuse()
{
    CNeoVM vm;
    auto root = List(vm), branch = List(vm), child = List(vm), next = List(vm);
    root._lst->_globalOwners = 1;
    Check(root._lst->InsertLast(&branch) && branch._lst->InsertLast(&child) &&
        child._lst->InsertLast(&branch) && child._lst->InsertLast(&child), "shared cyclic branch");
    auto read = [&](BoundaryValue& owner, int i) {
        vm.ObserveGlobalChild(*owner._lst, owner._lst->DataAt(i), StoragePolicy::List);
    };
    failAfter = 0;
    read(root, 0);
    failAfter = -1;
    Check(!CollectionTestAccess::Reached(vm, branch), "unavailable path storage falls back to traversal");
    read(root, 0);
    read(branch, 0);
    read(child, 0);
    read(child, 1);
    Check(CollectionTestAccess::Reached(vm, child), "transitive global path");
    const auto oldSlot = branch._lst->_globalPathSlot;
    Check(root._lst->Remove(0) && root._lst->InsertLast(&next), "replace branch");
    vm.CollectEmptyPages(true);
    read(root, 0);
    Check(oldSlot && next._lst->_globalPathSlot == oldSlot && CollectionTestAccess::Reached(vm, next) &&
        !CollectionTestAccess::Reached(vm, child), "a recycled parent slot must not prove reachability");
    Check(next._lst->InsertLast(&child), "reattach through another parent");
    read(next, 0);
    read(child, 0);
    Check(CollectionTestAccess::Reached(vm, branch), "relearn a cycle from its other end");
    child._lst->_globalOwners = 1;
    vm.GlobalOwnerChanged(*child._lst);
    Check(next._lst->Remove(0) && CollectionTestAccess::Reached(vm, branch), "direct owner supersedes old path");
    child._lst->_globalOwners = 0;
    vm.GlobalOwnerChanged(*child._lst);
    Check(!CollectionTestAccess::Reached(vm, branch), "dropping the last direct owner detaches descendants");
    vm.Var_Release(&branch);
    vm.Var_Release(&child);
    vm.CollectCycles(true);
    Check(Lists(vm) == 2, "only the detached cycle is released");
    root._lst->_globalOwners = 0;
    vm.GlobalOwnerChanged(*root._lst);
    vm.Var_Release(&root);
    vm.Var_Release(&next);
    vm.CollectCycles(true);
    Check(!Lists(vm), "path slots hold no references");
}

// 마지막 저장 경로가 사라지면 읽을 때 기록한 생존 정보보다 실제 간선의 해제가 우선한다.
void DetachGlobalChildren()
{
    const char* source = R"NC(
        struct Box { list<fn()->int> values; list<fn()->int> other; };
        Box box = Box(null, null);
        map<int,list<fn()->int>> table = {};
        export list<list<fn()->int>> items = [];
        list<fn()->int> Cycle() {
            list<fn()->int> values = [];
            values.append(fn()->int { return values.len(); });
            return values;
        }
        export int Field() { box.values = Cycle(); return box.values[0](); }
        export int Map() { table[1] = Cycle(); return table[1][0](); }
        export int List() { items.append(Cycle()); return items[0][0](); }
        export void BuildForHost() { items.append(Cycle()); }
        export void ClearField() { box.values = null; }
        export void Transfer() {
            box.other = box.values;
            box.values = null;
            box.other = box.other;
        }
        export void ClearOther() { box.other = null; }
        export void ReplaceMapItem() { table[1] = null; }
        export void RemoveKey() { table.remove(1); }
        export void ClearMap() { table.clear(); }
        export void ReplaceMap() { table = {}; }
        export void ReplaceListItem() { items[0] = []; }
        export void RemoveItem() { items.remove(0); }
        export void Resize() { items.resize(0); }
        export void DropList() { items = null; }
    )NC";
    const struct { const char* setup; const char* drop; } cases[] = {
        {"Field","ClearField"}, {"Field","Transfer"}, {"Map","ReplaceMapItem"}, {"Map","RemoveKey"}, {"Map","ClearMap"},
        {"Map","ReplaceMap"}, {"List","ReplaceListItem"}, {"List","RemoveItem"}, {"List","Resize"},
        {"List","DropList"}, {"List","Host"}, {"List","Reset"}, {"List","Destroy"}
    };
    for (bool deferred : {false,true}) {
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile(source, error);
        Check(!!program, error.message.c_str());
        program->SetDeferredDestruction(deferred);
        const auto base = program->GetObjectStats().closures.Outstanding();
        for (const auto& test : cases) {
            auto a = program->CreateInstance(error);
            Check(a && a->Run().ok(), "initialize nested owners");
            auto value = a->Call(test.setup);
            Check(value.ok() && value.value.asInt() == 1, test.setup);
            program->CollectGarbage(true);
            Check(program->GetObjectStats().closures.Outstanding() == base + 1, "nested cycle stays live");
            if (!std::strcmp(test.drop,"Transfer")) {
                Check(a->Call("Transfer").ok(), "transfer a cycle to another field");
                program->CollectGarbage(true);
                Check(program->GetObjectStats().closures.Outstanding() == base + 1, "new field keeps its cycle");
                Check(a->Call("ClearOther").ok(), "remove the last recorded field");
            }
            else if (!std::strcmp(test.drop,"Host"))
                Check(a->WriteGlobal("items", NeoCore::Scalar::Null()).ok(), "host release");
            else if (!std::strcmp(test.drop,"Reset")) Check(a->Reset(error), "reset nested owners");
            else if (!std::strcmp(test.drop,"Destroy")) a.reset();
            else Check(a->Call(test.drop).ok(), test.drop);
            program->CollectGarbage(true);
            Check(program->GetObjectStats().closures.Outstanding() == base, test.drop);
        }

        auto instance = program->CreateInstance(error);
        Check(instance && instance->Call("BuildForHost").ok(), "build host-owned child");
        program->CollectGarbage(true);
        const auto items = instance->ReadGlobal("items").value.Retain();
        const auto before = program->GetCollectionStats();
        Check(items.At(0).Count() == 1, "read a child through a retained global");
        program->CollectGarbage(true);
        Check(program->GetCollectionStats().slots == before.slots, "host read avoids traversal");
        items.Set(0, NeoCore::Scalar::Null());
        program->CollectGarbage(true);
        Check(program->GetObjectStats().closures.Outstanding() == base, "host replacement detaches the cycle");
    }
}

void CloseCycleDuringScan()
{
    // 루트의 간선을 센 뒤 자식의 긴 목록에서 멈춘다. 각각 회색과 검은색 탐색 중이다.
    for (size_t budget : { 8u, 144u })
    {
        CNeoVM vm;
        auto root = List(vm), child = List(vm);
        Check(root._lst->InsertLast(&child), "link root to live child");
        for (int i = 0; i < 128; ++i)
            Check(child._lst->InsertLast(&child), "extend live child");
        vm.QueueContainerForCycleCheck(root);
        CollectionTestAccess::Step(vm, budget);
        const auto paused = vm.GetCollectionStats();
        Check(paused.inProgress && paused.objects == 2, "pause after scanning root");

        // 새 자기 참조는 이미 센 내부 간선에 포함되지 않는다.
        Check(root._lst->InsertLast(&root), "close cycle after visiting root");
        vm.Var_Release(&root);
        vm.CollectCycles(true);
        const auto done = vm.GetCollectionStats();
        Check(!done.HasPendingWork() && done.unreachable == 1 && !done.restarts &&
            vm.GetObjectStats().lists.Outstanding() == 1, "recheck detached cycle after paused scan");
        vm.Var_Release(&child);
        vm.CollectCycles(true);
        Check(!vm.GetObjectStats().lists.Outstanding(), "release live child after recheck");
    }
}

// 탐색이 멈춘 동안 아직 방문하지 않은 목록의 집계가 어긋나는 두 경우를 확인한다.
// 전역 경로를 믿고 건너뛴 간선이 있거나, 이미 방문한 루트에 새 간선이 생긴 경우다.
void UnvisitedChangeDuringScan()
{
    for (bool global : { true, false })
    {
        CNeoVM vm;
        auto owner = List(vm), root = List(vm), middle = List(vm), target = List(vm);
        owner._lst->_globalOwners = 1;
        if (global) {
            Check(owner._lst->InsertLast(&target) && root._lst->InsertLast(&target), "share target with a global");
            vm.ObserveGlobalChild(*owner._lst, owner._lst->DataAt(0), StoragePolicy::List);
        }
        Check(root._lst->InsertLast(&middle), "link root to the long list");
        for (int i = 0; i < 128; ++i)
            Check(middle._lst->InsertLast(&middle), "extend the long list");
        Check(middle._lst->InsertLast(&target) && target._lst->InsertLast(&root), "close the cycle behind it");
        ListInfo* const visited = root._lst;
        vm.Var_Release(&middle);
        if (global) vm.Var_Release(&target);
        vm.CollectCycles(true);
        Check(!vm.GetCollectionStats().HasPendingWork() && Lists(vm) == 4, "start with live lists and an empty queue");

        vm.Var_Release(&root);
        CollectionTestAccess::Step(vm, 8);
        const auto paused = vm.GetCollectionStats();
        Check(paused.inProgress && Lists(vm) == 4, "pause before reaching the target again");
        if (global) Check(owner._lst->Remove(0), "drop the global path to the unvisited target");
        else {
            Check(visited->InsertLast(&target), "add an edge to the visited root");
            vm.Var_Release(&target);
        }
        vm.CollectCycles(true);
        Check(!vm.GetCollectionStats().HasPendingWork() && Lists(vm) == 1, "recheck the unvisited target after the scan");
        owner._lst->_globalOwners = 0;
        vm.GlobalOwnerChanged(*owner._lst);
        vm.Var_Release(&owner);
        Check(!Lists(vm), "release the former owner");
    }
}

void OwnerChangeDuringScan()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(R"NC(
        struct Node { list<Node> links; };
        list<list<Node>> holder = [];
        list<Node> pinned = null;
        export void Setup() {
            list<Node> live = [];
            for (int i in 0,4096) live.append(Node(live));
            holder.append(live);
        }
        export void Pin() { pinned = holder[0]; holder.clear(); }
        export int Count() { return pinned[0].links.len(); }
        export void Drop() { pinned = null; }
    )NC", error);
    // holder[0]을 처음 읽기 전 탐색을 시작하고, 탐색 도중 전역 경로와 직접 소유를 획득한다.
    Check(program && program->Call("Setup").ok(), "create indirectly held cycle");
    program->CollectGarbage();
    Check(program->GetCollectionStats().inProgress, "pause before transferring the owner");
    Check(program->Call("Pin").ok(), "move the cycle into a global during traversal");
    program->CollectGarbage(true);
    const auto count = program->Call("Count");
    Check(count.ok() && count.value.asInt() == 4096, "new global protects the partially visited cycle");
    const auto before = program->GetCollectionStats();
    Check(program->Call("Drop").ok(), "drop the last global after traversal");
    program->CollectGarbage(true);
    Check(program->GetCollectionStats().unreachable - before.unreachable == 4097,
        "global release rearms previously visited children");
}

void EmergencyCollection()
{
    NeoCore::Error error;
    NeoCore::HostSchema schema;
    const auto trigger = schema.AddObject("Trigger");
    Check(schema.AddGlobal("trigger", trigger), "add pressure callback");
    const auto enter = schema.AddMethod(trigger, "Enter", schema.Types().Int(), {});
    NeoCore::Instance* peer = nullptr;
    NeoCore::Runtime* shared = nullptr;
    NeoCore::HostBindings bindings(schema,
        [](void* data, NeoCore::TypeId, NeoCore::ObjectHandle) -> void* { return data; }, &peer);
    Check(bindings.BindGlobal("trigger", NeoCore::ObjectHandle(1)), "bind pressure callback");
    Check(bindings.Bind(enter, [&](NeoCore::HostCall& call) -> bool {
        Check(peer->Call("Wave").ok(), "allocate in reentrant call");
        Check(!shared->GetCollectionStats().emergencyCollections, "no collection inside a native callback");
        call.ReturnInt(12);
        return true;
    }), "bind reentry");
    auto runtime = NeoCore::Runtime::Create(bindings, error);
    Check(!!runtime, "pressure runtime");
    shared = runtime.get();
    auto program = runtime->Compile(R"NC(
        void Make() {
            list<fn()->int> items = [];
            items.append(fn()->int { return items.len(); });
        }
        export void Wave() { for (int i in 0,4000) Make(); }
        export int NoChange() { return 42; }
        export list<int> Nested() { return [trigger.Enter()]; }
        export void Deferred() { list<string> names = []; names.resize(12000); }
        export int Pause() { sleep(0); Deferred(); return 17; }
    )NC", error);
    Check(program && program->Run().ok(), "initialize pressure script");
    auto other = program->CreateInstance(error);
    Check(other && other->Run().ok(), "initialize second producer");
    peer = other.get();
    runtime->CollectGarbage(true);
    const auto baseline = runtime->GetObjectStats();
    Check(program->Call("Wave").ok(), "first surge");
    runtime->CollectGarbage();
    Check(other->Call("Wave").ok() && !runtime->GetCollectionStats().emergencyCollections,
        "a single pressure sample does not trigger emergency collection");
    program->CollectGarbageForFrame();
    Check(program->Call("NoChange").ok() && !runtime->GetCollectionStats().emergencyCollections,
        "a large queue alone does not trigger emergency collection");
    const auto before = runtime->GetCollectionStats();
    {
        const auto result = program->Call("Nested");
        Check(result.ok() && result.value.Count() == 1, "returned list survives emergency collection");
        const auto done = runtime->GetCollectionStats();
        Check(done.emergencyCollections == 1 && !done.HasPendingWork() &&
            done.unreachable - before.unreachable > 8192 &&
            runtime->GetObjectStats().closures.Outstanding() == baseline.closures.Outstanding(),
            "outermost return drains all graph work without a fixed limit");
    }
    Check(other->Call("Wave").ok() && program->Call("Wave").ok() &&
        runtime->GetCollectionStats().emergencyCollections == 1, "one emergency per shared runtime per frame");
    program->CollectGarbage(true);

    runtime->SetDeferredDestruction(true);
    Check(program->Call("Pause").suspended(), "suspend before pressure");
    for (int i = 0; i < 2; ++i) {
        Check(other->Call("Deferred").ok(), "grow the deferred queue");
        runtime->CollectGarbage();
    }
    const auto resumed = program->Resume();
    const auto end = runtime->GetCollectionStats();
    Check(resumed.ok() && resumed.value.asInt() == 17 && end.emergencyCollections == 2 &&
        !end.HasPendingWork() && runtime->GetObjectStats().lists.Outstanding() == baseline.lists.Outstanding(),
        "resume drains all deferred work");
    const auto frame = program->CollectGarbageForFrame();
    Check(frame.budget > 1024 && !frame.processedUnits, "emergency preserves the learned ordinary budget");
    runtime->SetDeferredDestruction(false);
    runtime->CollectGarbage(true);
    const auto warm = end.emergencyCollections;
    for (int i = 0; i < 100; ++i) {
        Check(program->Call("Wave").ok(), "sustained script allocation");
        runtime->CollectGarbage();
    }
    const auto steady = runtime->GetCollectionStats().emergencyCollections;
    Check(steady > warm && steady - warm < 20, "ordinary work learns from emergency frames");
    for (int i = 0; i < 30; ++i) {
        Check(program->Call("Wave").ok(), "steady script allocation");
        runtime->CollectGarbage();
    }
    Check(runtime->GetCollectionStats().emergencyCollections == steady, "steady input needs no further emergency");
}

// 순환 탐색과 지연 해제가 번갈아 차례를 얻는 부하에서, 해제량을 배우기 전에
// 긴급 회수가 반복되면 매번 대기열이 비어 일반 회수가 따라잡을 기회를 잃는다.
void DeferredFramePressure()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(R"NC(
        struct Unit { int id; string name; fn(int)->void onHit; list<Unit> kids; };
        export void Frame(int n) {
            for (int i in 0,n) {
                list<Unit> temp = [Unit(i,"name",null,[])];
            }
        }
    )NC", error);
    Check(program && program->Run().ok(), "initialize steady release workload");
    program->SetDeferredDestruction(true);
    for (int load : {200, 800}) {
        program->CollectGarbage(true);
        const auto initial = program->GetCollectionStats().emergencyCollections;
        const auto lists = program->GetObjectStats().lists.Outstanding();
        std::uint64_t warm = initial;
        bool blocked = false, released = false;
        for (int frame = 0; frame < 160; ++frame) {
            Check(program->Call("Frame", {NeoCore::Scalar::Int(load)}).ok(), "create temporary unit lists");
            const auto step = program->CollectGarbageForFrame();
            if (step.pendingUnits && !step.processedUnits) blocked = true;
            if (step.processedUnits) released = true;
            if (frame == 63) warm = program->GetCollectionStats().emergencyCollections;
        }
        const auto end = program->GetCollectionStats().emergencyCollections;
        Check(blocked && released, "exercise both graph and deferred turns");
        Check(load != 200 || end == initial, "ordinary releases absorb steady temporary lists");
        Check(end == warm, "learn a heavier steady load without repeated emergencies");
        for (int i = 0; i < 64 && program->GetCollectionStats().HasPendingWork(); ++i)
            program->CollectGarbageForFrame();
        Check(!program->GetCollectionStats().HasPendingWork() &&
            program->GetObjectStats().lists.Outstanding() == lists, "ordinary idle frames release all lists");
    }
}

void EmergencyAllocationFailure()
{
    CNeoVM vm;
    for (int batch = 0; batch < 3; ++batch) {
        for (int i = 0; i < 512; ++i) {
            auto item = List(vm);
            Check(item._lst->InsertLast(&item), "queue cycles before emergency allocation failure");
            vm.Var_Release(&item);
        }
        if (batch < 2) vm.CollectCycles();
    }
    failAfter = 0;
    vm.CollectAtSafePoint();
    const bool failed = failAfter == -1;
    failAfter = -1;
    Check(failed && vm.GetCollectionStats().emergencyCollections == 1 &&
        !vm.GetCollectionStats().HasPendingWork() && !Lists(vm), "emergency recovers in smaller batches");
}

void GraphPressure()
{
    for (int period : {1, 4}) {
        CNeoVM vm;
        const int perFrame = 512;
        for (int frame = 0; frame < 180; ++frame) {
            if (frame % period == 0) {
                for (int i = 0; i < period * perFrame; ++i) {
                    auto value = List(vm);
                    Check(value._lst->InsertLast(&value), "queue self cycle");
                    vm.Var_Release(&value);
                }
            }
            vm.CollectCycles();
            if (frame >= 120)
                Check(vm.GetObjectStats().lists.Outstanding() < 8 * perFrame,
                    "collector follows sustained and periodic arrivals");
        }
        for (int i = 0; i < 100 && vm.GetCollectionStats().HasPendingWork(); ++i)
            vm.CollectForFrame(0);
        Check(!vm.GetCollectionStats().HasPendingWork() && vm.GetObjectStats().lists.Outstanding() == 0,
            "ordinary calls catch up after arrivals stop");
    }
}

void DefaultSlices()
{
    CNeoVM vm;
    auto a = List(vm);
    for (int i = 0; i < 30000; ++i) Check(a._lst->InsertLast(&a), "default graph");
    vm.Var_Release(&a);
    Check(vm.CollectCycles(false) == 1 && vm.GetCollectionStats().inProgress, "default sliced");
    int calls = 1;
    while (vm.CollectCycles(false)) Check(++calls < 100, "legacy drain must terminate");
    Check(calls >= 4 && Lists(vm) == 0, "legacy drain must finish");
    Check(CollectionTestAccess::GraphBudget(vm) > 8192, "long traversal grows past the old limit");
    for (int i = 0; i < 100; ++i) vm.CollectCycles();
    Check(CollectionTestAccess::GraphBudget(vm) == 1024, "idle graph budget recovers");
    Check(CollectionTestAccess::BudgetArithmetic(), "adaptive budgets saturate without wrapping");
    Check(CollectionTestAccess::GraphOpportunities(), "estimate cycle arrivals per graph turn");
    Check(CollectionTestAccess::ReleaseOpportunities(), "blocked and idle frames have different release capacity");

    BoundaryValue m(VAR_MAP), key(NS_INT(1));
    m._tbl = vm.TableAlloc(4096, MapLayout(VAR_INT, VAR_MAP));
    ++m._tbl->_refCount;
    Check(m._tbl->Insert(&key, &m), "map cycle");
    vm.QueueContainerForCycleCheck(m);
    CollectionTestAccess::Step(vm, 4);
    m._tbl->Reserve(65536);
    CollectionTestAccess::Step(vm, 4);
    Check(vm.GetCollectionStats().restarts > 0, "rehash invalidates bucket cursor");
    m._tbl->Clear();
    vm.Var_Release(&m);
    vm.CollectCycles(true);
    Check(!vm.GetCollectionStats().HasPendingWork(), "map release");
}

void Slices()
{
    CNeoVM vm;
    auto v = List(vm);
    for (int i = 0; i < 4096; ++i) Check(v._lst->InsertLast(&v), "wide repeated edge");
    vm.QueueContainerForCycleCheck(v);
    CollectionTestAccess::Step(vm, 16);
    Check(vm.GetCollectionStats().inProgress && vm.GetCollectionStats().slots <= 16, "suspended");
    vm.CollectEmptyPages(true);
    Check(v._lst->InsertLast(&v), "mutation during pause");
    CollectionTestAccess::Step(vm, 16);
    Check(vm.GetCollectionStats().restarts == 1, "resume from changed list");
    vm.Var_Release(&v);
    Check(!vm.GetCollectionStats().inProgress && vm.GetCollectionStats().pendingCandidates == 1,
        "cancel on decrement");
    int calls = 0;
    while (vm.GetCollectionStats().HasPendingWork()) {
        const auto before = vm.GetCollectionStats().slots;
        CollectionTestAccess::Step(vm, 16);
        Check(vm.GetCollectionStats().slots - before <= 16 && ++calls < 1000, "bounded traversal");
    }
    Check(calls > 250 && !Lists(vm), "sliced repeated edges");
    auto a = List(vm), b = List(vm);
    Check(a._lst->InsertLast(&b) && b._lst->InsertLast(&a), "pair");
    vm.QueueContainerForCycleCheck(a);
    CollectionTestAccess::Step(vm, 1);
    vm.Var_Release(&a);
    vm.Var_Release(&b);
    CollectionTestAccess::Step(vm, 1);
    vm.CollectCycles(true);
    Check(!vm.GetCollectionStats().HasPendingWork() && !Lists(vm), "forced resume");
    auto p = List(vm), child = List(vm);
    Check(p._lst->InsertLast(&child), "child");
    vm.Var_Release(&child);
    vm.QueueContainerForCycleCheck(p);
    CollectionTestAccess::Step(vm, 1);
    vm.Var_Release(&p);
    Check(!Lists(vm) && !vm.GetCollectionStats().HasPendingWork(), "release before resume");
}

void Scratch()
{
    CNeoVM vm;
    auto v = List(vm);
    for (int i = 0; i < 5000; ++i) {
        auto child = List(vm);
        Check(child._lst->InsertLast(&v) && v._lst->InsertLast(&child), "wide cycle");
        vm.Var_Release(&child);
    }
    vm.Var_Release(&v);
    Check(vm.GetCollectionStats().pendingCandidates == 5001, "pending");
    vm.CollectCycles(true);
    auto stats = vm.GetCollectionStats();
    Check(stats.candidates == 5001 && stats.objects == 5001 && stats.slots == 10000 &&
        stats.unreachable == 5001 && !stats.pendingCandidates && stats.scratchBytes > 65536, "counts");
    vm.CollectEmptyPages(false);
    Check(vm.GetCollectionStats().scratchBytes == stats.scratchBytes, "keep for reuse");
    vm.CollectEmptyPages(true);
    Check(!vm.GetCollectionStats().scratchBytes && Lists(vm) == 0, "return scratch");
}

// 호스트가 한 단계만 직접 실행해 수집 순서를 바꾸는 API가 다시 노출되지 않게 한다.
template<class T>
auto PublicCycles(int) -> decltype(std::declval<T&>().CollectCycles(false), std::true_type());
template<class> std::false_type PublicCycles(...);
template<class T>
auto PublicTrim(int) -> decltype(std::declval<T&>().TrimMemory(false), std::true_type());
template<class> std::false_type PublicTrim(...);
static_assert(!decltype(PublicCycles<NeoCore::Runtime>(0))::value &&
              !decltype(PublicTrim<NeoCore::Runtime>(0))::value &&
              !decltype(PublicCycles<NeoCore::Program>(0))::value &&
              !decltype(PublicTrim<NeoCore::Program>(0))::value, "GC phases must stay private");

void UnifiedCollection()
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(!!runtime, "runtime creation");
    auto program = runtime->Compile(R"nc(
struct Node { list<Node> children; };
export int Make() {
    list<Node> children = [];
    Node parent = Node(children);
    for (int i in 0, 2048) children.append(parent);
    return children.len();
}
)nc", error, "garbage.nc");
    Check(!!program, error.message.c_str());
    auto instance = program->CreateInstance(error);
    Check(instance && instance->Run().ok(), "initialize");
    program->SetEmptyPageHoldSeconds(3600);
    program->SetTrimPagesPerCall(1);
    runtime->CollectGarbage(true);
    const auto baseline = NeoCore::GetAllocationStats().lists;
    for (int i = 0; i < 2; ++i) {
        auto result = instance->Call("Make");
        Check(result.ok() && result.value.asInt() == 2048, "make detached graph");
        if (i == 0) program->CollectGarbage();
        else runtime->CollectGarbage(false);
        auto partial = runtime->GetCollectionStats();
        Check(partial.inProgress && partial.lastTrimmedBytes == 0, "default respects both budgets");
        // 이 호출이 내부 간선을 지우고 곧바로 같은 페이지를 반환해야 한다.
        if (i == 0) runtime->CollectGarbage(true);
        else program->CollectGarbage(true);
        auto done = program->GetCollectionStats();
        Check(!done.HasPendingWork() && NeoCore::GetAllocationStats().lists == baseline,
            "force drains shared graph");
        Check(done.lastTrimmedBytes > 0 && done.lastTrimmedBytes == runtime->GetCollectionStats().lastTrimmedBytes,
            "force returns newly emptied pages");
        program->CollectGarbage();
        Check(runtime->GetCollectionStats().lastTrimmedBytes == 0, "idle resets the last trim");
    }
}

// 한 페이지에 노드 하나만 두고 실제 확장과 회수한 슬롯의 재사용을 구별한다.
template<class Pool>
void CheckPageSlotGrowth()
{
    Pool pool;
    int* items[257];
    const int count = sizeof(items) / sizeof(items[0]);
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < count; ++i) {
            const size_t before = CollectionTestAccess::PageCapacity(pool);
            items[i] = pool.Receive();
            *items[i] = i;
            const size_t after = CollectionTestAccess::PageCapacity(pool);
            if (!pass && before == static_cast<size_t>(i))
                Check(after >= (before ? before * 2 : 1), "grow the full page table geometrically");
            else
                Check(after == before, "keep spare and recycled page slots");
        }
        Check(CollectionTestAccess::PageCountIs(pool, count), "one header per slot across trims");
        for (int i = count - 1; i >= 0; --i) {
            Check(*items[i] == i, "existing page survives slot table growth");
            pool.Confer(items[i]);
        }
        int budget = count;
        failAfter = 0;
        pool.Collect(NeoPoolClock::time_point(), 0, budget);
        Check(failAfter == 0 && !budget && !pool.ReservedBytes(), "return all page payloads without allocating");
        failAfter = -1;
    }
}

void PageSlotGrowth()
{
    Check(PageSlotCapacityForAppend(8, 8, 13) == 13, "cap growth at the vector limit");
    bool full = false;
    try { PageSlotCapacityForAppend(13, 13, 13); }
    catch (const std::bad_alloc&) { full = true; }
    Check(full, "fail before exceeding the vector limit");
#if SIZE_MAX > UINT32_MAX
    const size_t slots = size_t(UINT32_MAX) + 1;
    Check(PageSlotCapacityForAppend(slots - 1, slots - 1, SIZE_MAX) == slots,
        "the last 32-bit slot is usable");
    full = false;
    try { PageSlotCapacityForAppend(slots, slots + 1, SIZE_MAX); }
    catch (const std::bad_alloc&) { full = true; }
    Check(full, "extra capacity cannot wrap the slot number");
#endif
    CheckPageSlotGrowth<CNVMAllocPool<int, 1>>();
    CheckPageSlotGrowth<CNVMInstPool<int, 1>>();

    // 원시 풀은 데이터에 malloc을 쓰므로 첫 new가 포인터 표를 확장한다.
    CNVMAllocPool<int, 1> pool;
    bool failed = false;
    failAfter = 0;
    try { pool.Receive(); }
    catch (const std::bad_alloc&) { failed = true; }
    failAfter = -1;
    Check(failed && !pool.ReservedBytes() && CollectionTestAccess::PageCountIs(pool, 0),
        "failed slot allocation publishes no header");
    pool.Confer(pool.Receive());
    Check(pool.HasEmptyPages(), "retry after failed slot allocation");
}

// 실제 대기 없이 두 종류의 풀이 32비트 밀리초 범위를 넘긴 뒤에도 만료 시각을 지키는지 본다.
template<class Pool>
void CheckLongPageHold(Pool& pool, std::int64_t holdMs)
{
    const NeoPoolClock::time_point start{};
    const auto expiry = start + std::chrono::hours(30 * 24);
    int budget = 1;
    pool.Confer(pool.Receive());
    Check(pool.Collect(start, holdMs, budget) == 0, "start long page hold");
    Check(pool.Collect(expiry - std::chrono::milliseconds(1), holdMs, budget) == 0 && budget == 1,
        "retain page until the last millisecond");
    Check(pool.Collect(expiry, holdMs, budget) > 0 && budget == 0, "release page after thirty days");
}

void EmptyPageHold()
{
    CNeoVM vm;
    vm.SetEmptyPageHoldSeconds(30 * 86400.0f);
    Check(vm.m_iEmptyPageHoldMs == 2592000000LL, "thirty days must fit in the page hold");
    CNVMAllocPool<int, 4> raw;
    CNVMInstPool<int, 4> objects;
    CheckLongPageHold(raw, vm.m_iEmptyPageHoldMs);
    CheckLongPageHold(objects, vm.m_iEmptyPageHoldMs);

    auto emptyPage = [&] {
        auto value = List(vm);
        vm.Var_Release(&value);
        Check(vm.AnyEmptyPages(), "prepare an empty page");
    };
    const float infinity = std::numeric_limits<float>::infinity();
    for (float hold : {2147483.5f, 2147483.75f, 3000000.0f, 1e9f, (std::numeric_limits<float>::max)(), infinity}) {
        vm.SetEmptyPageHoldSeconds(hold);
        emptyPage();
        Check(vm.CollectEmptyPages(false) == 0 && vm.AnyEmptyPages(), "ordinary trim respects long holds");
        Check(vm.CollectEmptyPages(true) > 0 && !vm.AnyEmptyPages(), "force overrides long holds");
    }
    vm.SetEmptyPageHoldSeconds(1e9f);
    Check(vm.m_iEmptyPageHoldMs == 1000000000000LL, "large whole seconds retain millisecond precision");
    vm.SetEmptyPageHoldSeconds(0.01f);
    Check(vm.m_iEmptyPageHoldMs == 10, "preserve short fractional holds");
    vm.SetEmptyPageHoldSeconds(infinity);
    emptyPage();
    vm.SetEmptyPageHoldSeconds(std::numeric_limits<float>::quiet_NaN());
    Check(vm.CollectEmptyPages(false) == 0, "ignore NaN without enabling automatic trimming");
    vm.SetEmptyPageHoldSeconds(0);
    Check(vm.CollectEmptyPages(false) > 0, "zero reenables ordinary trimming");
    vm.SetEmptyPageHoldSeconds(-1);
    emptyPage();
    Check(vm.CollectEmptyPages(false) > 0, "negative holds remain immediate");
}

void TypedRecords()
{
    Check(ValueRef::MayStoreContainer(ValueRef::CallableStorageType()) &&
        !ValueRef::MayStoreContainer(ValueRef::ObjectIdStorageType()), "callable and object ID");
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(!!runtime, "runtime");
    const std::string imageSource = R"nc(
struct Node { int id; string name; list<Node> links; fn()->int read; };
export int Make() {
    list<Node> edges = [];
    Node n = Node(17, "label", edges, fn()->int { return edges.len(); });
    edges.append(n);
    return edges[0].read();
}
)nc";
    auto program = runtime->Compile(imageSource, error, "cycle.nc");
    Check(!!program, error.message.c_str());
    std::vector<std::uint8_t> image;
    Check(runtime->CompileImage(imageSource, image, error, "cycle.nc"), "save");
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) program = runtime->LoadImage(image,error);
        Check(!!program, "image");
        auto instance = program->CreateInstance(error);
        Check(instance && instance->Run().ok(), "init");
        runtime->CollectGarbage(true);
        const auto before = NeoCore::GetAllocationStats();
        auto result = instance->Call("Make");
        Check(result.ok() && result.value.asInt() == 1, "captured list");
        runtime->CollectGarbage(true);
        const auto after = NeoCore::GetAllocationStats();
        Check(program->GetCollectionStats().unreachable == runtime->GetCollectionStats().unreachable &&
            runtime->GetCollectionStats().unreachable > 0, "shared stats");
        Check(before.lists == after.lists && before.closures == after.closures, "typed cycle released");
    }
}

void Cleared()
{
    CNeoVM vm;
    auto v = List(vm);
    Check(v._lst->InsertLast(&v), "list self");
    v._lst->Resize(0);
    Check(!v._lst->_cycleState._mayContainContainerChild && !vm.CollectCycles(false), "resized list");
    Check(v._lst->InsertLast(&v) && v._lst->Remove(0), "remove last");
    Check(!v._lst->_cycleState._mayContainContainerChild && !vm.CollectCycles(false), "empty list");

    BoundaryValue m(VAR_MAP), key(NS_INT(1));
    m._tbl = vm.TableAlloc(100000, MapLayout(VAR_INT, VAR_MAP));
    ++m._tbl->_refCount;
    Check(m._tbl->Insert(&key, &m), "map self");
    vm.QueueContainerForCycleCheck(m);
    m._tbl->Clear();
    Check(!m._tbl->_cycleState._mayContainContainerChild && !vm.CollectCycles(false), "cleared map");
    Check(m._tbl->Insert(&key, &m) && v._lst->InsertLast(&v), "reuse cleared containers");
    vm.Var_Release(&m);
    vm.Var_Release(&v);
    Check(vm.CollectCycles(true) == 2 && Lists(vm) == 0 && !NeoCore::GetAllocationStats().maps, "rearmed");
}

void RetainedRing()
{
    CNeoVM vm;
    std::vector<BoundaryValue> a;
    for (int i = 0; i < 1024; ++i) a.push_back(List(vm));
    for (size_t i = 0; i < a.size(); ++i) {
        Check(a[i]._lst->InsertLast(&a[(i+1)%a.size()]), "link ring");
        auto copy = a[i];
        ++copy._lst->_refCount;
        vm.Var_Release(&copy);
    }
    Check(vm.CollectCycles(false) == 21, "root budget");
    while (vm.GetCollectionStats().inProgress) Check(vm.CollectCycles(false) != 0, "resume live ring");
    Check(vm.CollectCycles(false) == 0 && Lists(vm) == 1024 &&
        vm.GetCollectionStats().objects == 1024, "one graph walk");
    for (auto& item : a) vm.Var_Release(&item);
    Check(vm.CollectCycles(true) != 0 && Lists(vm) == 0, "requeue after last release");

    auto x = List(vm), y = List(vm);
    Check(x._lst->InsertLast(&x) && x._lst->InsertLast(&y) && y._lst->InsertLast(&y), "mixed");
    vm.Var_Release(&x);
    vm.CollectCycles(false);
    Check(Lists(vm) == 1 && y._lst->_refCount == 2 && y._lst->_cycleState.IsQueued(y._lst),
        "white-to-black releases create fresh tickets");
    vm.Var_Release(&y);
    vm.CollectCycles(true);
    Check(Lists(vm) == 0, "last survivor");
}

// 한 목록이 소유한 칸 수만 바꿔 작업량을 만든다. 슬롯을 전부 비워야 부모가 반환된다.
void EnqueueUnits(CNeoVM& vm, int units)
{
    BoundaryValue value(VAR_LIST);
    value._lst = vm.ListAlloc(units - 1, ListLayout(ListRole::Sequence, VAR_LIST));
    ++value._lst->_refCount;
    vm.Var_Release(&value);
}

void EmergencyQueueIdentity()
{
    CNeoVM vm;
    vm.SetDeferredDestruction(true);
    for (int i = 0; i < 2; ++i) {
        EnqueueUnits(vm, 12000);
        vm.CollectForFrame(0);
    }
    // 지연 해제의 증가로 예약된 긴급 회수는 새 순환 후보만 들어오면 실행하지 않는다.
    for (int i = 0; i < 512; ++i) {
        auto cycle = List(vm);
        Check(cycle._lst->InsertLast(&cycle), "new graph pressure");
        vm.Var_Release(&cycle);
    }
    vm.CollectAtSafePoint();
    Check(!vm.GetCollectionStats().emergencyCollections && vm.GetCollectionStats().HasPendingWork(),
        "a different queue must not trigger a pending emergency");
    EnqueueUnits(vm, 12000);
    vm.CollectAtSafePoint();
    Check(vm.GetCollectionStats().emergencyCollections == 1 && !vm.GetCollectionStats().HasPendingWork() &&
        !Lists(vm), "continued growth of the same queue drains both queues");
}

std::uint64_t clockMicros;
std::uint64_t FakeMicros() { clockMicros += 100; return clockMicros; }

void FrameTime()
{
    CNeoVM vm;
    vm.SetDeferredDestruction(true);
    clockMicros = 0;
    Check(vm.CollectForFrame(1000, FakeMicros).processedUnits == 0 && !clockMicros, "idle skips clock");
    EnqueueUnits(vm, 10000);
    auto none = vm.CollectForFrame(0, FakeMicros);
    Check(none.processedUnits == 1024 && !none.extraUnits && !clockMicros, "no slack still makes progress");
    auto slow = vm.CollectForFrame(100, FakeMicros);
    Check(slow.processedUnits == slow.budget && !slow.extraUnits, "base work used the time allowance");
    auto fast = vm.CollectForFrame(300, FakeMicros);
    Check(fast.extraUnits == 512 && fast.processedUnits == fast.budget + 512, "stop at the deadline");
    auto spare = vm.CollectForFrame(1000000, FakeMicros);
    Check(spare.extraUnits == spare.budget && spare.pendingUnits, "extra work has a second bound");
    vm.CollectCycles(true);
    const auto reset = vm.CollectForFrame(0);
    Check(reset.budget == 1024 && reset.ceiling == 65536 && !reset.pendingUnits && !Lists(vm), "force resets history");

    // 실제 단조 시계도 거친다. 실행 환경에 따라 달라지는 시간이나 추가 묶음 수는 단정하지 않는다.
    EnqueueUnits(vm, 5000);
    auto real = vm.CollectForFrame(200);
    Check(real.processedUnits + real.pendingUnits == 5000 && real.extraUnits <= real.budget, "real clock accounting");
    vm.CollectCycles(true);
}

void FrameRate(int fps)
{
    CNeoVM vm;
    vm.SetDeferredDestruction(true);
    int phase = 0, ticks = 0, idle = 0;
    std::uint64_t processed = 0, idleWork = 0, steadyPeak = 0;
    NeoCore::FrameCollectionStats stats;
    // 초당 60회 갱신을 그대로 유지한다. 200 FPS에서는 중간에 빈 프레임이 있고
    // 30 FPS에서는 한 프레임에 갱신 두 번이 몰린다. 여유 시간이 없어도 따라잡아야 한다.
    for (int f = 0; f < fps * 10; ++f) {
        phase += 60;
        const int updates = phase / fps;
        phase %= fps;
        for (int i = 0; i < updates; ++i) EnqueueUnits(vm, 5000);
        ticks += updates;
        stats = vm.CollectForFrame(0);
        processed += stats.processedUnits;
        if (!updates) { ++idle; idleWork += stats.processedUnits; }
        Check(processed + stats.pendingUnits == std::uint64_t(ticks) * 5000, "frame work conservation");
        if (f >= fps * 5) steadyPeak = std::max(steadyPeak, stats.pendingUnits);
    }
    Check(ticks == 600 && steadyPeak < 5000, "periodic and sustained loads stay bounded");
    if (fps == 200) Check(idle == 1400 && idleWork > 0 && stats.nextBudget < 3000, "use idle frames");
    if (fps == 30) Check(!idle && !steadyPeak && stats.nextBudget >= 10000, "two updates per frame");
    std::printf("fps=%d ticks=%d idle=%d idleWork=%llu peakAfterWarmup=%llu nextBudget=%u pending=%llu\n",
        fps, ticks, idle, (unsigned long long)idleWork, (unsigned long long)steadyPeak,
        stats.nextBudget, (unsigned long long)stats.pendingUnits);
    for (int i = 0; i < 100; ++i) stats = vm.CollectForFrame(0);
    Check(stats.nextBudget == 256 && !stats.pendingUnits && !Lists(vm), "decay after updates stop");
}

void SustainedPressure()
{
    for (int period : {1, 4}) {
        CNeoVM vm;
        vm.SetDeferredDestruction(true);
        std::uint32_t peak = 0;
        NeoCore::FrameCollectionStats stats;
        for (int f = 0; f < 96; ++f) {
            if (f % period == 0) EnqueueUnits(vm, 80000 * period);
            stats = vm.CollectForFrame(0);
            peak = std::max(peak, stats.ceiling);
            if (f >= 64 && (f + 1) % period == 0) Check(!stats.pendingUnits, "above soft ceiling catches up");
        }
        Check(peak > 65536 && !stats.pendingUnits, "raise the ceiling on continued pressure");
        std::printf("period=%d peakCeiling=%u nextBudget=%u pending=%llu\n",
            period, peak, stats.nextBudget, (unsigned long long)stats.pendingUnits);
        for (int f = 0; f < 120; ++f) stats = vm.CollectForFrame(0);
        Check(stats.nextBudget == 256 && stats.ceiling == 65536 && !Lists(vm), "recover baseline");
    }
}

void MixedFrameWork()
{
    CNeoVM vm;
    auto ring = List(vm);
    for (int i = 0; i < 30000; ++i) Check(ring._lst->InsertLast(&ring), "make large cycle");
    vm.Var_Release(&ring);
    vm.SetDeferredDestruction(true);
    vm.CollectForFrame(0);
    Check(vm.GetCollectionStats().inProgress, "graph paused");
    for (int i = 0; i < 3; ++i) {
        EnqueueUnits(vm, 5000);
        auto frame = vm.CollectForFrame(500, FakeMicros);
        Check(frame.pendingUnits == (i + 1) * 5000u && frame.processedUnits == 0 &&
            frame.nextBudget == 1024, "paused traversal blocks release and pressure escalation");
    }
    int frames = 0;
    while (vm.GetCollectionStats().HasPendingWork()) {
        vm.CollectForFrame(0);
        Check(++frames < 100, "cycle and deferred work both complete");
    }
    Check(!Lists(vm) && vm.GetCollectionStats().unreachable == 1, "mixed frame balance");
}

void Failure()
{
    int failures = 0;
    for (int fail = 0; fail < 24; ++fail) {
        CNeoVM vm;
        std::vector<BoundaryValue> a;
        for (int i = 0; i < 37; ++i) a.push_back(List(vm));
        for (size_t i = 0; i < a.size(); ++i)
            Check(a[i]._lst->InsertLast(&a[(i+1)%a.size()]), "link");
        for (auto& item : a) vm.Var_Release(&item);
        failAfter = fail;
        vm.CollectCycles(false);
        const bool injected = failAfter == -1;
        failAfter = -1;
        if (injected) {
            ++failures;
            Check(vm.GetCollectionStats().restarts, "restart after growth failure");
        }
        vm.CollectCycles(true);
        Check(Lists(vm) == 0, "retry must recover every popped and discovered node");
        if (!injected) break;
    }
    Check(failures >= 2, "work list allocation failures");
}

void Destroy()
{
    CNeoVM vm;
    auto parent = List(vm);
    for (int i = 0; i < 4096; ++i) {
        auto child = List(vm);
        Check(parent._lst->InsertLast(&child), "append child");
        vm.Var_Release(&child);
    }
    failAfter = 0;
    vm.Var_Release(&parent);
    Check(failAfter == 0, "no allocation while draining children");
    failAfter = -1;
    Check(Lists(vm) == 0, "all children released");
}
}
int main()
{
    StringPositions();
    StringPoolAccounting();
    FailedDebugScopeDeclaration();
    FailedInstanceInitialization();
    LazyExecutionError();
    FailedWorkerLoadError();
    FailedInternGrowth();
    InternedKeyWraparound();
    InternedMapKeyOrder();
    ExecutionStackPool();
    for (bool jit : {false, true}) {
        if (jit && !NeoCore::Runtime::IsJitAvailable()) continue;
        NeoCore::RuntimeOptions options;
        options.enableJit = jit;
        FailedLogReentry(options);
        NestedCallOutOfMemory(options);
        CoroutineRootLookup(options);
        PersistentCollectionPressure(options);
    }
    FrameOwnership();
    DiscardedResults();
    CoroutineTeardown();
    CloseWaitingAncestor();
    DeferredCoroutineFrames();
    SharedCycleRecovery(true);
    SharedCycleRecovery(false);
    FrameRetryBatches();
    ResumeFinalRetryBatch(160);
    ResumeFinalRetryBatch(300);
    FrameRetryOrder();
    IndivisibleRetryOrder();
    ResumedRetryOrder();
    FailedContinuation();
    ReadDuringPass();
    MoveDuringPass();
    RepeatedEdgeChanges();
    ChangedGraph();
    ClosureSlices();
    DeferredOrder();
    RecordDestruction();
    SharedRecordRelease();
    Deferred();
    SweepLifetime();
    CoroutineCallOwners();
    DeferredCycleProgress(20, true, true, true);
    DeferredCycleProgress(100, true, true, false);
    DeferredCycleProgress(500, true, true, true);
    DeferredCycleProgress(20, false, true, true);
    DeferredCycleProgress(20, true, false, true);
    MixedRootProgress();
    CapturedCoroutineProgress();
    MixedRootBudgets();
    HttpBatchBoundary();
    AsyncRootProgress();
    NativeIsolation();
    MutatingMapProgress();
    AcyclicCollections();
    DirectGlobalOwners();
    NestedGlobalOwners();
    GlobalBufferExchange();
    UnrelatedGlobalChanges();
    GlobalPathReuse();
    GlobalLeafEdits();
    GlobalBranchEdits();
    BrokenGlobalPaths();
    SkipAcyclicGlobalPaths();
    TrimWorldPaths();
    DetachGlobalChildren();
    CloseCycleDuringScan();
    UnvisitedChangeDuringScan();
    OwnerChangeDuringScan();
    EmergencyCollection();
    DeferredFramePressure();
    EmergencyAllocationFailure();
    GraphPressure();
    DefaultSlices();
    Slices();
    Scratch();
    UnifiedCollection();
    PageSlotGrowth();
    EmptyPageHold();
    TypedRecords();
    Cleared();
    RetainedRing();
    EmergencyQueueIdentity();
    FrameTime();
    FrameRate(200);
    FrameRate(60);
    FrameRate(30);
    SustainedPressure();
    MixedFrameWork();
    Failure();
    Destroy();
    std::puts("GC checks passed");
}
