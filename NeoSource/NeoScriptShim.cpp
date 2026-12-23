//==============================================================================
// NeoScript v2 공개 API 구현. 공개 헤더(NeoScript.h)는 내부 타입을 노출하지 않으므로
// 이 번역 단위에서만 VM/Worker/Program 내부를 연결한다.
//
//==============================================================================

#include <algorithm>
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
static bool ReadVecN(ValueRef, float*, int);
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

// NeoVMSystem::Initialize 는 프로세스-1회 불변 테이블(토큰 문자열/빌트인 lib) 구축이다.
// Runtime 수명에 refcount 하지 않고 call_once 로 최초 1회만 실행 → 스레드 안전.
// per-Runtime auto-Shutdown 은 폐지(마지막 dtor 가 전역을 wipe → 타 스레드 compile 과
// 레이스 나던 문제 제거). Shutdown 은 필요 시 앱 종료 시점에 명시적으로 1회.
std::once_flag g_vmInitOnce;
std::atomic<uint64_t> g_runtimeIdentity{0};

// print/error 훅: 내부 IO_Print 는 (const char*) 시그니처라 공개 (StringView) 콜백을
// 그대로 대입할 수 없다 → 트램폴린으로 감싼다. 전역이지만 g_vmInitOnce(최초 init) 안에서만
// 1회 write 하므로 매 Runtime ctor 마다 쓰던 레이스가 없다(call_once 가 안전 발행 보장).
void (*g_userPrint)(StringView) = nullptr;
void (*g_userError)(StringView) = nullptr;
void PrintTrampoline(const char* s) { if (g_userPrint) g_userPrint(StringView(s ? s : "")); }
void ErrorTrampoline(const char* s) { if (g_userError) g_userError(StringView(s ? s : "")); }

struct RegisteredObject
{
    std::string name;
    NativeMethod method = nullptr;
    NativeProperty property = nullptr;
    void* defaultUserData = nullptr;
    bool declareGlobal = false;   // FreezeBindings 에서 전역 심볼로 낼지(등록 완료 후 일괄 구성)
};

struct InstanceRec;
// 캡처 람다 FunctionHandle의 실제 소유물. 공개 핸들은 이 객체 포인터만 불투명하게
// 들고 복사 시 refs를 공유한다. 일반 함수 핸들은 이 객체를 만들지 않는다.
struct FunctionRef;

// (instance, object) 바인딩 1건. RegisterTableCallBack 의 void* userData 로 넘긴다.
// 트램폴린이 이걸로 Runtime/Instance/디스패처/userData 를 복원한다.
struct ObjectBinding
{
    RuntimeImpl*            runtime = nullptr;
    uint64_t                generation = 0;
    const RegisteredObject* obj = nullptr;
    void*                   userData = nullptr;
    InstanceHandle          handle;   // CreateInstance 완료 후 채움(트램폴린이 ctx.instance() 로 노출)
};

// 첫 원소가 필요할 때만 deque 자체를 만든다. CallContextImpl 은 모든 네이티브 디스패치마다
// 스택에 만들어지므로, 사용하지 않는 builder/reader용 deque의 allocator proxy 할당을 피한다.
// deque는 기존처럼 원소 주소를 안정적으로 유지한다.
template <typename T>
struct LazyDeque;

// 컬렉션 리더 impl (공개 MapReader/ListReader 의 m_impl). InstanceRec 가 결과 리더를
// 담아야 하므로(CallReadMap/List) InstanceRec 앞에 정의. 중첩 리더는 pool 에 추가된다.
struct MapReaderImpl;
struct ListReaderImpl;
struct MapReaderImpl {
    MapReaderImpl(INeoVMWorker* worker = nullptr, MapInfo* value = nullptr,
        LazyDeque<MapReaderImpl>* maps = nullptr, LazyDeque<ListReaderImpl>* lists = nullptr)
        : w(worker), map(value), mpool(maps), lpool(lists) {}
    INeoVMWorker* w; MapInfo* map; LazyDeque<MapReaderImpl>* mpool; LazyDeque<ListReaderImpl>* lpool;
};
struct ListReaderImpl {
    ListReaderImpl(INeoVMWorker* worker = nullptr, ListInfo* value = nullptr,
        LazyDeque<MapReaderImpl>* maps = nullptr, LazyDeque<ListReaderImpl>* lists = nullptr)
        : w(worker), list(value), mpool(maps), lpool(lists) {}
    INeoVMWorker* w; ListInfo* list; LazyDeque<MapReaderImpl>* mpool; LazyDeque<ListReaderImpl>* lpool;
};

template <typename T>
struct LazyDeque
{
    LazyDeque() noexcept : m_constructed(false) {}
    ~LazyDeque()
    {
        if (m_constructed) deque()->~Deque();
    }

    LazyDeque(const LazyDeque&) = delete;
    LazyDeque& operator=(const LazyDeque&) = delete;

    void push_back(T&& value)
    {
        ensure()->push_back(std::move(value));
    }

    T& back() { return deque()->back(); }
    void clear() { if (m_constructed) deque()->clear(); }

private:
    typedef std::deque<T> Deque;
    typedef typename std::aligned_storage<sizeof(Deque), alignof(Deque)>::type Storage;

    Deque* deque() { return reinterpret_cast<Deque*>(&m_storage); }
    Deque* ensure()
    {
        if (!m_constructed)
        {
            ::new (static_cast<void*>(&m_storage)) Deque();
            m_constructed = true;
        }
        return deque();
    }

    Storage m_storage;
    bool m_constructed;
};

// 중첩 바인딩 dedup 키 (RegisteredObject*, userData) 해시 — O(1) 조회(unordered_map).
struct PtrPairHash
{
    std::size_t operator()(const std::pair<const void*, const void*>& p) const noexcept
    {
        std::size_t h1 = std::hash<const void*>()(p.first);
        std::size_t h2 = std::hash<const void*>()(p.second);
        // 황금비 상수는 size_t 폭에 맞춘다. 64비트 리터럴을 그대로 쓰면 32비트 빌드에서
        // 식 전체가 unsigned __int64 로 승격돼 반환 시 잘린다(C4244).
        const std::size_t kGolden = (sizeof(std::size_t) == 8)
            ? static_cast<std::size_t>(0x9e3779b97f4a7c15ULL)
            : static_cast<std::size_t>(0x9e3779b9UL);
        return h1 ^ (h2 + kGolden + (h1 << 6) + (h1 >> 2));
    }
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
    bool  runGlobalInit = true;        // CreateInstance 때의 설정(ResetInstance 가 그대로 재현)
    // CallReadMap/List 결과 리더 보관(다음 이 인스턴스 호출 전까지 유효). 중첩 리더도 여기 쌓임.
    LazyDeque<MapReaderImpl>  readMapPool;
    LazyDeque<ListReaderImpl> readListPool;
    // 구조화 반환(map/list)은 반환 컨텍스트를 유지해야 리더가 유효하므로 EndHostCall 을
    // 다음 호출까지 지연한다. 그 지연 상태를 여기에 보관.
    bool             hostCallPending = false;
    NeoHostCallBegin pendingBegin = NeoHostCallBegin::Acquired;
    bool             pendingNested = false;
    BoundaryValue nestedReturn;
	// Invocation 이 정지한 경우에는 반환 슬롯을 빌리지 않지만 실행 컨텍스트는
	// ResumeTop이 이어서 쓴다. 원래 Invocation이 살아 있으면 완료 결과도 보존한다.
	bool             suspendedHostCall = false;
    bool             suspendedResultOwnerAlive = false;
    uint64_t         suspendedSeq = 0;
	bool             suspendedNested = false;
    // 이 인스턴스의 객체 바인딩. 네이티브 값과 공유하여 별칭이 남은 동안 주소를 유지한다.
    std::vector<std::shared_ptr<ObjectBinding>> bindings;
    // setObject/pushObject 로 반환값에 중첩된 바인딩 객체들. 반환 맵/리스트가 호출 종료 후에도
    // 스크립트에 남아 메서드 호출될 수 있으므로 네이티브 값과 수명을 공유한다.
    // (ObjectType, userData) 기준 dedup → 같은 userData 를 서로 다른 타입으로 반환해도 각각 1개만
    // userData가 같아도 다른 타입은 별도 바인딩으로 보관한다. O(1) 해시.
    // 다른 인스턴스의 별칭을 포함해 네이티브 값들이 공유 바인딩의 수명을 유지한다.
    std::unordered_map<std::pair<const void*, const void*>, std::shared_ptr<ObjectBinding>, PtrPairHash> nestedByKey; // 키는 (RegisteredObject*, userData) 쌍이다.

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
    // 외부 엔진이 보관 중인 캡처 콜백. Instance Reset/Destroy 전에 무효화해 핸들
    // 소멸자가 이미 파괴된 worker를 건드리지 않게 한다.
    std::unordered_set<FunctionRef*> closureHandles;

    // 호스트 예산은 동기 콜백까지 제한한다. 디버거의 기본 예산은 바깥 실행만 분할한다.
    void SetExecutionBudget(uint32_t hostBudget) const
    {
        worker->SetInstructionBudget(hostBudget ? hostBudget : debugSliceBudget, hostBudget != 0);
    }
};

struct FunctionRef
{
    uint32_t refs = 1;
    InstanceRec* owner = nullptr;
    ClosureInfo* closure = nullptr;
};

static void ReleaseClosureRef(INeoVMWorker* worker, ClosureInfo* closure)
{
    if (worker == nullptr || closure == nullptr) return;
    BoundaryValue value(VAR_CLOSURE);
    value._closure = closure;
    worker->Var_Release(&value);
}

static void FunctionRefAdd(FunctionRef* ref)
{
    if (ref) ++ref->refs;
}

static void FunctionRefRelease(FunctionRef* ref)
{
    if (ref == nullptr || --ref->refs != 0) return;
    if (ref->owner != nullptr)
    {
        ref->owner->closureHandles.erase(ref);
        ReleaseClosureRef(ref->owner->worker, ref->closure);
    }
    delete ref;
}

static void InvalidateFunctionRefs(InstanceRec* inst)
{
    if (inst == nullptr) return;
    while (!inst->closureHandles.empty())
    {
        FunctionRef* ref = *inst->closureHandles.begin();
        inst->closureHandles.erase(inst->closureHandles.begin());
        ReleaseClosureRef(inst->worker, ref->closure);
        ref->closure = nullptr;
        ref->owner = nullptr;
    }
}

static void ClearCallClosure(InstanceRec* inst)
{
    if (inst == nullptr || inst->callClosure.GetType() != VAR_CLOSURE) return;
    inst->worker->Var_Release(&inst->callClosure);
}

} // namespace

FunctionHandle::FunctionHandle(const FunctionHandle& other)
    : index(other.index), programId(other.programId), programGeneration(other.programGeneration), runtimeId(other.runtimeId), m_impl(other.m_impl)
{
    FunctionRefAdd(static_cast<FunctionRef*>(m_impl));
}

FunctionHandle::FunctionHandle(FunctionHandle&& other) noexcept
    : index(other.index), programId(other.programId), programGeneration(other.programGeneration), runtimeId(other.runtimeId), m_impl(other.m_impl)
{
    other.index = UINT32_MAX;
    other.programId = 0;
    other.programGeneration = 0;
    other.runtimeId = 0;
    other.m_impl = nullptr;
}

FunctionHandle& FunctionHandle::operator=(const FunctionHandle& other)
{
    if (this == &other) return *this;
    FunctionRefRelease(static_cast<FunctionRef*>(m_impl));
    index = other.index;
    programId = other.programId;
    programGeneration = other.programGeneration;
    runtimeId = other.runtimeId;
    m_impl = other.m_impl;
    FunctionRefAdd(static_cast<FunctionRef*>(m_impl));
    return *this;
}

FunctionHandle& FunctionHandle::operator=(FunctionHandle&& other) noexcept
{
    if (this == &other) return *this;
    FunctionRefRelease(static_cast<FunctionRef*>(m_impl));
    index = other.index;
    programId = other.programId;
    programGeneration = other.programGeneration;
    runtimeId = other.runtimeId;
    m_impl = other.m_impl;
    other.index = UINT32_MAX;
    other.programId = 0;
    other.programGeneration = 0;
    other.runtimeId = 0;
    other.m_impl = nullptr;
    return *this;
}

