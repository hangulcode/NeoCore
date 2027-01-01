// 타입을 검사한 NeoCore 프로그램과 VM 사이의 호출 및 수명 관리.

#include "NeoProcessStorage.h"
#include <algorithm>
#include "NeoCore.h"
#ifdef NEOCORE_ENABLE_C1
#include "Jit/NeoC1.h"
#endif
#include "NeoScript.h"
#include "NeoCoreHostBridge.h"
#include "NeoCoreTypes.h"
#include "NeoCoreIR.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreModules.h"

// 내부 헤더 (공개 헤더는 이걸 include 하지 않는다 — 여기서만)
#include "NeoVM.h"
#include "NeoVMMap.h"
#include "NeoVMList.h"
#include "NeoVMProgram.h" // CNeoVMProgram::FindFunction (FindFunction 구현)
#include "NeoVMWorker.h"  // INeoVMWorker inline Var_Set*/Var_Release 정의
#ifdef NEOCORE_ENABLE_C1
#include "Jit/NeoJitCodeCache.h"
#endif
#include <stdexcept>
#include "NeoArchive.h"   // CNArchive (CompileToBytecode: 소스→바이트코드)

#include <atomic>
#include <cassert>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NeoScript
{
class RuntimeImpl; // 전방선언 (ObjectBinding 이 참조)

namespace
{

//------------------------------------------------------------------------------
// generation 검증 핸들 테이블. id=슬롯+1(0은 무효), generation 으로 use-after-free 감지.
//------------------------------------------------------------------------------
template <typename T>
class HandleTable
{
public:
    struct Slot { T* ptr = nullptr; uint32_t generation = 1; uint32_t nextFree = 0; };

    uint32_t add(T* ptr)
    {
        uint32_t slot;
        if (m_free) { slot = m_free - 1; m_free = m_slots[slot].nextFree; }
        else { slot = static_cast<uint32_t>(m_slots.size()); m_slots.emplace_back(); }
        m_slots[slot].ptr = ptr;
        return slot + 1; // id
    }
    T* get(uint32_t id, uint32_t generation) const
    {
        if (id == 0 || id > m_slots.size()) return nullptr;
        const Slot& s = m_slots[id - 1];
        if (!s.ptr || s.generation != generation) return nullptr;
        return s.ptr;
    }
    uint32_t generationOf(uint32_t id) const { return (id && id <= m_slots.size()) ? m_slots[id - 1].generation : 0; }
    void remove(uint32_t id, uint32_t generation)
    {
        if (id == 0 || id > m_slots.size()) return;
        Slot& s = m_slots[id - 1];
        if (!s.ptr || s.generation != generation) return;
        s.ptr = nullptr; ++s.generation; // 다음 재사용에서 옛 핸들 무효화
        // 예외 처리 중에도 새 메모리를 요청하지 않고 핸들을 반납한다.
        s.nextFree = m_free;
        m_free = id;
    }
    // 살아있는 항목 순회(Runtime 소멸 시 남은 소유물 일괄 반납용). fn 이 free 를 담당.
    template<typename Fn>
    void forEachLive(Fn fn) const
    {
        for (const Slot& s : m_slots)
            if (s.ptr) fn(s.ptr);
    }

private:
    std::vector<Slot> m_slots;
    uint32_t m_free = 0;
};

//------------------------------------------------------------------------------
// 내부 표현
//------------------------------------------------------------------------------
struct ProgramRec
{
    // 첫 연결에서 이 프로그램이 실제 참조한 네이티브 객체의 번호만 기록한다.
    std::vector<std::size_t> nativeObjects;
    bool nativeObjectsReady = false;
    CNeoVMProgram* program = nullptr; // refcount 공유 불변 이미지
    // 디버그 정보의 파일 번호 → 소스 이름. 프로그램 레코드가 먼저 사라져도 인스턴스가 쓰므로 함께 소유한다.
    std::shared_ptr<const std::vector<std::string>> sourceNames;
};

// 호스트의 전역 생성자와 작업 스레드도 이 경로를 사용한다. 최초 런타임이
// 토큰 표와 내장 API를 준비하고, 다른 런타임은 초기화가 끝난 뒤 공유한다.
std::once_flag g_vmInitOnce;
std::atomic<uint64_t> g_runtimeIdentity{0};

struct RegisteredObject
{
    std::string name;
    NativeMethod method = nullptr;
    void* defaultUserData = nullptr;
};

// (instance, object) 바인딩 1건. BindNativeObject 의 void* userData 로 넘긴다.
// 트램폴린이 이걸로 Runtime/Instance/디스패처/userData 를 복원한다.
struct ObjectBinding
{
    RuntimeImpl*            runtime = nullptr;
    uint64_t                generation = 0;
    const RegisteredObject* obj = nullptr;
    void*                   userData = nullptr;
    InstanceHandle          handle;
};

struct InstanceRec
{
    INeoVMWorker* worker = nullptr;
    RuntimeImpl*  runtime = nullptr;   // 글로벌 훅에서 복원(스택 지역변수 dangling 방지)
    InstanceHandle handle;             // 자기 핸들(CreateInstance 에서 채움; 중첩 바인딩이 사용)
    ProgramHandle program;
    std::shared_ptr<const std::vector<std::string>> sourceNames;
    void* instanceUserData = nullptr;
    bool lifecycleBusy = false;
    unsigned nativeCallbackDepth = 0;
    uint64_t bindingGeneration = 1;
    size_t invocationCount = 0;
    uint64_t debugSliceBudget = 0;
    bool  runTopLevel = true;        // CreateInstance 때의 설정(ResetInstance 가 그대로 재현)
    // Invocation이 결과를 읽는 동안 바깥 호출의 반환 슬롯 또는 중첩 호출의 복사본을 보존한다.
    bool             hostCallPending = false;
    NeoHostCallBegin pendingBegin = NeoHostCallBegin::Acquired;
    BoundaryValue nestedReturn;
	// Invocation 이 정지한 경우에는 반환 슬롯을 빌리지 않지만 실행 컨텍스트는
	// ResumeTop이 이어서 쓴다. 원래 Invocation이 살아 있으면 완료 결과도 보존한다.
	bool             suspendedHostCall = false;
    bool             suspendedResultOwnerAlive = false;
    uint64_t         suspendedSeq = 0;

    // Invocation 스크래치 (한 인스턴스에 동시 1개 Invocation). 인자를 VM BoundaryValue 로 직접 축적.
    int                  callFID = -1;
    // 캡처 람다 호출이면 이 임시 보유분이 RunHostCall 시작 전까지 ClosureInfo를 지킨다.
    // 일반 함수 호출은 VAR_NONE이다.
    BoundaryValue              callClosure;
    std::vector<BoundaryValue> callArgs;
    // 재진입 중에도 실행 인자와 준비 인자를 분리한다. 캐시에는 참조 없는 빈 버퍼만 둔다.
    std::vector<std::vector<BoundaryValue>> spareCallArgs;
    int32_t              callTimeoutMs = -1;
    uint32_t             callBudget = 0;
    RunStatus            callStatus = RunStatus::Failed;
    // 호출 시퀀스(소유권 토큰). Call 마다 ++callSeq 로 Invocation 에 유일 seq 를 부여한다.
    //  armedSeq  = 지금 arm 된(Call 됐으나 invoke/파괴 전) Invocation 의 seq. 0=없음.
    //              → armedSeq!=0 이면 두 번째 Call 을 거부(callFID/callArgs 덮임 방지). invoke() 시작 시 0.
    //  pendingSeq= 반환 컨텍스트(hostCallPending)를 소유한, invoke() 된 Invocation 의 seq. 0=없음.
    //              → 소멸자는 자기 seq 가 소유한 것만 정리한다(이전 Invocation 이 나중 호출 pending 을 닫는 버그 방지).
    uint64_t             callSeq = 0;
    uint64_t             armedSeq = 0;
    uint64_t             pendingSeq = 0;
    uint64_t             resultSeq = 0;
    // 직전 호출의 에러 스냅샷(Invocation::error 가 참조 반환 → InstanceRec 수명 동안 안정).
    Error                callError;
    // 이번 호출 중 네이티브가 CallContext::fail 로 준 코드(0=없음). 첫 호출만 유효.
    int32_t              failCode = 0;

    // 호스트 예산은 동기 콜백까지 제한한다. 디버거의 기본 예산은 바깥 실행만 분할한다.
    void SetExecutionBudget(uint32_t hostBudget) const
    {
        worker->SetInstructionBudget(hostBudget ? hostBudget : debugSliceBudget, hostBudget != 0);
    }
};

static void ClearCallClosure(InstanceRec* inst)
{
    if (inst == nullptr || inst->callClosure.GetType() != VAR_CLOSURE) return;
    inst->worker->Var_Release(&inst->callClosure);
}

} // namespace

//------------------------------------------------------------------------------
// 타입드 직접 마샬링 (owning Value 없음 — 규칙 통일, zero-copy).
//------------------------------------------------------------------------------
static RunStatus mapExecStatus(int st)
{
    switch (st)
    {
    case NEOEXEC_COMPLETED: return RunStatus::Completed;
    case NEOEXEC_SUSPENDED: return RunStatus::Suspended;
    case NEOEXEC_CANCELLED: return RunStatus::Cancelled;
    default:                return RunStatus::Failed;
    }
}

static void SetVarString(INeoVMWorker* w, ValueRef out, StringView s)
{
    w->Var_SetStringA(out, std::string(s.data(), s.size()));
}

namespace
{
struct CallContextImpl
{
    INeoVMWorker*  worker = nullptr;
    IRuntime*      runtime = nullptr;
    InstanceHandle instance;
    void*          bindingUserData = nullptr;
    void*          instanceUserData = nullptr;
    short          argCount = 0;
    // 0 이상이면 ret* 가 반환 슬롯 대신 이 인자의 창 슬롯에 쓴다(Out 인자).
    int            outputArgument = -1;
};

static StringView VmName(const VMString* s)
{
    if (s == nullptr) return StringView();
    return StringView(s->_str); // VMString 은 std::string _str 보유
}

static ValueType VarTypeToValueType(ValueRef v)
{
    switch (v.GetType())
    {
    case VAR_INT:    return ValueType::Int;
    case VAR_FLOAT:  return ValueType::Float;
    case VAR_BOOL:   return ValueType::Bool;
    case VAR_NONE:   return ValueType::None;
    case VAR_FUN: return ValueType::Function;
    case VAR_VEC: return ValueType::Vec2;
    case VAR_VEC3: return ValueType::Vec3;
    case VAR_VEC4: return ValueType::Vec4; // Quaternion도 네 성분으로 전달한다.
    case VAR_STRING: return ValueType::String;
    case VAR_ARRAY:  return ValueType::Array;
    case VAR_MAP:    return ValueType::Map;
    case VAR_LIST:   return ValueType::List;
    case VAR_SET:    return ValueType::Set;
    case VAR_CLOSURE: return ValueType::Function;
    default:         return ValueType::None;
    }
}
} // namespace

static bool MethodTrampoline(INeoVMWorker* N, void* pUserData, const VMString* pStr, short args);

// 공개 pimpl 타입의 m_impl 을 셋/겟하는 내부 전용 접근자(헤더에서 friend 로 허용).
struct NeoScriptInternal
{
    static CallContext ctx (void* i)        { CallContext c;  c.m_impl = i; return c; }
    static CallContextImpl* ctxImpl(const CallContext& c) { return static_cast<CallContextImpl*>(c.m_impl); }
    static Invocation  inv(void* i, uint64_t seq) { Invocation v; v.m_impl = i; v.m_seq = seq; ++static_cast<InstanceRec*>(i)->invocationCount; return v; }
    static void*       invImpl(const Invocation& v) { return v.m_impl; }
    static uint64_t    invSequence(const Invocation& v) { return v.m_seq; }
    static FunctionHandle fun(uint32_t index, uint32_t programId, uint32_t programGeneration, uint64_t runtimeId)
    {
        return FunctionHandle(index, programId, programGeneration, runtimeId);
    }
    static uint32_t funIndex(const FunctionHandle& f) { return f.index; }
    static bool functionMatchesProgram(const FunctionHandle& f, ProgramHandle p, uint64_t runtimeId)
    {
        return f.runtimeId == runtimeId && f.programId == p.id && f.programGeneration == p.generation;
    }
};

class DebuggerImpl;                       // IDebugger shim (RuntimeImpl 뒤에서 정의)
static void DestroyDebugger(DebuggerImpl*); // 완전 타입 소멸(dtor 뒤 정의)

//==============================================================================
// RuntimeImpl
//==============================================================================
class RuntimeImpl final : public IRuntime
{
    friend class DebuggerImpl;
    friend bool NeoCoreBackend::PrepareJit(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program, std::string& error);
    friend NeoCore::JitStats NeoCoreBackend::ReadJitStats(NeoScript::IRuntime&, NeoScript::ProgramHandle);
    friend struct NeoCoreBackend::ValueAccess;
    friend bool NeoCoreBackend::BindDebugSources(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program,
        const NeoCore::StaticCompileResult& checked, const NeoCore::ModuleBundle& bundle);
    friend bool NeoCoreBackend::ValidateImageContracts(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program, NeoCore::StaticCompileResult& checked,
        std::string& error);
public:
    explicit RuntimeImpl(const RuntimeDesc& desc);
    ~RuntimeImpl() override;

    //--- 초기 설정 ---
    bool RegisterObject(const NativeObjectDesc& desc) override;
    void FreezeBindings() override;

    //--- Program ---
    CompileResult Compile(const CompileDesc& desc) override;
    Error CompileToBytecode(const CompileDesc& desc, std::vector<uint8_t>& out) override;
    ProgramHandle LoadProgram(Span<const uint8_t> bytecode, Error* error) override;
    void DestroyProgram(ProgramHandle program) override;

    //--- Instance ---
    InstanceHandle CreateInstance(ProgramHandle program, const InstanceDesc& desc, std::string* loadError) override;
    void DestroyInstance(InstanceHandle instance) override;
    bool CanDestroyInstance(InstanceHandle instance) const override;
    bool CanDestroy() const override;
    bool ResetInstance(InstanceHandle instance, std::string* loadError) override;
    RunStatus RunTopLevel(InstanceHandle instance, int32_t timeoutMs, uint32_t instructionBudget) override;

    //--- 호출 ---
    FunctionHandle FindFunction(ProgramHandle program, StringView name) const override;
    Invocation Call(InstanceHandle instance, FunctionHandle function) override;
    Invocation Call(InstanceHandle instance, StringView functionName) override;

    //--- 재개/전역/async ---
    RunStatus Resume(InstanceHandle instance, const ResumeDesc& desc) override;
    bool Cancel(InstanceHandle instance) override;

    //--- 리플렉션/디버거 ---
    bool IsJitEnabled() const override { return m_vm->jitEnabled; }
    bool HasJitFailure() const override { return m_vm->jitFailed.load(std::memory_order_relaxed); }
    IDebugger* GetDebugger() override;
    void SetDeferredDestruction(bool enabled) { if (m_vm) m_vm->SetDeferredDestruction(enabled); }
    NeoCore::FrameCollectionStats CollectForFrame(std::uint32_t availableMicros)
    { return m_vm ? m_vm->CollectForFrame(availableMicros) : NeoCore::FrameCollectionStats(); }
    // 작업 워커의 안전 지점은 실행 복귀가 아니라 결과 게시 뒤다. 그쪽은
    // InstanceJobs::CollectWorker가 작업 사이의 적체와 유휴 전환을 처리한다.
    void UseJobCollection() { m_jobCollection = true; }
    void CollectAtSafePoint() noexcept { if (m_vm && !m_jobCollection) m_vm->CollectAtSafePoint(); }
    NeoCore::CollectionStats CollectionStats() const
    { return m_vm ? m_vm->GetCollectionStats() : NeoCore::CollectionStats(); }
    NeoCore::ObjectStats ObjectStats() const
    { return m_vm ? m_vm->GetObjectStats() : NeoCore::ObjectStats(); }
    void SetEmptyPageHoldSeconds(float sec) override;
    void SetTrimPagesPerCall(int pages) override;

    // 내부: 글로벌 인터페이스 훅에서 등록 객체를 워커 맵에 바인딩
    bool LoadInstanceWorker(InstanceRec* inst, CNeoVMProgram* program, std::string* loadError);
    void BindRegisteredObjects(INeoVMWorker* worker, InstanceRec* inst);
    // Invocation 이 쓰는 내부 훅
    uint64_t identity() const { return m_identity; }
    InstanceRec* resolveInstance(InstanceHandle h) const { return m_instances.get(h.id, h.generation); }
    InstanceRec* instanceForWorker(INeoVMWorker* worker) const {
        const auto it = m_workerHandle.find(worker);
        return it == m_workerHandle.end() ? nullptr : resolveInstance(it->second);
    }
    void FlushPendingCall(InstanceRec* inst);
    // 실행 중의 오류는 워커가 소유하며 호출이 끝나면 인스턴스의 반환용 스냅샷에 복사한다.
    void BeginCallError(InstanceRec* inst);
    void CaptureCallError(InstanceRec* inst, RunStatus status);
    // 네이티브 실패 원인과 코드는 호출한 인스턴스에만 기록한다.
    void NativeFail(InstanceHandle h, int32_t code, StringView message);

private:
    int64_t TrimMemory(bool force) override;
    int CollectCycles(bool force) override;
    ProgramRec*  resolveProgram(ProgramHandle h) const { return m_programs.get(h.id, h.generation); }
    void SetupCompilerParam(const CompileDesc& desc, NeoCompilerParam& param, std::string& err);

    const uint64_t m_identity;
    CNeoVM* m_vm = nullptr;
    NeoExecContextPool* m_pool = nullptr;
    bool m_frozen = false;
    bool m_jobCollection = false;
    DebuggerImpl* m_debugger = nullptr;                              // 지연 생성
    std::unordered_map<INeoVMWorker*, InstanceHandle> m_workerHandle; // worker→instance (디버거 역참조)

    std::unordered_set<std::string> m_registrationNames; // 등록이 끝나면 중복 검사 표를 반납한다.
    std::deque<RegisteredObject> m_objects;              // FreezeBindings 전 등록
    mutable HandleTable<ProgramRec> m_programs;
    mutable HandleTable<InstanceRec> m_instances;
};

//------------------------------------------------------------------------------
// 수명주기
//------------------------------------------------------------------------------
RuntimeImpl::RuntimeImpl(const RuntimeDesc& desc) : m_identity(++g_runtimeIdentity)
{
    std::call_once(g_vmInitOnce, [] { NeoVMSystem::Initialize(); });
    m_vm = NeoVMSystem::CreateVM(desc.httpTransport, desc.maxRegexPatternBytes, desc.enableJit);
    m_pool = NeoExecContextPool_Create();
}

RuntimeImpl::~RuntimeImpl()
{
    DestroyDebugger(m_debugger);
    // 호스트가 DestroyInstance/DestroyProgram 을 다 부르지 않고 Runtime 을 파괴해도 소유물 전부 반납(누수 방지).
    // 순서 중요(refcount·워커 의존): 인스턴스(워커 반납) → VM 파괴 → 프로그램(refcount 최종 반납).
    m_instances.forEachLive([this](InstanceRec* inst) {
        FlushPendingCall(inst);                       // 지연된 borrowed 컨텍스트 반납(pool 아직 살아있음)
        if (inst->worker)
        {
            ClearCallClosure(inst);
            if (!inst->callArgs.empty()) inst->worker->ReleaseArgs(inst->callArgs);
            m_workerHandle.erase(inst->worker);
            if (m_vm) m_vm->ReleaseWorker(inst->worker);
        }
        delete inst;
    });
    if (m_vm) NeoVMSystem::ReleaseVM(m_vm);
    m_programs.forEachLive([](ProgramRec* rec) {      // 인스턴스가 refcount 반납한 뒤라 여기서 실제 free
        if (rec->program) NeoVMSystem::ProgramRelease(rec->program);
        delete rec;
    });
    if (m_pool) NeoExecContextPool_Destroy(m_pool);
    // 다른 런타임이 계속 컴파일할 수 있으므로 공유 표의 사용을 여기서 중단하지 않는다.
}

//------------------------------------------------------------------------------
// 등록
//------------------------------------------------------------------------------
bool RuntimeImpl::RegisterObject(const NativeObjectDesc& desc)
{
    if (m_frozen || !desc.method || desc.name.empty() || desc.name.data() == nullptr) return false;
    RegisteredObject o;
    o.name = desc.name.str();
    if (!m_registrationNames.insert(o.name).second) return false;
    o.method = desc.method;
    o.defaultUserData = desc.userData;
    m_objects.push_back(std::move(o));
    return true;
}

void RuntimeImpl::FreezeBindings()
{
    m_frozen = true;
    std::unordered_set<std::string>().swap(m_registrationNames);
}

static void SetDebugLines(const CompileDesc& desc, NeoCompilerParam& param, std::vector<debug_info>& storage)
{
    if (!desc.includeDebugInfo || desc.debugSourceLines.empty()) return;
    storage.reserve(desc.debugSourceLines.size());
    for (const DebugSourceLine& line : desc.debugSourceLines) storage.push_back(debug_info(line.file, line.line));
    param.debugLines = storage.data();
    param.debugLineCount = static_cast<int>(std::min<std::size_t>(storage.size(), INT_MAX));
}

void RuntimeImpl::SetupCompilerParam(const CompileDesc& desc, NeoCompilerParam& param, std::string& err)
{
    param.err = &err;
    param.sourceName = desc.sourceName.str();
    param.debug = desc.includeDebugInfo;
    param.putASM = desc.emitAsm;   // ASM 덤프(진단): 내부 컴파일러가 OutAsm 으로 stdout 출력
    param.coreIntrinsicPrefix = desc.coreIntrinsicPrefix.str();
    param.coreTypedIR = desc.coreTypedIR;

}

CompileResult RuntimeImpl::Compile(const CompileDesc& desc)
{
    CompileResult r;
    if (desc.source.size() > INT_MAX - 1)
    {
        r.error.code = 1; r.error.message = "source bytes limit exceeded (maximum 2147483646)";
        r.error.sourceName = desc.sourceName.str(); return r;
    }
    // 백킹 스토리지(param 이 가리킴 — CompileToProgram 반환까지 생존).
    std::string err;
    NeoCompilerParam param(desc.source.data(), static_cast<int>(desc.source.size()));
    SetupCompilerParam(desc, param, err);
    NeoCompileDiagnostic diagnostic;
    param.diagnostic = &diagnostic;
    std::vector<debug_info> debugLines;
    SetDebugLines(desc, param, debugLines);

    CNeoVMProgram* prog = NeoVMSystem::CompileToProgram(param);
    if (prog == nullptr)
    {
        r.error.code = 1;
        r.error.message = err;
        r.error.sourceName = diagnostic.sourceName.empty() ? desc.sourceName.str() : diagnostic.sourceName;
        r.error.line = diagnostic.line;
        r.error.column = diagnostic.column;
        return r;
    }
    ProgramRec* rec = new ProgramRec();
    rec->program = prog; // refCount==1, 소유
    rec->sourceNames = std::make_shared<const std::vector<std::string>>(1, param.sourceName);
    uint32_t id = m_programs.add(rec);
    r.program = ProgramHandle{ id, m_programs.generationOf(id) };
    return r;
}

Error RuntimeImpl::CompileToBytecode(const CompileDesc& desc, std::vector<uint8_t>& out)
{
    out.clear();
    if (desc.source.size() > INT_MAX - 1)
    {
        Error e; e.code = 1; e.message = "source bytes limit exceeded (maximum 2147483646)";
        e.sourceName = desc.sourceName.str(); return e;
    }
    // 소스 → 바이트코드(빌드 산출물). Program 은 만들지 않는다. 저장/전송 후 LoadProgram 으로 로드.
    std::string err;
    NeoCompilerParam param(desc.source.data(), static_cast<int>(desc.source.size()));
    SetupCompilerParam(desc, param, err);
    NeoCompileDiagnostic diagnostic;
    param.diagnostic = &diagnostic;
    std::vector<debug_info> debugLines;
    SetDebugLines(desc, param, debugLines);

    CNArchive arw;   // 자체 버퍼(성장). NeoVMSystem::Compile 이 여기 바이트코드를 쓴다.
    if (!NeoVMSystem::Compile(arw, param))
    {
        Error e; e.code = 1; e.message = err;
        e.sourceName = diagnostic.sourceName.empty() ? desc.sourceName.str() : diagnostic.sourceName;
        e.line = diagnostic.line;
        e.column = diagnostic.column;
        return e;
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(arw.GetData());
    out.assign(bytes, bytes + arw.GetBufferOffset());
    return Error{};   // ok
}


ProgramHandle RuntimeImpl::LoadProgram(Span<const uint8_t> bytecode, Error* error)
{
    std::string err;
    CNeoVMProgram* prog = NeoVMSystem::CreateProgram(bytecode.data(), bytecode.size(), &err);
    if (prog == nullptr)
    {
        if (error) { error->code = 1; error->message = err; }
        return {};
    }
    ProgramRec* rec = new ProgramRec();
    rec->program = prog;
    uint32_t id = m_programs.add(rec);
    return ProgramHandle{ id, m_programs.generationOf(id) };
}


void RuntimeImpl::DestroyProgram(ProgramHandle h)
{
    ProgramRec* rec = resolveProgram(h);
    if (!rec) return;
    NeoVMSystem::ProgramRelease(rec->program); // 인스턴스가 AddRef 했으면 실제 free 는 지연
    delete rec;
    m_programs.remove(h.id, h.generation);
}


//------------------------------------------------------------------------------
// Instance
//------------------------------------------------------------------------------
// 글로벌 인터페이스 훅: LoadVM 이 새 워커에 대해 호출. param 에 (Runtime,Instance) 전달.
static void ShimGlobalInterface(INeoVMWorker* worker, void* param);

InstanceHandle RuntimeImpl::CreateInstance(ProgramHandle programHandle, const InstanceDesc& desc, std::string* loadError)
{
    if (loadError) loadError->clear();
    ProgramRec* prog = resolveProgram(programHandle);
    if (!prog) return {};

    if (IsJitEnabled() && prog->program->IsDebugInfo())
    {
        if (loadError) *loadError = "JIT does not support debugging";
        return {};
    }
    std::unique_ptr<InstanceRec> pending(new InstanceRec());
    InstanceRec* inst = pending.get();
    inst->runtime = this;
    inst->program = programHandle;
    inst->sourceNames = prog->sourceNames;
    inst->instanceUserData = desc.userData;
    inst->runTopLevel = desc.runTopLevel;
    inst->lifecycleBusy = true;

    // 전역 코드 실행 중에도 콜백에서 인스턴스를 찾을 수 있어야 한다.
    uint32_t id = m_instances.add(inst);
    InstanceHandle h{ id, m_instances.generationOf(id) };
    inst->handle = h;
    if (!LoadInstanceWorker(pending.release(), prog->program, loadError)) return {};
    return h;
}

// 생성과 리셋은 같은 훅을 거친다. 실패한 워커는 LoadVM이 정리하고 이쪽에서는 핸들을 무효화한다.
bool RuntimeImpl::LoadInstanceWorker(InstanceRec* inst, CNeoVMProgram* program, std::string* loadError)
{
    std::unique_ptr<InstanceRec> pending(inst);
    NeoLoadVMParam vparam;
    vparam.execPool = m_pool;
    vparam.NeoGlobalInterface = &ShimGlobalInterface;
    vparam.param = inst;
    try
    {
        if (m_vm->LoadVM(&vparam, program, inst->runTopLevel, loadError))
        {
            // ShimGlobalInterface가 워커와 역조회 핸들을 모두 등록했다.
            inst->lifecycleBusy = false;
            pending.release();
            return true;
        }
    }
    catch (...)
    {
        if (inst->worker) m_workerHandle.erase(inst->worker);
        m_instances.remove(inst->handle.id, inst->handle.generation);
        throw;
    }
    // 변수 준비가 실패하면 이미 등록된 워커를 LoadVM이 반환했으므로 역조회도 지운다.
    if (inst->worker) m_workerHandle.erase(inst->worker);
    m_instances.remove(inst->handle.id, inst->handle.generation);
    return false;
}

void RuntimeImpl::BindRegisteredObjects(INeoVMWorker* worker, InstanceRec* inst)
{
    inst->worker = worker;
    m_workerHandle[worker] = inst->handle;

    ProgramRec* program = resolveProgram(inst->program);
    if (program && !program->nativeObjectsReady)
    {
        std::vector<std::size_t> objects;
        for (std::size_t i = 0; i < m_objects.size(); ++i)
            if (worker->GetVar(m_objects[i].name)) objects.push_back(i);
        program->nativeObjects.swap(objects);
        program->nativeObjectsReady = true;
    }
    const std::size_t count = program ? program->nativeObjects.size() : m_objects.size();
    for (std::size_t i = 0; i < count; ++i)
    {
        const RegisteredObject& o = m_objects[program ? program->nativeObjects[i] : i];
        ValueRef pVar = worker->GetVar(o.name);
        if (!pVar) continue;
        if (!worker->ResetVarType(pVar, VAR_FP_NATIVE)) continue;

        void* userData = o.defaultUserData;

        auto binding = std::make_shared<ObjectBinding>();
        binding->runtime = this;
        binding->generation = inst->bindingGeneration;
        binding->obj = &o;
        binding->userData = userData;
        binding->handle = inst->handle;
        NeoVMSystem::BindNativeObject(pVar, binding.get(), &MethodTrampoline, &o, userData, binding);
    }
}

static void ShimGlobalInterface(INeoVMWorker* worker, void* param)
{
    InstanceRec* inst = static_cast<InstanceRec*>(param);
    if (inst && inst->runtime) inst->runtime->BindRegisteredObjects(worker, inst);
}

bool RuntimeImpl::CanDestroyInstance(InstanceHandle h) const
{
    const InstanceRec* inst = resolveInstance(h);
    return !inst || (!inst->lifecycleBusy && inst->nativeCallbackDepth == 0 && inst->invocationCount == 0 &&
        (!inst->worker || !inst->worker->IsInterpreterRunning()));
}
bool RuntimeImpl::CanDestroy() const
{
    bool allowed = true;
    m_instances.forEachLive([&](InstanceRec* inst) {
        if (!CanDestroyInstance(inst->handle)) allowed = false;
    });
    return allowed;
}
void RuntimeImpl::DestroyInstance(InstanceHandle h)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst || !CanDestroyInstance(h)) return;
    FlushPendingCall(inst); // 지연된 borrowed 컨텍스트 반납
    ClearCallClosure(inst);
    if (!inst->callArgs.empty()) inst->worker->ReleaseArgs(inst->callArgs);
    m_workerHandle.erase(inst->worker);
    m_vm->ReleaseWorker(inst->worker);
    delete inst;
    m_instances.remove(h.id, h.generation);
}

