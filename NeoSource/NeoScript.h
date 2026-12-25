#pragma once
#include "NeoHttp.h"
#include "NeoCoreDiagnostics.h"
namespace NeoCore { struct TypedIR; class Runtime; class Program; }
// NeoCore 전용 내부 인터페이스. 컴파일 입력은 타입 검사와 모듈 결합을 마친 소스다.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace NeoScript
{

//------------------------------------------------------------------------------
// C++11 용 문자열 뷰 (std::string_view 대체, C++17 불필요). 소유하지 않는다.
// const char* / std::string 양쪽에서 암시적 생성 → string_view 와 사용감 동일.
//------------------------------------------------------------------------------
class StringView
{
public:
    StringView() noexcept = default;
    StringView(const char* s) noexcept : m_data(s), m_size(s ? std::strlen(s) : 0) {}
    StringView(const char* s, std::size_t n) noexcept : m_data(s), m_size(n) {}
    StringView(const std::string& s) noexcept : m_data(s.c_str()), m_size(s.size()) {}

    const char* data() const noexcept { return m_data; }
    std::size_t size() const noexcept { return m_size; }
    bool empty() const noexcept { return m_size == 0; }
    std::string str() const { return std::string(m_data ? m_data : "", m_size); }

private:
    const char* m_data = nullptr;
    std::size_t m_size = 0;
};

//------------------------------------------------------------------------------
// C++11 용 경량 뷰 (std::span 대체). 소유하지 않는다.
//------------------------------------------------------------------------------
template <typename T>
class Span
{
public:
    constexpr Span() noexcept = default;
    constexpr Span(const T* data, std::size_t size) noexcept : m_data(data), m_size(size) {}
    template <std::size_t N>
    constexpr Span(const T (&arr)[N]) noexcept : m_data(arr), m_size(N) {}
    // vector<A> 에서 생성 — Span<const X> 가 vector<X>(non-const)도 받도록(A* → const X* 변환).
    template <typename A>
    Span(const std::vector<A>& v) noexcept : m_data(v.data()), m_size(v.size()) {}

    constexpr const T* data() const noexcept { return m_data; }
    constexpr std::size_t size() const noexcept { return m_size; }
    constexpr bool empty() const noexcept { return m_size == 0; }
    constexpr const T* begin() const noexcept { return m_data; }
    constexpr const T* end() const noexcept { return m_data + m_size; }
    constexpr const T& operator[](std::size_t i) const noexcept { return m_data[i]; }

private:
    const T* m_data = nullptr;
    std::size_t m_size = 0;
};

//------------------------------------------------------------------------------
// 핸들 — 포인터/refcount 은닉. generation 으로 use-after-free 감지.
//------------------------------------------------------------------------------
struct ProgramHandle
{
    constexpr ProgramHandle() noexcept = default;
    explicit constexpr ProgramHandle(uint32_t value, uint32_t version = 0) noexcept : id(value), generation(version) {}
    uint32_t id = 0;
    uint32_t generation = 0;
    explicit operator bool() const noexcept { return id != 0; }
};

struct InstanceHandle
{
    constexpr InstanceHandle() noexcept = default;
    explicit constexpr InstanceHandle(uint32_t value, uint32_t version = 0) noexcept : id(value), generation(version) {}
    uint32_t id = 0;
    uint32_t generation = 0;
    explicit operator bool() const noexcept { return id != 0; }
};

class FunctionHandle
{
public:
    FunctionHandle() noexcept = default;
    explicit operator bool() const noexcept { return index != UINT32_MAX; }

private:
    FunctionHandle(uint32_t i, uint32_t program, uint32_t generation, uint64_t runtime) noexcept
        : index(i), programId(program), programGeneration(generation), runtimeId(runtime) {}
    uint32_t index = UINT32_MAX;
    uint32_t programId = 0;
    uint32_t programGeneration = 0;
    uint64_t runtimeId = 0;
    friend struct NeoScriptInternal;
};

//------------------------------------------------------------------------------
// 상태 / 에러
//------------------------------------------------------------------------------
enum class RunStatus : uint8_t
{
    Completed,   // 끝까지 실행됨
    Suspended,   // sleep/디버거 등으로 정지 → Resume 필요
    Yielded,     // 코루틴 yield
    Failed,      // 런타임 에러
    Cancelled,   // Cancel 로 실행이 버려짐
};

enum class ValueType : uint8_t
{
    None,
    Bool,
    Int,
    Float,
    String,
    Vec2,
    Vec3,
    Vec4,
    Map,
    List,
    Array,
    Set,
    Function,
    Object,
};

struct Error
{
    // 0=에러 없음. 컴파일 에러는 컴파일러 코드, 런타임 에러는 1(일반) 또는
    // 네이티브가 CallContext::fail(code,...) 로 준 호스트 정의 코드.
    int32_t code = 0;
    std::string message;      // 소유(값) — string_view 는 임시 수명 문제라 값 보관
    std::string sourceName;
    uint32_t line = 0;
    uint32_t column = 0;

    std::vector<NeoCore::RuntimeStackFrame> stackTrace;
    bool stackTruncated = false;

    bool ok() const noexcept { return code == 0; }
};

class CallContext
{
public:
    void* userData() const;
    void* instanceUserData() const;  // InstanceDesc.userData (인스턴스 일반 데이터)
    // 인자 읽기 (zero-copy, VM 슬롯 직접)
    std::size_t argCount() const;
    ValueType   argType(std::size_t i) const;
    StringView  argString(std::size_t i) const;   // VM 문자열 뷰(호출 중 유효)
    // Out 인자 쓰기. 0 이상이면 뒤따르는 ret* 가 반환 슬롯 대신 그 인자의 창 슬롯에 쓴다. -1 로 되돌린다.
    // 호출 뒤에도 남는 슬롯은 컴파일러가 Out 으로 표시한 인자뿐이므로 그 인자에만 쓴다.
    void        selectOutput(int argument);
    // 반환 쓰기 (VM 반환 슬롯 직접)
    void        retInt(int64_t v);
    void        retFloat(double v);
    void        retBool(bool v);
    void        retString(StringView v);
    bool        retVec(const float* components, int dimension);
    bool        retQuat(const float wxyz[4]) { return retVec(wxyz, 4); }
    void        retVec2(float x, float y);
    void        retVec3(float x, float y, float z);
    void        retVec4(float x, float y, float z, float w);
    void        retNull();   // 반환 슬롯을 None 으로(예: 못 찾은 객체 반환)
    void        fail(int32_t code, StringView message);

private:
    friend struct NeoScriptInternal;
    void* m_impl = nullptr;
};

using NativeMethod   = bool (*)(CallContext& ctx, StringView method);
struct NativeObjectDesc
{
    StringView     name;                 // 스크립트 전역명 ("GameObject","Services")
    NativeMethod   method   = nullptr;   // obj.method(args) 디스패처
    void*          userData = nullptr;   // 기본 userData(인스턴스별 미지정 시)
};

//------------------------------------------------------------------------------
// 컴파일 / 인스턴스 / 호출 디스크립터
//------------------------------------------------------------------------------
// 컴파일하는 소스의 줄 하나가 디버그 정보에 남길 위치. file 은 호출자가 정한 소스 파일 번호, line 은 그 파일 안의
// 줄이다. line 이 0 이면 원본 소스에 없는 생성 코드다.
struct DebugSourceLine
{
    uint16_t file = 0;
    uint16_t line = 0;
};

struct CompileDesc
{
    StringView source;
    // 컴파일 진단과, debugSourcePath가 비어 있을 때 디버그 소스 경로에 쓰는 식별자.
    StringView sourceName;
    bool includeDebugInfo = false;
    bool emitAsm = false;   // true 면 컴파일 시 디스어셈블(ASM)을 stdout 으로 덤프(진단용)
    // NeoCore가 타입 검사한 내부 표현식에만 쓰는 컴파일 전용 접두사. 일반 소스는 비워 둔다.
    StringView coreIntrinsicPrefix;
    const NeoCore::TypedIR* coreTypedIR = nullptr;
    // 여러 파일을 합친 소스의 디버그 위치(선택). [n] 은 소스의 n+1 번째 줄이며, 표 밖의 줄은 생성 코드로 본다.
    // 주면 명령마다 소스의 줄 대신 이 표의 (파일, 줄)을 적으므로 줄 한계가 합친 소스가 아니라 파일마다 적용된다.
    Span<const DebugSourceLine> debugSourceLines;
};

struct CompileResult
{
    ProgramHandle program;
    Error error;
};

struct InstanceDesc
{
    void* userData = nullptr;
    bool runGlobalInit = true;   // 생성 시 스크립트 최상위(전역 초기화) 실행
};

struct ResumeDesc
{
    uint32_t instructionBudget = 0;
    float deltaTime = 0.0f;
};

// 호출이 끝난 뒤 반환 슬롯은 이 객체의 수명 안에서만 읽는다.
class Invocation
{
public:
    Invocation() noexcept = default;
    Invocation(Invocation&& o) noexcept : m_impl(o.m_impl), m_seq(o.m_seq) { o.m_impl = nullptr; o.m_seq = 0; }
    Invocation& operator=(Invocation&& o) noexcept;
    Invocation(const Invocation&) = delete;
    Invocation& operator=(const Invocation&) = delete;
    ~Invocation();
    explicit operator bool() const noexcept; // 아직 실행하지 않은 유효한 일회 호출이면 true

    // 인자 push (호출 순서대로)
    Invocation& argInt(int64_t v);
    Invocation& argFloat(double v);
    Invocation& argBool(bool v);
    Invocation& argString(StringView v);
    bool argVec(const float* components, int dimension);
    Invocation& timeout(int32_t ms);
    Invocation& budget(uint32_t ops);

    RunStatus invoke();
    // 직전 호출이 실패하면 이 객체에 진단이 남는다.
    // message = VM 이 조립한 상세("사유 : IP(n), Line(l)" + 스택트레이스), code 는 Error 참고.
    // 이 Invocation 이 소유한 스냅샷이라 TakeLastError() 처럼 소비되지 않고, 다른 인스턴스의
    // 에러와 섞이지도 않는다. (line/column 은 채우지 않는다 — 위치는 message 안에 있다.)
    const Error& error() const;
    ValueType  retType() const;
    int64_t    retInt() const;
    double      retFloat() const;
    bool       retBool() const;
    StringView retString() const;   // zero-copy VM 문자열 뷰
    bool       retVec(float* out, int dimension) const;
private:
    friend struct NeoScriptInternal;
    // 콜백 트램폴린(zero-alloc): void* 로 넘긴 람다 주소를 원래 타입으로 되돌려 호출.
    void* m_impl = nullptr;   // InstanceRec* (인스턴스별 호출 스크래치)
    uint64_t m_seq = 0;       // 이 Invocation 의 호출 시퀀스(소유권 토큰). Call 이 부여, 소멸자가 소유 확인에 사용.
};

//------------------------------------------------------------------------------
// 디버거 — 분리된 선택 인터페이스. Runtime::GetDebugger() 로 취득(없으면 nullptr).
//------------------------------------------------------------------------------
enum class DebugStopReason : uint8_t
{
    Breakpoint,
    Step,
    Pause,
    Exception,
};

struct DebugLocation
{
    int32_t opIndex = -1;
    int32_t file = -1;
    int32_t line = -1;
    int32_t callDepth = 0;
};

struct DebugBreakpoint
{
    int32_t file = -1;
    int32_t line = -1;
};

struct DebugStackFrame
{
    int32_t frameId = 0;
    int32_t functionId = -1;
    std::string functionName;
    int32_t file = -1;
    int32_t line = -1;
    int32_t opIndex = -1;
};

struct DebugVariable
{
    std::string name;
    std::string type;
    std::string value;
    std::vector<DebugVariable> children;
    NeoCore::DebugVariableScope scope = NeoCore::DebugVariableScope::Child;
    std::size_t symbolId = 0;
};

struct IDebugListener
{
    virtual ~IDebugListener() = default;
    virtual void OnStopped(InstanceHandle instance, const DebugLocation& location, DebugStopReason reason) = 0;
};

class IDebugger
{
public:
    virtual ~IDebugger() = default;

    virtual void SetListener(IDebugListener* listener) = 0;
    virtual void SetBreakpoints(InstanceHandle instance, Span<const DebugBreakpoint> breakpoints) = 0;

    virtual void Continue(InstanceHandle instance) = 0;
    virtual void StepInto(InstanceHandle instance) = 0;
    virtual void StepOver(InstanceHandle instance) = 0;
    virtual void StepOut(InstanceHandle instance) = 0;
    virtual void Pause(InstanceHandle instance) = 0;
    virtual bool IsPaused(InstanceHandle instance) = 0;
    // Continue/Step 로 재개 모드를 설정한 뒤(콜백 밖에서) 실행을 다음 정지/종료까지 진행한다.
    virtual RunStatus Run(InstanceHandle instance) = 0;
    // 디버거의 협력형 실행 분할 전용이다. 0이면 분할하지 않는다.
    virtual void SetSliceBudget(InstanceHandle instance, uint64_t budget) = 0;

    virtual void GetStackTrace(InstanceHandle instance, std::vector<DebugStackFrame>& frames) = 0;
    virtual void GetFrameVariables(InstanceHandle instance, int frameId, std::vector<DebugVariable>& vars) = 0;
    virtual bool GetVariable(InstanceHandle instance, int frameId, const std::string& name,
        bool localsOmitted, DebugVariable& value) = 0;

    // 파일별 실행가능 위치(file+line). DAP 처럼 다중 소스에서 라인을 파일로 구분할 때.
    virtual void GetExecutableLocations(ProgramHandle program, std::vector<DebugLocation>& out) = 0;
};

//------------------------------------------------------------------------------
// Runtime 생성 / 인터페이스
//------------------------------------------------------------------------------
struct RuntimeDesc
{
    // 전송은 VM 작업 스레드에서 호출된다. 런타임 종료까지 공유 소유한다.
    std::shared_ptr<IHttpTransport> httpTransport;
    // 정규식 패턴의 UTF-8 바이트 상한이다. 0이면 빈 패턴만 허용한다.
    size_t maxRegexPatternBytes = 16 * 1024;
};

class IRuntime
{
public:
    virtual ~IRuntime() = default;

    //--- 초기 설정 (FreezeBindings 이후 등록 불가) ---
    virtual bool RegisterObject(const NativeObjectDesc& desc) = 0;
    virtual void FreezeBindings() = 0;

    //--- Program (불변 공유 코드) ---
    // 컴파일 = 두 단계로 분리: (1) 소스→바이트코드(빌드 산출물), (2) 바이트코드→Program(실행 가능).
    //   • Compile           : 소스를 곧바로 Program 으로(내부에서 두 단계 수행). "지금 실행" 하는 흔한 경우.
    //   • CompileToBytecode  : 소스를 바이트코드로만. 그 바이트코드를 저장/전송해 뒀다가 LoadProgram 으로 로드.
    //     → "컴파일 결과를 저장하고 싶을 때만" 쓰는 경로(오프라인 캐시/서버 DB 저장). 별도 보관 상태 없음.
    virtual CompileResult Compile(const CompileDesc& desc) = 0;
    // 소스를 바이트코드로 컴파일해 outBytecode 에 채운다(Program 은 만들지 않음). 반환 Error.ok()==성공.
    // 저장한 바이트코드는 나중에 LoadProgram(bytecode) 으로 Program 화한다.
    virtual Error CompileToBytecode(const CompileDesc& desc, std::vector<uint8_t>& outBytecode) = 0;
    virtual ProgramHandle LoadProgram(Span<const uint8_t> bytecode, Error* error = nullptr) = 0;
    virtual void DestroyProgram(ProgramHandle program) = 0;   // 인스턴스 생존 시 refcount 로 지연 해제

    //--- Instance (프로그램별 실행 상태 + 전역변수) ---
    virtual InstanceHandle CreateInstance(ProgramHandle program, const InstanceDesc& desc = {}) = 0;
    virtual void DestroyInstance(InstanceHandle instance) = 0;
    // Invocation 또는 실행 중인 코드가 인스턴스를 쓰는 동안 파괴와 초기화를 거부한다.
    virtual bool CanDestroyInstance(InstanceHandle instance) const = 0;
    virtual bool CanDestroy() const = 0;
    // 인스턴스를 **핸들을 유지한 채** 갓 생성된 상태로 되돌린다(전역변수 초기화 + 바인딩 재구성 +
    // CreateInstance 때의 runGlobalInit 재실행). FindFunction으로 얻은 일반 FunctionHandle은
    // 그대로 유효하다. 호출 중에는 초기화를 거부한다.
    virtual bool ResetInstance(InstanceHandle instance) = 0;
    // CreateInstance(runGlobalInit=false) 로 만든 인스턴스의 최상위(전역 초기화) 코드를 실행.
    // 디버거로 전역 코드에 BP 를 걸려면: CreateInstance(false) → SetBreakpoints → RunGlobalInit.
    // 반환 Completed=완료, Suspended=디버거/sleep 로 정지(Continue/Resume 필요).
    virtual RunStatus RunGlobalInit(InstanceHandle instance) = 0;

    //--- 함수 조회/호출 ---
    virtual FunctionHandle FindFunction(ProgramHandle program, StringView name) const = 0;

    // 호출: Invocation 핸들을 만들어 인자를 VM 슬롯에 직접 쓰고(zero-copy) invoke → 반환을
    // in-place 로 읽는다. owning Value 없음 — 규칙 통일(살아있는 VM객체 위 핸들).
    virtual Invocation Call(InstanceHandle instance, FunctionHandle function) = 0;
    virtual Invocation Call(InstanceHandle instance, StringView functionName) = 0;

    //--- 중단/재개 ---
    virtual RunStatus Resume(InstanceHandle instance, const ResumeDesc& desc = {}) = 0;
    // 정지(sleep/디버거)됐거나 StartSliced 로 진행 중인 실행을 버리고 인스턴스를 Idle 로 되돌린다.
    // 전역변수와 바인딩은 보존된다(초기화까지 하려면 ResetInstance).
    // **실행 중인 인스턴스를 선점하지는 않는다** — 네이티브 콜백 안에서 자기 인스턴스를 Cancel 하면
    // false 를 반환한다(그 경우엔 ctx.fail() 로 실패시킬 것). 슬라이스 사이/정지 상태에서 호출할 것.
    virtual bool Cancel(InstanceHandle instance) = 0;

    // [비동기 네이티브는 지원하지 않는다] 네이티브 호출은 항상 동기 완료다. 스크립트가 오래 걸리는
    // 작업을 기다려야 하면 (1) 스크립트 레벨 async 라이브러리(system.async + async.get/wait)를 쓰거나
    // (2) 호스트가 결과를 폴링해 스크립트 콜백을 Call 하는 형태로 설계할 것.

    //--- 마지막 런타임 에러 (init/call 중 발생). 있으면 true+텍스트, 소비(clear)한다. ---
    virtual bool TakeLastError(StringView& out) = 0;

    //--- 리플렉션 / 디버거 ---
    virtual IDebugger* GetDebugger() = 0;   // 디버그 빌드가 아니면 nullptr

    //--- 메모리 ---
    // 현재 호출에서 객체가 반납된 페이지까지 같은 정책으로 정리한다.
    void CollectGarbage(bool force = false)
    {
        CollectCycles(force);
        TrimMemory(force);
    }

private:
    friend class ::NeoCore::Runtime;
    friend class ::NeoCore::Program;
    // 내부 단계의 결과 단위는 각각 풀 페이지 바이트와 처리한 후보 수다.
    virtual int64_t TrimMemory(bool force) = 0;
    virtual int CollectCycles(bool force) = 0;

public:
    // 빈 페이지 보유 시간(초). 0 이면 스윕이 빈 걸 본 즉시 회수 대상이 된다.
    virtual void SetEmptyPageHoldSeconds(float sec) = 0;
    // CollectGarbage(false) 한 번이 해제할 페이지 수 상한(기본 4). 회수 속도와 프레임당
    // 비용의 트레이드오프 손잡이다 — 크게 하면 빨리 돌려주고, 작게 하면 더 잘게 나눈다.
    // 0 이하면 상한 없음(예전처럼 한 번에 전부).
    virtual void SetTrimPagesPerCall(int pages) = 0;
};

IRuntime* CreateRuntime(const RuntimeDesc& desc = {});
void      DestroyRuntime(IRuntime* runtime);

// 전역 로그 싱크 — 모든 스크립트 print/error(런타임 무관, 컴파일 진단 포함)를 가로챈다.
void SetLogHandler(void (*print)(const char* msg), void (*error)(const char* msg));

} // namespace NeoScript