FunctionHandle::~FunctionHandle()
{
    FunctionRefRelease(static_cast<FunctionRef*>(m_impl));
}

FunctionHandle::operator bool() const noexcept
{
    if (index == UINT32_MAX) return false;
    FunctionRef* ref = static_cast<FunctionRef*>(m_impl);
    return ref == nullptr || (ref->owner != nullptr && ref->closure != nullptr);
}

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

// CompileDefine[] → 내부 NeoCompileDefines.
static void BuildNeoDefines(Span<const CompileDefine> defs, NeoCompileDefines& out)
{
    for (std::size_t i = 0; i < defs.size(); ++i)
    {
        const CompileDefine& d = defs[i];
        NeoCompileDefineToken tok;
        switch (d.kind)
        {
        case DefineKind::Int:    tok.type = NEO_DEFINE_TOKEN_INT; break;
        case DefineKind::Float:  tok.type = NEO_DEFINE_TOKEN_FLOAT; break;
        case DefineKind::String: tok.type = NEO_DEFINE_TOKEN_STRING; break;
        case DefineKind::Bool:   tok.type = (d.text.size() == 4 && std::memcmp(d.text.data(), "true", 4) == 0) ? NEO_DEFINE_TOKEN_TRUE : NEO_DEFINE_TOKEN_FALSE; break;
        case DefineKind::Null:   tok.type = NEO_DEFINE_TOKEN_NULL; break;
        default:                 tok.type = NEO_DEFINE_TOKEN_IDENTIFIER; break;
        }
        tok.text = std::string(d.text.data(), d.text.size());
        out.values[std::string(d.name.data(), d.name.size())] = tok;
    }
}

//------------------------------------------------------------------------------
// pimpl 내부 표현 (공개 CallContext/빌더/리더의 m_impl 이 이걸 가리킨다) + 트램폴린 선언.
//------------------------------------------------------------------------------
namespace
{
struct CallContextImpl;

// (MapReaderImpl/ListReaderImpl 은 InstanceRec 앞에서 이미 정의됨)
struct MapBuilderImpl {
    MapBuilderImpl(INeoVMWorker* worker = nullptr, MapInfo* value = nullptr, CallContextImpl* context = nullptr)
        : w(worker), map(value), ctx(context) {}
    INeoVMWorker* w; MapInfo* map; CallContextImpl* ctx;
};
struct ListBuilderImpl {
    ListBuilderImpl(INeoVMWorker* worker = nullptr, ListInfo* value = nullptr, CallContextImpl* context = nullptr)
        : w(worker), list(value), ctx(context) {}
    INeoVMWorker* w; ListInfo* list; CallContextImpl* ctx;
};

struct CallContextImpl
{
    INeoVMWorker*  worker = nullptr;
    IRuntime*      runtime = nullptr;
    InstanceHandle instance;
    void*          bindingUserData = nullptr;
    void*          instanceUserData = nullptr;
    short          argCount = 0;
    // 프로퍼티 접근용 오버라이드: get 은 retX 를 propertyVar 로, set 은 argX(0) 를 propertyVar 로.
    ValueRef       propertyVar = nullptr;
    bool           propertyIsArg = false;   // true=set(arg0=propertyVar), false=get(ret=propertyVar)
    // 0 이상이면 ret* 가 반환 슬롯 대신 이 인자의 창 슬롯에 쓴다(Out 인자).
    int            outputArgument = -1;
    // 이 호출 동안 실제로 요청된 builder/reader impl만 보관(안정 주소 위해 deque).
    LazyDeque<MapBuilderImpl>  mapB;
    LazyDeque<ListBuilderImpl> listB;
    LazyDeque<MapReaderImpl>   mapR;
    LazyDeque<ListReaderImpl>  listR;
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
    case VAR_FUN:
    case VAR_FUN_NATIVE: return ValueType::Function;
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
static bool PropertyTrampoline(INeoVMWorker* N, void* pUserData, const VMString* pStr, ValueRef p, bool get);

// 공개 pimpl 타입의 m_impl 을 셋/겟하는 내부 전용 접근자(헤더에서 friend 로 허용).
struct NeoScriptInternal
{
    static CallContext ctx (void* i)        { CallContext c;  c.m_impl = i; return c; }
    static CallContextImpl* ctxImpl(const CallContext& c) { return static_cast<CallContextImpl*>(c.m_impl); }
    static MapBuilder  mapB(void* i)        { MapBuilder b;   b.m_impl = i; return b; }
    static ListBuilder listB(void* i)       { ListBuilder b;  b.m_impl = i; return b; }
    static MapReader   mapR(const void* i)  { MapReader r;    r.m_impl = i; return r; }
    static ListReader  listR(const void* i) { ListReader r;   r.m_impl = i; return r; }
    static ArrayView   arrayV(const void* i) { ArrayView a;  a.m_impl = i; return a; }
    static Invocation  inv(void* i, uint64_t seq) { Invocation v; v.m_impl = i; v.m_seq = seq; ++static_cast<InstanceRec*>(i)->invocationCount; return v; }
    static void*       invImpl(const Invocation& v) { return v.m_impl; }
    static uint64_t    invSequence(const Invocation& v) { return v.m_seq; }
    static void*       funImpl(const FunctionHandle& f) { return f.m_impl; }
    static FunctionHandle fun(uint32_t index, uint32_t programId, uint32_t programGeneration, uint64_t runtimeId)
    {
        return FunctionHandle(index, programId, programGeneration, runtimeId);
    }
    static uint32_t funIndex(const FunctionHandle& f) { return f.index; }
    static bool functionMatchesProgram(const FunctionHandle& f, ProgramHandle p, uint64_t runtimeId)
    {
        return f.runtimeId == runtimeId && f.programId == p.id && f.programGeneration == p.generation;
    }
    // ObjectType 은 불투명 void*(RegisteredObject*) — 구성/해석은 여기서만(공개 API 에 노출 안 함).
    static ObjectType  objType(void* i)     { ObjectType t; t.m_impl = i; return t; }
    static void*       objImpl(ObjectType t) { return t.m_impl; }
    // CallResult 저장(invokeR 이 스칼라 반환을 값으로 스냅샷).
    static void setResult(CallResult& r, ValueType t, int64_t i, ValueRef vector, StringView s, double scalar = 0)
    {
        r.m_type = t; r.m_i = i; r.m_scalar = scalar;
        if (vector) ReadVecN(vector,r.m_f,vector.VectorComponentCount());
        if (s.data()) r.m_s.assign(s.data(), s.size());
    }
};

class DebuggerImpl;                       // IDebugger shim (RuntimeImpl 뒤에서 정의)
static void DestroyDebugger(DebuggerImpl*); // 완전 타입 소멸(dtor 뒤 정의)

// 공개 ILoader → 내부 INeoLoader 어댑터. RuntimeDesc.loader 를 실제로 배선한다(Runtime별).
// import 해석 시 내부 VM 이 Load/Unload 를 호출한다(버퍼 소유: Load 가 malloc, Unload 가 free).
struct LoaderAdapter : INeoLoader
{
    ILoader* user = nullptr;
    std::string libPath;
    bool Load(const char* pFileName, void*& pBuffer, int& iLen) override
    {
        if (!user) return false;
        std::vector<uint8_t> data;
        if (!user->Load(StringView(pFileName ? pFileName : ""), data)) return false;
        pBuffer = std::malloc(data.size() ? data.size() : 1);
        if (!pBuffer) return false;
        std::memcpy(pBuffer, data.data(), data.size());
        iLen = static_cast<int>(data.size());
        return true;
    }
    void Unload(const char*, void* pBuffer, int) override { std::free(pBuffer); }
    const char* GetLibPath() override { libPath = user ? user->LibPath().str() : std::string(); return libPath.c_str(); }
};

//==============================================================================
// RuntimeImpl
//==============================================================================
class RuntimeImpl final : public IRuntime
{
    friend class DebuggerImpl;
    friend struct NeoCoreBackend::ValueAccess;
    friend bool NeoCoreBackend::BindDebugSources(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program,
        const std::vector<std::string>& sourceNames, const NeoCore::ModuleBundle& bundle);
    friend bool NeoCoreBackend::ValidateImageContracts(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program, NeoCore::StaticCompileResult& checked,
        std::string& error);
public:
    explicit RuntimeImpl(const RuntimeDesc& desc);
    ~RuntimeImpl() override;

    //--- 초기 설정 ---
    bool RegisterObject(const NativeObjectDesc& desc) override;
    void FreezeBindings() override;
    // setObject/pushObject 내부용: 중첩 바인딩을 (type,userData) 로 dedup 재사용(주소 안정).
    std::shared_ptr<ObjectBinding> AcquireNestedBinding(InstanceHandle handle, const RegisteredObject* ro, void* userData);

    //--- Program ---
    CompileResult Compile(const CompileDesc& desc) override;
    Error CompileToBytecode(const CompileDesc& desc, std::vector<uint8_t>& out) override;
    ProgramHandle LoadProgram(Span<const uint8_t> bytecode, Error* error) override;
    void DestroyProgram(ProgramHandle program) override;

    //--- Instance ---
    InstanceHandle CreateInstance(ProgramHandle program, const InstanceDesc& desc) override;
    void DestroyInstance(InstanceHandle instance) override;
    bool CanDestroyInstance(InstanceHandle instance) const override;
    bool CanDestroy() const override;
    bool ResetInstance(InstanceHandle instance) override;
    RunStatus RunGlobalInit(InstanceHandle instance) override;

    //--- 호출 ---
    FunctionHandle FindFunction(ProgramHandle program, StringView name) const override;
    Invocation Call(InstanceHandle instance, FunctionHandle function) override;
    Invocation Call(InstanceHandle instance, StringView functionName) override;

    //--- 재개/전역/async ---
    RunStatus Resume(InstanceHandle instance, const ResumeDesc& desc) override;
    bool Cancel(InstanceHandle instance) override;

    bool TakeLastError(StringView& out) override;

    //--- 리플렉션/디버거 ---
    IDebugger* GetDebugger() override;
    void SetDeferredDestruction(bool enabled) { if (m_vm) m_vm->SetDeferredDestruction(enabled); }
    NeoCore::FrameCollectionStats CollectForFrame(std::uint32_t availableMicros)
    { return m_vm ? m_vm->CollectForFrame(availableMicros) : NeoCore::FrameCollectionStats(); }
    NeoCore::CollectionStats CollectionStats() const
    { return m_vm ? m_vm->GetCollectionStats() : NeoCore::CollectionStats(); }
    NeoCore::ObjectStats ObjectStats() const
    { return m_vm ? m_vm->GetObjectStats() : NeoCore::ObjectStats(); }
    void SetEmptyPageHoldSeconds(float sec) override;
    void SetTrimPagesPerCall(int pages) override;