bool RuntimeImpl::ResetInstance(InstanceHandle h, std::string* loadError)
{
    if (loadError) loadError->clear();
    InstanceRec* inst = resolveInstance(h);
    if (!inst) return false;
    // 살아있는 Invocation 이 이 인스턴스의 워커/스크래치를 붙들고 있으면 재생성이 UB → 거부.
    if (!CanDestroyInstance(h)) return false;
    ProgramRec* prog = resolveProgram(inst->program);
    if (!prog || !prog->program) return false;

    inst->lifecycleBusy = true;
    ++inst->bindingGeneration;
    // 1) 옛 워커에 매달린 것 전부 정리. callArgs 는 옛 워커 소유 BoundaryValue 라 반드시 먼저 해제.
    FlushPendingCall(inst);
    if (inst->worker)
    {
        ClearCallClosure(inst);
        if (!inst->callArgs.empty()) inst->worker->ReleaseArgs(inst->callArgs);
        m_workerHandle.erase(inst->worker);
        m_vm->ReleaseWorker(inst->worker);
        inst->worker = nullptr;
    }
    inst->callArgs.clear();
    inst->spareCallArgs.clear();
    inst->callFID = -1;
    inst->callTimeoutMs = -1;
    inst->callBudget = 0;
    inst->callStatus = RunStatus::Failed;
    inst->armedSeq = 0;
    inst->pendingSeq = 0;
	inst->suspendedHostCall = false;
    inst->suspendedResultOwnerAlive = false;
    inst->suspendedSeq = 0;
    inst->callError = Error();
    inst->failCode = 0;

    return LoadInstanceWorker(inst, prog->program, loadError);
}

