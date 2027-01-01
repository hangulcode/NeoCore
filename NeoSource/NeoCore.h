#pragma once
#include "NeoCoreGC.h"

#include "NeoCoreOptions.h"
#include "NeoCoreDiagnostics.h"
#include "NeoCoreProfile.h"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace NeoCore
{

class HostBindings;
class Program;
class Instance;
class Debugger;
struct ObjectHandle;

// 두 성분을 VM 한 슬롯에 순서대로 보관한다.
using Vector2ArrayElement = std::array<float, 2>;
static_assert(sizeof(Vector2ArrayElement) == 2 * sizeof(float), "Vector2 array stride");

// 배열 전송용이다. 네 번째 칸을 항상 0으로 유지해 VM과 배열 전체를 한 번에 복사한다.
class alignas(16) Vector3ArrayElement
{
public:
    Vector3ArrayElement(float x = 0, float y = 0, float z = 0) : data_{x, y, z, 0} {}
    float X() const { return data_[0]; }
    float Y() const { return data_[1]; }
    float Z() const { return data_[2]; }
private:
    float data_[4];
};
static_assert(sizeof(Vector3ArrayElement) == 4 * sizeof(float), "Vector3 array stride");

// 성분은 xyzw 순서다. 배열 전송 시 네 칸 모두 값으로 사용한다.
using Vector4ArrayElement = std::array<float, 4>;
static_assert(sizeof(Vector4ArrayElement) == 4 * sizeof(float), "Vector4 array stride");

struct Error
{
    std::string message;
    std::string sourceName;
    int line = 0;
    int column = 0;
    std::vector<CompileDiagnostic> diagnostics;
    std::vector<RuntimeStackFrame> stackTrace;
    bool stackTruncated = false;
    bool ok() const { return message.empty(); }
};

// 호스트 경계에서만 쓰는 소유 값이다. VM의 변수 배치나 동적 컴파일 API를 노출하지 않는다.
class Scalar
{
public:
    enum class Kind { Void, Int, Float, Bool, String, Null, Vector2, Vector3, Vector4, Quaternion, Object,
        List, Map, Set, Array, Function, Struct };
    Scalar() = default;
    static Scalar Int(std::int64_t value);
    static Scalar Float(double value);
    static Scalar Bool(bool value);
    static Scalar String(const std::string& value);
    static Scalar Null();
    static Scalar Vector(Kind kind, const float* components);
    static Scalar Object(const std::string& typeName, std::uint64_t id);
    Kind kind() const { return kind_; }
    std::int64_t asInt() const;
    double asFloat() const;
    bool asBool() const;
    const std::string& asString() const;
    const float* asVector() const;
    std::uint64_t asObject() const;
    const std::string& objectType() const;
    std::string typeName() const;
    std::size_t Count() const;
    Scalar At(std::size_t index) const;
    Scalar KeyAt(std::size_t index) const;
    Scalar Get(const Scalar& key) const;
    bool Contains(const Scalar& key) const;
    void Set(std::size_t index, const Scalar& value) const;
    void Put(const Scalar& key, const Scalar& value) const;
    void Append(const Scalar& value) const;
    bool Remove(const Scalar& key) const;
    void Resize(std::size_t count) const;
    void Reserve(std::size_t capacity) const;
    void RemoveAt(std::size_t index) const;
    void ReadArray(std::int64_t* output, std::size_t count, std::size_t offset = 0) const;
    void ReadArray(double* output, std::size_t count, std::size_t offset = 0) const;
    void ReadArray(std::int32_t* output, std::size_t count, std::size_t offset = 0) const;
    void ReadArray(float* output, std::size_t count, std::size_t offset = 0) const;
    void ReadArray(Vector2ArrayElement* output, std::size_t count, std::size_t offset = 0) const;
    void ReadArray(Vector3ArrayElement* output, std::size_t count, std::size_t offset = 0) const;
    void ReadArray(Vector4ArrayElement* output, std::size_t count, std::size_t offset = 0) const;
    void WriteArray(const std::int64_t* input, std::size_t count, std::size_t offset = 0) const;
    void WriteArray(const double* input, std::size_t count, std::size_t offset = 0) const;
    void WriteArray(const std::int32_t* input, std::size_t count, std::size_t offset = 0) const;
    void WriteArray(const float* input, std::size_t count, std::size_t offset = 0) const;
    void WriteArray(const Vector2ArrayElement* input, std::size_t count, std::size_t offset = 0) const;
    void WriteArray(const Vector3ArrayElement* input, std::size_t count, std::size_t offset = 0) const;
    void WriteArray(const Vector4ArrayElement* input, std::size_t count, std::size_t offset = 0) const;
    void Clear() const;
    bool SameStorage(const Scalar& other) const;
    // Clone은 외부 컬렉션을 복사하고 Retain은 같은 컬렉션을 가리킨다. 구조체는 둘 다 값으로 복사한다.
    Scalar Clone() const;
    Scalar Retain() const;
private:
    friend struct BoundaryAccess;
    friend class Program;
    friend class Instance;
    struct BoundValue;
    Kind kind_ = Kind::Void;
    std::int64_t integer_ = 0;
    double number_ = 0;
    std::string string_;
    float vector_[4] = {};
    std::uint64_t object_ = 0;
    std::shared_ptr<BoundValue> bound_;
};

// 모든 런타임을 합산한 프로세스 전역 진단 값이다. 프로그램 하나의 사용량이 아니다.
struct AllocationStats
{
    std::int32_t strings = 0;
    std::int32_t maps = 0;
    std::int32_t lists = 0;
    std::int32_t sets = 0;
    std::int32_t coroutines = 0;
    std::int32_t modules = 0;
    std::int32_t asyncs = 0;
    std::int32_t vectors = 0;
    std::int32_t arrays = 0;
    std::int32_t closures = 0;
    std::int64_t bufferBytes = 0;
    std::int64_t poolBytes = 0;
    std::int64_t stringIdleBytes = 0;
};
AllocationStats GetAllocationStats();
// 로그 연결은 프로세스 전체에 적용된다. 작업 스레드 여러 개에서 동시에 호출될 수 있으므로
// 공유 데이터를 동기화하고 모든 작업이 멈춘 뒤에만 연결을 변경한다.
void SetLogHandler(void (*print)(const char*), void (*error)(const char*));

enum class ExecutionStatus { Completed, Suspended, Failed };

struct Result
{
    Error error;
    Scalar value;
    ExecutionStatus status = ExecutionStatus::Completed;
    bool suspended() const { return status == ExecutionStatus::Suspended; }
    bool ok() const { return error.ok(); }
};

// 런타임 하나가 고정된 호스트 계약과 여러 프로그램의 VM 자원을 공유한다.
// 같은 런타임에 속한 프로그램과 인스턴스는 한 스레드에서 사용한다.
class Runtime
{
public:
    static std::unique_ptr<Runtime> Create(Error& error, const RuntimeOptions& options = RuntimeOptions());
    static std::unique_ptr<Runtime> Create(const HostBindings& bindings, Error& error,
        const RuntimeOptions& options = RuntimeOptions());
    // 사용 가능 여부는 코드 한 페이지의 생성·발행까지 검사하므로 시작할 때만 조회한다.
    static bool IsJitAvailable();
    bool IsJitEnabled() const;
    // 코드 생성 실패만 기록한다. 런타임 수명이 보장되면 제어 스레드에서도 읽을 수 있다.
    bool HasJitFailure() const;
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    std::unique_ptr<Program> Compile(const std::string& source, Error& error,
        const std::string& sourceName = "<source>", bool debug = false,
        const CompileOptions& options = CompileOptions());
    // 기본 인스턴스 없이 코드만 준비한다. 전역 변수는 CreateInstance에서 초기화한다.
    // 실행·재개·프로파일링은 돌려받은 인스턴스에서 수행한다.
    std::unique_ptr<Program> Prepare(const std::string& source, Error& error,
        const std::string& sourceName = "<source>", bool debug = false,
        const CompileOptions& options = CompileOptions());
    bool CompileImage(const std::string& source, std::vector<std::uint8_t>& image, Error& error,
        const std::string& sourceName = "<source>", bool debug = false, const CompileOptions& options = CompileOptions());
    std::unique_ptr<Program> LoadImage(const std::vector<std::uint8_t>& image,
        Error& error, const CompileOptions& options = CompileOptions());
    // 반환 포인터는 인스턴스를 소유하지 않는다. 파괴될 수 있는 호출을 거치면 ID로 다시 찾는다.
    Instance* FindInstance(std::uint64_t id) const;
    Debugger* GetDebugger();
    // 모든 인스턴스의 갱신이 끝나면 공유 런타임에서 프레임당 한 번 호출한다.
    // 할당과 미처리 작업이 연속으로 순증하면 다음 실행 복귀 시 한 번 전체 회수할 수 있다.
    // 이때 시간 제한은 적용하지 않으며 일반 회수에서 학습한 처리량은 유지한다.
    // 먼저 순환 참조와 지연 파괴를 처리하고, 이번에 비게 된 풀 페이지까지 검사한다.
    // 기본 호출은 작업량과 페이지 예산을 각각 적용한다. true는 남은 작업을 끝내고
    // 보유 시간과 예산에 관계없이 빈 페이지를 모두 반환한다. 살아 있는 값은 유지한다.
    void CollectGarbage(bool force = false);
    // CollectGarbage(false)와 같은 자동 회수를 진행하고 이번 호출의 처리량을 반환한다.
    // 남은 시간(마이크로초)은 추가 작업에만 쓴다. 0이면 시계 없이 기본 작업만 한다.
    FrameCollectionStats CollectGarbageForFrame(std::uint32_t availableMicros = 0);
    CollectionStats GetCollectionStats() const;
    // 기존 수집 작업 통계와 별도로 객체 종류별 생성·반환·해제 대기 수를 조회한다.
    ObjectStats GetObjectStats() const;
    // 기본 false. true면 마지막 참조를 놓은 목록, 맵, 집합, 셀, 클로저와 소유 참조가 있는
    // 구조체를 다음 수집 때 나눠 해제한다. 소유 참조가 없는 구조체는 즉시 반환한다.
    // 이후 false로 바꿔도 이미 쌓인 대기열은 남는다. 즉시 끝내려면 CollectGarbage(true).
    void SetDeferredDestruction(bool enabled);
    void SetEmptyPageHoldSeconds(float seconds);
    void SetTrimPagesPerCall(int pages);
private:
    std::int64_t CollectCycles(bool force);
    std::int64_t TrimMemory(bool force);
    friend class Program;
    friend class Instance;
    friend class Debugger;
    friend struct ConsoleCompileAccess;
    struct Impl;
    explicit Runtime(std::shared_ptr<Impl> impl);
    std::unique_ptr<Program> CompileSource(const std::string& source, Error& error,
        const std::string& sourceName, bool debug, const CompileOptions& options, bool instancesOnly);
    static std::unique_ptr<Runtime> CreateImpl(const HostBindings* bindings, Error& error,
        const RuntimeOptions& options);
    std::shared_ptr<Impl> impl_;
};

// 컴파일 결과와 바인딩 메타데이터를 공유한다. 각 인스턴스의 전역 값과 실행 상태는 독립적이다.
// 같은 런타임에 속한 인스턴스는 한 스레드에서 순서대로 실행한다.
class Program
{
public:
    static std::unique_ptr<Program> Compile(const std::string& source, Error& error,
        const std::string& sourceName = "<source>", bool debug = false,
        const CompileOptions& options = CompileOptions());
    static std::unique_ptr<Program> Compile(const std::string& source, const HostBindings& bindings,
        Error& error, const std::string& sourceName = "<source>", bool debug = false,
        const CompileOptions& options = CompileOptions());
    // 이미지에는 바이트코드와 정적 타입 계약이 함께 들어간다. 호스트 연결과 객체 ID는 저장하지 않는다.
    static bool CompileImage(const std::string& source, std::vector<std::uint8_t>& image, Error& error,
        const std::string& sourceName = "<source>", bool debug = false, const CompileOptions& options = CompileOptions());
    static bool CompileImage(const std::string& source, const HostBindings& bindings, std::vector<std::uint8_t>& image,
        Error& error, const std::string& sourceName = "<source>", bool debug = false,
        const CompileOptions& options = CompileOptions());
    static std::unique_ptr<Program> LoadImage(const std::vector<std::uint8_t>& image,
        Error& error, const CompileOptions& options = CompileOptions());
    static std::unique_ptr<Program> LoadImage(const std::vector<std::uint8_t>& image,
        const HostBindings& bindings, Error& error, const CompileOptions& options = CompileOptions());
    // 동기 로드 중에만 입력을 빌리므로 큰 이미지를 벡터로 복사할 필요가 없다.
    static std::unique_ptr<Program> LoadImage(const std::uint8_t* bytes, std::size_t length,
        const HostBindings& bindings, Error& error, const CompileOptions& options = CompileOptions());
    ~Program();
    JitStats GetJitStats() const;
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;

    std::unique_ptr<Instance> CreateInstance(Error& error);
    // 컴파일은 됐지만 알려야 할 일의 목록. 지금은 디버그 정보에 줄을 적지 못한 파일(65,535 번째 줄 이후에 코드가 있는
    // 파일)을 알린다. 이미지에서 읽은 프로그램은 비어 있다.
    const std::vector<CompileDiagnostic>& CompileWarnings() const;

    // 기본 인스턴스에 위임한다. 전역 코드는 생성·Reset 후 한 번만 실행하며 중단되면 Resume으로 이어 간다.
    Result Run();
    Result Run(const ExecutionLimits& limits);
    // Call의 제한은 요청한 함수에만 적용한다. 선행 전역 코드도 제한하려면 먼저 Run(limits)를 완료한다.
    Result Call(const std::string& name, const std::vector<Scalar>& arguments = {},
        const ExecutionLimits& limits = ExecutionLimits());
    Result Resume(double deltaTime = 0.0, std::uint32_t instructionBudget = 0);
    bool IsSuspended() const;
    bool IsExecuting() const;
    bool Cancel(Error& error);
    bool Reset(Error& error);
    bool SetProfiling(bool enabled, Error& error);
    bool ResetProfile(Error& error);
    ProfileSnapshot ReadProfile() const;
    Scalar CreateValue(const std::string& typeName, Error& error);
    Scalar CreateValue(const std::string& typeName, const std::vector<Scalar>& fields, Error& error);
    Scalar FindFunction(const std::string& name, Error& error);
    Scalar ParseJson(const std::string& typeName, const std::string& json, Error& error, bool strictIntegers = true);
    std::string ToJson(const Scalar& value, Error& error, bool sortKeys = false);
    // 전역 객체의 ID만 바꾼다. 다음 멤버 호출에서 호스트가 실제 생존 여부를 검사한다.
    bool SetHostObject(const std::string& name, ObjectHandle object, Error& error);
    // 프로그램이 공유하는 런타임 전체에 적용된다. 프레임마다 Program 또는 Runtime 중
    // 한 곳에서만 호출한다. 씬의 인스턴스와 보관한 값을 놓은 뒤 true로 남은 작업을 끝낸다.
    void CollectGarbage(bool force = false);
    FrameCollectionStats CollectGarbageForFrame(std::uint32_t availableMicros = 0);
    // Runtime의 동일 API에 위임한다. 한 프로그램에서 바꾼 설정은 공유 VM 전체에 적용된다.
    CollectionStats GetCollectionStats() const;
    ObjectStats GetObjectStats() const;
    void SetDeferredDestruction(bool enabled);
    void SetEmptyPageHoldSeconds(float seconds);
    void SetTrimPagesPerCall(int pages);
private:
    std::int64_t CollectCycles(bool force);
    std::int64_t TrimMemory(bool force);
    friend class Runtime;
    friend class Instance;
    friend class Debugger;
    friend struct DebugAccess;
    friend struct ConsoleCompileAccess;
    friend class InstanceJobs;
    struct Impl;
    static std::shared_ptr<Impl> PrepareSource(const std::string& source, Error& error,
        const std::string& sourceName, bool debug, const std::shared_ptr<Runtime::Impl>& runtime, const CompileOptions& options,
        const std::string* privateEntrySource, std::vector<CompileDiagnostic>* unusedWarnings, bool checkOnly = false);
    static std::unique_ptr<Program> CompileImpl(const std::string& source, Error& error,
        const std::string& sourceName, bool debug, const std::shared_ptr<Runtime::Impl>& runtime, const CompileOptions& options,
        const std::string* privateEntrySource = nullptr, std::vector<CompileDiagnostic>* unusedWarnings = nullptr,
        bool checkOnly = false, bool instancesOnly = false);
    static std::unique_ptr<Program> LoadImageImpl(const std::uint8_t* bytes, std::size_t length,
        Error& error, const std::shared_ptr<Runtime::Impl>& runtime, const CompileOptions& options);
    explicit Program(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
    std::unique_ptr<Instance> defaultInstance_;
};

// 객체 ID와 스크립트 전역 값, 대기 중 호출은 인스턴스마다 따로 소유한다.
// Program 객체가 먼저 파괴되어도 생성한 인스턴스는 컴파일 결과를 계속 보유한다.
class Instance
{
public:
    ~Instance();
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;
    // CreateInstance와 Reset은 전역 변수 초기화를 중단 없이 끝낸다. int a=3은 3, int b=F()는 0으로 준비된다.
    // Run은 전역 코드(위 예의 F() 호출과 b 대입 포함)를 실행한다. 인자 없는 Run은 호스트 제한이 없다.
    // 제한에 도달하면 Suspended를 반환한다. Run을 다시 호출해도 재개하지 않으며 완료한 코드를 반복하지 않는다.
    Result Run();
    Result Run(const ExecutionLimits& limits);
    // 첫 Call이 대신 실행하는 전역 코드에는 호스트 제한이 없다. limits는 요청한 함수에만 적용한다.
    // 전역 코드가 중단되면 그 첫 요청만 보관한다. 중단 중 새 Call은 대기열에 넣지 않고 거부한다.
    Result Call(const std::string& name, const std::vector<Scalar>& arguments = {},
        const ExecutionLimits& limits = ExecutionLimits());
    // Run 또는 Call이 중단된 지점부터 재개한다. 시간 제한은 유지하고 명령 수 예산은 새로 지정한다.
    // HTTP wait는 실행 제한 없이도 중단할 수 있다. Resume은 응답을 기다리지 않고 상태만 확인한다.
    // sleep은 실제 경과 시간을 사용한다. deltaTime은 예약된 프레임 시간이며 현재 타이머를 앞당기지 않는다.
    Result Resume(double deltaTime = 0.0, std::uint32_t instructionBudget = 0);
    bool IsSuspended() const;
    bool IsExecuting() const;
    bool Cancel(Error& error);
    bool Reset(Error& error);
    Result Call(const Scalar& function, const std::vector<Scalar>& arguments = {},
        const ExecutionLimits& limits = ExecutionLimits());
    // 생성·Reset 직후에도 접근할 수 있다. 읽기·쓰기는 최상위 코드를 실행하지 않는다.
    // 동적 선언은 Run이 그 선언에 도달할 때 호스트가 미리 쓴 값을 덮어쓴다.
    Result ReadGlobal(const std::string& name);
    Result WriteGlobal(const std::string& name, const Scalar& value);
    bool SetHostObject(const std::string& name, ObjectHandle object, Error& error);
    // ID와 사용자 포인터는 Reset 후에도 유지된다. 지연 이벤트 취소는 호스트가 담당한다.
    std::uint64_t Id() const;
    void SetUserData(void* value);
    void* GetUserData() const;
    bool SetProfiling(bool enabled, Error& error);
    bool ResetProfile(Error& error);
    ProfileSnapshot ReadProfile() const;
private:
    friend class Program;
    friend class Runtime;
    friend class Debugger;
    friend struct DebugAccess;
    friend struct BoundaryAccess;
    friend class InstanceJobs;
    struct Impl;
    explicit Instance(std::unique_ptr<Impl> impl);
    Result Invoke(const std::string& name, const Scalar* function, const std::vector<Scalar>& arguments,
        const ExecutionLimits& limits);
    std::unique_ptr<Impl> impl_;
};

}