    // 내부: 글로벌 인터페이스 훅에서 등록 객체를 워커 맵에 바인딩
    bool LoadInstanceWorker(InstanceRec* inst, CNeoVMProgram* program);
    void BindRegisteredObjects(INeoVMWorker* worker, InstanceRec* inst);
    // Invocation 이 쓰는 내부 훅
    uint64_t identity() const { return m_identity; }
    InstanceRec* resolveInstance(InstanceHandle h) const { return m_instances.get(h.id, h.generation); }
    InstanceRec* instanceForWorker(INeoVMWorker* worker) const {
        const auto it = m_workerHandle.find(worker);
        return it == m_workerHandle.end() ? nullptr : resolveInstance(it->second);
    }
    void FlushPendingCall(InstanceRec* inst);
    // 호출 에러 스냅샷: 실행 전 VM 에러 상태를 비우고(스티키 에러가 새 에러를 가리는 것 방지),
    // 실행 후 실패했으면 VM 상세 메시지 + fail() 코드를 인스턴스에 스냅샷한다.
    void BeginCallError(InstanceRec* inst);
    void CaptureCallError(InstanceRec* inst, RunStatus status);
    // CallContext::fail 이 사용(네이티브 실패 사유를 VM 에러로 등록 + 코드 보관).
    void NativeFail(InstanceHandle h, int32_t code, StringView message);
    // 내부 전용: 인스턴스 워커/바인딩 헬퍼(BindGlobalObject/MapObject, retInstanceGlobal 이 사용).
    INeoVMWorker* instanceWorker(InstanceHandle h) const;
    void BindObjectInto(void* worker, ValueRef mapVar, StringView key, ObjectType type, void* userData);
    void BindObjectToVar(void* worker, ValueRef varInfo, ObjectType type, void* userData);

private:
    int64_t TrimMemory(bool force) override;
    int CollectCycles(bool force) override;
    ProgramRec*  resolveProgram(ProgramHandle h) const { return m_programs.get(h.id, h.generation); }
    // CompileDesc → NeoCompilerParam. 백킹 스토리지(err/gtab/inlineDefines/dbgPath)는 호출자가 소유하고
    // 컴파일 호출까지 살아있어야 한다(param 이 그 주소를 가리킴). Compile / CompileToBytecode 공용.
    void SetupCompilerParam(const CompileDesc& desc, NeoCompilerParam& param, std::string& err,
                            NeoGlobalSymbolTable& gtab, std::vector<NeoGlobalSymbol>& nativeGlobals,
                            NeoCompileDefines& inlineDefines, std::string& dbgPath);

    RuntimeDesc m_desc;
    const uint64_t m_identity;
    LoaderAdapter m_loaderAdapter;   // 공개 ILoader* 배선(nativeLoader 없을 때 사용)
    CNeoVM* m_vm = nullptr;
    NeoExecContextPool* m_pool = nullptr;
    bool m_frozen = false;
    DebuggerImpl* m_debugger = nullptr;                              // 지연 생성
    std::unordered_map<INeoVMWorker*, InstanceHandle> m_workerHandle; // worker→instance (디버거 역참조)
    std::string m_lastError;                                          // TakeLastError 반환 뷰 소유

    std::deque<RegisteredObject> m_objects;              // FreezeBindings 전 등록
    std::vector<NeoGlobalSymbol> m_globalSymbols;         // 컴파일에 넘길 전역 심볼
    mutable HandleTable<ProgramRec> m_programs;
    mutable HandleTable<InstanceRec> m_instances;
};

//------------------------------------------------------------------------------
// 수명주기
//------------------------------------------------------------------------------
RuntimeImpl::RuntimeImpl(const RuntimeDesc& desc) : m_desc(desc), m_identity(++g_runtimeIdentity)
{
    // 프로세스-1회 전역 초기화. call_once → 멀티스레드에서 각 스레드가 Runtime 을 만들어도
    // 최초 1회만, 그 사이 다른 스레드는 완료까지 블록. print/error 훅도 여기서만 설정한다
    // (VM 생성마다 X → 전역 포인터 write 레이스 없음). loader/printFn/errorFn 모두 최초
    // 호출 Runtime 의 것이 프로세스 전체에 적용됨(스레드별 다른 import loader 는 별도 축).
    m_loaderAdapter.user = m_desc.loader; // 공개 ILoader* 배선(Compile 에서 nativeLoader 없으면 이걸 사용)
    std::call_once(g_vmInitOnce, [this] {
        NeoVMSystem::Initialize();   // 토큰/빌트인 lib 1회 구축(loader 는 Compile 마다 param.loader 로 전달)
        // print/error 는 내부 VM 의 프로세스-전역 훅(Runtime별 아님). g_once 안에서만 설정 → write 레이스 없음.
        // 즉 최초 생성 Runtime 의 printFn/errorFn 이 프로세스 전체에 적용된다(헤더에 명시).
        if (m_desc.printFn) { g_userPrint = m_desc.printFn; NeoVMSystem::m_pFunPrint = &PrintTrampoline; }
        if (m_desc.errorFn) { g_userError = m_desc.errorFn; NeoVMSystem::m_pFunError = &ErrorTrampoline; }
    });
    m_vm = NeoVMSystem::CreateVM(m_desc.httpTransport, m_desc.maxRegexPatternBytes);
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
            InvalidateFunctionRefs(inst);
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
    // NeoVMSystem::Shutdown 은 프로세스 전역(토큰/lib) 파괴라 per-Runtime 에서 부르지 않는다
    // (타 스레드가 compile 중일 수 있음). 필요 시 앱 종료 시점에 명시적으로 1회.
}

//------------------------------------------------------------------------------
// 등록
//------------------------------------------------------------------------------
bool RuntimeImpl::RegisterObject(const NativeObjectDesc& desc)
{
    if (m_frozen || desc.name.empty() || desc.name.data() == nullptr) return false;
    for (const RegisteredObject& existing : m_objects)
        if (existing.name == desc.name.str()) return false;
    RegisteredObject o;
    o.name = desc.name.str();
    o.method = desc.method;
    o.property = desc.property;
    o.defaultUserData = desc.userData;
    o.declareGlobal = desc.declareGlobal;
    m_objects.push_back(std::move(o));
    // 주의: 전역 심볼(NeoGlobalSymbol.name = c_str())은 FreezeBindings 에서 일괄 구성한다.
    // 여기서 m_objects.back().name.c_str() 을 저장하면 다음 RegisterObject 의 push_back 이
    // vector 를 재할당해 그 포인터가 dangling 된다(다중 등록 시 garbage 심볼명 버그).
    return true;
}

void RuntimeImpl::FreezeBindings()
{
    m_frozen = true;
    // 등록이 끝나 m_objects 가 더는 안 커지는 시점에 전역 심볼 구성(요소 std::string 주소 안정).
    // 스크립트가 `export var` 로 직접 선언하는 객체(declareGlobal=false)는 중복 방지 위해 제외.
    m_globalSymbols.clear();
    for (const RegisteredObject& o : m_objects)
        if (o.declareGlobal)
            m_globalSymbols.push_back(NeoGlobalSymbol{ o.name.c_str(), /*exported=*/true });
}


std::shared_ptr<ObjectBinding> RuntimeImpl::AcquireNestedBinding(InstanceHandle handle, const RegisteredObject* ro, void* userData)
{
    InstanceRec* inst = resolveInstance(handle);
    if (inst == nullptr) return nullptr;
    // (type,userData) dedup: 같은 (타입,객체) 가 반복 반환돼도 바인딩 1개만(살아있는 객체 수만큼 bounded).
    auto key = std::make_pair(static_cast<const void*>(ro), static_cast<const void*>(userData));
    auto it = inst->nestedByKey.find(key);
    if (it != inst->nestedByKey.end())
        return it->second;
    auto binding = std::make_shared<ObjectBinding>();
    binding->runtime = this;
    binding->generation = inst->bindingGeneration;
    binding->obj = ro;
    binding->userData = userData;
    binding->handle = inst->handle;
    inst->nestedByKey.emplace(key, binding);
    return binding;
}

//------------------------------------------------------------------------------
// Program
//------------------------------------------------------------------------------
// 공개 형식의 줄 표를 컴파일러가 적는 디버그 레코드로 옮긴다. storage 는 컴파일이 끝날 때까지 살아 있어야 한다.
static void SetDebugLines(const CompileDesc& desc, NeoCompilerParam& param, std::vector<debug_info>& storage)
{
    if (!desc.includeDebugInfo || desc.debugSourceLines.empty()) return;
    storage.reserve(desc.debugSourceLines.size());
    for (const DebugSourceLine& line : desc.debugSourceLines) storage.push_back(debug_info(line.file, line.line));
    param.debugLines = storage.data();
    param.debugLineCount = static_cast<int>(std::min<std::size_t>(storage.size(), INT_MAX));
}

void RuntimeImpl::SetupCompilerParam(const CompileDesc& desc, NeoCompilerParam& param, std::string& err,
                                    NeoGlobalSymbolTable& gtab, std::vector<NeoGlobalSymbol>& nativeGlobals,
                                    NeoCompileDefines& inlineDefines, std::string& dbgPath)
{
    param.err = &err;
    param.sourceName = desc.sourceName.str();
    param.debug = desc.includeDebugInfo;
    param.putASM = desc.emitAsm;   // ASM 덤프(진단): 내부 컴파일러가 OutAsm 으로 stdout 출력
    param.coreIntrinsicPrefix = desc.coreIntrinsicPrefix.str();
    param.coreTypedIR = desc.coreTypedIR;
    const std::vector<NeoGlobalSymbol>* globals = &m_globalSymbols;
    if (desc.coreTypedIR && !desc.coreTypedIR->nativeGlobals.empty())
    {
        nativeGlobals = m_globalSymbols;
        for (const std::string& name : desc.coreTypedIR->nativeGlobals)
        {
            if (std::find_if(nativeGlobals.begin(), nativeGlobals.end(), [&name](const NeoGlobalSymbol& symbol) {
                return name == symbol.name;
            }) == nativeGlobals.end())
                nativeGlobals.push_back(NeoGlobalSymbol{ name.c_str(), true });
        }
        globals = &nativeGlobals;
    }
    gtab = NeoGlobalSymbolTable{ globals->data(), static_cast<int>(globals->size()) };
    param.globalSymbols = globals->empty() ? nullptr : &gtab;
    if (!desc.defines.empty())
    {
        BuildNeoDefines(desc.defines, inlineDefines);
        param.defines = &inlineDefines;
    }

    const StringView debugSourcePath = !desc.debugSourcePath.empty() ? desc.debugSourcePath : desc.sourceName;
    if (!debugSourcePath.empty())
    {
        dbgPath.assign(debugSourcePath.data(), debugSourcePath.size());
        param.debugSourcePath = dbgPath.c_str();
    }
    param.debugSourceFiles = desc.debugSourceFiles;
    // import 해석: 이 Runtime 의 loader(전역 아님). nativeLoader(interop) 우선, 없으면 공개 ILoader 어댑터.
    param.loader = m_desc.nativeLoader ? static_cast<INeoLoader*>(m_desc.nativeLoader)
                 : (m_desc.loader ? &m_loaderAdapter : nullptr);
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
    std::string err, dbgPath;
    NeoGlobalSymbolTable gtab{};
    std::vector<NeoGlobalSymbol> nativeGlobals;
    NeoCompileDefines inlineDefines;
    NeoCompilerParam param(desc.source.data(), static_cast<int>(desc.source.size()));
    SetupCompilerParam(desc, param, err, gtab, nativeGlobals, inlineDefines, dbgPath);
    NeoCompileDiagnostic diagnostic;
    param.diagnostic = &diagnostic;
    std::vector<debug_info> debugLines;
    SetDebugLines(desc, param, debugLines);
    std::vector<std::string> localSourceNames;
    if (param.debugSourceFiles == nullptr) param.debugSourceFiles = &localSourceNames;

    CNeoVMProgram* prog = NeoVMSystem::CompileToProgram(param, desc.generatedBytecode);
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
    rec->sourceNames = std::make_shared<const std::vector<std::string>>(*param.debugSourceFiles);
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
    std::string err, dbgPath;
    NeoGlobalSymbolTable gtab{};
    std::vector<NeoGlobalSymbol> nativeGlobals;
    NeoCompileDefines inlineDefines;
    NeoCompilerParam param(desc.source.data(), static_cast<int>(desc.source.size()));
    SetupCompilerParam(desc, param, err, gtab, nativeGlobals, inlineDefines, dbgPath);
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
    CNeoVMProgram* prog = NeoVMSystem::CreateProgram(bytecode.data(), static_cast<int>(bytecode.size()), &err);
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

InstanceHandle RuntimeImpl::CreateInstance(ProgramHandle programHandle, const InstanceDesc& desc)
{
    ProgramRec* prog = resolveProgram(programHandle);
    if (!prog) return {};

    std::unique_ptr<InstanceRec> pending(new InstanceRec());
    InstanceRec* inst = pending.get();
    inst->runtime = this;
    inst->program = programHandle;
    inst->sourceNames = prog->sourceNames;
    inst->instanceUserData = desc.userData;
    inst->runGlobalInit = desc.runGlobalInit;
    inst->lifecycleBusy = true;

    // LoadVM 훅(ShimGlobalInterface→onInstanceBind→BindObjectInto)이 워커→핸들 조회를 하므로
    // 핸들을 LoadVM 전에 확보한다(과거엔 LoadVM 후 설정 → 중첩 바인딩이 핸들 못 찾던 버그).
    uint32_t id = m_instances.add(inst);
    InstanceHandle h{ id, m_instances.generationOf(id) };
    inst->handle = h;
    if (!LoadInstanceWorker(pending.release(), prog->program)) return {};
    return h;
}

// 생성과 리셋은 같은 훅을 거친다. 실패한 워커는 LoadVM이 정리하고 이쪽에서는 핸들을 무효화한다.
bool RuntimeImpl::LoadInstanceWorker(InstanceRec* inst, CNeoVMProgram* program)
{
    std::unique_ptr<InstanceRec> pending(inst);
    NeoLoadVMParam vparam;
    vparam.execPool = m_pool;
    vparam.NeoGlobalInterface = &ShimGlobalInterface;
    vparam.param = inst;
    try
    {
        if (m_vm->LoadVM(&vparam, program, false, inst->runGlobalInit))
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
    m_instances.remove(inst->handle.id, inst->handle.generation);
    return false;
}

void RuntimeImpl::BindRegisteredObjects(INeoVMWorker* worker, InstanceRec* inst)
{
    // 훅 시점(LoadVM 중)에 worker→handle 을 등록: 이 함수 끝의 onInstanceBind→BindObjectInto(중첩
    // 바인딩)가 워커로 인스턴스를 찾을 수 있어야 하기 때문. (CreateInstance 는 LoadVM 후 재설정)
    inst->worker = worker;
    m_workerHandle[worker] = inst->handle;

    // 각 등록 객체를 이 워커의 전역 맵에 바인딩(현 neo_globalinterface 모델).
    inst->bindings.clear();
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
    if (program) inst->bindings.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        const RegisteredObject& o = m_objects[program ? program->nativeObjects[i] : i];
        if (o.method == nullptr && o.property == nullptr) continue; // 선언 전용(디스패처 없음)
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
        inst->bindings.push_back(binding);
        NeoVMSystem::RegisterTableCallBack(pVar, binding.get(),
            (o.method != nullptr) ? &MethodTrampoline : nullptr,
            (o.property != nullptr) ? &PropertyTrampoline : nullptr, &o, userData, binding);
    }
    // 소비자의 전역 바인딩 훅 트리거.
    if (m_desc.onInstanceBind)
        m_desc.onInstanceBind(this, inst->handle, inst->instanceUserData);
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
    InvalidateFunctionRefs(inst);
    if (!inst->callArgs.empty()) inst->worker->ReleaseArgs(inst->callArgs);
    m_workerHandle.erase(inst->worker);
    m_vm->ReleaseWorker(inst->worker);
    delete inst;
    m_instances.remove(h.id, h.generation);
}


INeoVMWorker* RuntimeImpl::instanceWorker(InstanceHandle h) const   // 내부 전용
{
    InstanceRec* inst = resolveInstance(h);
    return inst ? inst->worker : nullptr;
}



void RuntimeImpl::BindObjectInto(void* worker, ValueRef mapVar, StringView key, ObjectType type, void* userData)
{
    // [전이용] 구 neo_globalinterface2 대체: mapVar(VAR_MAP)에 key 로 v2 바인딩 객체 삽입.
    INeoVMWorker* w = static_cast<INeoVMWorker*>(worker);
    ValueRef pMap = mapVar;
    const RegisteredObject* ro = static_cast<const RegisteredObject*>(NeoScriptInternal::objImpl(type));
    if (!w || !pMap || pMap.GetType() != VAR_MAP || !pMap->_tbl || !ro) return;
    auto it = m_workerHandle.find(w);   // 워커 → 인스턴스 핸들
    if (it == m_workerHandle.end()) return;
    auto bind = AcquireNestedBinding(it->second, ro, userData);
    if (!bind) return;
    BoundaryValue v{};
    w->ResetVarType(&v, VAR_FP_NATIVE);
    NeoVMSystem::RegisterTableCallBack(&v, bind.get(),
        (ro->method)   ? &MethodTrampoline   : nullptr,
        (ro->property) ? &PropertyTrampoline : nullptr, ro, userData, bind);
    pMap->_tbl->Insert(std::string(key.data(), key.size()), &v);
    w->Var_Release(&v);
}

void RuntimeImpl::BindObjectToVar(void* worker, ValueRef varInfo, ObjectType type, void* userData)
{
    // [전이용] varInfo 를 그 자체로 v2 바인딩 객체(VAR_MAP + 디스패처)로. 구 neo_globalinterface2 대체.
    INeoVMWorker* w = static_cast<INeoVMWorker*>(worker);
    ValueRef pVar = varInfo;
    const RegisteredObject* ro = static_cast<const RegisteredObject*>(NeoScriptInternal::objImpl(type));
    if (!w || !pVar || !ro) return;
    auto it = m_workerHandle.find(w);
    if (it == m_workerHandle.end()) return;
    if (!w->ResetVarType(pVar, VAR_FP_NATIVE)) return;
    auto bind = AcquireNestedBinding(it->second, ro, userData);
    if (!bind) return;
    NeoVMSystem::RegisterTableCallBack(pVar, bind.get(),
        (ro->method)   ? &MethodTrampoline   : nullptr,
        (ro->property) ? &PropertyTrampoline : nullptr, ro, userData, bind);
}

bool RuntimeImpl::ResetInstance(InstanceHandle h)
{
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
        InvalidateFunctionRefs(inst);
        if (!inst->callArgs.empty()) inst->worker->ReleaseArgs(inst->callArgs);
        m_workerHandle.erase(inst->worker);
        m_vm->ReleaseWorker(inst->worker);
        inst->worker = nullptr;
    }
    inst->callArgs.clear();
    inst->spareCallArgs.clear();
    inst->bindings.clear();          // LoadVM 훅(BindRegisteredObjects)이 새로 채운다
    inst->nestedByKey.clear();
    inst->readMapPool.clear();
    inst->readListPool.clear();
    inst->callFID = -1;
    inst->callTimeoutMs = -1;
    inst->callBudget = 0;
    inst->callStatus = RunStatus::Failed;
    inst->armedSeq = 0;
    inst->pendingSeq = 0;
	inst->suspendedHostCall = false;
    inst->suspendedResultOwnerAlive = false;
    inst->suspendedSeq = 0;
	inst->suspendedNested = false;
    inst->callError = Error();
    inst->failCode = 0;

    return LoadInstanceWorker(inst, prog->program);
}

RunStatus RuntimeImpl::RunGlobalInit(InstanceHandle h)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst || inst->lifecycleBusy || inst->armedSeq || inst->worker->IsInterpreterRunning()) return RunStatus::Failed;
    FlushPendingCall(inst);
    if (inst->worker->GetExecutionState() != NeoExecutionState::Idle) return RunStatus::Failed;
    inst->worker->SetTimeout(-1, NEO_DEFAULT_CHECKOP);
    inst->SetExecutionBudget(0);
    BeginCallError(inst); // 스티키 VM 에러 제거(이번 실행 사유만 남김)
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
    inst->worker->EndHostCall(inst->pendingBegin);   // 여기서 반환 컨텍스트 반납 → 이전 리더 무효
    inst->pendingNested = false;
    inst->readMapPool.clear();
    inst->readListPool.clear();
}