RunStatus RuntimeImpl::RunTopLevel(InstanceHandle h, int32_t timeoutMs, uint32_t instructionBudget)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst || inst->lifecycleBusy || inst->armedSeq || inst->worker->IsInterpreterRunning()) return RunStatus::Failed;
    FlushPendingCall(inst);
    if (inst->worker->GetExecutionState() != NeoExecutionState::Idle) return RunStatus::Failed;
    // LoadVM에서 변수 초기화(FUNT_INIT)는 이미 끝났다. 이 제한은 0번 함수 및 그 안의 스크립트 호출에만 적용한다.
    inst->worker->SetTimeout(timeoutMs, NEO_DEFAULT_CHECKOP);
    inst->SetExecutionBudget(instructionBudget);
    BeginCallError(inst);
    std::vector<BoundaryValue> args;
    const RunStatus status = mapExecStatus(inst->worker->ExecuteTop(0, args));
    if (status == RunStatus::Failed)
        CaptureCallError(inst, status);
    return status;
}



//------------------------------------------------------------------------------
// 호출
//------------------------------------------------------------------------------
FunctionHandle RuntimeImpl::FindFunction(ProgramHandle h, StringView name) const
{
    // 함수 인덱스는 프로그램 불변 → 프로그램 함수테이블에서 직접 조회(인스턴스 불요).
    // 프로그램 로드 직후 1회 캐시해 프레임 호출은 정수 핸들만 쓰게 하는 핫패스용.
    ProgramRec* rec = resolveProgram(h);
    if (!rec || !rec->program) return {};
    int idx = rec->program->FindFunction(std::string(name.data(), name.size()));
    if (idx < 0) return {};
    return NeoScriptInternal::fun(static_cast<uint32_t>(idx), h.id, h.generation, m_identity);
}

