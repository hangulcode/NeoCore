#include "NeoCoreDebugger.h"
#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <unordered_map>

namespace NeoCore
{
struct Debugger::Impl : NeoScript::IDebugListener
{
    struct FrameValues
    {
        std::vector<DebugVariable> locals;
        std::unordered_map<std::string, std::size_t> byName;
    };
    struct Target
    {
        Instance* instance = nullptr;
        std::weak_ptr<int> lifetime;
        NeoScript::InstanceHandle handle;
        bool stopped = false;
        bool faulted = false;
        DebugLocation location;
        std::vector<DebugStackFrame> frames;
        std::map<int, FrameValues> variables;
    };
    Runtime::Impl* state;
    NeoScript::IDebugger* backend;
    NeoCore::IDebugListener* listener = nullptr;
    std::vector<Target> targets;

    explicit Impl(Runtime::Impl* owner) : state(owner), backend(owner->runtime->GetDebugger())
    { if (backend) backend->SetListener(this); }
    ~Impl() { if (backend) backend->SetListener(nullptr); }

    Target* Find(Instance& instance)
    {
        if (!instance.impl_ || instance.impl_->module->runtimeState.get() != state) return nullptr;
        for (Target& target : targets)
            if (!target.lifetime.expired() && target.instance == &instance &&
                target.handle.id == instance.impl_->instance.id && target.handle.generation == instance.impl_->instance.generation &&
                target.lifetime.lock() == instance.impl_->debugLifetime) return &target;
        return nullptr;
    }
    std::string Normalize(std::string path) const
    {
#ifndef _WIN32
        std::replace(path.begin(), path.end(), '\\', '/');
#endif
        return NormalizeSourcePath(std::move(path), state->lowercasePaths);
    }
    // 백엔드의 위치는 (파일 번호, 그 파일 안의 줄)이다. 파일 번호를 소스 이름으로 바꾼다.
    static DebugLocation Location(const Program::Impl& program, int file, int line)
    {
        DebugLocation value;
        value.sourceName = file > 0 && static_cast<std::size_t>(file) < program.bundle.sourceFiles.size()
            ? program.bundle.sourceFiles[static_cast<std::size_t>(file)] : program.sourceName;
        value.line = line;
        return value;
    }
    static std::string Name(const Program::Impl& program, const std::string& name)
    {
        const auto found = program.bundle.symbolNames.find(name);
        return found == program.bundle.symbolNames.end() ? name : found->second;
    }
    static DebugVariable Variable(const NeoScript::DebugVariable& source)
    {
        DebugVariable result;
        result.name = source.name; result.type = source.type; result.value = source.value;
        result.scope = source.scope; result.symbolId = source.symbolId;
        for (const auto& child : source.children) result.children.push_back(Variable(child));
        return result;
    }
    // 저장된 원시 숫자에 정적 타입을 결합한다. 미등록 값은 캐스팅 문법으로 그대로 나타낸다.
    static std::string EnumValue(const TypeRegistry& types, TypeId id, const std::string& text)
    {
        std::int64_t number;
        if (!NeoScript::JsonInternal::ParseCanonicalInt64(text, number)) return text;
        const EnumMember* member = types.FindEnumMember(id, number);
        const std::string name = types.DiagnosticName(id);
        if (member) return name + "." + member->name + " (" + text + ")";
        return name + "(" + text + ")";
    }
    // 저장 셀을 벗긴 지역 변수와 클로저 캡처에 원본 선언의 이름과 타입을 적용한다.
    static bool DescribeSymbol(const Program::Impl& program, DebugVariable& value, unsigned depth)
    {
        const auto& symbols = program.checked.debugSymbols;
        if (!value.symbolId || value.symbolId > symbols.size()) return false;
        const auto& symbol = symbols[value.symbolId - 1];
        value.name = Name(program, symbol.name);
        Value(program, value, symbol.type, depth);
        return true;
    }
    static void Value(const Program::Impl& program, DebugVariable& value, TypeId id, unsigned depth = 0)
    {
        if (depth > 16 || value.type == "omitted" || value.type == "unavailable") return;
        const TypeRegistry& types = program.checked.types;
        const TypeDesc& type = types.Get(id);
        const bool isNull = value.type == "none";
        value.type = types.DiagnosticName(id);
        // null 을 담을 수 있는 타입의 null 값은 자식 없이 그대로 보인다.
        if (isNull && types.AllowsNull(id)) { value.value = "null"; return; }
        if (type.kind == TypeKind::String) { value.value = QuotedLiteral(value.value); return; }
        if (type.kind == TypeKind::Enum) { value.value = EnumValue(types, id, value.value); return; }
        if (type.kind == TypeKind::Quaternion)
        {
            // VM은 Vector4와 저장 형식을 공유한다. 값과 표시 순서는 유지하고 성분 이름만 바꾼다.
            for (std::size_t i = 0; i < value.children.size() && i < 4; ++i)
                value.children[i].name = "wxyz"[i];
        }
        else if (type.kind == TypeKind::Struct)
        {
            value.type = Name(program, type.name); value.value = value.type;
            for (std::size_t i = 0; i < value.children.size() && i < type.fields.size(); ++i)
            {
                if (value.children[i].type == "omitted") break;
                value.children[i].name = type.fields[i].name;
                Value(program, value.children[i], type.fields[i].type, depth + 1);
            }
        }
        else if (type.kind == TypeKind::Function)
        {
            for (auto& child : value.children)
                if (child.type != "omitted") DescribeSymbol(program, child, depth + 1);
        }
        else if (type.kind == TypeKind::List || type.kind == TypeKind::Array || type.kind == TypeKind::Array32 || type.kind == TypeKind::Set)
        {
            // 배열의 원소 저장 타입 대신 선언 타입을 표시하고 개수는 스냅샷에서 유지한다.
            if (type.kind == TypeKind::Array || type.kind == TypeKind::Array32)
            {
                const auto count = value.value.find('(');
                if (count != std::string::npos) value.value.replace(0, count, value.type);
            }
            for (auto& child : value.children) Value(program, child, type.element, depth + 1);
        }
        else if (type.kind == TypeKind::Map)
        {
            const bool enumKey = types.Get(type.key).kind == TypeKind::Enum;
            for (auto& child : value.children)
            {
                if (enumKey && child.name.size() > 2 && child.name.front() == '[' && child.name.back() == ']')
                    child.name = "[" + EnumValue(types, type.key, child.name.substr(1, child.name.size() - 2)) + "]";
                Value(program, child, type.value, depth + 1);
            }
        }
    }
    static void Variables(const Program::Impl& program, const std::vector<NeoScript::DebugVariable>& raw, FrameValues& output)
    {
        output.locals.reserve(raw.size());
        for (const auto& source : raw)
        {
            DebugVariable value = Variable(source);
            // 생략 안내는 선언이 없으므로 기호 조회와 타입 변환을 거치지 않는다.
            if (value.type != "omitted")
            {
                if (!DescribeSymbol(program, value, 0)) continue;
                output.byName.emplace(value.name, output.locals.size());
            }
            output.locals.push_back(std::move(value));
        }
    }
    void Capture(Target& target, const NeoScript::DebugLocation& location, bool faulted)
    {
        const Program::Impl& program = *target.instance->impl_->module;
        target.stopped = true; target.faulted = faulted;
        target.location = Location(program, location.file, location.line);
        target.frames.clear(); target.variables.clear();
        std::vector<NeoScript::DebugStackFrame> frames;
        backend->GetStackTrace(target.handle, frames);
        for (const auto& frame : frames)
        {
            DebugStackFrame translated;
            translated.frameId = frame.frameId; translated.functionName = program.bundle.FrameName(frame.functionName);
            translated.location = Location(program, frame.file, frame.line); target.frames.push_back(translated);
            std::vector<NeoScript::DebugVariable> variables;
            backend->GetFrameVariables(target.handle, frame.frameId, variables);
            Variables(program, variables, target.variables[frame.frameId]);
        }
    }
    void OnStopped(NeoScript::InstanceHandle handle, const NeoScript::DebugLocation& location, NeoScript::DebugStopReason reason) override
    {
        for (Target& target : targets)
        {
            if (target.lifetime.expired() || target.handle.id != handle.id || target.handle.generation != handle.generation) continue;
            Capture(target, location, reason == NeoScript::DebugStopReason::Exception);
            const DebugLocation stoppedLocation = target.location;
            if (listener)
            {
                // 정지 알림에서는 조회만 허용하고 같은 런타임의 실행 재진입을 막는다.
                struct NotificationScope
                {
                    explicit NotificationScope(unsigned& count) : count_(count) { ++count_; }
                    ~NotificationScope() { --count_; }
                    unsigned& count_;
                } notification(state->debugNotifications);
                listener->OnStopped(*target.instance, stoppedLocation, static_cast<DebugStopReason>(reason));
            }
            return;
        }
    }
    bool Control(Instance& instance, int operation)
    {
        Target* target = Find(instance);
        if (!target || !backend || instance.IsExecuting()) return false;
        if (operation != 4 && (!backend->IsPaused(target->handle) || target->faulted)) return false;
        switch (operation)
        {
        case 0: backend->Continue(target->handle); break;
        case 1: backend->StepInto(target->handle); break;
        case 2: backend->StepOver(target->handle); break;
        case 3: backend->StepOut(target->handle); break;
        case 4:
            if (target->faulted)
            {
                backend->Continue(target->handle);
                target->faulted = target->stopped = false;
                target->frames.clear(); target->variables.clear();
            }
            backend->Pause(target->handle); return true;
        default: return false;
        }
        target->stopped = false; target->frames.clear(); target->variables.clear();
        return true;
    }
};

Debugger::Debugger(Runtime& runtime) : impl_(new Impl(runtime.impl_.get())) {}
Debugger::~Debugger() = default;
bool Debugger::Attach(Instance& instance, Error& error)
{
    error = Error();
    if (!impl_->backend || !instance.impl_ || instance.impl_->module->runtimeState.get() != impl_->state)
    { error.message = "debug instance must belong to this runtime"; return false; }
    if (instance.IsExecuting()) { error.message = "cannot attach while the instance is executing"; return false; }
    if (impl_->Find(instance)) return true;
    impl_->targets.erase(std::remove_if(impl_->targets.begin(), impl_->targets.end(), [](const Impl::Target& target) { return target.lifetime.expired(); }), impl_->targets.end());
    Impl::Target target;
    target.instance = &instance; target.lifetime = instance.impl_->debugLifetime; target.handle = instance.impl_->instance;
    impl_->targets.push_back(target);
    // 디버거 생성 뒤 만들어진 워커에도 정지 알림 어댑터를 설치한다.
    impl_->backend->SetBreakpoints(target.handle, std::vector<NeoScript::DebugBreakpoint>());
    return true;
}
void Debugger::Detach(Instance& instance)
{
    Impl::Target* target = impl_->Find(instance);
    // 정지 알림 도중 Continue로 정지를 풀면 VM이 남은 명령을 실행하지 않고 완료로 판정한다.
    if (!target || instance.IsExecuting()) return;
    if (impl_->backend)
    {
        impl_->backend->SetBreakpoints(target->handle, std::vector<NeoScript::DebugBreakpoint>());
        impl_->backend->SetSliceBudget(target->handle, 0);
        impl_->backend->Continue(target->handle);
    }
    impl_->targets.erase(std::remove_if(impl_->targets.begin(), impl_->targets.end(), [&](const Impl::Target& value) { return value.instance == &instance; }), impl_->targets.end());
}
void Debugger::SetListener(IDebugListener* listener) { impl_->listener = listener; }
void Debugger::ClearStop(Instance& instance)
{
    Impl::Target* target = impl_->Find(instance);
    if (!target) return;
    // 오류 컨텍스트는 이미 반납되었으므로 다음 실행에는 이전 정지 모드를 남기지 않는다.
    if (target->faulted) impl_->backend->Continue(target->handle);
    target->stopped = false; target->faulted = false;
    target->location = DebugLocation(); target->frames.clear(); target->variables.clear();
}
bool Debugger::SetBreakpoints(Instance& instance, const std::vector<DebugLocation>& points, Error& error)
{
    error = Error();
    Impl::Target* target = impl_->Find(instance);
    if (!target || instance.IsExecuting()) { error.message = "debug instance is not attached or is executing"; return false; }
    std::vector<NeoScript::DebugBreakpoint> backend;
    // 파일 이름은 점마다 다시 정규화하지 않도록 한 번만 바꿔 둔다.
    const std::vector<std::string>& names = instance.impl_->module->bundle.sourceFiles;
    std::vector<std::string> files;
    files.reserve(names.size());
    for (const std::string& name : names) files.push_back(impl_->Normalize(name));
    for (const DebugLocation& point : points)
    {
        if (point.line <= 0) { error.message = "breakpoint line must be positive"; return false; }
        // 줄을 적지 못한 구간(65,535 번째 줄 이후)에는 걸 수 없다. 실행 가능 위치에도 나오지 않는다.
        if (point.line >= DebugLineUnknown) continue;
        const std::string path = impl_->Normalize(point.sourceName);
        for (std::size_t i = 0; i < files.size(); ++i)
        {
            if (files[i] != path) continue;
            NeoScript::DebugBreakpoint bp; bp.file = static_cast<int>(i); bp.line = point.line; backend.push_back(bp);
        }
    }
    impl_->backend->SetBreakpoints(target->handle, backend); return true;
}
bool Debugger::Continue(Instance& instance) { return impl_->Control(instance, 0); }
bool Debugger::StepInto(Instance& instance) { return impl_->Control(instance, 1); }
bool Debugger::StepOver(Instance& instance) { return impl_->Control(instance, 2); }
bool Debugger::StepOut(Instance& instance) { return impl_->Control(instance, 3); }
bool Debugger::Pause(Instance& instance) { return impl_->Control(instance, 4); }
bool Debugger::IsPaused(Instance& instance) const
{ Impl::Target* target = impl_->Find(instance); return target && impl_->backend && impl_->backend->IsPaused(target->handle); }
bool Debugger::SetSliceBudget(Instance& instance, std::uint32_t budget)
{
    Impl::Target* target = impl_->Find(instance);
    if (!target || instance.IsExecuting()) return false;
    impl_->backend->SetSliceBudget(target->handle, budget);
    return true;
}
bool Debugger::GetLocation(Instance& instance, DebugLocation& location) const
{
    location = DebugLocation(); Impl::Target* target = impl_->Find(instance);
    if (!target || !target->stopped || (!target->faulted && !impl_->backend->IsPaused(target->handle))) return false;
    location = target->location; return true;
}
bool Debugger::GetStackTrace(Instance& instance, std::vector<DebugStackFrame>& frames) const
{
    frames.clear(); Impl::Target* target = impl_->Find(instance);
    if (!target || !target->stopped || (!target->faulted && !impl_->backend->IsPaused(target->handle))) return false;
    frames = target->frames; return true;
}
bool Debugger::GetFrameVariables(Instance& instance, int frameId, std::vector<DebugVariable>& variables) const
{
    variables.clear(); Impl::Target* target = impl_->Find(instance);
    if (!target || !target->stopped || (!target->faulted && !impl_->backend->IsPaused(target->handle))) return false;
    const auto found = target->variables.find(frameId);
    if (found == target->variables.end()) return false;
    variables = found->second.locals; return true;
}
bool Debugger::GetVariable(Instance& instance, int frameId, const std::string& name, DebugVariable& value) const
{
    value = DebugVariable();
    Impl::Target* target = impl_->Find(instance);
    if (!target || !target->stopped || name.empty() ||
        (!target->faulted && !impl_->backend->IsPaused(target->handle))) return false;
    const auto found = target->variables.find(frameId);
    if (found == target->variables.end()) return false;
    const auto& frame = found->second;
    const auto local = frame.byName.find(name);
    if (local != frame.byName.end())
    {
        value = frame.locals[local->second];
        return true;
    }
    if (target->faulted) return false;
    NeoScript::DebugVariable raw;
    const bool omitted = !frame.locals.empty() && frame.locals.back().type == "omitted";
    if (!impl_->backend->GetVariable(target->handle, frameId, name, omitted, raw)) return false;
    value = Impl::Variable(raw);
    return Impl::DescribeSymbol(*instance.impl_->module, value, 0);
}
bool Debugger::GetExecutableLocations(const Program& program, std::vector<DebugLocation>& locations) const
{
    locations.clear();
    if (!impl_->backend || !program.impl_ || program.impl_->runtimeState.get() != impl_->state) return false;
    std::vector<NeoScript::DebugLocation> raw; impl_->backend->GetExecutableLocations(program.impl_->program, raw);
    std::set<std::pair<std::string, int>> seen;
    for (const auto& item : raw)
    {
        DebugLocation location = Impl::Location(*program.impl_, item.file, item.line);
        if (location.line > 0 && seen.insert(std::make_pair(location.sourceName, location.line)).second) locations.push_back(location);
    }
    return true;
}
bool Debugger::GetSourceFiles(const Program& program, std::vector<std::string>& files) const
{
    files.clear();
    if (!program.impl_ || program.impl_->runtimeState.get() != impl_->state) return false;
    files = program.impl_->bundle.sourceFiles;
    return true;
}
}