Invocation RuntimeImpl::Call(InstanceHandle h, FunctionHandle fn)
{
    InstanceRec* inst = resolveInstance(h);
    if (!inst || !fn || (inst->lifecycleBusy && !inst->worker->IsInterpreterRunning())) return Invocation();
    // 모든 v2 함수 핸들은 Runtime이 Program 소유권과 함께 발급한다. 다른 Program의
    // 인스턴스에 넘기면 호출 전 거부한다.
    if (!NeoScriptInternal::functionMatchesProgram(fn, inst->program, m_identity))
        return Invocation();
    // 겹침 방지: 이전 Invocation 이 arm 된 채(invoke/파괴 전)면 두 번째 Call 을 안전 거부(상태 파괴 회피).
    if (inst->armedSeq != 0 || inst->worker->IsSuspended()) return Invocation();
    FlushPendingCall(inst);
    ClearCallClosure(inst);
    inst->callFID = static_cast<int>(NeoScriptInternal::funIndex(fn));
    // 캡처 람다는 이를 만든 Instance의 worker/전역 상태에 귀속된다. 같은 Program이라도
    // 다른 Instance에서 호출하면 capture 값이 어느 VM 소유인지 모호하므로 거부한다.
    FunctionRef* ref = static_cast<FunctionRef*>(NeoScriptInternal::funImpl(fn));
    if (ref != nullptr)
    {
        if (ref->owner != inst || ref->closure == nullptr || ref->closure->_funIndex != inst->callFID)
            return Invocation();
        inst->callClosure = BoundaryValue(VAR_CLOSURE);
        inst->callClosure._closure = ref->closure;
        ++ref->closure->_refCount; // arm 상태의 Invocation이 호출 전까지 보유
    }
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
                    inst->pendingNested = false;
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
            inst->suspendedNested = false;
        }
    }
    // Invocation 없이 시작한 전역 초기화도 재개 실패의 위치와 메시지를 보존한다.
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
    // 반환 컨텍스트를 붙들고 있던 지연 호출부터 정리(리더 무효화) — 그 뒤 실행 컨텍스트를 버린다.
    FlushPendingCall(inst);
    if (!inst->callArgs.empty()) { inst->worker->ReleaseArgs(inst->callArgs); inst->callArgs.clear(); }
    // 인터프리터 실행 중(네이티브 콜백 안)이면 지금 밟고 있는 스택이라 VM 이 거부한다.
    if (!inst->worker->CancelExecution()) return false;
	if (inst->suspendedHostCall && inst->suspendedNested)
		inst->worker->EndNestedScriptCall();
	inst->suspendedHostCall = false;
    inst->suspendedResultOwnerAlive = false;
    inst->suspendedSeq = 0;
	inst->suspendedNested = false;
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
    // VM 에러는 ClearLastErrorMsg 전까지 sticky 다(= 새 에러가 기록되지 않고 첫 에러가 고정).
    // 호출마다 비워야 이 호출의 실패 사유가 정확히 남는다.
    if (m_vm) m_vm->ClearLastErrorMsg();
}