void RuntimeImpl::FlushPendingCall(InstanceRec* inst)
{
    if (!inst->hostCallPending) return;
    inst->worker->Var_Release(&inst->nestedReturn);
    inst->hostCallPending = false;
    inst->pendingSeq = 0;                            // pending 사라짐 → 소유자 없음
    inst->worker->EndHostCall(inst->pendingBegin);
}

Invocation RuntimeImpl::Call(InstanceHandle h, FunctionHandle fn)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst || !fn || (inst->lifecycleBusy && !inst->worker->IsInterpreterRunning())) return Invocation();
    // 모든 함수 핸들은 Runtime이 Program 소유권과 함께 발급한다. 다른 Program의
    // 인스턴스에 넘기면 호출 전 거부한다.
    if (!NeoScriptInternal::functionMatchesProgram(fn, inst->program, m_identity))
        return Invocation();
    // 겹침 방지: 이전 Invocation 이 arm 된 채(invoke/파괴 전)면 두 번째 Call 을 안전 거부(상태 파괴 회피).
    if (inst->armedSeq != 0 || inst->worker->IsSuspended()) return Invocation();
    FlushPendingCall(inst);
    ClearCallClosure(inst);
    inst->callFID = static_cast<int>(NeoScriptInternal::funIndex(fn));
    inst->callArgs.clear();
    inst->callTimeoutMs = -1;
    inst->callBudget = 0;
    inst->callStatus = RunStatus::Failed;
    uint64_t seq = ++inst->callSeq;   // 이 Invocation 의 유일 소유권 토큰(0 은 "없음" 이라 pre-increment)
    inst->armedSeq = seq;
    return NeoScriptInternal::inv(inst, seq);
}
Invocation RuntimeImpl::Call(InstanceHandle h, StringView functionName)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst) return Invocation();
    int iFID = inst->worker->FindFunction(functionName.str());
    if (iFID < 0) return Invocation();
    return Call(h, NeoScriptInternal::fun(static_cast<uint32_t>(iFID), inst->program.id, inst->program.generation, m_identity));
}

static RunStatus ResumeInstanceExecution(InstanceRec* inst)
{
    const bool suspendedCall = inst->suspendedHostCall;
    const uint64_t ownerSeq = inst->suspendedSeq;
    const bool retainResult = suspendedCall && inst->suspendedResultOwnerAlive;
    const RunStatus status = mapExecStatus(inst->worker->ResumeTop(retainResult));
    if (suspendedCall)
    {
        // 재개 중의 중첩 호출이 공유 상태를 쓰더라도 원래 호출의 소유권을 되살린다.
        inst->resultSeq = ownerSeq;
        inst->callStatus = status;
        inst->runtime->FlushPendingCall(inst);
        if (status != RunStatus::Suspended)
        {
            if (status == RunStatus::Completed && retainResult)
            {
                if (inst->suspendedResultOwnerAlive)
                {
                    inst->hostCallPending = true;
                    inst->pendingBegin = NeoHostCallBegin::Acquired;
                    inst->pendingSeq = ownerSeq;
                }
                else
                    inst->worker->EndHostCall(NeoHostCallBegin::Acquired);
            }
            else if (status == RunStatus::Failed)
                inst->runtime->CaptureCallError(inst, status);
            inst->suspendedHostCall = false;
            inst->suspendedResultOwnerAlive = false;
            inst->suspendedSeq = 0;
        }
    }
    // Invocation 없이 시작한 전역 코드도 재개 실패의 위치와 메시지를 보존한다.
    else if (status == RunStatus::Failed)
        inst->runtime->CaptureCallError(inst, status);
    return status;
}
RunStatus RuntimeImpl::Resume(InstanceHandle h, const ResumeDesc& desc)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst || inst->lifecycleBusy || inst->armedSeq || inst->worker->IsInterpreterRunning()) return RunStatus::Failed;
    if (inst->hostCallPending) return RunStatus::Failed;
    inst->SetExecutionBudget(desc.instructionBudget);
    return ResumeInstanceExecution(inst);
}
bool RuntimeImpl::Cancel(InstanceHandle h)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst || !inst->worker || inst->lifecycleBusy || inst->worker->IsInterpreterRunning()) return false;
    // 실행 컨텍스트를 버리기 전에 대여한 반환 슬롯을 반납한다.
    FlushPendingCall(inst);
    if (!inst->callArgs.empty()) { inst->worker->ReleaseArgs(inst->callArgs); inst->callArgs.clear(); }
    // 인터프리터 실행 중(네이티브 콜백 안)이면 지금 밟고 있는 스택이라 VM 이 거부한다.
    if (!inst->worker->CancelExecution()) return false;
	inst->suspendedHostCall = false;
    inst->suspendedResultOwnerAlive = false;
    inst->suspendedSeq = 0;
    inst->callStatus = RunStatus::Cancelled;
    return true;
}



//------------------------------------------------------------------------------
// 호출 에러 스냅샷 / 네이티브 실패 보고
//------------------------------------------------------------------------------
void RuntimeImpl::BeginCallError(InstanceRec* inst)
{
    inst->callError = Error();
    inst->failCode = 0;
}

void RuntimeImpl::CaptureCallError(InstanceRec* inst, RunStatus status)
{
    if (status == RunStatus::Completed) return;
    // 오류 저장소 자체를 할당할 수 없는 경우에도 그 워커의 메모리 부족을 보고한다.
    if (inst->worker && inst->worker->IsOutOfMemoryPoisoned())
    {
        inst->callError.code = 1;
        try
        {
            // 짧은 리터럴은 일반적인 STL SSO 경로지만, OOM 중에도 절대 예외가 VM
            // 밖으로 새지 않도록 방어한다.
            inst->callError.message = "out of memory";
        }
        catch (const std::bad_alloc&)
        {
            inst->callError.message.clear();
        }
        return;
    }
    const auto* worker = static_cast<const CNeoVMWorker*>(inst->worker);
    const auto* error = worker ? worker->LastError() : nullptr;
    if (error) inst->callError.message = error->Message();
    if (inst->callError.message.empty()) inst->callError.message = "script call failed";
    inst->callError.code = (inst->failCode != 0) ? inst->failCode : 1;   // 1 = 일반 런타임 에러
    if (status == RunStatus::Failed && error)
    {
        const NeoDebugLocation location = worker->GetLastErrorLocation();
        if (location.line > 0) inst->callError.line = static_cast<uint32_t>(location.line);
        const std::vector<std::string>* names = inst->sourceNames.get();
        if (names && location.file >= 0 && static_cast<std::size_t>(location.file) < names->size())
            inst->callError.sourceName = (*names)[location.file];
        inst->callError.stackTrace.clear();
        inst->callError.stackTruncated = error->stackTruncated;
        for (const auto& raw : error->frames) {
            NeoCore::RuntimeStackFrame frame;
            frame.functionName = raw.functionName;
            frame.functionId = raw.functionId;
            frame.instruction = raw.opIndex;
            frame.line = raw.line > 0 ? raw.line : 0;
            if (names && raw.file >= 0 && static_cast<std::size_t>(raw.file) < names->size())
                frame.sourceName = (*names)[raw.file];
            inst->callError.stackTrace.push_back(std::move(frame));
        }
    }
}

