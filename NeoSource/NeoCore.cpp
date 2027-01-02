#include "NeoCore.h"
#include "NeoCoreModules.h"
#include "NeoCoreJobs.h"
#include "NeoCoreConsoleAccess.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreScriptHost.h"
#include "NeoCoreImage.h"
#include "NeoCoreDebugAccess.h"
#include "NeoCoreDebugger.h"
#include "NeoCoreHostRuntime.h"
#include "NeoCoreHostBridge.h"
#include "NeoCoreInstanceContext.h"
#include "NeoCoreValueBoundary.h"
#include "NeoScript.h"
#include "NeoStringLimits.h"
#include "NeoJson.h"
#include <stdexcept>
#include <cmath>
#include <limits>
#include <utility>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <set>

namespace NeoCore
{
void SetLogHandler(void (*print)(const char*), void (*error)(const char*))
{ NeoScript::SetLogHandler(print,error); }

std::string NormalizeSourcePath(std::string path, bool lowercasePaths)
{
#ifdef _WIN32
    for (char& ch : path)
    {
        if (ch == '\\') ch = '/';
        else if (lowercasePaths && ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    // 드라이브 문자는 폴더 설정과 관계없이 대소문자를 구분하지 않는다.
    // 편집기의 e:/와 컴파일할 때 지정한 E:/가 같은 소스를 가리키게 한다.
    if (!lowercasePaths && path.size() >= 3 && path[1] == ':' && path[2] == '/' && path[0] >= 'a' && path[0] <= 'z')
        path[0] = static_cast<char>(path[0] - 'a' + 'A');
#else
    (void)lowercasePaths;
#endif
    return path;
}

Scalar Scalar::Int(std::int64_t value) { Scalar s; s.kind_ = Kind::Int; s.integer_ = value; return s; }
Scalar Scalar::Float(double value) { Scalar s; s.kind_ = Kind::Float; s.number_ = value; return s; }
Scalar Scalar::Bool(bool value) { Scalar s; s.kind_ = Kind::Bool; s.integer_ = value; return s; }
Scalar Scalar::String(const std::string& value) { Scalar s; s.kind_ = Kind::String; s.string_ = value; return s; }
Scalar Scalar::Null() { Scalar s; s.kind_ = Kind::Null; return s; }
Scalar Scalar::Vector(Kind kind, const float* components)
{
    if (!components || kind < Kind::Vector2 || kind > Kind::Quaternion)
        throw std::invalid_argument("invalid vector value");
    Scalar value;
    value.kind_ = kind;
    const int count = kind == Kind::Vector2 ? 2 : kind == Kind::Vector3 ? 3 : 4;
    std::copy(components, components + count, value.vector_);
    return value;
}
Scalar Scalar::Object(const std::string& typeName, std::uint64_t id)
{
    if (typeName.empty() || !id) throw std::invalid_argument("native value requires a type and nonzero ID");
    Scalar value;
    value.kind_ = Kind::Object;
    value.string_ = typeName;
    value.object_ = id;
    return value;
}
const float* Scalar::asVector() const
{
    if (kind_ < Kind::Vector2 || kind_ > Kind::Quaternion) throw std::logic_error("NeoCore value is not a vector");
    return vector_;
}
std::uint64_t Scalar::asObject() const
{
    if (kind_ != Kind::Object) throw std::logic_error("NeoCore value is not a native object");
    return object_;
}
const std::string& Scalar::objectType() const
{
    if (kind_ != Kind::Object) throw std::logic_error("NeoCore value is not a native object");
    return string_;
}
std::int64_t Scalar::asInt() const
{
    if (kind_ != Kind::Int) throw std::logic_error("NeoCore scalar is not int");
    return integer_;
}
double Scalar::asFloat() const
{
    if (kind_ != Kind::Float) throw std::logic_error("NeoCore scalar is not float");
    return number_;
}
bool Scalar::asBool() const
{
    if (kind_ != Kind::Bool) throw std::logic_error("NeoCore scalar is not bool");
    return integer_ != 0;
}
const std::string& Scalar::asString() const
{
    if (kind_ != Kind::String) throw std::logic_error("NeoCore scalar is not string");
    return string_;
}

static Error TranslateError(const NeoScript::Error& backend, const std::string& name);
static bool RegisterJsonFunctions(NeoScript::IRuntime& runtime, std::string& error);

struct Runtime::Impl
{
    NeoScript::IRuntime* runtime = nullptr;
    std::shared_ptr<HostRuntime> host;
    std::shared_ptr<NeoScript::IHttpTransport> httpTransport;
    bool lowercasePaths = true;
    std::unique_ptr<Debugger> debugger;
    std::unordered_map<std::uint64_t, Instance*> instances;
    unsigned executing = 0;
    unsigned debugNotifications = 0;
    std::shared_ptr<IJobExecutor> jobExecutor;
    ~Impl()
    {
        debugger.reset();
        if (runtime) NeoScript::DestroyRuntime(runtime);
    }
};

struct Program::Impl : NeoCoreBackend::ValueDomain
{
    std::shared_ptr<Runtime::Impl> runtimeState;
    CompileOptions jobOptions;
    StaticCompileResult checked;
    ModuleBundle bundle;
    std::string sourceName;
    bool includeDebugInfo = false;
    void FinishSourceMappings();
    bool CompileBackend(Error& error, bool emitAsm, std::vector<std::uint8_t>* bytecode);
    std::vector<CompileDiagnostic> warnings;
    NeoScript::IRuntime* runtime = nullptr;
    NeoScript::ProgramHandle program;
    std::shared_ptr<HostRuntime> host;
    ~Impl()
    {
        if (!runtime) return;
        if (program) runtime->DestroyProgram(program);
    }
    bool BuildDebugSources(std::vector<NeoScript::DebugSourceLine>* sourceLines,
        std::vector<CompileDiagnostic>* lineWarnings, Error& error);
    Error BackendError(const std::string& message)
    {
        Error error;
        error.sourceName = sourceName;
        error.message = message;
        return error;
    }
};

static Result Failure(const std::string& message, const std::string& source)
{
    Result result;
    result.status = ExecutionStatus::Failed;
    result.error.message = message;
    result.error.sourceName = source;
    return result;
}

struct Instance::Impl
{
    explicit Impl(std::shared_ptr<Program::Impl> shared)
        : module(std::move(shared)), checked(module->checked), sourceName(module->sourceName), runtime(module->runtime), debugLifetime(new int(0)) {}
    std::shared_ptr<Program::Impl> module;
    StaticCompileResult& checked;
    const std::string& sourceName;
    NeoScript::IRuntime* runtime;
    NeoScript::InstanceHandle instance;
    std::unique_ptr<HostInstance> host;
    BackendInstanceContext backendContext;
    std::unique_ptr<InstanceJobs> jobs;
    std::shared_ptr<int> debugLifetime;
    std::uint64_t id = 0;
    void* userData = nullptr;
    // 변수 값은 워커 생성 시 완성된다. 아래 상태는 0번 최상위 실행문에만 해당한다.
    enum class TopLevel { Pending, Running, Finished };
    TopLevel topLevel = TopLevel::Pending;
    bool suspended = false;
    unsigned executing = 0;
    Result topLevelResult;
    NeoScript::Invocation pending;
    // 직전 jsonDecodeOr/jsonDecodeLenientOr 의 실패 이유. 성공하면 비어 있다.
    std::string jsonError;
    const StaticFunctionSignature* pendingSignature = nullptr;
    StaticFunctionSignature pendingOwnedSignature;
    std::string pendingName;
    bool deferredCall = false;
    std::string deferredName;
    std::vector<Scalar> deferredArguments;
    ExecutionLimits deferredLimits;
    Scalar deferredFunction;

    ~Impl()
    {
        // 대기 중 반환값 소유자를 먼저 반납한 뒤 실행 컨텍스트와 바인딩을 파괴한다.
        pending = NeoScript::Invocation();
        if (instance)
        {
            if (suspended) runtime->Cancel(instance);
            runtime->DestroyInstance(instance);
        }
    }
    Error BackendError(const std::string& fallback)
    {
        NeoScript::Error backend;
        if (instance && NeoCoreBackend::ReadLastCallError(*runtime, instance, backend))
        {
            Error error = TranslateError(backend, sourceName);
            module->bundle.TranslateRuntime(error);
            return error;
        }
        return module->BackendError(fallback);
    }
    // 실행 전에 거부한 호출이다. 이 인스턴스가 실행 중이면 호스트가 결과를 무시해도 바깥 호출을 이 자리에서 끝낸다.
    Result Refuse(const std::string& message)
    {
        NeoCoreBackend::FailRunning(*runtime, instance, message);
        return Failure(message, sourceName);
    }
    Result ReadResult(NeoScript::Invocation& call, const StaticFunctionSignature& signature, const std::string& name);
};

// 재진입 호출은 허용하되 실행 중인 인스턴스를 Resume으로 다시 진행하지 않는다.
struct ExecutionScope
{
    ExecutionScope(unsigned& count, unsigned& runtimeCount, NeoScript::IRuntime& runtime)
        : count_(count), runtimeCount_(runtimeCount), runtime_(runtime) { ++count_; ++runtimeCount_; }
    ~ExecutionScope()
    {
        --count_;
        // 다른 인스턴스로 재진입한 호출도 모두 복귀하고 반환값이 보호된 뒤에만 확인한다.
        if (!--runtimeCount_) NeoCoreBackend::CollectAtSafePoint(runtime_);
    }
    unsigned& count_;
    unsigned& runtimeCount_;
    NeoScript::IRuntime& runtime_;
};
Runtime::Runtime(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
Runtime::~Runtime() = default;
Program::Program(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
Program::~Program() = default;
const std::vector<CompileDiagnostic>& Program::CompileWarnings() const { return impl_->warnings; }
Instance::Instance(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Instance::~Instance()
{
    if (impl_->module->runtimeState->debugger) impl_->module->runtimeState->debugger->Detach(*this);
    impl_->debugLifetime.reset();
    impl_->module->runtimeState->instances.erase(impl_->id);
}

bool Runtime::IsJitAvailable() { return NeoScript::IsJitAvailable(); }
bool Runtime::IsJitEnabled() const { return impl_->runtime->IsJitEnabled(); }
bool Runtime::HasJitFailure() const { return impl_->runtime->HasJitFailure(); }

std::unique_ptr<Runtime> Runtime::Create(Error& error, const RuntimeOptions& options)
{ return CreateImpl(nullptr, error, options); }
std::unique_ptr<Runtime> Runtime::Create(const HostBindings& bindings, Error& error, const RuntimeOptions& options)
{ return CreateImpl(&bindings, error, options); }
std::unique_ptr<Runtime> Runtime::CreateImpl(const HostBindings* bindings, Error& error, const RuntimeOptions& options)
{
    error = Error();
    if (bindings && !bindings->Validate(error.message)) return std::unique_ptr<Runtime>();
    std::shared_ptr<Impl> state(new Impl());
    state->lowercasePaths = options.lowercasePaths;
    state->jobExecutor = options.jobExecutor;
    state->httpTransport = options.httpTransport;
    NeoScript::RuntimeDesc desc;
    desc.httpTransport = options.httpTransport;
    desc.enableJit = options.enableJit;
    state->runtime = NeoScript::CreateRuntime(desc);
    if (!state->runtime) { error.message = options.enableJit ? "JIT is unavailable in this runtime" : "could not create NeoCore runtime"; return std::unique_ptr<Runtime>(); }
    if (bindings)
    {
        state->host.reset(new HostRuntime(*bindings));
        // 바인딩 항목 주소와 인자 계획은 모든 프로그램이 공유하므로 한 번만 등록한다.
        if (!state->host->Link(*state->runtime, "$neocore_host_", error.message)) return std::unique_ptr<Runtime>();
    }
    if (!RegisterJsonFunctions(*state->runtime, error.message)) return std::unique_ptr<Runtime>();
    state->runtime->FreezeBindings();
    return std::unique_ptr<Runtime>(new Runtime(std::move(state)));
}
std::unique_ptr<Program> Runtime::Compile(const std::string& source, Error& error,
    const std::string& sourceName, bool debug, const CompileOptions& options)
{
    return CompileSource(source, error, sourceName, debug, options, false);
}
std::unique_ptr<Program> Runtime::Prepare(const std::string& source, Error& error,
    const std::string& sourceName, bool debug, const CompileOptions& options)
{
    return CompileSource(source, error, sourceName, debug, options, true);
}
std::unique_ptr<Program> Runtime::CompileSource(const std::string& source, Error& error,
    const std::string& sourceName, bool debug, const CompileOptions& options, bool instancesOnly)
{
    error = Error();
    error.sourceName = sourceName;
    if (impl_->executing) { error.message = "cannot compile while the runtime is executing"; return std::unique_ptr<Program>(); }
    if (options.enableJit && !IsJitEnabled())
    { error.message = "JIT is fixed when the runtime is created"; return std::unique_ptr<Program>(); }
    if (options.httpTransport && options.httpTransport != impl_->httpTransport)
    { error.message = "HTTP transport is fixed when the runtime is created"; return std::unique_ptr<Program>(); }
    if (debug && IsJitEnabled())
    { error.message = "JIT does not support debugging"; return {}; }
    return Program::CompileImpl(source, error, sourceName, debug, impl_, options, nullptr, nullptr, false, instancesOnly);
}
std::unique_ptr<Program> Runtime::LoadImage(const std::vector<std::uint8_t>& image, Error& error, const CompileOptions& options)
{
    error = Error();
    if (impl_->executing) { error.message = "cannot load an image while the runtime is executing"; return std::unique_ptr<Program>(); }
    if (options.enableJit && !IsJitEnabled())
    { error.message = "JIT is fixed when the runtime is created"; return std::unique_ptr<Program>(); }
    if (options.httpTransport && options.httpTransport != impl_->httpTransport)
    { error.message = "HTTP transport is fixed when the runtime is created"; return std::unique_ptr<Program>(); }
    return Program::LoadImageImpl(image.data(), image.size(), error, impl_, options);
}
Instance* Runtime::FindInstance(std::uint64_t id) const
{
    const auto found = impl_->instances.find(id);
    return found == impl_->instances.end() ? nullptr : found->second;
}
Debugger* Runtime::GetDebugger()
{
    if (IsJitEnabled()) return nullptr;
    if (!impl_->debugger) impl_->debugger.reset(new Debugger(*this));
    return impl_->debugger.get();
}
void Runtime::CollectGarbage(bool force)
{
    CollectCycles(force);
    TrimMemory(force);
}
FrameCollectionStats Runtime::CollectGarbageForFrame(std::uint32_t availableMicros)
{
    const auto stats = NeoCoreBackend::CollectForFrame(*impl_->runtime, availableMicros);
    TrimMemory(false);
    return stats;
}
std::int64_t Runtime::TrimMemory(bool force) { return impl_->runtime->TrimMemory(force); }
std::int64_t Runtime::CollectCycles(bool force) { return impl_->runtime->CollectCycles(force); }
CollectionStats Runtime::GetCollectionStats() const { return NeoCoreBackend::ReadCollectionStats(*impl_->runtime); }
ObjectStats Runtime::GetObjectStats() const { return NeoCoreBackend::ReadObjectStats(*impl_->runtime); }
void Runtime::SetDeferredDestruction(bool enabled) { NeoCoreBackend::SetDeferredDestruction(*impl_->runtime, enabled); }
void Runtime::SetEmptyPageHoldSeconds(float seconds) { impl_->runtime->SetEmptyPageHoldSeconds(seconds); }
void Runtime::SetTrimPagesPerCall(int pages) { impl_->runtime->SetTrimPagesPerCall(pages); }
std::uint64_t Instance::Id() const { return impl_->id; }
void Instance::SetUserData(void* value) { impl_->userData = value; }
void* Instance::GetUserData() const { return impl_->userData; }
bool Instance::SetProfiling(bool enabled, Error& error)
{
    error = Error();
    if (enabled && impl_->runtime->IsJitEnabled())
    { error.message = "JIT does not support profiling"; return false; }
    if (impl_->executing || impl_->suspended ||
        !NeoCoreBackend::ConfigureProfile(*impl_->runtime, impl_->instance, enabled, false)) {
        error.message = "profiling can only be configured on an idle instance";
        return false;
    }
    return true;
}
bool Instance::ResetProfile(Error& error)
{
    error = Error();
    const bool enabled = NeoCoreBackend::ReadProfile(*impl_->runtime, impl_->instance).enabled;
    if (impl_->executing || impl_->suspended ||
        !NeoCoreBackend::ConfigureProfile(*impl_->runtime, impl_->instance, enabled, true)) {
        error.message = "profiling can only be reset on an idle instance";
        return false;
    }
    return true;
}
ProfileSnapshot Instance::ReadProfile() const
{
    ProfileSnapshot snapshot = NeoCoreBackend::ReadProfile(*impl_->runtime, impl_->instance);
    for (auto& entry : snapshot.entries) {
        if (entry.kind != ProfileKind::Script) continue;
        const auto name = impl_->module->bundle.symbolNames.find(entry.name);
        if (name != impl_->module->bundle.symbolNames.end()) entry.name = name->second;
        // 줄은 함수의 첫 명령이 있는 파일 안의 줄이고, 파일 이름은 백엔드가 디버그 정보에서 채운다.
        if (entry.sourceName.empty()) entry.sourceName = impl_->sourceName;
    }
    std::stable_sort(snapshot.entries.begin(), snapshot.entries.end(), [](const ProfileEntry& a, const ProfileEntry& b) {
        if (a.selfNanoseconds != b.selfNanoseconds) return a.selfNanoseconds > b.selfNanoseconds;
        if (a.calls != b.calls) return a.calls > b.calls;
        return a.name < b.name;
    });
    return snapshot;
}

bool DebugAccess::Get(Program& owner, NeoScript::IRuntime*& runtime,
    NeoScript::ProgramHandle& program, NeoScript::InstanceHandle& instance,
    const StaticCompileResult*& checked, const ModuleBundle*& bundle)
{
    runtime = nullptr;
    program = NeoScript::ProgramHandle();
    instance = NeoScript::InstanceHandle();
    checked = nullptr;
    bundle = nullptr;
    if (!owner.impl_ || !owner.defaultInstance_ || !owner.defaultInstance_->impl_) return false;
    runtime = owner.impl_->runtime;
    program = owner.impl_->program;
    instance = owner.defaultInstance_->impl_->instance;
    checked = &owner.impl_->checked;
    bundle = &owner.impl_->bundle;
    return runtime && program && instance;
}

// 컴파일 오류와 경고를 원본 위치로 변환한 뒤에만 호출한다.
// 디버그 실행은 파일 번호와 줄을 사용하고, 일반 실행은 파일 목록만 공개한다.
void Program::Impl::FinishSourceMappings()
{
    std::vector<std::uint8_t>().swap(bundle.columns);
    if (includeDebugInfo)
    {
        for (auto& line : bundle.lines) line.firstColumn = line.columnCount = 0;
        return;
    }
    bundle.sourceFiles.push_back(sourceName);
    std::set<std::string> seen{sourceName};
    const std::string* previous = nullptr;
    for (const auto& line : bundle.lines)
    {
        // 같은 모듈의 연속된 줄은 이름 문자열을 공유한다.
        const std::string& name = line.sourceName.str();
        if (&name == previous) continue;
        previous = &name;
        if (seen.insert(name).second) bundle.sourceFiles.push_back(name);
    }
    std::vector<ModuleSourceLine>().swap(bundle.lines);
}

// 디버그 정보는 명령마다 (파일 번호, 그 파일 안의 줄)을 16비트씩 적는다. 파일 번호는 진입 파일이 0 이고 나머지는
// 묶음에 처음 나온 순서다. 묶음의 줄 표에서만 정하므로 이미지를 읽을 때도 같은 번호가 나온다.
// sourceLines 를 주면 백엔드가 컴파일하는 소스의 줄마다 적을 위치도 만든다. 묶음 뒤에 붙는 생성 코드는 원본 줄로
// 돌리거나(람다 본문, 호스트 쓰기) 줄 0 으로 둔다. 한 파일의 65,535 번째 줄부터는 줄을 적을 수 없으므로 파일 번호와
// DebugLineUnknown 을 적는다. 컴파일을 막지 않고, lineWarnings 를 주면 그런 파일마다 한 번 알린다.
bool Program::Impl::BuildDebugSources(std::vector<NeoScript::DebugSourceLine>* sourceLines,
    std::vector<CompileDiagnostic>* lineWarnings, Error& error)
{
    std::vector<bool> warned;
    bundle.sourceFiles.assign(1, sourceName);
    std::unordered_map<std::string, std::uint16_t> files;
    files.emplace(sourceName, static_cast<std::uint16_t>(0));
    if (sourceLines) { sourceLines->clear(); sourceLines->reserve(bundle.lines.size() + checked.hostWriteSourceLines.size()); }
    std::uint16_t file = 0;
    // 줄을 적지 못하는 줄이 비었는지 볼 때만 묶음 글을 줄 단위로 따라간다.
    std::size_t textLine = 0, textBegin = 0;
    for (std::size_t i = 0; i < bundle.lines.size(); ++i)
    {
        const ModuleSourceLine& source = bundle.lines[i];
        if (!i || source.sourceName.str() != bundle.lines[i - 1].sourceName.str())
        {
            const auto added = files.emplace(source.sourceName.str(), static_cast<std::uint16_t>(bundle.sourceFiles.size()));
            if (added.second)
            {
                if (bundle.sourceFiles.size() >= MaxModuleSourceFiles)
                {
                    error.sourceName = source.sourceName; error.line = source.line; error.column = 1;
                    error.message = "debug information supports at most " + std::to_string(MaxModuleSourceFiles) + " source files";
                    return false;
                }
                bundle.sourceFiles.push_back(source.sourceName);
            }
            file = added.first->second;
        }
        if (!sourceLines) continue;
        NeoScript::DebugSourceLine entry;
        entry.file = file;
        if (source.line >= DebugLineUnknown)
        {
            entry.line = static_cast<std::uint16_t>(DebugLineUnknown);
            if (lineWarnings && !(file < warned.size() && warned[file]))
            {
                // 빈 줄에는 명령이 생기지 않는다. 마지막 개행 뒤의 줄처럼 빈 줄뿐이면 알리지 않고, 글이 있는 첫 줄에서 알린다.
                for (; textLine < i && textBegin < bundle.source.size(); ++textLine)
                {
                    const std::size_t end = bundle.source.find('\n', textBegin);
                    textBegin = end == std::string::npos ? bundle.source.size() : end + 1;
                }
                std::size_t textEnd = bundle.source.find('\n', textBegin);
                if (textEnd == std::string::npos) textEnd = bundle.source.size();
                if (bundle.source.find_first_not_of(" \t\r", textBegin) < textEnd)
                {
                    if (warned.size() <= file) warned.resize(static_cast<std::size_t>(file) + 1);
                    warned[file] = true;
                    CompileDiagnostic warning;
                    warning.message = "debug information has no line numbers from line 65535 of a source file";
                    warning.sourceName = source.sourceName; warning.line = source.line; warning.column = 1;
                    lineWarnings->push_back(warning);
                }
            }
        }
        else if (source.line > 0) entry.line = static_cast<std::uint16_t>(source.line);
        sourceLines->push_back(entry);
    }
    if (!sourceLines) return true;
    const std::size_t sourceCount = sourceLines->size();
    for (const std::pair<int, int>& mapping : checked.hostWriteSourceLines)
    {
        if (mapping.first <= 0) continue;
        const std::size_t generated = static_cast<std::size_t>(mapping.first);
        if (generated > sourceLines->size()) sourceLines->resize(generated);
        (*sourceLines)[generated - 1] = mapping.second > 0 && static_cast<std::size_t>(mapping.second) <= sourceCount
            ? (*sourceLines)[static_cast<std::size_t>(mapping.second) - 1] : NeoScript::DebugSourceLine();
    }
    return true;
}

static Error TranslateError(const NeoScript::Error& backend, const std::string& name)
{
    Error error;
    error.message = backend.message;
    error.sourceName = backend.sourceName.empty() ? name : backend.sourceName;
    error.line = static_cast<int>(backend.line);
    error.column = static_cast<int>(backend.column);
    error.stackTrace = backend.stackTrace;
    error.stackTruncated = backend.stackTruncated;
    return error;
}

std::unique_ptr<Program> Program::Compile(const std::string& source, Error& error,
    const std::string& sourceName, bool debug, const CompileOptions& options)
{
    std::unique_ptr<Runtime> runtime = Runtime::Create(error, options);
    return runtime ? runtime->Compile(source, error, sourceName, debug, options) : std::unique_ptr<Program>();
}

std::unique_ptr<Program> Program::Compile(const std::string& source, const HostBindings& bindings,
    Error& error, const std::string& sourceName, bool debug, const CompileOptions& options)
{
    std::unique_ptr<Runtime> runtime = Runtime::Create(bindings, error, options);
    return runtime ? runtime->Compile(source, error, sourceName, debug, options) : std::unique_ptr<Program>();
}

std::unique_ptr<Program> ConsoleCompileAccess::Compile(const std::string& source, const HostBindings* bindings,
    Error& error, const std::string& sourceName, bool debug, const CompileOptions& options,
    const std::string& entrySourceName)
{
    error = Error();
    if (entrySourceName.empty())
    {
        error.sourceName = sourceName;
        error.message = "entry private access requires an entry source name";
        return std::unique_ptr<Program>();
    }
    // 예외는 이번 프로그램의 모듈 묶음에만 전달한다. 런타임이나 공개 옵션에는 저장하지 않는다.
    std::unique_ptr<Runtime> runtime = bindings ? Runtime::Create(*bindings, error, options) : Runtime::Create(error, options);
    return runtime ? Program::CompileImpl(source, error, sourceName, debug, runtime->impl_, options, &entrySourceName)
        : std::unique_ptr<Program>();
}

std::unique_ptr<Program> ConsoleCompileAccess::Check(const std::string& source, const HostBindings* bindings,
    Error& error, const std::string& sourceName, bool debug, const CompileOptions& options,
    const std::string* privateEntrySource, std::vector<CompileDiagnostic>& unusedWarnings, bool warnUnused)
{
    error = Error(); unusedWarnings.clear();
    std::unique_ptr<Runtime> runtime = bindings ? Runtime::Create(*bindings, error, options) : Runtime::Create(error, options);
    std::unique_ptr<Program> program = runtime ? Program::CompileImpl(source, error, sourceName, debug, runtime->impl_,
        options, privateEntrySource, warnUnused ? &unusedWarnings : nullptr, true) : std::unique_ptr<Program>();
    if (!program) unusedWarnings.clear();
    return program;
}

std::shared_ptr<Program::Impl> Program::PrepareSource(const std::string& source, Error& error,
    const std::string& sourceName, bool debug, const std::shared_ptr<Runtime::Impl>& runtime, const CompileOptions& options,
    const std::string* privateEntrySource, std::vector<CompileDiagnostic>* unusedWarnings, bool checkOnly)
{
    error = Error();
    std::shared_ptr<Impl> impl(new Impl());
    impl->runtimeState = runtime;
    impl->runtime = runtime->runtime;
    impl->host = runtime->host;
    // 모듈 로더가 호스트의 파일 목록을 재할당할 수 있으므로 이후에는 저장한 이름만 쓴다.
    impl->sourceName = sourceName;
    impl->includeDebugInfo = debug;
    std::vector<std::string> externalNames;
    // 모듈 로더가 실행되는 동안에도 빌린 문자열의 원본을 유지한다.
    const PredefinedSymbols symbols = options.symbols;
    if (impl->host)
    {
        const HostSchema& schema = impl->host->Schema();
        for (const auto& global : schema.Globals()) externalNames.push_back(global.name);
        for (const auto& type : schema.Types().NamedTypes())
            if (schema.Types().Get(type.second).kind == TypeKind::Native || schema.Types().Get(type.second).kind == TypeKind::Struct) externalNames.push_back(type.first);
    }
    if (!BundleModules(source, impl->sourceName, options.moduleLoader, impl->bundle, error, externalNames, &options.defines,
        options.diagnosticLimit, privateEntrySource, options.moduleCacheKey, nullptr, symbols.get(),
        options.scriptHost ? &options.scriptHost->implementation : nullptr, checkOnly))
        return {};
    const auto implementationSource = [&](int line) {
        return options.scriptHost && options.scriptHost->allowsSource && line > 0 &&
            static_cast<std::size_t>(line) <= impl->bundle.lines.size() &&
            options.scriptHost->allowsSource(impl->bundle.lines[static_cast<std::size_t>(line - 1)].sourceName);
    };
    if (!CompileBundledSource(impl->bundle, impl->checked, impl->host ? &impl->host->Schema() : nullptr,
        options.diagnosticLimit, options.scriptHost.get(), implementationSource, unusedWarnings, true, debug))
    {
        error.message = impl->checked.errorMessage;
        error.sourceName = impl->sourceName;
        error.line = impl->checked.errorLine;
        error.column = impl->checked.errorColumn;
        impl->bundle.Translate(error);
        for (const CompileDiagnostic& diagnostic : impl->checked.diagnostics)
        {
            Error translated; translated.message = diagnostic.message; translated.sourceName = impl->sourceName;
            translated.line = diagnostic.line; translated.column = diagnostic.column; impl->bundle.Translate(translated);
            CompileDiagnostic original; original.message = translated.message; original.sourceName = translated.sourceName;
            original.line = translated.line; original.column = translated.column; error.diagnostics.push_back(original);
        }
        return {};
    }
    // 사용한 형식은 타입 레지스트리에 있으므로 임시 목록은 더 이상 필요 없다.
    impl->bundle.usedEnums.clear();
    if (options.moduleLoader && impl->checked.types.LookupNamed("JobPool") != InvalidType)
    {
        impl->jobOptions.moduleLoader = options.moduleLoader;
        impl->jobOptions.moduleCacheKey = options.moduleCacheKey;
        impl->jobOptions.defines = options.defines;
        impl->jobOptions.symbols = symbols;
        impl->jobOptions.jobExecutor = runtime->jobExecutor;
        impl->jobOptions.lowercasePaths = runtime->lowercasePaths;
    }
    return impl;
}

bool Program::CompileImage(const std::string& source, std::vector<std::uint8_t>& image, Error& error,
    const std::string& sourceName, bool debug, const CompileOptions& options)
{
    image.clear();
    auto runtime = Runtime::Create(error, options);
    return runtime && runtime->CompileImage(source, image, error, sourceName, debug, options);
}

bool Program::CompileImage(const std::string& source, const HostBindings& bindings,
    std::vector<std::uint8_t>& image, Error& error, const std::string& sourceName, bool debug, const CompileOptions& options)
{
    image.clear();
    auto runtime = Runtime::Create(bindings, error, options);
    return runtime && runtime->CompileImage(source, image, error, sourceName, debug, options);
}

bool Program::Impl::CompileBackend(Error& error, bool emitAsm, std::vector<std::uint8_t>* bytecode)
{
    NeoScript::CompileDesc desc;
    const auto& stream = checked.typedIR.stream;
    if (stream) stream->text.swap(checked.loweredSource);
    desc.source = stream ? stream->text : checked.loweredSource;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    desc.sourceName = sourceName;
    desc.includeDebugInfo = includeDebugInfo;
    desc.emitAsm = emitAsm;
    std::vector<NeoScript::DebugSourceLine> debugLines;
    if (includeDebugInfo)
    {
        if (!BuildDebugSources(&debugLines, bytecode ? nullptr : &warnings, error)) return false;
        desc.debugSourceLines = debugLines;
    }
    std::string().swap(bundle.source);
    NeoScript::Error failure;
    if (bytecode) failure = runtime->CompileToBytecode(desc, *bytecode);
    else
    {
        auto result = runtime->Compile(desc);
        program = result.program;
        failure = std::move(result.error);
    }
    checked.typedIR = TypedIR();
    std::string().swap(checked.loweredSource);
    if (!failure.ok() || (!bytecode && !program))
    {
        error = TranslateError(failure, sourceName);
        bundle.Translate(error);
        if (error.ok()) error = BackendError("backend compilation failed");
        return false;
    }
    return true;
}

std::unique_ptr<Program> Program::CompileImpl(const std::string& source, Error& error,
    const std::string& sourceName, bool debug, const std::shared_ptr<Runtime::Impl>& runtime, const CompileOptions& options,
    const std::string* privateEntrySource, std::vector<CompileDiagnostic>* unusedWarnings, bool checkOnly, bool instancesOnly)
{
    auto impl = PrepareSource(source, error, sourceName, debug, runtime, options, privateEntrySource, unusedWarnings, checkOnly);
    if (!impl || !impl->CompileBackend(error, options.emitAsm, nullptr)) return {};
    if (debug && !NeoCoreBackend::BindDebugSources(*impl->runtime, impl->program, impl->checked, impl->bundle))
    {
        error.sourceName = impl->sourceName;
        error.message = "could not configure NeoCore debug source information";
        return std::unique_ptr<Program>();
    }
    std::unique_ptr<Program> result(new Program(std::move(impl)));
    if (instancesOnly)
    {
        if (runtime->runtime->IsJitEnabled() &&
            !NeoCoreBackend::PrepareJit(*result->impl_->runtime, result->impl_->program, error.message))
            return {};
    }
    else
    {
        result->defaultInstance_ = result->CreateInstance(error);
        if (!result->defaultInstance_) return {};
    }
    if (unusedWarnings)
    {
        for (CompileDiagnostic& warning : *unusedWarnings)
        {
            Error location; location.sourceName = result->impl_->sourceName;
            location.line = warning.line; location.column = warning.column;
            result->impl_->bundle.Translate(location);
            warning.sourceName = location.sourceName; warning.line = location.line; warning.column = location.column;
        }
        std::stable_sort(unusedWarnings->begin(), unusedWarnings->end(), [](const CompileDiagnostic& a, const CompileDiagnostic& b) {
            if (a.sourceName != b.sourceName) return a.sourceName < b.sourceName;
            return a.line != b.line ? a.line < b.line : a.column < b.column;
        });
    }
    result->impl_->FinishSourceMappings();
    return result;
}

bool Runtime::CompileImage(const std::string& source, std::vector<std::uint8_t>& image, Error& error,
    const std::string& sourceName, bool debug, const CompileOptions& options)
{
    image.clear();
    error = Error();
    error.sourceName = sourceName;
    if (impl_->executing) { error.message = "cannot compile while the runtime is executing"; return false; }
    if (options.enableJit && !IsJitEnabled())
    { error.message = "JIT is fixed when the runtime is created"; return false; }
    if (options.httpTransport && options.httpTransport != impl_->httpTransport)
    { error.message = "HTTP transport is fixed when the runtime is created"; return false; }
    auto prepared = Program::PrepareSource(source, error, sourceName, debug, impl_, options, nullptr, nullptr);
    Image::Data data;
    if (!prepared || !prepared->CompileBackend(error, options.emitAsm, &data.bytecode)) return false;
    prepared->FinishSourceMappings();
    data.checked = std::move(prepared->checked);
    data.bundle = std::move(prepared->bundle);
    data.sourceName = std::move(prepared->sourceName);
    data.debug = debug;
    return Image::Write(data, prepared->host ? &prepared->host->Schema() : nullptr, image, error);
}

std::unique_ptr<Program> Program::LoadImage(const std::vector<std::uint8_t>& image,
    Error& error, const CompileOptions& options)
{
    std::unique_ptr<Runtime> runtime = Runtime::Create(error, options);
    return runtime ? runtime->LoadImage(image, error, options) : std::unique_ptr<Program>();
}

std::unique_ptr<Program> Program::LoadImage(const std::vector<std::uint8_t>& image,
    const HostBindings& bindings, Error& error, const CompileOptions& options)
{
    return LoadImage(image.data(), image.size(), bindings, error, options);
}

std::unique_ptr<Program> Program::LoadImage(const std::uint8_t* bytes, std::size_t length,
    const HostBindings& bindings, Error& error, const CompileOptions& options)
{
    auto runtime = Runtime::Create(bindings, error, options);
    return runtime ? LoadImageImpl(bytes, length, error, runtime->impl_, options) : std::unique_ptr<Program>();
}

std::unique_ptr<Program> Program::LoadImageImpl(const std::uint8_t* bytes, std::size_t length,
    Error& error, const std::shared_ptr<Runtime::Impl>& runtime, const CompileOptions& options)
{
    error = Error();
    Image::Data data;
    Image::BytecodeView code;
    if (!Image::Read(bytes, length, runtime->host ? &runtime->host->Schema() : nullptr, data, error, &code)) return std::unique_ptr<Program>();
    if (runtime->host && data.checked.hostPrefix != "$neocore_host_")
    { error.message = "NeoCore host image has an incompatible binding prefix"; return std::unique_ptr<Program>(); }
    std::shared_ptr<Impl> impl(new Impl());
    impl->runtimeState = runtime;
    impl->runtime = runtime->runtime;
    impl->host = runtime->host;
    impl->checked = std::move(data.checked);
    if (options.moduleLoader && impl->checked.types.LookupNamed("JobPool") != InvalidType)
    {
        impl->jobOptions.moduleLoader = options.moduleLoader;
        impl->jobOptions.moduleCacheKey = options.moduleCacheKey;
        impl->jobOptions.defines = options.defines;
        impl->jobOptions.symbols = options.symbols;
        impl->jobOptions.jobExecutor = runtime->jobExecutor;
        impl->jobOptions.lowercasePaths = runtime->lowercasePaths;
    }
    impl->bundle = std::move(data.bundle);
    impl->sourceName = std::move(data.sourceName);
    impl->includeDebugInfo = data.debug;
    NeoScript::Error backendError;
    impl->program = impl->runtime->LoadProgram(
        NeoScript::Span<const std::uint8_t>(code.data, code.size), &backendError);
    if (!impl->program || !backendError.ok())
    {
        error = TranslateError(backendError, impl->sourceName);
        if (error.ok()) error = impl->BackendError("could not load NeoCore bytecode");
        return std::unique_ptr<Program>();
    }
    if (!NeoCoreBackend::ValidateImageContracts(*impl->runtime, impl->program, impl->checked, error.message))
        return std::unique_ptr<Program>();
    if (impl->includeDebugInfo && (!impl->BuildDebugSources(nullptr, nullptr, error) ||
        !NeoCoreBackend::BindDebugSources(*impl->runtime, impl->program, impl->checked, impl->bundle)))
    { error.message = "could not restore NeoCore image source locations"; return std::unique_ptr<Program>(); }
    std::unique_ptr<Program> result(new Program(std::move(impl)));
    result->defaultInstance_ = result->CreateInstance(error);
    if (!result->defaultInstance_) return std::unique_ptr<Program>();
    return result;
}

std::unique_ptr<Instance> Program::CreateInstance(Error& error)
{
    error = Error();
    std::unique_ptr<Instance::Impl> state(new Instance::Impl(impl_));
    std::unique_ptr<Instance> result(new Instance(std::move(state)));
    if (impl_->host) result->impl_->host = impl_->host->CreateInstance(*result);
    NeoScript::InstanceDesc desc;
    // 전역 변수 초기화는 항상 여기서 완료한다. 0번 전역 코드만 Run 또는 첫 Call까지 미룬다.
    desc.runTopLevel = false;
    result->impl_->backendContext.owner = result.get();
    result->impl_->backendContext.host = result->impl_->host ? result->impl_->host->UserData() : nullptr;
    desc.userData = &result->impl_->backendContext;
    if (impl_->jobOptions.moduleLoader)
        result->impl_->jobs.reset(new InstanceJobs(impl_->jobOptions, impl_->sourceName));
    result->impl_->instance = impl_->runtime->CreateInstance(impl_->program, desc, &error.message);
    if (!result->impl_->instance ||
        !NeoCoreBackend::ConfigureInstance(*impl_->runtime, result->impl_->instance, result->impl_->jobs.get()))
    {
        if (error.message.empty()) error.message = "could not create NeoCore instance";
        error.sourceName = impl_->sourceName;
        return std::unique_ptr<Instance>();
    }
    static std::atomic<std::uint64_t> nextId(1);
    result->impl_->id = nextId.fetch_add(1, std::memory_order_relaxed);
    if (!result->impl_->id) throw std::overflow_error("NeoCore instance ID space exhausted");
    impl_->runtimeState->instances.emplace(result->impl_->id, result.get());
    return result;
}
std::unique_ptr<Program> InstanceJobs::LoadWorker(const std::vector<std::uint8_t>& image,
    const std::atomic<bool>& stop, Error& error)
{
    auto program = Program::LoadImage(image, error);
    if (!program) return program;
    auto& state = *program->defaultInstance_->impl_;
    if (!NeoCoreBackend::ConfigureInstance(*state.runtime, state.instance, nullptr, &stop))
    {
        error.message = "could not configure job worker";
        return nullptr;
    }
    return program;
}

// Prepare로 만든 프로그램은 실행 상태를 소유하지 않는다.
static bool RequireInstance(Error& error)
{
    error = Error();
    error.message = "prepared program requires CreateInstance";
    return false;
}
static Result MissingInstance()
{
    Result result;
    result.status = ExecutionStatus::Failed;
    RequireInstance(result.error);
    return result;
}
Result Program::Run() { return defaultInstance_ ? defaultInstance_->Run() : MissingInstance(); }
Result Program::Run(const ExecutionLimits& limits) { return defaultInstance_ ? defaultInstance_->Run(limits) : MissingInstance(); }
Result Program::Call(const std::string& name, const std::vector<Scalar>& arguments, const ExecutionLimits& limits)
{
    return defaultInstance_ ? defaultInstance_->Call(name, arguments, limits) : MissingInstance();
}
Result Program::Resume(double deltaTime, std::uint32_t budget)
{ return defaultInstance_ ? defaultInstance_->Resume(deltaTime, budget) : MissingInstance(); }
JitStats Program::GetJitStats() const { return NeoCoreBackend::ReadJitStats(*impl_->runtime, impl_->program); }
bool Program::IsSuspended() const { return defaultInstance_ ? defaultInstance_->IsSuspended() : false; }
bool Program::IsExecuting() const { return defaultInstance_ ? defaultInstance_->IsExecuting() : false; }
bool Program::Cancel(Error& error) { return defaultInstance_ ? defaultInstance_->Cancel(error) : RequireInstance(error); }
bool Program::Reset(Error& error) { return defaultInstance_ ? defaultInstance_->Reset(error) : RequireInstance(error); }
bool Program::SetProfiling(bool enabled, Error& error) { return defaultInstance_ ? defaultInstance_->SetProfiling(enabled, error) : RequireInstance(error); }
bool Program::ResetProfile(Error& error) { return defaultInstance_ ? defaultInstance_->ResetProfile(error) : RequireInstance(error); }
ProfileSnapshot Program::ReadProfile() const { return defaultInstance_ ? defaultInstance_->ReadProfile() : ProfileSnapshot(); }
void Program::CollectGarbage(bool force)
{
    CollectCycles(force);
    TrimMemory(force);
}
FrameCollectionStats Program::CollectGarbageForFrame(std::uint32_t availableMicros)
{
    const auto stats = NeoCoreBackend::CollectForFrame(*impl_->runtime, availableMicros);
    TrimMemory(false);
    return stats;
}
std::int64_t Program::TrimMemory(bool force) { return impl_->runtime->TrimMemory(force); }
std::int64_t Program::CollectCycles(bool force) { return impl_->runtime->CollectCycles(force); }
CollectionStats Program::GetCollectionStats() const { return NeoCoreBackend::ReadCollectionStats(*impl_->runtime); }
ObjectStats Program::GetObjectStats() const { return NeoCoreBackend::ReadObjectStats(*impl_->runtime); }
void Program::SetDeferredDestruction(bool enabled) { NeoCoreBackend::SetDeferredDestruction(*impl_->runtime, enabled); }
void Program::SetEmptyPageHoldSeconds(float seconds) { impl_->runtime->SetEmptyPageHoldSeconds(seconds); }
void Program::SetTrimPagesPerCall(int pages) { impl_->runtime->SetTrimPagesPerCall(pages); }
bool Program::SetHostObject(const std::string& name, ObjectHandle object, Error& error)
{
    return defaultInstance_ ? defaultInstance_->SetHostObject(name, object, error) : RequireInstance(error);
}
bool Instance::SetHostObject(const std::string& name, ObjectHandle object, Error& error)
{
    error = Error();
    error.sourceName = impl_->sourceName;
    if (!impl_->host) { error.message = "program has no host bindings"; return false; }
    return impl_->host->SetGlobal(name, object, error.message);
}
bool Instance::IsSuspended() const { return impl_->suspended; }
bool Instance::IsExecuting() const { return impl_->executing != 0; }
bool Instance::Cancel(Error& error)
{
    error = Error();
    if (impl_->executing) { error.message = "cannot cancel an executing instance"; return false; }
    if (!impl_->runtime->Cancel(impl_->instance)) { error = impl_->BackendError("could not cancel instance"); return false; }
    if (impl_->module->runtimeState->debugger) impl_->module->runtimeState->debugger->ClearStop(*this);
    impl_->pending = NeoScript::Invocation();
    impl_->pendingSignature = nullptr;
    impl_->pendingName.clear();
    impl_->deferredCall = false;
    impl_->deferredArguments.clear();
    impl_->deferredFunction = Scalar();
    impl_->deferredName.clear();
    impl_->suspended = false;
    if (impl_->topLevel == Impl::TopLevel::Running)
    {
        impl_->topLevel = Impl::TopLevel::Finished;
        impl_->topLevelResult = Failure("top-level execution was cancelled; reset before running again", impl_->sourceName);
    }
    if (!impl_->module->runtimeState->executing) NeoCoreBackend::CollectAtSafePoint(*impl_->runtime);
    return true;
}
bool Instance::Reset(Error& error)
{
    error = Error();
    if (impl_->executing) { error.message = "cannot reset an executing instance"; return false; }
    if (impl_->suspended && !Cancel(error)) return false;
    if (impl_->module->runtimeState->debugger) impl_->module->runtimeState->debugger->Detach(*this);
    impl_->debugLifetime.reset(new int(0));
    impl_->pending = NeoScript::Invocation();
    if (impl_->jobs) impl_->jobs->Close();
    if (!impl_->runtime->ResetInstance(impl_->instance, &error.message))
    {
        if (error.message.empty()) error.message = "could not reset instance";
        error.sourceName = impl_->sourceName;
        return false;
    }
    if (!NeoCoreBackend::ConfigureInstance(*impl_->runtime, impl_->instance, impl_->jobs.get()))
    { error = impl_->BackendError("could not reset cooperative execution"); return false; }
    impl_->topLevel = Impl::TopLevel::Pending;
    impl_->suspended = false;
    impl_->topLevelResult = Result();
    impl_->jsonError.clear();
    return true;
}

Result Instance::Run() { return Run(ExecutionLimits()); }

Result Instance::Run(const ExecutionLimits& limits)
{
    if (impl_->module->runtimeState->debugNotifications)
        return Failure("cannot execute from a debugger stop notification", impl_->sourceName);
    if (limits.timeoutMs < -1) return impl_->Refuse("run timeout must be -1 or nonnegative");
    if (impl_->topLevel == Impl::TopLevel::Running)
    {
        if (impl_->suspended) return impl_->topLevelResult;
        return impl_->Refuse("script reentry is not allowed before top-level execution completes");
    }
    if (impl_->suspended) return Failure("instance has a suspended call; resume it before starting another call", impl_->sourceName);
    if (impl_->topLevel == Impl::TopLevel::Finished) return impl_->topLevelResult;
    if (impl_->module->runtimeState->debugger) impl_->module->runtimeState->debugger->ClearStop(*this);
    impl_->topLevel = Impl::TopLevel::Running;
    ExecutionScope executing(impl_->executing, impl_->module->runtimeState->executing, *impl_->runtime);
    const NeoScript::RunStatus status = impl_->runtime->RunTopLevel(
        impl_->instance, limits.timeoutMs, limits.instructionBudget);
    if (status == NeoScript::RunStatus::Suspended || status == NeoScript::RunStatus::Yielded)
    {
        impl_->suspended = true;
        impl_->topLevelResult.status = ExecutionStatus::Suspended;
    }
    else
    {
        impl_->topLevel = Impl::TopLevel::Finished;
        if (status != NeoScript::RunStatus::Completed)
        {
            impl_->topLevelResult.status = ExecutionStatus::Failed;
            impl_->topLevelResult.error = impl_->BackendError("top-level execution did not complete");
        }
    }
    return impl_->topLevelResult;
}

static TypeId ScalarType(const TypeRegistry& types, Scalar::Kind kind)
{
    switch (kind)
    {
    case Scalar::Kind::Void: return types.Void();
    case Scalar::Kind::Int: return types.Int();
    case Scalar::Kind::Float: return types.Float();
    case Scalar::Kind::Bool: return types.Bool();
    case Scalar::Kind::String: return types.String();
    case Scalar::Kind::Null: return types.Null();
    case Scalar::Kind::Vector2: return types.Vector2();
    case Scalar::Kind::Vector3: return types.Vector3();
    case Scalar::Kind::Vector4: return types.Vector4();
    case Scalar::Kind::Quaternion: return types.Quaternion();
    case Scalar::Kind::Object: return InvalidType;
    case Scalar::Kind::List:
    case Scalar::Kind::Map:
    case Scalar::Kind::Set:
    case Scalar::Kind::Array:
    case Scalar::Kind::Function:
    case Scalar::Kind::Struct: return InvalidType;
    }
    return InvalidType;
}

#include "NeoCoreValueBoundary.inl"

static bool DispatchJsonEncode(NeoScript::CallContext& context, NeoScript::StringView)
{
    try
    {
        BackendInstanceContext* instance = static_cast<BackendInstanceContext*>(context.instanceUserData());
        if (!instance || !instance->owner || (context.argCount() != 3 && context.argCount() != 4) ||
            context.argType(0) != NeoScript::ValueType::Int || context.argType(2) != NeoScript::ValueType::Bool ||
            (context.argCount() == 4 && context.argType(3) != NeoScript::ValueType::Bool))
        {
            context.fail(0, "invalid internal JSON encode arguments");
            return false;
        }
        const std::int64_t type = NeoCoreBackend::ReadInt(context, 0);
        if (type <= 0 || static_cast<std::uint64_t>(type) > std::numeric_limits<TypeId>::max())
        {
            context.fail(0, "invalid internal JSON type");
            return false;
        }
        std::string text, error;
        if (!BoundaryAccess::EncodeJson(*instance->owner, context, 1, static_cast<TypeId>(type),
            NeoCoreBackend::ReadBool(context, 2), text, error))
        {
            if (context.argCount() == 4 && NeoCoreBackend::ReadBool(context, 3))
            {
                context.retNull();
                return true;
            }
            context.fail(0, error);
            return false;
        }
        context.retString(text);
        return true;
    }
    catch (const std::exception& failure) { context.fail(0, failure.what()); }
    catch (...) { context.fail(0, "JSON encode failed"); }
    return false;
}

static bool DispatchJsonDecode(NeoScript::CallContext& context, NeoScript::StringView)
{
    try
    {
        // 인자: (타입 ID, 텍스트, [대체값], 모드). 모드 비트 0 은 너그러운 해독, 비트 1 은 대체값 존재.
        // 텍스트는 string 변수이므로 null 일 수 있다. 그 경우는 잘못된 호출이 아니라 해독 실패다.
        BackendInstanceContext* instance = static_cast<BackendInstanceContext*>(context.instanceUserData());
        const std::size_t count = context.argCount();
        const bool nullText = count > 1 && context.argType(1) == NeoScript::ValueType::None;
        if (!instance || !instance->owner || (count != 3 && count != 4) ||
            context.argType(0) != NeoScript::ValueType::Int || (!nullText && context.argType(1) != NeoScript::ValueType::String) ||
            context.argType(count - 1) != NeoScript::ValueType::Int)
        {
            context.fail(0, "invalid internal JSON decode arguments");
            return false;
        }
        const std::int64_t type = NeoCoreBackend::ReadInt(context, 0);
        if (type <= 0 || static_cast<std::uint64_t>(type) > std::numeric_limits<TypeId>::max())
        {
            context.fail(0, "invalid internal JSON type");
            return false;
        }
        const std::int64_t mode = NeoCoreBackend::ReadInt(context, count - 1);
        const bool lenient = (mode & 1) != 0;
        const bool hasFallback = (mode & 2) != 0;
        if (hasFallback != (count == 4))
        {
            context.fail(0, "invalid internal JSON decode mode");
            return false;
        }
        // 반환 슬롯을 쓰기 전에 동기 해독이 끝난다. 원문은 호출 인자에서 빌리고 보관하지 않는다.
        const auto text = nullText ? NeoScript::StringView() : context.argString(1);
        std::string error;
        if (BoundaryAccess::DecodeJson(*instance->owner, context, static_cast<TypeId>(type), text, lenient,
            hasFallback ? 2 : -1, error)) return true;
        context.fail(0, error);
    }
    catch (const std::exception& failure) { context.fail(0, failure.what()); }
    catch (...) { context.fail(0, "JSON decode failed"); }
    return false;
}

static bool DispatchJsonError(NeoScript::CallContext& context, NeoScript::StringView)
{
    try
    {
        BackendInstanceContext* instance = static_cast<BackendInstanceContext*>(context.instanceUserData());
        if (!instance || !instance->owner || context.argCount() != 0)
        {
            context.fail(0, "invalid internal JSON error arguments");
            return false;
        }
        context.retString(BoundaryAccess::JsonError(*instance->owner));
        return true;
    }
    catch (const std::exception& failure) { context.fail(0, failure.what()); }
    catch (...) { context.fail(0, "JSON error query failed"); }
    return false;
}

static bool RegisterJsonFunctions(NeoScript::IRuntime& runtime, std::string& error)
{
    NeoScript::NativeObjectDesc encode;
    encode.name = "$neocore_json_encode";
    encode.method = &DispatchJsonEncode;
    NeoScript::NativeObjectDesc decode;
    decode.name = "$neocore_json_decode";
    decode.method = &DispatchJsonDecode;
    NeoScript::NativeObjectDesc lastError;
    lastError.name = "$neocore_json_error";
    lastError.method = &DispatchJsonError;
    if (runtime.RegisterObject(encode) && runtime.RegisterObject(decode) && runtime.RegisterObject(lastError)) return true;
    error = "could not register typed JSON functions";
    return false;
}

static TypeId BoundaryTypeByName(const TypeRegistry& types, const std::string& name)
{
    TypeId displayed = InvalidType;
    for(TypeId type=1; types.Get(type).kind!=TypeKind::Invalid; ++type)
    {
        if(types.DisplayName(type)==name) return type;
        if(types.DiagnosticName(type)==name)
        {
            if(displayed!=InvalidType) throw std::invalid_argument("ambiguous module type name: " + name);
            displayed=type;
        }
    }
    if(displayed!=InvalidType) return displayed;
    throw std::invalid_argument("type is not declared by this program: " + name);
}

Scalar Program::CreateValue(const std::string& typeName, Error& error)
{
    error = Error();
    try
    {
        const TypeId type=BoundaryTypeByName(impl_->checked.types,typeName);
        if (impl_->checked.types.Get(type).kind == TypeKind::Struct)
            return DefaultBoundaryValue(*impl_->runtime,impl_->checked.types,type,impl_);
        return BoundaryAccess::Wrap(*impl_->runtime,impl_->checked.types,type,impl_,
            NewCollection(*impl_->runtime,impl_->checked.types,type,impl_));
    }
    catch (const std::exception& failure) { error.message = failure.what(); }
    return Scalar();
}

Scalar Program::CreateValue(const std::string& typeName, const std::vector<Scalar>& fields, Error& error)
{
    error=Error();
    try
    {
        const auto& types=impl_->checked.types;
        const TypeId type=BoundaryTypeByName(types,typeName);
        const TypeDesc& desc=types.Get(type);
        if(desc.kind!=TypeKind::Struct) throw std::invalid_argument("field initialization requires a struct type");
        if(fields.size()!=desc.fields.size()) throw std::invalid_argument("struct field count does not match its declaration");
        const auto value=NewCollection(*impl_->runtime,types,type,impl_);
        for(std::size_t index=0; index<fields.size(); ++index)
            if(!NeoCoreBackend::ValueSet(value,index,BoundaryAccess::Copy(*impl_->runtime,types,desc.fields[index].type,impl_,fields[index])))
                throw std::runtime_error("could not initialize struct field");
        return BoundaryAccess::Wrap(*impl_->runtime,types,type,impl_,value);
    }
    catch(const std::exception& failure) { error.message=failure.what(); }
    return Scalar();
}

Scalar Program::FindFunction(const std::string& name, Error& error)
{
    error=Error();
    try
    {
        const StaticFunctionSignature* signature=nullptr;
        for(const auto& candidate:impl_->checked.functions)
            if(candidate.name==name && candidate.exported) { signature=&candidate; break; }
        if(!signature) throw std::invalid_argument("exported function not found: "+name);
        const TypeId type=impl_->checked.types.FunctionOf(signature->returnType,signature->parameterTypes);
        return BoundaryAccess::Wrap(*impl_->runtime,impl_->checked.types,type,impl_,
            NeoCoreBackend::FindFunction(*impl_->runtime,impl_->program,name,impl_));
    }
    catch(const std::exception& failure) { error.message=failure.what(); }
    return Scalar();
}

Scalar Program::ParseJson(const std::string& typeName, const std::string& json, Error& error, bool strictIntegers)
{
    error=Error();
    try
    {
        if (!defaultInstance_) { RequireInstance(error); return Scalar(); }
        if(defaultInstance_->IsExecuting()) throw std::logic_error("cannot parse JSON through the default instance during execution");
        const TypeId type=BoundaryTypeByName(impl_->checked.types,typeName);
        return BoundaryAccess::ParseJson(*defaultInstance_,type,json,strictIntegers,error.message);
    }
    catch(const std::exception& failure) { error.message=failure.what(); }
    return Scalar();
}

std::string Program::ToJson(const Scalar& value, Error& error, bool sortKeys)
{
    error=Error();
    try
    {
        const auto& types=impl_->checked.types;
        const TypeId type=value.bound_?BoundaryTypeByName(types,value.typeName()):ScalarType(types,value.kind());
        if(type==InvalidType || type==types.Void() || value.kind()==Scalar::Kind::Object)
            throw std::invalid_argument("value cannot be encoded as JSON");
        if(value.kind()==Scalar::Kind::Null) return "null";
        const auto raw=BoundaryAccess::Copy(*impl_->runtime,types,type,impl_,value);
        if (!types.IsJsonType(type))
            throw std::invalid_argument("JSON does not support this declared type: " + types.DiagnosticName(type));
        std::string result;
        std::vector<std::string> warnings;
        if(!NeoCoreBackend::EncodeJson(raw,types,type,sortKeys,result,error.message,warnings)) return std::string();
        return result;
    }
    catch(const std::exception& failure) { error.message=failure.what(); }
    return std::string();
}

Result Instance::ReadGlobal(const std::string& name)
{
    try
    {
        if (impl_->executing || impl_->suspended || impl_->module->runtimeState->debugNotifications)
            return Failure("cannot read globals while the instance is busy",impl_->sourceName);
        const StaticGlobalSignature* global = nullptr;
        for (const auto& candidate : impl_->checked.globals)
            if (candidate.name == name && candidate.exported) { global=&candidate; break; }
        if (!global) return Failure("exported global not found: " + name,impl_->sourceName);
        Result result;
        auto value=NeoCoreBackend::ReadGlobal(*impl_->runtime,impl_->instance,name,impl_->module);
        if (global->boxed) value = NeoCoreBackend::ValueAt(value, 0);
        result.value=BoundaryAccess::Wrap(*impl_->runtime,impl_->checked.types,global->type,impl_->module,value);
        if(result.value.kind()==Scalar::Kind::Struct)
            result.value=BoundaryAccess::Wrap(*impl_->runtime,impl_->checked.types,global->type,impl_->module,
                BoundaryAccess::Copy(*impl_->runtime,impl_->checked.types,global->type,impl_->module,result.value));
        return result;
    }
    catch(const std::exception& failure) { return Failure(failure.what(),impl_->sourceName); }
}
Result Instance::WriteGlobal(const std::string& name, const Scalar& value)
{
    try
    {
        if (impl_->executing || impl_->suspended || impl_->module->runtimeState->debugNotifications)
            return Failure("cannot write globals while the instance is busy",impl_->sourceName);
        const StaticGlobalSignature* global = nullptr;
        for (const auto& candidate : impl_->checked.globals)
            if (candidate.name == name && candidate.exported) { global=&candidate; break; }
        if (!global) return Failure("exported global not found: " + name,impl_->sourceName);
        if (!BoundaryAccess::Accepts(impl_->checked.types,global->type,value))
            return Failure("global value requires " + impl_->checked.types.DisplayName(global->type),impl_->sourceName);
        if(value.bound_ && (value.bound_->lifetime.get() != impl_->module.get() ||
            !NeoCoreBackend::CanPassValue(*impl_->runtime,impl_->instance,value.bound_->value)))
            return Failure("global value belongs to another program or contains an unavailable closure, coroutine or AsyncRequest",impl_->sourceName);
        const auto stored=BoundaryAccess::Copy(*impl_->runtime,impl_->checked.types,global->type,impl_->module,value);
        const bool written = global->boxed ? NeoCoreBackend::ValueSet(NeoCoreBackend::ReadGlobal(*impl_->runtime,impl_->instance,name,impl_->module),0,stored)
            : NeoCoreBackend::WriteGlobal(*impl_->runtime,impl_->instance,name,stored);
        if (!written)
            return Failure("could not update exported global",impl_->sourceName);
        return Result();
    }
    catch(const std::exception& failure) { return Failure(failure.what(),impl_->sourceName); }
}

Result Instance::Call(const std::string& name, const std::vector<Scalar>& arguments, const ExecutionLimits& limits)
{ return Invoke(name,nullptr,arguments,limits); }
Result Instance::Call(const Scalar& function, const std::vector<Scalar>& arguments, const ExecutionLimits& limits)
{
    // 첫 호출의 전역 코드가 호스트의 콜백 등록을 교체하거나 목록을 재할당할 수 있다.
    // Invoke가 실행하거나 재개용으로 보관할 때까지 요청받은 함수 값을 유지한다.
    if (impl_->topLevel == Impl::TopLevel::Pending && function.kind() == Scalar::Kind::Function)
    {
        const Scalar requested = function;
        return Invoke("<callback>", &requested, arguments, limits);
    }
    return Invoke("<callback>", &function, arguments, limits);
}

Result Instance::Invoke(const std::string& name, const Scalar* function, const std::vector<Scalar>& arguments, const ExecutionLimits& limits)
{
    if (impl_->module->runtimeState->debugNotifications)
        return Failure("cannot execute from a debugger stop notification", impl_->sourceName);
    if (impl_->suspended) return Failure("instance has a suspended call; resume it before starting another call", impl_->sourceName);
    if (limits.timeoutMs < -1) return impl_->Refuse("call timeout must be -1 or nonnegative");
    Result result;
    result.status = ExecutionStatus::Failed;
    result.error.sourceName = impl_->sourceName;
    const StaticFunctionSignature* signature = nullptr;
    StaticFunctionSignature callable;
    if (function)
    {
        if (function->kind() == Scalar::Kind::Null)
            return impl_->Refuse("callback is null");
        if(function->kind()!=Scalar::Kind::Function || !function->bound_ ||
            function->bound_->runtime!=impl_->runtime || function->bound_->lifetime.get()!=impl_->module.get())
            return impl_->Refuse("callback does not belong to this program");
        if(!NeoCoreBackend::CanPassValue(*impl_->runtime,impl_->instance,function->bound_->value))
            return impl_->Refuse("callback is unavailable in this instance");
        const TypeDesc& desc=function->bound_->types->Get(function->bound_->type);
        callable.name=name;
        callable.parameterTypes=desc.parameters;
        callable.returnType=desc.returnType;
        signature=&callable;
    }
    else for (const auto& candidate : impl_->checked.functions)
        if (candidate.name == name && candidate.exported) { signature = &candidate; break; }
    if (!signature) return impl_->Refuse("exported function not found: " + name);
    if (signature->parameterTypes.size() != arguments.size())
        return impl_->Refuse("argument count mismatch for " + name);
    const TypeRegistry& types = impl_->checked.types;
    const TypeId hostReturn = signature->returnType;
    const TypeKind hostKind = types.Get(hostReturn).kind;
    if (hostKind != TypeKind::Void && hostKind != TypeKind::Int && hostKind != TypeKind::Float &&
        hostKind != TypeKind::Bool && hostKind != TypeKind::String &&
        hostKind != TypeKind::Vector2 && hostKind != TypeKind::Vector3 && hostKind != TypeKind::Vector4 &&
        hostKind != TypeKind::Quaternion && hostKind != TypeKind::Native && hostKind != TypeKind::Array &&
        hostKind != TypeKind::Array32 && hostKind != TypeKind::List && hostKind != TypeKind::Map &&
        hostKind != TypeKind::Set && hostKind != TypeKind::Function && hostKind != TypeKind::Struct &&
        hostKind != TypeKind::Enum)
    {
        // 호스트 경계로 전달할 수 없는 반환형이면 전역 코드나 함수 본문도 실행하지 않는다.
        return impl_->Refuse("host API does not support return type " + types.DisplayName(signature->returnType));
    }
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        if(arguments[i].bound_ && (arguments[i].bound_->lifetime.get()!=impl_->module.get() ||
            !NeoCoreBackend::CanPassValue(*impl_->runtime,impl_->instance,arguments[i].bound_->value)))
            return impl_->Refuse("argument belongs to another program or contains an unavailable closure, coroutine or AsyncRequest");
        if (!BoundaryAccess::Accepts(types,signature->parameterTypes[i],arguments[i]) ||
            arguments[i].kind() == Scalar::Kind::Void)
            return impl_->Refuse("argument " + std::to_string(i + 1) + " requires " +
                types.DisplayName(signature->parameterTypes[i]));
    }
    // Call의 예산은 요청한 함수가 시작할 때부터 적용한다. 전역 코드에 별도 제한이 필요하면
    // 호스트가 Call 전에 Run(limits)와 필요한 Resume을 끝낸다.
    Result startup = Run();
    if (!startup.ok()) return startup;
    if (startup.suspended())
    {
        // 최상위 코드가 양보해도 최초 요청의 함수와 소유 인자 값을 버리지 않는다.
        impl_->deferredCall = true;
        impl_->deferredName = name;
        impl_->deferredArguments = arguments;
        impl_->deferredLimits = limits;
        impl_->deferredFunction = function ? *function : Scalar();
        return startup;
    }
    if (impl_->module->runtimeState->debugger) impl_->module->runtimeState->debugger->ClearStop(*this);
    NeoScript::Invocation call = function ? NeoCoreBackend::CallFunction(*impl_->runtime,impl_->instance,function->bound_->value)
        : impl_->runtime->Call(impl_->instance, name);
    if (!call)
    {
        result.error = impl_->BackendError("could not invoke " + name);
        NeoCoreBackend::FailRunning(*impl_->runtime, impl_->instance, result.error.message);
        return result;
    }
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        const TypeId target = signature->parameterTypes[i];
        const Scalar& argument = arguments[i];
        switch (argument.kind())
        {
        case Scalar::Kind::Void: break;
        case Scalar::Kind::Int:
            if (target == types.Float()) call.argFloat(static_cast<double>(argument.asInt()));
            else call.argInt(argument.asInt());
            break;
        case Scalar::Kind::Float: call.argFloat(argument.asFloat()); break;
        case Scalar::Kind::Bool: call.argBool(argument.asBool()); break;
        case Scalar::Kind::String: call.argString(argument.asString()); break;
        case Scalar::Kind::Null:
            if (!NeoCoreBackend::AppendNull(call)) return impl_->Refuse("could not append null argument");
            break;
        case Scalar::Kind::Vector2: call.argVec(argument.asVector(), 2); break;
        case Scalar::Kind::Vector3: call.argVec(argument.asVector(), 3); break;
        case Scalar::Kind::Vector4:
        case Scalar::Kind::Quaternion: call.argVec(argument.asVector(), 4); break;
        case Scalar::Kind::Object:
        {
            const std::uint64_t id = argument.asObject();
            std::int64_t bits;
            std::memcpy(&bits, &id, sizeof(bits));
            call.argInt(bits);
            break;
        }
        case Scalar::Kind::List:
        case Scalar::Kind::Map:
        case Scalar::Kind::Set:
        case Scalar::Kind::Array:
        case Scalar::Kind::Function:
        case Scalar::Kind::Struct:
            try
            {
                if (!NeoCoreBackend::AppendValue(call,BoundaryAccess::Copy(*impl_->runtime,types,target,impl_->module,argument)))
                    return impl_->Refuse("could not transfer typed argument");
            }
            catch(const std::exception& failure) { return impl_->Refuse(failure.what()); }
            break;
        }
    }
    ExecutionScope executing(impl_->executing, impl_->module->runtimeState->executing, *impl_->runtime);
    const NeoScript::RunStatus status = call.timeout(limits.timeoutMs).budget(limits.instructionBudget).invoke();
    if (status == NeoScript::RunStatus::Suspended || status == NeoScript::RunStatus::Yielded)
    {
        impl_->suspended = true;
        impl_->pending = std::move(call);
        impl_->pendingOwnedSignature = *signature;
        impl_->pendingSignature = &impl_->pendingOwnedSignature;
        impl_->pendingName = name;
        result.status = ExecutionStatus::Suspended;
        return result;
    }
    if (status != NeoScript::RunStatus::Completed)
    {
        result.error = TranslateError(call.error(), impl_->sourceName);
        impl_->module->bundle.TranslateRuntime(result.error);
        if (result.error.ok()) result.error = impl_->BackendError("function did not complete");
        return result;
    }
    return impl_->ReadResult(call, *signature, name);
}

Result Instance::Impl::ReadResult(NeoScript::Invocation& call, const StaticFunctionSignature& signature, const std::string& name)
{
    Result result;
    result.status = ExecutionStatus::Failed;
    result.error.sourceName = sourceName;
    const TypeRegistry& types = checked.types;
    TypeId expected = signature.returnType;
    const TypeKind expectedKind = types.Get(expected).kind;
    if (expectedKind == TypeKind::Array || expectedKind == TypeKind::Array32 || expectedKind == TypeKind::List ||
        expectedKind == TypeKind::Map || expectedKind == TypeKind::Set || expectedKind == TypeKind::Function || expectedKind == TypeKind::Struct)
    {
        try
        {
            result.value = BoundaryAccess::Wrap(*runtime,types,signature.returnType,module,NeoCoreBackend::CaptureResult(call,module));
            if (expectedKind == TypeKind::Struct && result.value.kind() != Scalar::Kind::Null)
                result.value = BoundaryAccess::Wrap(*runtime,types,expected,module,BoundaryAccess::Copy(*runtime,types,expected,module,result.value));
            result.status = ExecutionStatus::Completed;
        }
        catch (const std::exception& failure) { result.error.message = failure.what(); }
        return result;
    }
    switch (call.retType())
    {
    case NeoScript::ValueType::None:
        if (signature.returnType != types.Void()) result.value = Scalar::Null();
        break;
    case NeoScript::ValueType::Bool: result.value = Scalar::Bool(call.retBool()); break;
    case NeoScript::ValueType::Int:
        if (expectedKind == TypeKind::Native)
        {
            const std::int64_t bits = call.retInt();
            std::uint64_t objectId;
            std::memcpy(&objectId, &bits, sizeof(objectId));
            if (!objectId) { result.error.message = "backend returned an invalid object ID"; return result; }
            result.value = Scalar::Object(types.Get(expected).name, objectId);
        }
        else result.value = Scalar::Int(call.retInt());
        break;
    case NeoScript::ValueType::Float: result.value = Scalar::Float(call.retFloat()); break;
    case NeoScript::ValueType::String: result.value = Scalar::String(call.retString().str()); break;
    case NeoScript::ValueType::Vec2:
    case NeoScript::ValueType::Vec3:
    case NeoScript::ValueType::Vec4:
    {
        float components[4] = {};
        const int dimension = expectedKind == TypeKind::Vector2 ? 2 : expectedKind == TypeKind::Vector3 ? 3 : 4;
        if (!call.retVec(components, dimension)) { result.error.message = "backend vector dimension mismatch"; return result; }
        const Scalar::Kind kind = expectedKind == TypeKind::Quaternion ? Scalar::Kind::Quaternion :
            dimension == 2 ? Scalar::Kind::Vector2 : dimension == 3 ? Scalar::Kind::Vector3 : Scalar::Kind::Vector4;
        result.value = Scalar::Vector(kind, components);
        break;
    }
    default: result.error.message = "backend returned an unsupported host value"; return result;
    }
    // 실제 값의 타입도 대조하여 변환 누락을 호스트로 조용히 전달하지 않는다.
    TypeId actual = result.value.kind() == Scalar::Kind::Object
        ? types.LookupNamed(result.value.objectType()) : ScalarType(types, result.value.kind());
    expected = Underlying(types, expected);
    if (expected != actual && !(types.AllowsNull(expected) && actual == types.Null()))
        result.error.message = "backend result type disagrees with the static signature of " + name;
    result.status = result.error.ok() ? ExecutionStatus::Completed : ExecutionStatus::Failed;
    return result;
}


Result Instance::Resume(double deltaTime, std::uint32_t instructionBudget)
{
    if (impl_->module->runtimeState->debugNotifications)
        return Failure("cannot execute from a debugger stop notification", impl_->sourceName);
    if (!std::isfinite(deltaTime) || deltaTime < 0.0 || deltaTime > (std::numeric_limits<float>::max)())
        return impl_->Refuse("resume delta time must be finite and nonnegative");
    if (impl_->executing) return impl_->Refuse("cannot resume an executing instance");
    if (!impl_->suspended) return Failure("instance has no suspended execution", impl_->sourceName);
    NeoScript::ResumeDesc desc;
    desc.deltaTime = static_cast<float>(deltaTime);
    desc.instructionBudget = instructionBudget;
    ExecutionScope executing(impl_->executing, impl_->module->runtimeState->executing, *impl_->runtime);
    impl_->suspended = false;
    const NeoScript::RunStatus status = impl_->runtime->Resume(impl_->instance, desc);
    Result result;
    if (status == NeoScript::RunStatus::Suspended || status == NeoScript::RunStatus::Yielded)
    {
        impl_->suspended = true;
        result.status = ExecutionStatus::Suspended;
        return result;
    }
    impl_->suspended = false;
    if (status != NeoScript::RunStatus::Completed)
    {
        result.status = ExecutionStatus::Failed;
        result.error = impl_->BackendError("resumed execution did not complete");
    }
    else if (impl_->pendingSignature)
        result = impl_->ReadResult(impl_->pending, *impl_->pendingSignature, impl_->pendingName);
    if (impl_->topLevel == Impl::TopLevel::Running)
    {
        impl_->topLevel = Impl::TopLevel::Finished;
        impl_->topLevelResult = result;
    }
    impl_->pending = NeoScript::Invocation();
    impl_->pendingSignature = nullptr;
    impl_->pendingName.clear();
    if (impl_->deferredCall)
    {
        const std::string name = std::move(impl_->deferredName);
        std::vector<Scalar> arguments = std::move(impl_->deferredArguments);
        Scalar function = std::move(impl_->deferredFunction);
        impl_->deferredCall = false;
        if (result.ok()) return function.kind() == Scalar::Kind::Function
            ? Call(function,arguments,impl_->deferredLimits) : Call(name, arguments, impl_->deferredLimits);
    }
    return result;
}

}

#include "NeoCoreDebugger.inl"