void RuntimeImpl::CaptureCallError(InstanceRec* inst, RunStatus status)
{
    if (status == RunStatus::Completed) return;
    // OOM은 VM 공유 오류 버퍼에 넣지 않는다. 같은 Runtime의 다른 워커가 계속
    // 실행될 수 있어야 하므로, 실패 워커를 가진 이 인스턴스에만 기록한다.
    if (inst && inst->worker && inst->worker->IsOutOfMemoryPoisoned())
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
    const char* detail = (m_vm && m_vm->IsLastErrorMsg()) ? m_vm->GetLastErrorMsg() : nullptr;
    inst->callError.message = detail ? detail : "script call failed";
    inst->callError.code = (inst->failCode != 0) ? inst->failCode : 1;   // 1 = 일반 런타임 에러
    if (status == RunStatus::Failed && inst->worker)
    {
        const NeoDebugLocation location = static_cast<CNeoVMWorker*>(inst->worker)->GetLastErrorLocation();
        if (location.line > 0) inst->callError.line = static_cast<uint32_t>(location.line);
        const std::vector<std::string>* names = inst->sourceNames.get();
        if (names && location.file >= 0 && static_cast<std::size_t>(location.file) < names->size())
            inst->callError.sourceName = (*names)[location.file];
        const CNeoVMWorker& worker = *static_cast<CNeoVMWorker*>(inst->worker);
        inst->callError.stackTrace.clear();
        inst->callError.stackTruncated = worker.IsLastErrorStackTruncated();
        for (const auto& raw : worker.GetLastErrorStack()) {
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
    // VM 에 사유를 남긴다. 네이티브가 이어서 false 를 반환하면 CallNative/PropertyNative 가
    // 에러 opcode 로 점프하고, handle_ERROR 가 이 메시지에 IP/Line/스택트레이스를 붙여 상세를 만든다.
    // (VM 의 SetError 는 first-wins 라 중첩 실패에서도 가장 안쪽 원인이 보존된다.)
    if (InstanceRec* instance = resolveInstance(h))
        if (instance->worker) static_cast<CNeoVMWorker*>(instance->worker)->RememberErrorLocation();
    if (m_vm)
    {
        if (message.empty()) message = "native call failed";
        m_vm->SetError(message.data(), message.size());
    }
    if (code != 0)
        if (InstanceRec* inst = resolveInstance(h))
            if (inst->failCode == 0) inst->failCode = code;
}

bool RuntimeImpl::TakeLastError(StringView& out)
{
    if (!m_vm || !m_vm->IsLastErrorMsg()) return false;
    const char* s = m_vm->GetLastErrorMsg();
    m_lastError = s ? s : "";
    m_vm->ClearLastErrorMsg();
    out = StringView(m_lastError);
    return true;
}


//==============================================================================
// 팩토리
//==============================================================================
IRuntime* CreateRuntime(const RuntimeDesc& desc) { return new RuntimeImpl(desc); }
void      DestroyRuntime(IRuntime* runtime) { if (runtime && runtime->CanDestroy()) delete runtime; }

// 전역 로그 싱크 — 내부 NeoVMSystem::m_pFunPrint/m_pFunError(IO_Print=void(*)(const char*)) 를 직접 설정.
// 콜백 시그니처가 동일해 트램폴린 없이 그대로 연결(널 종료 보장). RuntimeDesc.printFn 과 같은 전역을
// 공유하므로 last-writer-wins(호스트 전역 로깅과 런타임별 print 를 섞지 말 것).
void SetLogHandler(void (*print)(const char*), void (*error)(const char*))
{
    NeoVMSystem::m_pFunPrint = print;
    NeoVMSystem::m_pFunError = error;
}

void GetAllocStats(AllocStats& out)
{
    SNeoVMAllocStats s;
    GetNeoVMAllocStats(s);   // 내부 전역 통계(NeoVM.h)
    out.strings = s.strings; out.maps = s.maps; out.lists = s.lists; out.sets = s.sets;
    out.coroutines = s.coroutines; out.modules = s.modules; out.asyncs = s.asyncs;
    out.vectors = 0; out.arrays = s.arrays; out.bufferBytes = s.bufferBytes; out.poolBytes = s.poolBytes;
    out.stringIdleBytes = s.stringIdleBytes;
    out.closures = s.closures;
}

//==============================================================================
// CallContext (타입드, zero-copy). 프로퍼티 접근 시 arg0/ret 를 propertyVar 로 라우팅.
//==============================================================================
static CallContextImpl* Ctx(void* p) { return static_cast<CallContextImpl*>(p); }
static ValueRef CtxArgVar(CallContextImpl* c, std::size_t i)
{
    if (i >= static_cast<std::size_t>(c->argCount)) return nullptr;
    if (c->propertyVar && c->propertyIsArg && i == 0) return c->propertyVar;
    return c->worker->GetStackVar(static_cast<int>(i) + 1); // 인자 1-based
}
static ValueRef CtxRetVar(CallContextImpl* c)
{
    if (c->outputArgument >= 0) return c->worker->GetStackVar(c->outputArgument + 1);
    if (c->propertyVar && !c->propertyIsArg) return c->propertyVar;
    return c->worker->GetReturnVar();
}
// 성분 수를 지정하지 않은 기존 API만 네 성분과 남는 레인의 0 채움을 보장한다.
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
static void ReadVec(ValueRef v, float out[4])
{
    if (!v || !v.IsVector()) { out[0] = out[1] = out[2] = out[3] = 0.0f; return; }
    switch(v.VectorComponentCount())
    {
        case 2: v.GetVec2(out); out[2] = out[3] = 0.0f; return;
        case 3: v.GetVec3(out); out[3] = 0.0f; return;
        case 4: v.GetVec4(out); return;
    }
    out[0] = out[1] = out[2] = out[3] = 0.0f; return;
}

void* CallContext::userData() const { return Ctx(m_impl)->bindingUserData; }
void* CallContext::instanceUserData() const { return Ctx(m_impl)->instanceUserData; }
IRuntime* CallContext::runtime() const { return Ctx(m_impl)->runtime; }
InstanceHandle CallContext::instance() const { return Ctx(m_impl)->instance; }
// (raw INeoVMWorker*/ValueRef 접근자는 공개 API 에 없다 — 전부 shim 내부.)
std::size_t CallContext::argCount() const { return static_cast<std::size_t>(Ctx(m_impl)->argCount); }
ValueType CallContext::argType(std::size_t i) const { CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i); return v?VarTypeToValueType(v):ValueType::None; }
bool CallContext::argIsNativeObject(std::size_t i) const { ValueRef v=CtxArgVar(Ctx(m_impl),i); return v && v.GetType()==VAR_FP_NATIVE; }
int64_t CallContext::argInt(std::size_t i) const { CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i); return v ? c->worker->PopInt(v) : 0; }
double CallContext::argFloat(std::size_t i) const { CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i); return v ? static_cast<double>(c->worker->PopFloat(v)) : 0.0f; }
bool CallContext::argBool(std::size_t i) const { CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i); return v && c->worker->PopBool(v); }
StringView CallContext::argString(std::size_t i) const
{
    CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i);
    // 문자열은 NUL을 포함해 원래 길이를 보존한다. 다른 타입의 기존 변환은 유지한다.
    if (v && v.GetType() == VAR_STRING) return StringView(v->_str->_str);
    if (!v) return StringView();
    const char* s=c->worker->PopString(v); return StringView(s?s:"");
}
void CallContext::argVec(std::size_t i, float out[4]) const { CallContextImpl* c=Ctx(m_impl); ReadVec(CtxArgVar(c,i), out); }
bool CallContext::argVec(std::size_t i, float* out, int dimension) const { return m_impl && ReadVecN(CtxArgVar(Ctx(m_impl),i), out, dimension); }
FunctionHandle CallContext::argFunction(std::size_t i) const
{
    // 일반 함수는 기존처럼 정수 function index만 든다. 캡처 람다는 ClosureInfo를
    // FunctionHandle의 내부 보유분으로 AddRef해, 네이티브가 호출 프레임 밖에 오래
    // 저장해도 생성 시점의 지역 BoundaryValue 복사본이 살아 있게 한다.
    CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i);
    if (!v || (v.GetType() != VAR_FUN && v.GetType() != VAR_CLOSURE)) return FunctionHandle{};
    InstanceRec* inst = c->runtime ? static_cast<RuntimeImpl*>(c->runtime)->instanceForWorker(c->worker) : nullptr;
    if (!inst) return FunctionHandle{};
    const int funIndex = (v.GetType() == VAR_FUN) ? v.FunctionIndex() : v->_closure->_funIndex;
    FunctionHandle fh = NeoScriptInternal::fun(static_cast<uint32_t>(funIndex), inst->program.id, inst->program.generation, inst->runtime->identity());
    if (v.GetType() == VAR_CLOSURE)
    {
        FunctionRef* ref = new FunctionRef();
        ref->owner = inst;
        ref->closure = v->_closure;
        ++ref->closure->_refCount;
        try
        {
            inst->closureHandles.insert(ref);
        }
        catch (...)
        {
            ReleaseClosureRef(inst->worker, ref->closure);
            delete ref;
            return FunctionHandle{};
        }
        fh.m_impl = ref;
    }
    return fh;
}
bool CallContext::argAsMap(std::size_t i, MapReader& out) const
{
    CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i);
    if (!v || v.GetType()!=VAR_MAP || v->_tbl==nullptr) return false;
    c->mapR.push_back(MapReaderImpl{ c->worker, v->_tbl, &c->mapR, &c->listR });
    out = NeoScriptInternal::mapR(&c->mapR.back()); return true;
}
bool CallContext::argAsList(std::size_t i, ListReader& out) const
{
    CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i);
    if (!v || v.GetType()!=VAR_LIST || v->_lst==nullptr) return false;
    c->listR.push_back(ListReaderImpl{ c->worker, v->_lst, &c->mapR, &c->listR });
    out = NeoScriptInternal::listR(&c->listR.back()); return true;
}
bool CallContext::argAsArray(std::size_t i, ArrayView& out) const
{
    CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i);
    if (!v || v.GetType()!=VAR_ARRAY || v->_array==nullptr) return false;
    out = NeoScriptInternal::arrayV(v->_array); return true;
}
void* CallContext::argObjectUserData(std::size_t i) const
{
    CallContextImpl* c=Ctx(m_impl); ValueRef v=CtxArgVar(c,i);
    if (!v || v.GetType()!=VAR_FP_NATIVE || v->_fpNative==nullptr) return nullptr;
    void* ud = v->_fpNative->_pUserData;
    // v2 로 바인딩된 객체는 _pUserData 가 ObjectBinding* → .userData 를 푼다.
    // old(neo_globalinterface2) 바인딩은 _pUserData 가 userData(eventID) 그대로.
    if (v->_fpNative->_fun._func == &MethodTrampoline && ud != nullptr)
        return static_cast<ObjectBinding*>(ud)->userData;
    return ud;
}
bool CallContext::argToJson(std::size_t index, std::string& text, JsonResult& result, bool sortKeys) const
{
    auto value = CtxArgVar(Ctx(m_impl), index);
    if (!value) { result = JsonResult(); text.clear(); return result.Fail("$", "missing JSON argument"); }
    return JsonInternal::Encode(*value, text, result, sortKeys);
}
bool CallContext::retJson(StringView text, JsonResult& result, bool strictIntegers, bool requireMap)
{
    auto* c = Ctx(m_impl);
    if (JsonInternal::Decode(*static_cast<CNeoVMWorker*>(c->worker), text.data(), text.size(),
        *CtxRetVar(c), result, strictIntegers, requireMap)) return true;
    retNull(); return false;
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
void CallContext::retInstanceGlobal(InstanceHandle instance, StringView name)
{
    CallContextImpl* c=Ctx(m_impl);
    INeoVMWorker* src = c->runtime ? static_cast<RuntimeImpl*>(c->runtime)->instanceWorker(instance) : nullptr;
    ValueRef v = src ? src->GetVar(std::string(name.data(), name.size())) : nullptr;
    if (v) c->worker->Var_Move(CtxRetVar(c), v);          // Var_Move → 반환 슬롯(구 ReturnValue(GetVar) 재현)
    else   c->worker->Var_Release(CtxRetVar(c)); // None
}
void CallContext::retVec3(float x, float y, float z) { CallContextImpl* c=Ctx(m_impl); c->worker->Var_SetVec3(CtxRetVar(c), x, y, z); }
void CallContext::retVec4(float x, float y, float z, float w) { CallContextImpl* c=Ctx(m_impl); c->worker->Var_SetVec4(CtxRetVar(c), x, y, z, w); }
// 호스트도 생성 시점에 원소 선언을 제공한다. 저장할 때마다 태그를 붙이지 않는다.
static VAR_TYPE BuilderStorage(ValueType element)
{
    switch (element)
    {
    case ValueType::Bool: return VAR_BOOL;
    case ValueType::Int: return VAR_INT;
    case ValueType::Float: return VAR_FLOAT;
    case ValueType::String: return VAR_STRING;
    case ValueType::Vec2: return VAR_VEC;
    case ValueType::Vec3: return VAR_VEC3;
    case ValueType::Vec4: return VAR_VEC4;
    case ValueType::Map: return VAR_MAP;
    case ValueType::List: return VAR_LIST;
    case ValueType::Array: return VAR_ARRAY;
    case ValueType::Set: return VAR_SET;
    case ValueType::Function: return ValueRef::CallableStorageType();
    case ValueType::Object: return VAR_FP_NATIVE;
    default: throw std::invalid_argument("a builder requires a fixed element type");
    }
}

static MapBuilder BeginMap(CallContextImpl* c, ValueRef dest, ValueType element)
{
    auto* worker = static_cast<CNeoVMWorker*>(c->worker);
    worker->Var_SetTable(dest, worker->GetVM()->TableAlloc(0, MapLayout(VAR_STRING, BuilderStorage(element))));
    c->mapB.push_back(MapBuilderImpl{worker, dest->_tbl, c});
    return NeoScriptInternal::mapB(&c->mapB.back());
}
static ListBuilder BeginList(CallContextImpl* c, ValueRef dest, ValueType element)
{
    auto* worker = static_cast<CNeoVMWorker*>(c->worker);
    worker->Var_SetList(dest, worker->GetVM()->ListAlloc(0, ListLayout(ListRole::Sequence, BuilderStorage(element))));
    c->listB.push_back(ListBuilderImpl{worker, dest->_lst, c});
    return NeoScriptInternal::listB(&c->listB.back());
}
MapBuilder CallContext::retMap(ValueType element) { auto* c = Ctx(m_impl); return BeginMap(c, CtxRetVar(c), element); }
ListBuilder CallContext::retList(ValueType element) { auto* c = Ctx(m_impl); return BeginList(c, CtxRetVar(c), element); }
void CallContext::retObject(ObjectType type, void* userData) {
    CallContextImpl* c=Ctx(m_impl);
    const RegisteredObject* ro=static_cast<const RegisteredObject*>(NeoScriptInternal::objImpl(type));
    ValueRef r=CtxRetVar(c); if(!ro||!r) return;
    c->worker->ResetVarType(r, VAR_FP_NATIVE);
    RuntimeImpl* rt=static_cast<RuntimeImpl*>(c->runtime);
    auto b=rt->AcquireNestedBinding(c->instance, ro, userData); if(!b) return;
    NeoVMSystem::RegisterTableCallBack(r, b.get(), (ro->method)?&MethodTrampoline:nullptr, (ro->property)?&PropertyTrampoline:nullptr, ro, userData, b);
}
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
// MapBuilder / ListBuilder (타입드) — VM 소유 컬렉션 조립
//
// [소유권 규칙] MapInfo::Insert / ListInfo::InsertLast / SetValue 는 넘긴 BoundaryValue 를 "공유"한다
// (Move → Move_DestNoRelease = incref). Var_SetStringA / Var_SetVec3 등이 만든 임시 BoundaryValue 는
// 이미 refCount 1 이므로, 넣고 나서 로컬 참조를 놓지 않으면 refCount 가 1 로 남아 컨테이너가
// 해제돼도 영원히 회수되지 않는다. 스칼라(int/float/bool)는 alloc 타입이 아니라 해당 없음.
// (Resource.LoadJson 처럼 키가 수만 개인 경로에서 그대로 수만 개 누수로 드러났다.)
//==============================================================================
static NEOS_FORCEINLINE ValueRef MapInsertKey(MapBuilderImpl* b, StringView key, VAR_TYPE type);
void MapBuilder::setInt(StringView key, int64_t v)    { MapBuilderImpl* b=static_cast<MapBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetInt(&it, v);   b->map->Insert(std::string(key.data(),key.size()), &it); }
void MapBuilder::setFloat(StringView key, double v)    { MapBuilderImpl* b=static_cast<MapBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetFloat(&it, v); b->map->Insert(std::string(key.data(),key.size()), &it); }
void MapBuilder::setBool(StringView key, bool v)      { MapBuilderImpl* b=static_cast<MapBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetBool(&it, v);  b->map->Insert(std::string(key.data(),key.size()), &it); }
void MapBuilder::setString(StringView key, StringView v) { MapBuilderImpl* b=static_cast<MapBuilderImpl*>(m_impl); BoundaryValue it; SetVarString(b->w, &it, v); b->map->Insert(std::string(key.data(),key.size()), &it); b->w->Var_Release(&it); }
void MapBuilder::setVec2(StringView key, float x, float y) { auto* b=static_cast<MapBuilderImpl*>(m_impl); if (auto slot=MapInsertKey(b,key,VAR_VEC)) b->w->Var_SetVec2(slot,x,y); }
void MapBuilder::setVec3(StringView key, float x, float y, float z) { auto* b=static_cast<MapBuilderImpl*>(m_impl); if (auto slot=MapInsertKey(b,key,VAR_VEC3)) b->w->Var_SetVec3(slot,x,y,z); }
void MapBuilder::setVec4(StringView key, float x, float y, float z, float w) { auto* b=static_cast<MapBuilderImpl*>(m_impl); if (auto slot=MapInsertKey(b,key,VAR_VEC4)) b->w->Var_SetVec4(slot,x,y,z,w); }
bool MapBuilder::setVec(StringView key, const float* data, int dimension)
{
    if (!m_impl || !data || dimension < 2 || dimension > 4) return false;
    auto* b=static_cast<MapBuilderImpl*>(m_impl); return WriteVecN(b->w,MapInsertKey(b,key,static_cast<VAR_TYPE>(VAR_VEC + dimension - 2)),data,dimension);
}
static NEOS_FORCEINLINE ValueRef MapInsertKey(MapBuilderImpl* b, StringView key, VAR_TYPE type)
{
    if (b->map->_layout.value != type) throw std::invalid_argument("map builder value type mismatch");
    BoundaryValue k; b->w->Var_SetStringA(&k, std::string(key.data(), key.size()));
    ValueRef slot = b->map->Insert(&k);
    b->w->Var_Release(&k);
    return slot;
}
MapBuilder MapBuilder::setMap(StringView key, ValueType element)
{
    auto* b = static_cast<MapBuilderImpl*>(m_impl);
    b->map->MarkContainerChild();
    return BeginMap(b->ctx, MapInsertKey(b, key, VAR_MAP), element);
}
ListBuilder MapBuilder::setList(StringView key, ValueType element)
{
    auto* b = static_cast<MapBuilderImpl*>(m_impl);
    b->map->MarkContainerChild();
    return BeginList(b->ctx, MapInsertKey(b, key, VAR_LIST), element);
}
void MapBuilder::setObject(StringView key, ObjectType type, void* userData) {
    MapBuilderImpl* b=static_cast<MapBuilderImpl*>(m_impl);
    const RegisteredObject* ro=static_cast<const RegisteredObject*>(NeoScriptInternal::objImpl(type)); if(!ro) return;
    ValueRef slot=MapInsertKey(b, key, VAR_FP_NATIVE); b->w->ResetVarType(slot, VAR_FP_NATIVE);
    RuntimeImpl* rt=static_cast<RuntimeImpl*>(b->ctx->runtime);
    auto bind=rt->AcquireNestedBinding(b->ctx->instance, ro, userData); if(!bind) return;
    NeoVMSystem::RegisterTableCallBack(slot, bind.get(), (ro->method)?&MethodTrampoline:nullptr, (ro->property)?&PropertyTrampoline:nullptr, ro, userData, bind);
}

void ListBuilder::reserve(int count) { static_cast<ListBuilderImpl*>(m_impl)->list->Reserve(count); }
void ListBuilder::resize(int count)  { static_cast<ListBuilderImpl*>(m_impl)->list->Resize(count); }
int  ListBuilder::count() const      { return static_cast<ListBuilderImpl*>(m_impl)->list->GetCount(); }
void ListBuilder::pushInt(int64_t v)    { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetInt(&it, v);   b->list->InsertLast(&it); }
void ListBuilder::pushFloat(double v)    { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetFloat(&it, v); b->list->InsertLast(&it); }
void ListBuilder::pushBool(bool v)      { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetBool(&it, v);  b->list->InsertLast(&it); }
void ListBuilder::pushNull() { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; b->list->InsertLast(&it); }
void ListBuilder::pushString(StringView v) { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; SetVarString(b->w, &it, v); b->list->InsertLast(&it); b->w->Var_Release(&it); }
bool ListBuilder::pushVec(const float* data, int dimension)
{
    if (!m_impl || !data || dimension < 2 || dimension > 4) return false;
    auto* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue value;
    WriteVecN(b->w,&value,data,dimension); const bool ok=b->list->InsertLast(&value); b->w->Var_Release(&value); return ok;
}
bool ListBuilder::setVec(int index, const float* data, int dimension)
{
    if (!m_impl || !data || dimension < 2 || dimension > 4) return false;
    auto* b=static_cast<ListBuilderImpl*>(m_impl); ValueRef value=b->list->GetValue(index);
    return value && b->list->_layout.element == VAR_VEC + dimension - 2 && WriteVecN(b->w,value,data,dimension);
}
void ListBuilder::pushVec2(float x, float y) { auto* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue value; b->w->Var_SetVec2(&value,x,y); b->list->InsertLast(&value); b->w->Var_Release(&value); }
void ListBuilder::pushVec4(float x, float y, float z, float w) { auto* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue value; b->w->Var_SetVec4(&value,x,y,z,w); b->list->InsertLast(&value); b->w->Var_Release(&value); }
void ListBuilder::pushVec3(float x, float y, float z) { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetVec3(&it, x, y, z); b->list->InsertLast(&it); b->w->Var_Release(&it); }
void ListBuilder::setInt(int index, int64_t v)    { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetInt(&it, v);   b->list->SetValue(index, &it); }
void ListBuilder::setFloat(int index, double v)    { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; b->w->Var_SetFloat(&it, v); b->list->SetValue(index, &it); }
void ListBuilder::setString(int index, StringView v) { ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl); BoundaryValue it; SetVarString(b->w, &it, v); b->list->SetValue(index, &it); b->w->Var_Release(&it); }
static ValueRef AppendChild(ListBuilderImpl* b, VAR_TYPE type)
{
    if (b->list->_layout.element != type) throw std::invalid_argument("list builder element type mismatch");
    const int index = b->list->GetCount();
    b->list->Resize(index + 1);
    b->list->MarkContainerChild();
    return b->list->GetValue(index);
}
MapBuilder ListBuilder::pushMap(ValueType element)
{
    auto* b = static_cast<ListBuilderImpl*>(m_impl);
    return BeginMap(b->ctx, AppendChild(b, VAR_MAP), element);
}
ListBuilder ListBuilder::pushList(ValueType element)
{
    auto* b = static_cast<ListBuilderImpl*>(m_impl);
    return BeginList(b->ctx, AppendChild(b, VAR_LIST), element);
}
void ListBuilder::pushObject(ObjectType type, void* userData) {
    ListBuilderImpl* b=static_cast<ListBuilderImpl*>(m_impl);
    const RegisteredObject* ro=static_cast<const RegisteredObject*>(NeoScriptInternal::objImpl(type)); if(!ro) return;
    ValueRef slot=AppendChild(b, VAR_FP_NATIVE); b->w->ResetVarType(slot, VAR_FP_NATIVE);
    RuntimeImpl* rt=static_cast<RuntimeImpl*>(b->ctx->runtime);
    auto bind=rt->AcquireNestedBinding(b->ctx->instance, ro, userData); if(!bind) return;
    NeoVMSystem::RegisterTableCallBack(slot, bind.get(), (ro->method)?&MethodTrampoline:nullptr, (ro->property)?&PropertyTrampoline:nullptr, ro, userData, bind);
}