void RuntimeImpl::NativeFail(InstanceHandle h, int32_t code, StringView message)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst || !inst->worker) return;
    if (message.empty()) message = "native call failed";
    // 호출 창이 살아 있을 때 최초 원인을 기록한다. 실패 반환 뒤 오류 명령이 상세 메시지를 만든다.
    static_cast<CNeoVMWorker*>(inst->worker)->RecordError(message.data(), message.size());
    if (inst->failCode == 0) inst->failCode = code;
}

//==============================================================================
// 팩토리
//==============================================================================
bool IsJitAvailable()
{
#ifdef NEOCORE_ENABLE_C1
    return NeoCore::Jit::CodeCache::CanPublish();
#else
    return false;
#endif
}

IRuntime* CreateRuntime(const RuntimeDesc& desc)
{
    if (desc.enableJit && !IsJitAvailable()) return nullptr;
    return new RuntimeImpl(desc);
}
void      DestroyRuntime(IRuntime* runtime) { if (runtime && runtime->CanDestroy()) delete runtime; }

// 전역 로그 싱크 — 내부 NeoVMSystem::m_pFunPrint/m_pFunError(IO_Print=void(*)(const char*)) 를 직접 설정.
void SetLogHandler(void (*print)(const char*), void (*error)(const char*))
{
    NeoVMSystem::m_pFunPrint = print;
    NeoVMSystem::m_pFunError = error;
}

//==============================================================================
// 호스트 호출의 인자 창과 반환 슬롯
//==============================================================================
static CallContextImpl* Ctx(void* p) { return static_cast<CallContextImpl*>(p); }
static ValueRef CtxArgVar(CallContextImpl* c, std::size_t i)
{
    if (i >= static_cast<std::size_t>(c->argCount)) return nullptr;
    return c->worker->GetStackVar(static_cast<int>(i) + 1); // 인자 1-based
}
static ValueRef CtxRetVar(CallContextImpl* c)
{
    if (c->outputArgument >= 0) return c->worker->GetStackVar(c->outputArgument + 1);
    return c->worker->GetReturnVar();
}
// 성분 수를 먼저 검사한다. 실패 시 출력과 미사용 레인은 건드리지 않는다.
static bool ReadVecN(ValueRef v, float* out, int dimension)
{
    if (!out || dimension < 2 || dimension > 4 || !v || v.VectorComponentCount() < dimension) return false;
    // 작은 출력 버퍼에는 요청한 성분만 쓴다. 원본과 출력이 겹쳐도 먼저 값을 확보한다.
    float components[4];
    v.CopyVectorComponents(components);
    std::memmove(out, components, dimension * sizeof(float));
    return true;
}
static bool WriteVecN(INeoVMWorker* worker, ValueRef value, const float* data, int dimension)
{
    if (!worker || !value || !data || dimension < 2 || dimension > 4) return false;
    // 인자를 먼저 읽으므로 쓰기 대상의 이전 저장소가 해제되어도 입력이 유효하다.
    switch (dimension) {
    case 2: worker->Var_SetVec2(value, data[0], data[1]); break;
    case 3: worker->Var_SetVec3(value, data[0], data[1], data[2]); break;
    case 4: worker->Var_SetVec4(value, data[0], data[1], data[2], data[3]); break;
    }
    return true;
}
void* CallContext::userData() const { return Ctx(m_impl)->bindingUserData; }
void* CallContext::instanceUserData() const { return Ctx(m_impl)->instanceUserData; }
std::size_t CallContext::argCount() const { return static_cast<std::size_t>(Ctx(m_impl)->argCount); }
ValueType CallContext::argType(std::size_t i) const { CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i); return v?VarTypeToValueType(v):ValueType::None; }
StringView CallContext::argString(std::size_t i) const
{
    CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i);
    // 문자열은 NUL을 포함해 원래 길이를 보존한다. 다른 타입의 기존 변환은 유지한다.
    if (v && v.GetType() == VAR_STRING) return StringView(v->_str->_str);
    if (!v) return StringView();
    const char* s=c->worker->PopString(v); return StringView(s?s:"");
}
void CallContext::selectOutput(int argument)
{
    CallContextImpl* c=Ctx(m_impl);
    c->outputArgument = argument >= 0 && argument < c->argCount ? argument : -1;
}
void CallContext::retInt(int64_t v) { CallContextImpl* c=Ctx(m_impl); c->worker->Var_SetInt(CtxRetVar(c), v); }
void CallContext::retFloat(double v) { CallContextImpl* c=Ctx(m_impl); c->worker->Var_SetFloat(CtxRetVar(c), v); }
void CallContext::retBool(bool v) { CallContextImpl* c=Ctx(m_impl); c->worker->Var_SetBool(CtxRetVar(c), v); }
void CallContext::retString(StringView v) { CallContextImpl* c=Ctx(m_impl); SetVarString(c->worker, CtxRetVar(c), v); }
bool CallContext::retVec(const float* data, int dimension)
{
    if (!m_impl || !data || dimension < 2 || dimension > 4) return false;
    CallContextImpl* c=Ctx(m_impl); return WriteVecN(c->worker, CtxRetVar(c), data, dimension);
}
void CallContext::retVec2(float x, float y) { CallContextImpl* c=Ctx(m_impl); c->worker->Var_SetVec2(CtxRetVar(c), x, y); }
void CallContext::retVec3(float x, float y, float z) { CallContextImpl* c=Ctx(m_impl); c->worker->Var_SetVec3(CtxRetVar(c), x, y, z); }
void CallContext::retVec4(float x, float y, float z, float w) { CallContextImpl* c=Ctx(m_impl); c->worker->Var_SetVec4(CtxRetVar(c), x, y, z, w); }
// 호스트도 생성 시점에 원소 선언을 제공한다. 저장할 때마다 태그를 붙이지 않는다.
void CallContext::retNull() { CallContextImpl* c=Ctx(m_impl); c->worker->ResetVarType(CtxRetVar(c), VAR_NONE); }
void CallContext::fail(int32_t code, StringView message)
{
    CallContextImpl* c = Ctx(m_impl);
    if (c->runtime)
    {
        RuntimeImpl* runtime = static_cast<RuntimeImpl*>(c->runtime);
        InstanceRec* caller = runtime->instanceForWorker(c->worker);
        runtime->NativeFail(caller ? caller->handle : c->instance, code, message);
    }
}

//==============================================================================
// Invocation (호스트→스크립트 호출 핸들) — 인자 VM 슬롯 직접, 반환 in-place zero-copy
//==============================================================================
static InstanceRec* Inv(void* p) { return static_cast<InstanceRec*>(p); }
// 소유권 정리: 이 Invocation(seq)이 소유한 것만 되돌린다.
//  - 내가 arm 상태인데 invoke 없이 파괴 → un-arm(다음 Call 허용).
//  - 내가 소유한 pending 컨텍스트만 flush(나중 Invocation 의 pending 은 안 건드림 — 저수준 겹침 버그 방지).
static void InvFinish(void* p, uint64_t seq)
{
    if (!p || seq == 0) return;
    InstanceRec* i = Inv(p);
    if (i->armedSeq == seq)
    {
        i->armedSeq = 0;                                     // 내가 arm 이었으면 해제
        // invoke 없이 파괴된 경우: 쌓아둔 인자는 VM 참조(문자열/맵)를 들고 있으므로 여기서 반납.
        // (vector::clear 는 BoundaryValue 참조를 풀지 않는다 → 누수)
        if (!i->callArgs.empty() && i->worker) { i->worker->ReleaseArgs(i->callArgs); i->callArgs.clear(); }
        ClearCallClosure(i);
    }
    if (i->pendingSeq == seq && i->runtime) i->runtime->FlushPendingCall(i); // 내 pending 만 반납
    if (i->suspendedHostCall && i->suspendedSeq == seq) i->suspendedResultOwnerAlive = false;
    --i->invocationCount;
}

static bool InvArmed(void* p, uint64_t seq)
{
    return p && seq && Inv(p)->armedSeq == seq;
}
static ValueRef InvReturn(void* p, uint64_t seq)
{
    if (!p) return nullptr;
    InstanceRec* i = Inv(p);
    return i->pendingSeq == seq && i->hostCallPending && i->callStatus == RunStatus::Completed
        ? (i->pendingBegin == NeoHostCallBegin::Nested ? &i->nestedReturn : i->worker->GetReturnVar()) : nullptr;
}
Invocation::operator bool() const noexcept { return InvArmed(m_impl, m_seq); }

Invocation& Invocation::operator=(Invocation&& o) noexcept
{
    if (this != &o) { InvFinish(m_impl, m_seq); m_impl = o.m_impl; m_seq = o.m_seq; o.m_impl = nullptr; o.m_seq = 0; }
    return *this;
}
Invocation::~Invocation() { InvFinish(m_impl, m_seq); }

Invocation& Invocation::argInt(int64_t v)    { if (InvArmed(m_impl, m_seq)){ InstanceRec* i=Inv(m_impl); i->callArgs.emplace_back(); i->worker->Var_SetInt(&i->callArgs.back(), v); } return *this; }
Invocation& Invocation::argFloat(double v)    { if (InvArmed(m_impl, m_seq)){ InstanceRec* i=Inv(m_impl); i->callArgs.emplace_back(); i->worker->Var_SetFloat(&i->callArgs.back(), v); } return *this; }
Invocation& Invocation::argBool(bool v)      { if (InvArmed(m_impl, m_seq)){ InstanceRec* i=Inv(m_impl); i->callArgs.emplace_back(); i->worker->Var_SetBool(&i->callArgs.back(), v); } return *this; }
Invocation& Invocation::argString(StringView v) { if (InvArmed(m_impl, m_seq)){ InstanceRec* i=Inv(m_impl); i->callArgs.emplace_back(); SetVarString(i->worker, &i->callArgs.back(), v); } return *this; }
bool Invocation::argVec(const float* data, int dimension)
{
    if (!InvArmed(m_impl,m_seq) || !data || dimension < 2 || dimension > 4) return false;
    auto* i=Inv(m_impl); i->callArgs.emplace_back(); return WriteVecN(i->worker,&i->callArgs.back(),data,dimension);
}
Invocation& Invocation::timeout(int32_t ms)  { if (InvArmed(m_impl, m_seq)) Inv(m_impl)->callTimeoutMs = ms;  return *this; }
Invocation& Invocation::budget(uint32_t ops) { if (InvArmed(m_impl, m_seq)) Inv(m_impl)->callBudget = ops;     return *this; }

RunStatus Invocation::invoke()
{
    if (!InvArmed(m_impl, m_seq)) return RunStatus::Failed;
    InstanceRec* inst = Inv(m_impl);
    INeoVMWorker* w = inst->worker;
    inst->armedSeq = 0;
    inst->runtime->FlushPendingCall(inst);
    inst->runtime->BeginCallError(inst);
    const int fid = inst->callFID;
    const int timeoutMs = inst->callTimeoutMs;
    const uint32_t budget = inst->callBudget;
    // 재진입 호출도 같은 준비 공간을 쓰므로 현재 호출 인자는 별도로 보관한다.
    std::vector<BoundaryValue> args;
    args.swap(inst->callArgs);
    if (!inst->spareCallArgs.empty())
    {
        inst->callArgs.swap(inst->spareCallArgs.back());
        inst->spareCallArgs.pop_back();
    }
    NeoHostCallBegin begin;
    int execStatus = NEOEXEC_ERROR;
    BoundaryValue completedResult;
    {
        // 중첩 호출의 OOM이 바깥 실행까지 전파될 때도 분리한 인자와 클로저를 한 번만 반납한다.
        struct CallScope
        {
            INeoVMWorker* worker;
            std::vector<BoundaryValue>& args;
            BoundaryValue closure;
            bool nested;

            NEOS_FORCEINLINE ~CallScope()
            {
                if (nested) worker->EndNestedScriptCall();
                worker->ReleaseArgs(args);
                if (closure.GetType() == VAR_CLOSURE) worker->Var_Release(&closure);
            }
        } call{w, args, inst->callClosure, false};
        inst->callClosure = BoundaryValue();
        begin = w->BeginHostCall();
        if (begin == NeoHostCallBegin::Acquired)
        {
            w->SetTimeout(timeoutMs, NEO_DEFAULT_CHECKOP);
            inst->SetExecutionBudget(budget);
        }
        else if (begin == NeoHostCallBegin::Nested)
        {
            if (timeoutMs >= 0 || budget > 0)
            {
                // 호스트가 결과를 무시해도 바깥 호출을 이 자리에서 끝낸다. 기록만 남기면 나중에 난 다른 오류를 가린다.
                static_cast<CNeoVMWorker*>(w)->SetError("time-limited execution is not allowed during synchronous native-to-script calls");
            }
            else
            {
                w->BeginNestedScriptCall();
                call.nested = true;
            }
        }
        if (begin == NeoHostCallBegin::Acquired || call.nested)
            execStatus = w->RunHostCall(fid, args, call.closure.GetType() == VAR_CLOSURE ? &call.closure : nullptr, &completedResult);
    }
    args.clear();
    // 콜백이 밖에 남긴 준비 호출은 건드리지 않고, 비어 있는 준비 공간에 큰 버퍼를 돌려준다.
    if (inst->armedSeq == 0 && inst->callArgs.empty() && inst->callArgs.capacity() < args.capacity())
        args.swap(inst->callArgs);
    if (args.capacity() != 0 && inst->spareCallArgs.size() < inst->spareCallArgs.max_size())
    {
        try
        {
            inst->spareCallArgs.emplace_back();
            inst->spareCallArgs.back().swap(args);
        }
        catch (const std::bad_alloc&)
        {
            // 선택적인 캐시 확장 실패는 호출 결과에 영향을 주지 않는다. 빈 버퍼만 해제한다.
        }
    }
    const bool nested = begin == NeoHostCallBegin::Nested;
    inst->resultSeq = m_seq;
    if (execStatus == NEOEXEC_SUSPENDED)
    {
        inst->runtime->FlushPendingCall(inst);
        inst->callStatus = RunStatus::Suspended;
        inst->suspendedHostCall = true;
        inst->suspendedResultOwnerAlive = true;
        inst->suspendedSeq = m_seq;
        return inst->callStatus;
    }
    if (execStatus == NEOEXEC_COMPLETED)
    {
        if (!nested) w->GC();
        inst->callStatus = RunStatus::Completed;
    }
    else if (execStatus == NEOEXEC_CANCELLED)
        inst->callStatus = RunStatus::Cancelled;
    else
    {
        inst->callStatus = RunStatus::Failed;
        inst->runtime->CaptureCallError(inst, inst->callStatus);
        if (begin != NeoHostCallBegin::Acquired && !nested && begin != NeoHostCallBegin::OutOfMemory)
        {
            inst->callError.code = 1;
            inst->callError.message = "instance is not callable (suspended or invalid state)";
        }
    }
    // 외부에 남은 자식 호출의 반환 대여를 닫고 바깥 호출에 반환 소유권을 준다.
    inst->runtime->FlushPendingCall(inst);
    if (nested && execStatus == NEOEXEC_COMPLETED) w->Var_Move(&inst->nestedReturn, &completedResult);
    w->Var_Release(&completedResult);
    if (begin == NeoHostCallBegin::Acquired || nested)
    {
        inst->hostCallPending = true;
        inst->pendingBegin = begin;
        inst->pendingSeq = m_seq;
    }
    return inst->callStatus;
}
const Error& Invocation::error() const
{
    // 종료 중 취소된 작업도 이 경로로 온다. 정상 호출은 인스턴스에 저장된 오류를 바로 돌려준다.
    if (m_impl && Inv(m_impl)->resultSeq == m_seq) return Inv(m_impl)->callError;
    return NeoCoreInternal::ProcessConstant<Error>();
}

ValueType Invocation::retType() const { ValueRef v=InvReturn(m_impl,m_seq); return v?VarTypeToValueType(v):ValueType::None; }
int64_t Invocation::retInt() const { ValueRef v=InvReturn(m_impl,m_seq); return v?Inv(m_impl)->worker->PopInt(v):0; }
double Invocation::retFloat() const { ValueRef v=InvReturn(m_impl,m_seq); return v?static_cast<double>(Inv(m_impl)->worker->PopFloat(v)):0.0f; }
bool Invocation::retBool() const { ValueRef v=InvReturn(m_impl,m_seq); return v && Inv(m_impl)->worker->PopBool(v); }
StringView Invocation::retString() const {
    ValueRef v=InvReturn(m_impl,m_seq);
    if (!v) return StringView();
    if (v.GetType()==VAR_STRING) return StringView(v->_str->_str);
    const char* text=Inv(m_impl)->worker->PopString(v); return StringView(text?text:"");
}
bool Invocation::retVec(float* out, int dimension) const { return ReadVecN(InvReturn(m_impl,m_seq),out,dimension); }
//==============================================================================
// 호스트 메서드 호출
//==============================================================================
struct BindingCallbackScope
{
    InstanceRec* instance;
    explicit BindingCallbackScope(InstanceRec* value) : instance(value) { ++instance->nativeCallbackDepth; }
    ~BindingCallbackScope() { --instance->nativeCallbackDepth; }
};
static InstanceRec* BindingInstance(ObjectBinding* binding)
{
    if (!binding || !binding->runtime) return nullptr;
    InstanceRec* instance = binding->runtime->resolveInstance(binding->handle);
    if (!instance || instance->bindingGeneration != binding->generation)
    {
        binding->runtime->NativeFail(binding->handle, 1, "native object source instance is no longer alive");
        return nullptr;
    }
    return instance;
}
static bool MethodTrampoline(INeoVMWorker* N, void* pUserData, const VMString* pStr, short args)
{
    ObjectBinding* b = static_cast<ObjectBinding*>(pUserData);
    if (!b || !b->obj || !b->obj->method) return false;
    InstanceRec* source = BindingInstance(b); if (!source) return false;
    BindingCallbackScope scope(source);
    CallContextImpl impl;
    impl.worker = N;
    impl.runtime = static_cast<IRuntime*>(b->runtime);
    impl.instance = b->handle;
    impl.bindingUserData = b->userData;
    impl.instanceUserData = source->instanceUserData;
    impl.argCount = args;
    CallContext ctx = NeoScriptInternal::ctx(&impl);
    return b->obj->method(ctx, VmName(pStr));
}
//==============================================================================
// IDebugger shim — 워커의 Debug* 메서드 래핑. 내부 리스너를 워커에 설치해
// OnNeoDebugStopped → 공개 IDebugListener::OnStopped 로 변환.
//==============================================================================
static DebugStopReason ToPublicReason(NeoDebugStopReason r)
{
    switch (r)
    {
    case NEO_DEBUG_STOP_BREAKPOINT: return DebugStopReason::Breakpoint;
    case NEO_DEBUG_STOP_STEP:       return DebugStopReason::Step;
    case NEO_DEBUG_STOP_PAUSE:      return DebugStopReason::Pause;
    case NEO_DEBUG_STOP_EXCEPTION:  return DebugStopReason::Exception;
    default:                        return DebugStopReason::Pause;
    }
}
static DebugLocation ToPublicLoc(const NeoDebugLocation& l)
{
    DebugLocation o; o.opIndex = l.opIndex; o.file = l.file; o.line = l.line; o.callDepth = l.callDepth; return o;
}
static DebugVariable ToPublicVariable(const NeoDebugVariable& source)
{
    DebugVariable out;
    out.name = source.name; out.type = source.type; out.value = source.value; out.scope = source.scope;
    out.symbolId = source.symbolId;
    out.children.reserve(source.children.size());
    for (const auto& child : source.children) out.children.push_back(ToPublicVariable(child));
    return out;
}

class DebuggerImpl final : public IDebugger
{
public:
    explicit DebuggerImpl(RuntimeImpl* rt) : m_rt(rt) { m_adapter.owner = this; }