//==============================================================================
// MapReader / ListReader (타입드) — VM 소유 컬렉션 열람
//==============================================================================
static ValueRef MapFind(const MapReaderImpl* r, StringView key) { return r->map->Find(std::string(key.data(), key.size())); }

bool MapReader::stringKeys(std::vector<StringView>& out, ValueType* unsupportedKeyType) const
{
    out.clear();
    if (unsupportedKeyType) *unsupportedKeyType = ValueType::None;
    const MapReaderImpl* r = static_cast<const MapReaderImpl*>(m_impl);
    for (CollectionIterator it = r->map->FirstNode(); it._pTableNode; r->map->NextNode(it))
    {
        BoundaryValue key(r->map->Key(it._pTableNode->data));
        if (key.GetType() != VAR_STRING)
        {
            if (unsupportedKeyType) *unsupportedKeyType = VarTypeToValueType(&key);
            out.clear();
            return false;
        }
        out.emplace_back(key._str->_str);
    }
    return true;
}
bool MapReader::sameStorage(const MapReader& other) const
{
    return m_impl && other.m_impl && static_cast<const MapReaderImpl*>(m_impl)->map ==
        static_cast<const MapReaderImpl*>(other.m_impl)->map;
}
bool ListReader::sameStorage(const ListReader& other) const
{
    return m_impl && other.m_impl && static_cast<const ListReaderImpl*>(m_impl)->list ==
        static_cast<const ListReaderImpl*>(other.m_impl)->list;
}

bool MapReader::has(StringView key) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); return MapFind(r,key)!=nullptr; }
ValueType MapReader::type(StringView key) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); return v?VarTypeToValueType(v):ValueType::None; }
bool MapReader::isNull(StringView key) const { ValueRef v=MapFind(static_cast<const MapReaderImpl*>(m_impl),key); return v && v.GetType()==VAR_NONE; }
bool MapReader::isNativeObject(StringView key) const { ValueRef v=MapFind(static_cast<const MapReaderImpl*>(m_impl),key); return v && v.GetType()==VAR_FP_NATIVE; }
bool MapReader::getInt(StringView key, int64_t& out) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); if(!v) return false; out=r->w->PopInt(v); return true; }
bool MapReader::getFloat(StringView key, double& out) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); if(!v) return false; out=static_cast<double>(r->w->PopFloat(v)); return true; }
bool MapReader::getBool(StringView key, bool& out) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); if(!v) return false; out=r->w->PopBool(v); return true; }
bool MapReader::getString(StringView key, StringView& out) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); if(!v||v.GetType()!=VAR_STRING) return false; out=StringView(v->_str->_str); return true; }
bool MapReader::getVec(StringView key, float out[4]) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); if(!v) return false; ReadVec(v,out); return v.IsVector(); }
bool MapReader::getVec(StringView key, float* out, int dimension) const { return m_impl && ReadVecN(MapFind(static_cast<const MapReaderImpl*>(m_impl),key),out,dimension); }
bool MapReader::getMap(StringView key, MapReader& out) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); if(!v||v.GetType()!=VAR_MAP||!v->_tbl) return false; r->mpool->push_back(MapReaderImpl{r->w,v->_tbl,r->mpool,r->lpool}); out=NeoScriptInternal::mapR(&r->mpool->back()); return true; }
bool MapReader::getList(StringView key, ListReader& out) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); if(!v||v.GetType()!=VAR_LIST||!v->_lst) return false; r->lpool->push_back(ListReaderImpl{r->w,v->_lst,r->mpool,r->lpool}); out=NeoScriptInternal::listR(&r->lpool->back()); return true; }
bool MapReader::getArray(StringView key, ArrayView& out) const { const MapReaderImpl* r=static_cast<const MapReaderImpl*>(m_impl); ValueRef v=MapFind(r,key); if(!v||v.GetType()!=VAR_ARRAY||!v->_array) return false; out=NeoScriptInternal::arrayV(v->_array); return true; }

int ListReader::count() const { return static_cast<const ListReaderImpl*>(m_impl)->list->GetCount(); }
ValueType ListReader::type(int index) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); return v?VarTypeToValueType(v):ValueType::None; }
bool ListReader::isNull(int index) const { ValueRef v=static_cast<const ListReaderImpl*>(m_impl)->list->GetValue(index); return v && v.GetType()==VAR_NONE; }
bool ListReader::isNativeObject(int index) const { ValueRef v=static_cast<const ListReaderImpl*>(m_impl)->list->GetValue(index); return v && v.GetType()==VAR_FP_NATIVE; }
bool ListReader::getInt(int index, int64_t& out) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); if(!v) return false; out=r->w->PopInt(v); return true; }
bool ListReader::getFloat(int index, double& out) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); if(!v) return false; out=static_cast<double>(r->w->PopFloat(v)); return true; }
bool ListReader::getBool(int index, bool& out) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); if(!v) return false; out=r->w->PopBool(v); return true; }
bool ListReader::getString(int index, StringView& out) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); if(!v||v.GetType()!=VAR_STRING) return false; out=StringView(v->_str->_str); return true; }
bool ListReader::getVec(int index, float out[4]) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); if(!v) return false; ReadVec(v,out); return v.IsVector(); }
bool ListReader::getVec(int index, float* out, int dimension) const { return m_impl && ReadVecN(static_cast<const ListReaderImpl*>(m_impl)->list->GetValue(index),out,dimension); }
bool ListReader::getMap(int index, MapReader& out) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); if(!v||v.GetType()!=VAR_MAP||!v->_tbl) return false; r->mpool->push_back(MapReaderImpl{r->w,v->_tbl,r->mpool,r->lpool}); out=NeoScriptInternal::mapR(&r->mpool->back()); return true; }
bool ListReader::getList(int index, ListReader& out) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); if(!v||v.GetType()!=VAR_LIST||!v->_lst) return false; r->lpool->push_back(ListReaderImpl{r->w,v->_lst,r->mpool,r->lpool}); out=NeoScriptInternal::listR(&r->lpool->back()); return true; }
bool ListReader::getArray(int index, ArrayView& out) const { const ListReaderImpl* r=static_cast<const ListReaderImpl*>(m_impl); ValueRef v=r->list->GetValue(index); if(!v||v.GetType()!=VAR_ARRAY||!v->_array) return false; out=NeoScriptInternal::arrayV(v->_array); return true; }