    void SetListener(IDebugListener* listener) override
    {
        m_user = listener;
        if (!listener)
            for (auto& kv : m_rt->m_workerHandle) kv.first->DebugSetListener(nullptr);
    }
    void SetAttached(InstanceHandle inst, bool attached) override
    {
        // 어댑터만 있어도 VM은 오류에서 정지한다. 연결된 워커만 정지 알림을 받는다.
        if (INeoVMWorker* w = worker(inst)) w->DebugSetListener(attached ? &m_adapter : nullptr);
    }
    void SetBreakpoints(InstanceHandle inst, Span<const DebugBreakpoint> bps) override
    {
        INeoVMWorker* w = worker(inst); if (!w) return;
        std::vector<NeoDebugBreakpoint> v; v.reserve(bps.size());
        for (std::size_t i = 0; i < bps.size(); ++i) { NeoDebugBreakpoint n; n.file = bps[i].file; n.line = bps[i].line; v.push_back(n); }
        w->DebugSetBreakpoints(v);
    }
    void Continue(InstanceHandle i) override { if (INeoVMWorker* w = worker(i)) w->DebugContinue(); }
    void StepInto(InstanceHandle i) override { if (INeoVMWorker* w = worker(i)) w->DebugStepInto(); }
    void StepOver(InstanceHandle i) override { if (INeoVMWorker* w = worker(i)) w->DebugStepOver(); }
    void StepOut(InstanceHandle i) override  { if (INeoVMWorker* w = worker(i)) w->DebugStepOut(); }
    void Pause(InstanceHandle i) override    { if (INeoVMWorker* w = worker(i)) w->DebugPause(); }
    bool IsPaused(InstanceHandle i) override { INeoVMWorker* w = worker(i); return w ? w->DebugIsPaused() : false; }
    RunStatus Run(InstanceHandle i) override
    {
        INeoVMWorker* w = worker(i);
        if (!w || w->IsInterpreterRunning() || w->GetExecutionState() == NeoExecutionState::Idle) return RunStatus::Failed;
        InstanceRec* inst = m_rt->resolveInstance(i);
        if (inst->hostCallPending || inst->armedSeq) return RunStatus::Failed;
        inst->SetExecutionBudget(0);
        return mapExecStatus(w->ResumeTop());
    }
    void SetSliceBudget(InstanceHandle i, uint64_t budget) override {
        if (InstanceRec* inst = m_rt->resolveInstance(i))
            if (!inst->worker->IsInterpreterRunning()) inst->debugSliceBudget = budget;
    }
    void GetStackTrace(InstanceHandle i, std::vector<DebugStackFrame>& out) override
    {
        out.clear(); INeoVMWorker* w = worker(i); if (!w) return;
        std::vector<NeoDebugStackFrame> src; w->DebugGetStackTrace(src);
        out.reserve(src.size());
        for (const NeoDebugStackFrame& f : src)
        {
            DebugStackFrame o; o.frameId = f.frameId; o.functionId = f.functionId; o.functionName = f.functionName;
            o.file = f.file; o.line = f.line; o.opIndex = f.opIndex; out.push_back(std::move(o));
        }
    }
    void GetFrameVariables(InstanceHandle i, int frameId, std::vector<DebugVariable>& out) override
    {
        out.clear(); INeoVMWorker* w = worker(i); if (!w) return;
        std::vector<NeoDebugVariable> src; w->DebugGetFrameVariables(frameId, src);
        out.reserve(src.size());
        for (const auto& var : src) out.push_back(ToPublicVariable(var));
    }
    bool GetVariable(InstanceHandle i, int frameId, const std::string& name,
        bool localsOmitted, DebugVariable& out) override
    {
        INeoVMWorker* w = worker(i);
        NeoDebugVariable value;
        if (!w || !w->DebugGetVariable(frameId, name, localsOmitted, value)) return false;
        out = ToPublicVariable(value);
        return true;
    }
    void GetExecutableLocations(ProgramHandle p, std::vector<DebugLocation>& out) override
    {
        out.clear(); INeoVMWorker* w = anyWorkerOfProgram(p); if (!w) return;
        std::vector<NeoDebugLocation> src; w->DebugGetExecutableLocations(src);
        out.reserve(src.size());
        for (const NeoDebugLocation& l : src) out.push_back(ToPublicLoc(l));
    }

    void OnStop(INeoVMWorker* w, const NeoDebugLocation& loc, NeoDebugStopReason reason)
    {
        if (!m_user) return;
        auto it = m_rt->m_workerHandle.find(w);
        InstanceHandle h = (it != m_rt->m_workerHandle.end()) ? it->second : InstanceHandle();
        m_user->OnStopped(h, ToPublicLoc(loc), ToPublicReason(reason));
    }

private:
    struct Adapter : INeoVMDebugListener
    {
        DebuggerImpl* owner = nullptr;
        void OnNeoDebugStopped(INeoVMWorker* worker, const NeoDebugLocation& location, NeoDebugStopReason reason) override
        { if (owner) owner->OnStop(worker, location, reason); }
    };

    INeoVMWorker* worker(InstanceHandle h) { InstanceRec* r = m_rt->resolveInstance(h); return r ? r->worker : nullptr; }
    INeoVMWorker* anyWorkerOfProgram(ProgramHandle p)
    {
        for (auto& kv : m_rt->m_workerHandle)
        {
            InstanceRec* r = m_rt->resolveInstance(kv.second);
            if (r && r->program.id == p.id && r->program.generation == p.generation) return kv.first;
        }
        return nullptr;
    }

    RuntimeImpl*    m_rt = nullptr;
    IDebugListener* m_user = nullptr;
    Adapter         m_adapter;
};

IDebugger* RuntimeImpl::GetDebugger()
{
    if (IsJitEnabled()) return nullptr;
    if (!m_debugger) m_debugger = new DebuggerImpl(this);
    return m_debugger;
}

//------------------------------------------------------------------------------
// 메모리 회수
//------------------------------------------------------------------------------
int64_t RuntimeImpl::TrimMemory(bool force)
{
    if (m_vm == nullptr) return 0;
    return ((CNeoVM*)m_vm)->CollectEmptyPages(force);
}
int RuntimeImpl::CollectCycles(bool force)
{
    if (m_vm == nullptr) return 0;
    return ((CNeoVM*)m_vm)->CollectCycles(force);
}
void RuntimeImpl::SetEmptyPageHoldSeconds(float sec)
{
    if (m_vm != nullptr) ((CNeoVM*)m_vm)->SetEmptyPageHoldSeconds(sec);
}
void RuntimeImpl::SetTrimPagesPerCall(int pages)
{
    if (m_vm != nullptr) ((CNeoVM*)m_vm)->SetTrimPagesPerCall(pages);
}

static void DestroyDebugger(DebuggerImpl* d) { delete d; }

} // namespace NeoScript

#include "NeoCoreValues.inl"

NeoCore::AllocationStats NeoCore::GetAllocationStats()
{
    NeoScript::SNeoVMAllocStats backend;
    NeoScript::GetNeoVMAllocStats(backend);
    AllocationStats result;
    result.strings = backend.strings;
    result.maps = backend.maps;
    result.lists = backend.lists;
    result.sets = backend.sets;
    result.coroutines = backend.coroutines;
    result.modules = backend.modules;
    result.asyncs = backend.asyncs;
    result.arrays = backend.arrays;
    result.closures = backend.closures;
    result.bufferBytes = backend.bufferBytes;
    result.poolBytes = backend.poolBytes;
    result.stringIdleBytes = backend.stringIdleBytes;
    return result;
}