ArrayElementType ArrayView::elementType() const
{
    const ArrayInfo* a=static_cast<const ArrayInfo*>(m_impl);
    if (!a) return ArrayElementType::Bool;
    switch (a->_elementType)
    {
    case NeoArrayElementType::Bool:  return ArrayElementType::Bool;
    case NeoArrayElementType::Int:   return ArrayElementType::Int;
    case NeoArrayElementType::Float: return ArrayElementType::Float;
    case NeoArrayElementType::Vector2: return ArrayElementType::Vector2;
    case NeoArrayElementType::Vector3: return ArrayElementType::Vector3;
    case NeoArrayElementType::Vector4: return ArrayElementType::Vector4;
    case NeoArrayElementType::Int32: return ArrayElementType::Int32;
    case NeoArrayElementType::Float32: return ArrayElementType::Float32;
    }
    return ArrayElementType::Bool;
}
int ArrayView::count() const { const ArrayInfo* a=static_cast<const ArrayInfo*>(m_impl); return a?a->_count:0; }
uint8_t* ArrayView::boolBits() const { ArrayInfo* a=const_cast<ArrayInfo*>(static_cast<const ArrayInfo*>(m_impl)); return a&&a->_elementType==NeoArrayElementType::Bool?a->BoolBits():nullptr; }
int64_t* ArrayView::ints() const { ArrayInfo* a=const_cast<ArrayInfo*>(static_cast<const ArrayInfo*>(m_impl)); return a&&a->_elementType==NeoArrayElementType::Int?reinterpret_cast<int64_t*>(a->IntData()):nullptr; }
double* ArrayView::floats() const { ArrayInfo* a=const_cast<ArrayInfo*>(static_cast<const ArrayInfo*>(m_impl)); return a&&a->_elementType==NeoArrayElementType::Float?reinterpret_cast<double*>(a->FloatData()):nullptr; }
int32_t* ArrayView::ints32() const { ArrayInfo* a=const_cast<ArrayInfo*>(static_cast<const ArrayInfo*>(m_impl)); return a&&a->_elementType==NeoArrayElementType::Int32?a->Int32Data():nullptr; }
float* ArrayView::floats32() const { ArrayInfo* a=const_cast<ArrayInfo*>(static_cast<const ArrayInfo*>(m_impl)); return a&&a->_elementType==NeoArrayElementType::Float32?a->Float32Data():nullptr; }
int ArrayView::vectorDimension() const { const ArrayInfo* a=static_cast<const ArrayInfo*>(m_impl); return a?a->VectorDimension():0; }
bool ArrayView::getVec(int index, float out[4]) const
{
    const ArrayInfo* a = static_cast<const ArrayInfo*>(m_impl);
    if (!out) return false;
    std::fill_n(out, 4, 0.0f);
    if (!a || !a->VectorDimension() || !a->IsValidIndex(index)) return false;
    a->VectorAt(index).CopyVectorComponents(out);
    return true;
}
bool ArrayView::getVec(int index, float* out, int dimension) const
{
    auto* a=static_cast<const ArrayInfo*>(m_impl);
    if (!out || dimension < 2 || dimension > 4 || !a || a->VectorDimension() < dimension || !a->IsValidIndex(index)) return false;
    return ReadVecN(a->VectorAt(index), out, dimension);
}
bool ArrayView::setVec(int index, const float* components, int dimension) const
{
    ArrayInfo* a = const_cast<ArrayInfo*>(static_cast<const ArrayInfo*>(m_impl));
    return a && a->SetVectorComponents(index, components, dimension);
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
Invocation& Invocation::argVec2(float x, float y) { if (InvArmed(m_impl,m_seq)) { auto* i=Inv(m_impl); i->callArgs.emplace_back(); i->worker->Var_SetVec2(&i->callArgs.back(),x,y); } return *this; }
Invocation& Invocation::argVec4(float x, float y, float z, float w) { if (InvArmed(m_impl,m_seq)) { auto* i=Inv(m_impl); i->callArgs.emplace_back(); i->worker->Var_SetVec4(&i->callArgs.back(),x,y,z,w); } return *this; }
Invocation& Invocation::argVec3(float x, float y, float z) { if (InvArmed(m_impl, m_seq)){ InstanceRec* i=Inv(m_impl); i->callArgs.emplace_back(); i->worker->Var_SetVec3(&i->callArgs.back(), x, y, z); } return *this; }
Invocation& Invocation::argObject(ObjectType type, void* userData)
{
    // 바인딩된 네이티브 객체를 인자 슬롯(callArgs)에 VAR_MAP 으로 바인딩(구 neo_globalinterface2 arg 대체).
    if (InvArmed(m_impl, m_seq))
    {
        InstanceRec* i = Inv(m_impl);
        const RegisteredObject* ro = static_cast<const RegisteredObject*>(NeoScriptInternal::objImpl(type));
        i->callArgs.emplace_back();
        ValueRef pVar = &i->callArgs.back();
        if (ro && i->runtime && i->worker->ResetVarType(pVar, VAR_FP_NATIVE))
        {
            auto bind = i->runtime->AcquireNestedBinding(i->handle, ro, userData);
            if (bind)
                NeoVMSystem::RegisterTableCallBack(pVar, bind.get(),
                    (ro->method)   ? &MethodTrampoline   : nullptr,
                    (ro->property) ? &PropertyTrampoline : nullptr, ro, userData, bind);
        }
    }
    return *this;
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
    BoundaryValue closure = inst->callClosure;
    inst->callClosure = BoundaryValue();
    NeoHostCallBegin begin = w->BeginHostCall();
    const bool nested = begin == NeoHostCallBegin::Nested;
    int execStatus = NEOEXEC_ERROR;
    BoundaryValue completedResult;
    if (begin == NeoHostCallBegin::Acquired || nested)
    {
        if (nested && (timeoutMs >= 0 || budget > 0))
        {
            inst->runtime->NativeFail(inst->handle, 1, "time-limited execution is not allowed during synchronous native-to-script calls");
        }
        else
        {
            if (!nested)
            {
                w->SetTimeout(timeoutMs, NEO_DEFAULT_CHECKOP);
                inst->SetExecutionBudget(budget);
            }
            if (nested) w->BeginNestedScriptCall();
            execStatus = w->RunHostCall(fid, args, closure.GetType() == VAR_CLOSURE ? &closure : nullptr, &completedResult);
            if (nested) w->EndNestedScriptCall();
        }
    }
    w->ReleaseArgs(args);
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
    if (closure.GetType() == VAR_CLOSURE) w->Var_Release(&closure);
    inst->resultSeq = m_seq;
    if (execStatus == NEOEXEC_SUSPENDED)
    {
        inst->runtime->FlushPendingCall(inst);
        inst->callStatus = RunStatus::Suspended;
        inst->suspendedHostCall = true;
        inst->suspendedResultOwnerAlive = true;
        inst->suspendedSeq = m_seq;
        inst->suspendedNested = false;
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
        inst->pendingNested = false;
        inst->pendingSeq = m_seq;
    }
    return inst->callStatus;
}
RunStatus Invocation::status() const { return m_impl && Inv(m_impl)->resultSeq == m_seq ? Inv(m_impl)->callStatus : RunStatus::Failed; }
const Error& Invocation::error() const
{
    static const Error empty;
    return m_impl && Inv(m_impl)->resultSeq == m_seq ? Inv(m_impl)->callError : empty;   // InstanceRec 소유 스냅샷(비파괴)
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
void Invocation::retVec(float out[4]) const { ReadVec(InvReturn(m_impl,m_seq), out); }
bool Invocation::retVec(float* out, int dimension) const { return ReadVecN(InvReturn(m_impl,m_seq),out,dimension); }
bool Invocation::retMap(MapReader& out) const
{
    if(!m_impl) return false; InstanceRec* i=Inv(m_impl); ValueRef rv=InvReturn(m_impl,m_seq);
    if(!rv||rv.GetType()!=VAR_MAP||!rv->_tbl) return false;
    i->readMapPool.push_back(MapReaderImpl{ i->worker, rv->_tbl, &i->readMapPool, &i->readListPool });
    out = NeoScriptInternal::mapR(&i->readMapPool.back()); return true;
}
bool Invocation::retList(ListReader& out) const
{
    if(!m_impl) return false; InstanceRec* i=Inv(m_impl); ValueRef rv=InvReturn(m_impl,m_seq);
    if(!rv||rv.GetType()!=VAR_LIST||!rv->_lst) return false;
    i->readListPool.push_back(ListReaderImpl{ i->worker, rv->_lst, &i->readMapPool, &i->readListPool });
    out = NeoScriptInternal::listR(&i->readListPool.back()); return true;
}
bool Invocation::retArray(ArrayView& out) const
{
    if(!m_impl) return false; ValueRef rv=InvReturn(m_impl,m_seq);
    if(!rv||rv.GetType()!=VAR_ARRAY||!rv->_array) return false;
    out = NeoScriptInternal::arrayV(rv->_array); return true;
}

// 안전 반환: 스칼라를 값으로 스냅샷 → 컨텍스트 즉시 반납(리더 안 남김). Invocation 수명/다음 Call 과 무관.
bool CallResult::asVec(float* out, int dimension) const noexcept
{
    const int actual=m_type==ValueType::Vec2?2:m_type==ValueType::Vec3?3:m_type==ValueType::Vec4?4:0;
    if (!out || dimension < 2 || dimension > 4 || actual < dimension) return false;
    std::memmove(out,m_f,size_t(dimension)*sizeof(float)); return true;
}

CallResult Invocation::invokeR()
{
    CallResult r;
    r.status = invoke();                     // 실행(+hostCallPending)
    if (m_impl)
    {
        InstanceRec* i = Inv(m_impl);
        // Completed 일 때만 반환 슬롯을 스냅샷한다. 실패면 CallResult 는 기본값(type None, 0/빈) 유지 →
        // asInt()==0 / asString()=="" 등 접근자의 무효값이 나온다(실패했는데 이전 성공 호출 값이 새는 것 방지).
        ValueRef rv = (r.status == RunStatus::Completed) ? InvReturn(m_impl,m_seq) : nullptr;
        if (rv)
        {
            ValueType vt = VarTypeToValueType(rv);
            if (vt == ValueType::String)
                NeoScriptInternal::setResult(r, vt, 0, nullptr, StringView(rv->_str->_str));
            else
            {
                ValueRef vector = nullptr; int64_t iv = 0; double scalar = 0;
                switch (vt)
                {
                case ValueType::Bool:  iv = i->worker->PopBool(rv) ? 1 : 0; scalar = static_cast<double>(iv); break;
                case ValueType::Int:   iv = i->worker->PopInt(rv);          scalar = static_cast<double>(iv); break;
                case ValueType::Float: scalar = i->worker->PopFloat(rv); iv = NeoFloatToInt(scalar); break;
                case ValueType::Vec2: case ValueType::Vec3: case ValueType::Vec4: vector = rv; scalar = rv.VectorComponent(0); break;
                default: break; // None/Map/List → 스칼라 없음
                }
                NeoScriptInternal::setResult(r, vt, iv, vector, StringView(), scalar);
            }
        }
        if (i->pendingSeq == m_seq) i->runtime->FlushPendingCall(i);     // 스냅샷 완료 → 컨텍스트 즉시 반납
    }
    return r;
}

// 안전 반환: 컬렉션을 콜백 스코프 안에서만 읽게 강제 → 콜백 종료 시 컨텍스트 반납(리더 무효화).
RunStatus Invocation::invokeReadMapImpl(void* ctx, void(*cb)(void*, MapReader))
{
    RunStatus st = invoke();                 // 실행(+hostCallPending: 컨텍스트 살아있음)
    if (m_impl)
    {
        InstanceRec* i = Inv(m_impl);
        // 실패(Completed 아님)면 콜백을 호출하지 않는다(반환 슬롯에 남은 이전 성공 호출의 map 누출 방지).
        ValueRef rv = (st == RunStatus::Completed) ? InvReturn(m_impl,m_seq) : nullptr;
        if (cb && rv && rv.GetType() == VAR_MAP && rv->_tbl)
        {
            i->readMapPool.clear(); i->readListPool.clear();
            i->readMapPool.push_back(MapReaderImpl{ i->worker, rv->_tbl, &i->readMapPool, &i->readListPool });
            cb(ctx, NeoScriptInternal::mapR(&i->readMapPool.back())); // 컨텍스트 살아있는 스코프에서만
        }
        if (i->pendingSeq == m_seq) i->runtime->FlushPendingCall(i);     // 콜백 종료 → 반납
    }
    return st;
}

RunStatus Invocation::invokeReadListImpl(void* ctx, void(*cb)(void*, ListReader))
{
    RunStatus st = invoke();
    if (m_impl)
    {
        InstanceRec* i = Inv(m_impl);
        // 실패(Completed 아님)면 콜백을 호출하지 않는다(반환 슬롯에 남은 이전 성공 호출의 list 누출 방지).
        ValueRef rv = (st == RunStatus::Completed) ? InvReturn(m_impl,m_seq) : nullptr;
        if (cb && rv && rv.GetType() == VAR_LIST && rv->_lst)
        {
            i->readMapPool.clear(); i->readListPool.clear();
            i->readListPool.push_back(ListReaderImpl{ i->worker, rv->_lst, &i->readMapPool, &i->readListPool });
            cb(ctx, NeoScriptInternal::listR(&i->readListPool.back()));
        }
        if (i->pendingSeq == m_seq) i->runtime->FlushPendingCall(i);
    }
    return st;
}

RunStatus Invocation::invokeReadArrayImpl(void* ctx, void(*cb)(void*, ArrayView))
{
    RunStatus st = invoke();
    if (m_impl)
    {
        InstanceRec* i = Inv(m_impl);
        ValueRef rv = (st == RunStatus::Completed) ? InvReturn(m_impl,m_seq) : nullptr;
        if (cb && rv && rv.GetType() == VAR_ARRAY && rv->_array)
            cb(ctx, NeoScriptInternal::arrayV(rv->_array));
        if (i->pendingSeq == m_seq) i->runtime->FlushPendingCall(i);
    }
    return st;
}

//==============================================================================
// 트램폴린 — 공개 NativeMethod/NativeProperty ↔ 내부 Neo_NativeFunction/Property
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
static bool PropertyTrampoline(INeoVMWorker* N, void* pUserData, const VMString* pStr, ValueRef p, bool get)
{
    ObjectBinding* b = static_cast<ObjectBinding*>(pUserData);
    if (!b || !b->obj || !b->obj->property) return false;
    InstanceRec* source = BindingInstance(b); if (!source) return false;
    BindingCallbackScope scope(source);
    CallContextImpl impl;
    impl.worker = N;
    impl.runtime = static_cast<IRuntime*>(b->runtime);
    impl.instance = b->handle;
    impl.bindingUserData = b->userData;
    impl.instanceUserData = source->instanceUserData;
    impl.propertyVar = p;          // get: retX 가 p 에 씀 / set: argX(0) 가 p 를 읽음
    impl.propertyIsArg = !get;
    impl.argCount = get ? 0 : 1;
    CallContext ctx = NeoScriptInternal::ctx(&impl);
    return b->obj->property(ctx, VmName(pStr), get);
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
static void ToPublicVars(const std::vector<NeoDebugVariable>& src, std::vector<DebugVariable>& dst)
{
    dst.clear(); dst.reserve(src.size());
    for (const NeoDebugVariable& v : src)
    {
        DebugVariable o; o.name = v.name; o.type = v.type; o.value = v.value; o.scope = v.scope;
        ToPublicVars(v.children, o.children);
        dst.push_back(std::move(o));
    }
}

class DebuggerImpl final : public IDebugger
{
public:
    explicit DebuggerImpl(RuntimeImpl* rt) : m_rt(rt) { m_adapter.owner = this; }

    void SetListener(IDebugListener* listener) override
    {
        m_user = listener;
        for (auto& kv : m_rt->m_workerHandle)               // 현재 모든 워커에 어댑터 설치/해제
            kv.first->DebugSetListener(listener ? &m_adapter : nullptr);
    }
    void SetBreakpoints(InstanceHandle inst, Span<const DebugBreakpoint> bps) override
    {
        INeoVMWorker* w = worker(inst); if (!w) return;
        if (m_user) w->DebugSetListener(&m_adapter);        // 이 워커에 아직 미설치면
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
        ToPublicVars(src, out);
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
NeoCore::CollectionStats ReadCollectionStats(NeoScript::IRuntime& runtime)
{
    return static_cast<NeoScript::RuntimeImpl&>(runtime).CollectionStats();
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

void ReadVector(const NeoScript::CallContext& context, std::size_t index, float out[4])
{
    // 차원과 값 타입은 정적 서명에서 확정된다. 동적 변환 없이 재진입 전에 성분을 복사한다.
    Argument(context, index).CopyVectorComponents(out);
}

// 디버거의 전역 보기는 정지한 프레임의 파일에 선언된 전역만 보여 준다. 파일 번호마다 그 파일의 전역 슬롯 목록을 만든다.
// 선언 줄은 합친 소스의 줄이므로 묶음의 줄 표로 파일을 찾는다.
static bool BindDebugGlobals(NeoScript::CNeoVMProgram& program, const std::vector<std::string>& sourceNames,
    const NeoCore::ModuleBundle& bundle)
{
    if (program.debugGlobalDeclarationLines.empty()) return true;
    std::unique_ptr<NeoScript::DebugModuleGlobals> globals(new NeoScript::DebugModuleGlobals);
    globals->slots.resize(sourceNames.size());
    std::unordered_map<std::string, std::size_t> files;
    for (std::size_t i = 0; i < sourceNames.size(); ++i) files.emplace(sourceNames[i], i);
    for (const auto& declaration : program.debugGlobalDeclarationLines)
    {
        const int line = declaration.second;
        if (line <= 0 || static_cast<std::size_t>(line) > bundle.lines.size()) return false;
        const auto file = files.find(bundle.lines[line - 1].sourceName.str());
        if (file == files.end()) return false;
        globals->slots[file->second].push_back(declaration.first);
    }
    program.debugModuleGlobals = std::move(globals);
    return true;
}

bool BindDebugSources(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program,
    const std::vector<std::string>& sourceNames, const NeoCore::ModuleBundle& bundle)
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
    if (!BindDebugGlobals(*record->program, sourceNames, bundle)) return false;
    record->sourceNames = std::make_shared<const std::vector<std::string>>(sourceNames);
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
        const auto* layout = NeoScript::FindSlotLayout(record->program->globalStorage, static_cast<short>(slot));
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