namespace NeoCoreBackend
{
void SetDeferredDestruction(NeoScript::IRuntime& runtime, bool enabled)
{
    static_cast<NeoScript::RuntimeImpl&>(runtime).SetDeferredDestruction(enabled);
}
NeoCore::FrameCollectionStats CollectForFrame(NeoScript::IRuntime& runtime, std::uint32_t availableMicros)
{
    return static_cast<NeoScript::RuntimeImpl&>(runtime).CollectForFrame(availableMicros);
}
void CollectAtSafePoint(NeoScript::IRuntime& runtime) noexcept
{
    static_cast<NeoScript::RuntimeImpl&>(runtime).CollectAtSafePoint();
}
NeoCore::CollectionStats ReadCollectionStats(NeoScript::IRuntime& runtime)
{
    return static_cast<NeoScript::RuntimeImpl&>(runtime).CollectionStats();
}
bool PrepareJit(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program, std::string& error)
{
    auto& host = static_cast<NeoScript::RuntimeImpl&>(runtime);
    auto* record = host.resolveProgram(program);
    if (!record || !record->program) { error = "invalid program"; return false; }
    return host.m_vm->PrepareJit(record->program, &error);
}
NeoCore::JitStats ReadJitStats(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program)
{
#ifdef NEOCORE_ENABLE_C1
    auto* record = static_cast<NeoScript::RuntimeImpl&>(runtime).resolveProgram(program);
    if (record && record->program) return NeoCore::Jit::ReadStats(*record->program);
#else
    (void)runtime;
    (void)program;
#endif
    return NeoCore::JitStats();
}

NeoCore::ObjectStats ReadObjectStats(NeoScript::IRuntime& runtime)
{
    return static_cast<NeoScript::RuntimeImpl&>(runtime).ObjectStats();
}

namespace
{
// 인자 범위만 점검한다. 타입은 정적 검사기가 보장하며 네이티브 호출 프레임은 기존 경로가 관리한다.
NeoScript::ValueRef Argument(const NeoScript::CallContext& context, std::size_t index)
{
    NeoScript::CallContextImpl* impl = NeoScript::NeoScriptInternal::ctxImpl(context);
    assert(impl != nullptr);
    const NeoScript::ValueRef value = NeoScript::CtxArgVar(impl, index);
    assert(value != nullptr);
    return value;
}
}

void ReadHostValues(const NeoScript::CallContext& context, const NeoCore::TypeKind* kinds, std::size_t count, HostValue* out)
{
    if (!count) return;
    // 0번은 수신자다. 링크된 메서드 인자는 그 뒤 연속 슬롯에 있으며 복사 중에는 재진입하지 않는다.
    assert(context.argCount() == count + 1);
    const NeoScript::VarInfo* slots = Argument(context, 1).Data();
    using NeoCore::TypeKind;
    for (std::size_t i = 0; i < count; ++i)
    {
        switch (kinds[i])
        {
        case TypeKind::Int: out[i].integer = slots[i]._int; break;
        case TypeKind::Float: out[i].number = slots[i]._float; break;
        case TypeKind::Bool: out[i].boolean = slots[i]._bl; break;
        case TypeKind::Vector2: std::memcpy(out[i].vector, slots[i]._vecXY, 2 * sizeof(float)); break;
        case TypeKind::Vector3:
            std::memcpy(out[i].vector, slots + i, 3 * sizeof(float));
            ++slots;
            break;
        case TypeKind::Vector4:
        case TypeKind::Quaternion:
            std::memcpy(out[i].vector, slots + i, 4 * sizeof(float));
            ++slots;
            break;
        default: assert(false); break;
        }
    }
}

std::int64_t ReadInt(const NeoScript::CallContext& context, std::size_t index)
{
    return Argument(context, index)->_int;
}

double ReadFloat(const NeoScript::CallContext& context, std::size_t index)
{
    return Argument(context, index)->_float;
}

bool ReadBool(const NeoScript::CallContext& context, std::size_t index)
{
    return Argument(context, index)->_bl;
}

std::string ReadString(const NeoScript::CallContext& context, std::size_t index)
{
    const NeoScript::ValueRef value = Argument(context, index);
    assert(value->_str != nullptr);
    return value->_str->_str;
}

bool IsNull(const NeoScript::CallContext& context, std::size_t index)
{
    return Argument(context, index).GetType() == NeoScript::VAR_NONE;
}

void FailRunning(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, const std::string& message)
{
    auto* record = static_cast<NeoScript::RuntimeImpl&>(runtime).resolveInstance(instance);
    if (record && record->worker) static_cast<NeoScript::CNeoVMWorker*>(record->worker)->FailNativeCall(message.c_str());
}

bool IsCallEnded(const NeoScript::CallContext& context)
{
    const auto* call = NeoScript::NeoScriptInternal::ctxImpl(context);
    return static_cast<const NeoScript::CNeoVMWorker*>(call->worker)->IsNativeCallEnded();
}

void ReadVector(const NeoScript::CallContext& context, std::size_t index, float out[4])
{
    // 차원과 값 타입은 정적 서명에서 확정된다. 동적 변환 없이 재진입 전에 성분을 복사한다.
    Argument(context, index).CopyVectorComponents(out);
}

// 원본에 없는 임시 슬롯은 숨긴다. 선언 번호와 파일별 전역 슬롯을 한 번 색인해 두면
// 정지할 때와 Watch에서 값을 읽을 때 프로그램 전체의 선언이나 전역을 순회할 필요가 없다.
static bool BindDebugVariables(NeoScript::CNeoVMProgram& program, const NeoCore::StaticCompileResult& checked,
    const NeoCore::ModuleBundle& bundle)
{
    std::unique_ptr<NeoScript::DebugSourceVariables> vars(new NeoScript::DebugSourceVariables);
    for (std::size_t i = 0; i < checked.debugSymbols.size(); ++i)
    {
        const auto& symbol = checked.debugSymbols[i];
        const auto original = bundle.symbolNames.find(symbol.name);
        vars->names.emplace(symbol.backendName, NeoScript::DebugSourceVariables::Symbol{
            original == bundle.symbolNames.end() ? symbol.name : original->second, i + 1});
    }
    if (!program.debugGlobalDeclarationLines.empty())
    {
        vars->modules.resize(bundle.sourceFiles.size());
        std::unordered_map<std::string, std::size_t> files;
        for (std::size_t i = 0; i < bundle.sourceFiles.size(); ++i) files.emplace(bundle.sourceFiles[i], i);
        for (const auto& declaration : program.debugGlobalDeclarationLines)
        {
            const int line = declaration.second;
            if (line <= 0 || static_cast<std::size_t>(line) > bundle.lines.size()) return false;
            const auto file = files.find(bundle.lines[line - 1].sourceName.str());
            if (file == files.end()) return false;
            const auto name = vars->names.find(program.debugGlobalNames.at(declaration.first));
            if (name == vars->names.end()) continue;
            auto& module = vars->modules[file->second];
            module.emplace(name->second.name, NeoScript::DebugSourceVariables::Global{declaration.first, name->second.id});
        }
    }
    program.debugSourceVariables = std::move(vars);
    return true;
}

bool BindDebugSources(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program,
    const NeoCore::StaticCompileResult& checked, const NeoCore::ModuleBundle& bundle)
{
    // NeoCore가 CreateRuntime으로 만든 구현에만 연결하는 내부 브리지다.
    NeoScript::RuntimeImpl& impl = static_cast<NeoScript::RuntimeImpl&>(runtime);
    NeoScript::ProgramRec* record = impl.resolveProgram(program);
    if (record == nullptr || record->program == nullptr) return false;
    bool inUse = false;
    impl.m_instances.forEachLive([&](NeoScript::InstanceRec* instance) {
        if (instance->program.id == program.id && instance->program.generation == program.generation)
            inUse = true;
    });
    if (inUse) return false;
    if (!BindDebugVariables(*record->program, checked, bundle)) return false;
    record->sourceNames = std::make_shared<const std::vector<std::string>>(bundle.sourceFiles);
    return true;
}

bool ValidateImageContracts(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program, NeoCore::StaticCompileResult& checked,
    std::string& error)
{
    NeoScript::RuntimeImpl& impl = static_cast<NeoScript::RuntimeImpl&>(runtime);
    NeoScript::ProgramRec* record = impl.resolveProgram(program);
    if (!record || !record->program) { error = "invalid NeoCore image program"; return false; }
    const auto& types = checked.types;
    for (const auto& row : record->program->rowLayouts)
    {
        NeoScript::ScalarRowLayout expected;
        if (!expected.Describe(types, row.listType) || expected.fields != row.fields)
        { error = "NeoCore image row layout does not match type metadata"; return false; }
    }
    // 두 목록이 단지 같은 저장 형식을 쓴다는 이유로 다른 필드나 다른 숫자 타입을 읽지 않게 한다.
    for (const auto& access : record->program->rowListAccesses)
    {
        const auto& list = types.Get(access.listType);
        const auto& row = types.Get(list.element);
        if (list.kind != NeoCore::TypeKind::List || row.kind != NeoCore::TypeKind::Struct || access.field >= row.fields.size())
        { error = "NeoCore image row list field does not match type metadata"; return false; }
        const auto& field = types.Get(row.fields[access.field].type);
        const auto element = (access.flags & NeoScript::ROW_LIST_FLOAT) ? types.Float() : types.Int();
        if (field.kind != NeoCore::TypeKind::List || field.element != element)
        { error = "NeoCore image row list element does not match type metadata"; return false; }
    }
    if (!record->program->ValidateCollectionLayouts(types))
    { error = "NeoCore image collection layout does not match type metadata"; return false; }
    for (const auto& signature : checked.functions)
    {
        if (!signature.exported) continue;
        const int index = record->program->FindFunction(signature.name);
        if (index < 0 || static_cast<std::size_t>(index) >= record->program->functions.size() ||
            record->program->functions[index]._argsCount < 0 ||
            static_cast<std::size_t>(record->program->functions[index]._argsCount) != signature.parameterTypes.size())
        {
            error = "NeoCore image function contract does not match bytecode: " + signature.name;
            return false;
        }
    }
    // 성분을 쓰는 Vector2 전역은 list<Vector2> 셀에 저장된다. 공개 타입과 슬롯을
    // 로드할 때 한 번만 대조한다. 일반 목록과 구조체도 슬롯 종류는 List다.
    for (auto& global : checked.globals)
    {
        if (!global.exported) continue;
        const int slot = record->program->FindGlobalVar(global.name);
        const auto* layout = NeoScript::FindSlotLayout(record->program->globalStorage, slot);
        if (!layout)
        { error = "NeoCore image global missing from bytecode: " + global.name; return false; }
        const auto declared = NeoScript::CoreStorageType(types, global.type);
        global.boxed = declared.kind == NeoScript::SlotKind::Vector2 && layout->kind == NeoScript::SlotKind::List &&
            types.Get(layout->typeId).kind == NeoCore::TypeKind::List && types.Get(layout->typeId).element == global.type;
        if (!global.boxed && (layout->kind != declared.kind || layout->typeId != global.type))
        { error = "NeoCore image global contract does not match bytecode: " + global.name; return false; }
    }
    return true;
}

bool ConfigureInstance(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, JobFactory* jobs,
    const std::atomic<bool>* jobStop)
{
    NeoScript::RuntimeImpl& impl = static_cast<NeoScript::RuntimeImpl&>(runtime);
    NeoScript::InstanceRec* record = impl.resolveInstance(instance);
    if (record == nullptr || record->worker == nullptr || record->worker->IsInterpreterRunning()) return false;
    auto* worker = static_cast<NeoScript::CNeoVMWorker*>(record->worker);
    worker->EnableCooperativeSleep();
    worker->jobFactory = jobs;
    worker->jobStop = jobStop;
    if (jobStop) impl.UseJobCollection();
    return true;
}

bool ReadLastCallError(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, NeoScript::Error& error)
{
    NeoScript::RuntimeImpl& impl = static_cast<NeoScript::RuntimeImpl&>(runtime);
    NeoScript::InstanceRec* record = impl.resolveInstance(instance);
    if (record == nullptr || record->callError.ok()) return false;
    error = record->callError;
    return true;
}
bool ConfigureProfile(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, bool enabled, bool reset)
{
    NeoScript::RuntimeImpl& impl = static_cast<NeoScript::RuntimeImpl&>(runtime);
    NeoScript::InstanceRec* record = impl.resolveInstance(instance);
    return record && record->worker &&
        static_cast<NeoScript::CNeoVMWorker*>(record->worker)->ConfigureProfile(enabled, reset);
}
NeoCore::ProfileSnapshot ReadProfile(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance)
{
    NeoScript::RuntimeImpl& impl = static_cast<NeoScript::RuntimeImpl&>(runtime);
    NeoScript::InstanceRec* record = impl.resolveInstance(instance);
    if (!record || !record->worker) return NeoCore::ProfileSnapshot();
    const NeoScript::CNeoVMWorker& worker = *static_cast<NeoScript::CNeoVMWorker*>(record->worker);
    NeoCore::ProfileSnapshot snapshot = worker.ReadProfile();
    // 줄은 함수의 첫 명령이 있는 파일 안의 줄이다. 그 파일의 이름을 함께 준다.
    if (const std::vector<std::string>* names = record->sourceNames.get())
        for (NeoCore::ProfileEntry& entry : snapshot.entries)
        {
            if (entry.kind != NeoCore::ProfileKind::Script) continue;
            const int file = worker.GetFunctionDebugFile(entry.functionId);
            if (file >= 0 && static_cast<std::size_t>(file) < names->size()) entry.sourceName = (*names)[file];
        }
    return snapshot;
}
ProfileHostScope::ProfileHostScope(const NeoScript::CallContext& context, const std::string& name) : worker_(nullptr)
{
    auto* binding = NeoScript::NeoScriptInternal::ctxImpl(context);
    if (binding && binding->worker) {
        auto* worker = static_cast<NeoScript::CNeoVMWorker*>(binding->worker);
        if (worker->ProfileHostBegin(name)) worker_ = worker;
    }
}
ProfileHostScope::~ProfileHostScope()
{
    if (worker_) static_cast<NeoScript::CNeoVMWorker*>(worker_)->ProfileHostEnd();
}
}
