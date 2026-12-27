#include "NeoCoreDebugger.h"
#include "NeoCoreHost.h"
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace
{
int checks = 0, failures = 0;
void Check(bool condition, const std::string& message)
{
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message.c_str()); }
}
struct Listener : NeoCore::IDebugListener
{
    NeoCore::Instance* stopped = nullptr;
    NeoCore::DebugLocation location;
    NeoCore::DebugStopReason reason = NeoCore::DebugStopReason::Pause;
    int count = 0;
    NeoCore::Debugger* debugger = nullptr;
    NeoCore::Instance* peer = nullptr;
    bool inspection = false;
    bool reentryRejected = false;
    bool detachOnStop = false;
    void OnStopped(NeoCore::Instance& instance, const NeoCore::DebugLocation& at, NeoCore::DebugStopReason why) override
    {
        stopped = &instance; location = at; reason = why; ++count;
        if (detachOnStop) debugger->Detach(instance);
        if (peer)
        {
            std::vector<NeoCore::DebugStackFrame> frames;
            inspection = debugger->GetStackTrace(instance, frames) && !frames.empty();
            const NeoCore::Result run = instance.Run();
            const NeoCore::Result call = instance.Call("Step", {NeoCore::Scalar::Int(0)});
            const NeoCore::Result resume = instance.Resume();
            const NeoCore::Result other = peer->Call("Step", {NeoCore::Scalar::Int(0)});
            // 알림에서 거부한 호출은 정지한 실행을 끝내지 않는다.
            NeoCore::ExecutionLimits invalid;
            invalid.timeoutMs = -2;
            reentryRejected = !run.ok() && !call.ok() && !resume.ok() && !other.ok() &&
                !instance.Run(invalid).ok() && !instance.Call("Missing").ok() && !instance.Resume(-1.0).ok();
            peer = nullptr;
        }
    }
};
NeoCore::DebugLocation Point(const char* file, int line)
{ NeoCore::DebugLocation point; point.sourceName = file; point.line = line; return point; }

// 같은 소스로 직접 컴파일한 프로그램과 디버그 이미지를 다시 불러온 프로그램을 각각 검사한다.
std::unique_ptr<NeoCore::Program> DebugProgram(NeoCore::Runtime& runtime, const char* source,
    const char* file, bool saved, NeoCore::Error& error)
{
    if (!saved) return runtime.Compile(source, error, file, true);
    std::vector<std::uint8_t> image;
    if (!runtime.CompileImage(source, image, error, file, true)) return nullptr;
    return runtime.LoadImage(image, error);
}

// 첫 핸들러의 오류는 바깥 호출에 남되 뒤의 핸들러가 실행되는지는 디버거 연결과 무관하다.
void CheckHandlerIsolation(bool saved)
{
    using namespace NeoCore;
    HostSchema schema;
    const auto service = schema.AddObject("Service");
    const auto fire = schema.AddMethod(service, "Fire", schema.Types().Int(), {});
    schema.AddGlobal("svc", service);
    int owner = 0;
    bool direct = false;
    std::string results;
    HostBindings bindings(schema, [](void* p, TypeId, ObjectHandle) -> void* { return p; }, &owner);
    Check(bindings.BindGlobal("svc", ObjectHandle(1)) && bindings.Bind(fire, [&](HostCall& call) {
        for (const char* name : {"Bad", "Good", "Good", "Good"})
        {
            const auto r = direct ? call.CallerInstance().Call(name) : call.CallScript(name);
            results += !r.ok() ? 'F' : r.suspended() ? 'P' : 'S';
        }
        call.ReturnInt(1);
        return true;
    }), "bind handler dispatcher");
    Error error;
    auto runtime = Runtime::Create(bindings, error);
    Check(bool(runtime), "create event runtime");
    if (!runtime) return;
    auto program = DebugProgram(*runtime, R"(
        export int gold=0;
        export int Bad(){list<int> values=[7]; return values[3];}
        export int Good(){gold+=10; return gold;}
        export int Start(){gold=0; return svc.Fire();}
    )", "handlers.nc", saved, error);
    Check(bool(program), "compile handlers: " + error.message);
    if (!program) return;
    auto target = program->CreateInstance(error);
    auto peer = program->CreateInstance(error);
    Check(target && peer, "create event instances");
    if (!target || !peer) return;
    const auto dispatch = [&](Instance& instance, const std::string& state) {
        for (bool useDirect : {false, true})
        {
            direct = useDirect;
            results.clear();
            const auto outer = instance.Call("Start");
            const auto gold = instance.ReadGlobal("gold");
            const std::string label = state + (saved ? " image" : " source") + (direct ? " Call" : " CallScript");
            Check(!outer.ok() && outer.error.message.find("list index out of range") != std::string::npos,
                label + " preserves the first error");
            Check(results == "FSSS" && gold.ok() && gold.value.asInt() == 30,
                label + " runs later handlers: " + results);
        }
    };
    dispatch(*peer, "before debugger creation");
    Debugger* debugger = runtime->GetDebugger();
    Check(debugger != nullptr, "get event debugger");
    if (!debugger) return;
    dispatch(*peer, "debugger only");
    Listener listener;
    debugger->SetListener(&listener);
    Check(debugger->Attach(*target, error), "attach event target");
    dispatch(*peer, "other target attached");
    auto later = program->CreateInstance(error);
    Check(bool(later), "create instance after attachment");
    if (later) dispatch(*later, "new instance");
    Check(listener.count == 0, "unattached handlers do not notify the debugger");
    Check(debugger->Attach(*peer, error) && debugger->SetBreakpoints(*peer, {}, error), "attach without breakpoints");
    Check(!peer->Call("Bad").ok() && listener.count == 1 && listener.stopped == peer.get() &&
        listener.reason == DebugStopReason::Exception, "empty breakpoints retain exception notifications");
    debugger->Detach(*peer);
    dispatch(*peer, "detached after error");
    Check(listener.count == 1 && !target->Call("Bad").ok() && listener.count == 2 && listener.stopped == target.get(),
        "detaching a peer leaves the target connected");
    Check(debugger->Attach(*peer, error), "reattach event peer");
    dispatch(*peer, "reattached");
    debugger->SetListener(nullptr);
}

// 두 런타임을 함께 둔다. 이후 Compile이나 LoadImage에서 옵션을 생략해도 생성 시의 규칙을 유지한다.
void CheckPathCase(NeoCore::Runtime& defaults)
{
    using namespace NeoCore;
    Error error;
    CompileOptions options;
    Check(options.lowercasePaths, "lowercase paths by default");
    options.lowercasePaths = false;
    auto exact = Runtime::Create(error, options);
    Check(bool(exact), "create case-sensitive runtime");
    if (!exact) return;
    options.lowercasePaths = true;
    for (Runtime* runtime : {exact.get(), &defaults})
    {
        Debugger* debugger = runtime->GetDebugger();
        Check(debugger != nullptr, "debugger for path case");
        if (!debugger) continue;
        const char* file = "MyGame/Step.nc";
        const char* source = "export int Step(int n){\n return n+1;\n}\n";
        for (bool saved : {false, true})
        {
            auto program = DebugProgram(*runtime, source, file, saved, error);
            Check(bool(program), "compile mixed-case source: " + error.message);
            if (!program) continue;
            auto instance = program->CreateInstance(error);
            Check(instance && debugger->Attach(*instance, error), "attach mixed-case program");
            if (!instance) continue;
            for (const char* name : {"mygame/step.nc", file})
            {
                bool match = std::string(name) == file;
#ifdef _WIN32
                match = match || runtime == &defaults;
#endif
                Check(debugger->SetBreakpoints(*instance, {Point(name, 2)}, error), "set path breakpoint");
                Result result = instance->Call("Step", {Scalar::Int(3)});
                Check(result.suspended() == match && debugger->IsPaused(*instance) == match, "runtime path comparison");
                if (result.suspended())
                {
                    debugger->Continue(*instance);
                    result = instance->Resume();
                }
                Check(result.ok() && !result.suspended() && result.value.asInt() == 4, "finish mixed-case call");
            }
            debugger->Detach(*instance);
        }
    }
}

// 정지 알림 안에서 분리해도 실행을 완료한 것으로 처리하거나 정지 정보를 지우면 안 된다.
void CheckDetachDuringStop(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger, Listener& listener)
{
    using namespace NeoCore;
    const char* file = "detach.nc";
    const char* source =
        "export int ran=0;\n"
        "ran+=1;\n"
        "ran+=2;\n"
        "export int F(int n){\n"
        " int r=n+1;\n"
        " r+=5;\n"
        " sleep(0);\n"
        " ran+=1;\n"
        " return r;\n"
        "}\n"
        "export int Bad(){int zero=0;return 1/zero;}\n";
    listener.detachOnStop = true;
    for (bool saved : {false, true})
    {
        Error error;
        auto program = DebugProgram(runtime, source, file, saved, error);
        Check(bool(program), "compile or load detach fixture: " + error.message);
        if (!program) continue;
        auto instance = program->CreateInstance(error);
        Check(instance && debugger.Attach(*instance, error) && debugger.Pause(*instance), "pause top-level code");
        if (!instance) continue;
        auto paused = [&](const Result& result, DebugStopReason reason, int line) {
            DebugLocation location;
            const bool stopped = result.ok() && result.suspended() && instance->IsSuspended() &&
                debugger.IsPaused(*instance) && listener.reason == reason &&
                debugger.GetLocation(*instance, location) && location.line == line;
            Check(stopped, "detach in notification preserves stop on line " + std::to_string(line));
            return stopped;
        };
        if (paused(instance->Run(), DebugStopReason::Pause, 2))
        {
            Check(debugger.StepOver(*instance), "step after ignored detach");
            if (!paused(instance->Resume(), DebugStopReason::Step, 3)) continue;
            debugger.Detach(*instance);
            const Result done = instance->Resume();
            Check(done.ok() && !done.suspended() && instance->ReadGlobal("ran").value.asInt() == 3,
                "detach after notification preserves top-level statements");
        }

        Check(debugger.Attach(*instance, error) &&
            debugger.SetBreakpoints(*instance, {Point(file, 6), Point(file, 8)}, error), "break before and after sleep");
        if (!paused(instance->Call("F", {Scalar::Int(3)}), DebugStopReason::Breakpoint, 6)) continue;
        Check(debugger.Continue(*instance), "continue after ignored detach");
        const Result waiting = instance->Resume();
        Check(waiting.suspended() && !debugger.IsPaused(*instance), "sleep remains pending");
        if (!paused(instance->Resume(), DebugStopReason::Breakpoint, 8)) continue;
        debugger.Detach(*instance);
        DebugLocation location;
        Check(!debugger.GetLocation(*instance, location), "detach outside notification clears the snapshot");
        const Result done = instance->Resume();
        Check(done.ok() && !done.suspended() && done.value.asInt() == 9 && instance->ReadGlobal("ran").value.asInt() == 4,
            "resume after detach preserves the return value and runs the rest exactly once");

        Check(debugger.Attach(*instance, error), "reattach for exception");
        const Result failed = instance->Call("Bad");
        Check(!failed.ok() && !failed.suspended() && listener.reason == DebugStopReason::Exception &&
            debugger.GetLocation(*instance, location) && location.line == 11, "detach in notification preserves fault snapshot");
        debugger.Detach(*instance);
    }
    listener.detachOnStop = false;
}

void CheckGlobalGetter(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger, const Listener& listener)
{
    using namespace NeoCore;
    const char* file = "global-getter.nc";
    const char* source =
        "int score=7;\nint GetScore(){\n return score;\n}\n"
        "export int Read(){\n int n=GetScore();\n return n;\n}\n";
    Error error;
    for (bool saved : {false, true})
    {
        auto program = DebugProgram(runtime, source, file, saved, error);
        Check(bool(program), "compile or load getter: " + error.message);
        if (!program) continue;
        for (bool step : {false, true})
        {
            auto instance = program->CreateInstance(error);
            Check(instance && debugger.Attach(*instance, error) &&
                debugger.SetBreakpoints(*instance, {Point(file, step ? 6 : 3)}, error), "arm getter stop");
            if (!instance) continue;
            Result result = instance->Call("Read");
            if (step && result.suspended())
            {
                Check(listener.location.line == 6 && debugger.StepInto(*instance), "step into getter");
                result = instance->Resume();
            }
            Check(result.suspended() && listener.location.line == 3 &&
                listener.reason == (step ? DebugStopReason::Step : DebugStopReason::Breakpoint),
                "stop at the global return statement");
            if (!result.suspended()) continue;
            Check(debugger.Continue(*instance), "continue from getter");
            result = instance->Resume();
            Check(result.ok() && !result.suspended() && result.value.asInt() == 7, "debug getter result");
        }
    }
}

// 마지막 줄에서 StepInto를 눌러 호출이 끝나면 다음 호스트 호출에 정지 요청이 남지 않아야 한다.
// 반대로 명령 예산만 소진된 경우에는 같은 실행이 이어지므로 다음 줄에서 멈춰야 한다.
void CheckStepLifetime(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger, const Listener& listener)
{
    using namespace NeoCore;
    const char* file = "step-lifetime.nc";
    const char* source =
        "export int First(){return 1;}\n"
        "export int Second(){\n"
        " int n=1; n+=1;\n"
        " return n;\n"
        "}\n";
    Error error;
    for (bool saved : {false, true})
    {
        auto program = DebugProgram(runtime, source, file, saved, error);
        Check(bool(program), "compile or load step lifetime: " + error.message);
        if (!program) return;
        auto instance = program->CreateInstance(error);
        Check(instance && debugger.Attach(*instance, error) &&
            debugger.SetBreakpoints(*instance, {Point(file, 1)}, error), "arm breakpoint in First");
        if (!instance) return;
        Result result = instance->Call("First");
        Check(result.suspended() && listener.reason == DebugStopReason::Breakpoint && listener.location.line == 1,
            "stop on the last statement of First");
        if (!result.suspended()) return;
        Check(debugger.SetBreakpoints(*instance, {}, error) && debugger.StepInto(*instance), "step off the last statement");
        result = instance->Resume();
        Check(result.ok() && !result.suspended() && result.value.asInt() == 1, "complete First without another step");
        const int before = listener.count;
        result = instance->Call("Second");
        Check(result.ok() && !result.suspended() && result.value.asInt() == 2 && listener.count == before,
            saved ? "image: no step leaks into Second" : "source: no step leaks into Second");
        if (result.suspended()) continue;

        // 다음 호출에 대해 호스트가 따로 요청한 일시 정지와 중단점은 유지한다.
        Check(debugger.SetBreakpoints(*instance, {Point(file, 1)}, error) && debugger.Pause(*instance), "arm explicit pause");
        result = instance->Call("Second");
        Check(result.suspended() && listener.reason == DebugStopReason::Pause && listener.location.line == 3,
            "pause at the start of the next call");
        if (!result.suspended()) return;
        Check(debugger.StepInto(*instance), "step across an instruction slice");
        result = instance->Resume(0.0, 1);
        Check(result.suspended() && !debugger.IsPaused(*instance), "slice ends before the next debug stop");
        result = instance->Resume();
        Check(result.suspended() && listener.reason == DebugStopReason::Step && listener.location.line == 4,
            "pending step survives a slice");
        if (!result.suspended()) return;
        Check(debugger.StepInto(*instance), "step off the last statement of Second");
        result = instance->Resume();
        Check(result.ok() && !result.suspended() && result.value.asInt() == 2, "finish Second");
        result = instance->Call("First");
        Check(result.suspended() && listener.reason == DebugStopReason::Breakpoint && listener.location.line == 1,
            "explicit breakpoint survives the previous call");
        debugger.Detach(*instance);
        result = instance->Resume();
        Check(result.ok() && !result.suspended() && result.value.asInt() == 1, "finish First after detaching");
    }
}

// 코루틴의 실행 컨텍스트마다 호출 깊이가 다르다. 마지막 문장에서 Step Over를 누르면
// 실제로 돌아간 재개자의 다음 문장에서 멈춰야 하며, 뒤에 만든 코루틴을 따라가면 안 된다.
void CheckCoroutineStepOver(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger, const Listener& listener)
{
    using namespace NeoCore;
    const char* file = "coroutine-step.nc";
    const std::string prelude =
        "import coroutine;\n"
        "export int count=0;\n"
        "void A(){\n"
        " count+=1;\n"
        "}\n"
        "void B(){\n"
        " count+=10;\n"
        " return;\n"
        "}\n"
        "void Run(fn()->void task){\n"
        " coroutine<fn()->void> c=coroutine.create(task);\n"
        " coroutine.resume(c);\n"
        " count+=2;\n"
        "}\n";
    struct Case
    {
        const char* name;
        const char* body;
        std::vector<int> stops;
        int result;
    };
    const Case cases[] = {
        {"implicit return and a later coroutine", "Run(A);\nRun(B);\n", {4, 5, 13}, 15},
        {"explicit return", "Run(B);\n", {8, 13}, 12},
        {"nested resumers", "void Parent(){\n Run(A);\n count+=3;\n}\nRun(Parent);\n",
            {5, 13, 14, 17, 18, 13}, 8},
        {"yield and resume elsewhere",
            "void Pause(){\n yield;\n count+=5;\n}\n"
            "coroutine<fn()->void> task=coroutine.create(Pause);\n"
            "void Finish(){\n coroutine.resume(task);\n count+=3;\n}\n"
            "coroutine.resume(task);\nRun(B);\nFinish();\n", {16, 17, 18, 22}, 20},
        {"closed waiting parent",
            "coroutine<fn()->void> parent=null;\n"
            "void Child(){\n coroutine.close(parent);\n return;\n}\n"
            "void Parent(){Run(Child);}\nparent=coroutine.create(Parent);\n"
            "coroutine.resume(parent);\ncount+=4;\n", {17, 18, 23}, 4},
        {"discarded suspended coroutine",
            "void Pause(){\n yield;\n}\n"
            "void Drop(){coroutine<fn()->void> c=coroutine.create(Pause);coroutine.resume(c);}\n"
            "Drop();\nRun(B);\n", {16}, 12}
    };
    for (bool saved : {false, true}) for (const Case& test : cases)
    {
        const std::string label = std::string(saved ? "image: " : "source: ") + test.name;
        Error error;
        auto program = DebugProgram(runtime, (prelude + test.body).c_str(), file, saved, error);
        Check(bool(program), label + " compile: " + error.message);
        if (!program) continue;
        auto instance = program->CreateInstance(error);
        Check(instance && debugger.Attach(*instance, error) &&
            debugger.SetBreakpoints(*instance, {Point(file, test.stops.front())}, error), label + " attach");
        if (!instance) continue;
        Result result = instance->Run();
        for (std::size_t i = 0; i < test.stops.size(); ++i)
        {
            const bool stopped = result.suspended() && debugger.IsPaused(*instance);
            Check(stopped && listener.reason == (i ? DebugStopReason::Step : DebugStopReason::Breakpoint) &&
                listener.location.line == test.stops[i], label + " expected line " + std::to_string(test.stops[i]) +
                (stopped ? ", got " + std::to_string(listener.location.line) : ", execution ended"));
            if (!stopped) break;
            // 한 번만 실행되는 코루틴은 yield 이후 해제되어도 다음 코루틴에서 정지하면 안 된다.
            const bool step = i + 1 < test.stops.size() || test.stops.size() == 1;
            Check(step ? debugger.StepOver(*instance) : debugger.Continue(*instance), label + " resume");
            result = instance->Resume();
        }
        Check(result.ok() && !result.suspended() && instance->ReadGlobal("count").value.asInt() == test.result,
            label + " finish without an extra stop");
    }
}

// 중첩 함수가 yield한 뒤 Step Out은 원래 코루틴이 살아 있을 때만 복귀를 기다린다.
void CheckCoroutineStepOut(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger, const Listener& listener)
{
    using namespace NeoCore;
    const char* file = "coroutine-step-out.nc";
    const std::string prelude =
        "import coroutine;\n"
        "export int count=0;\n"
        "void Nested(){\n yield;\n count+=1;\n}\n"
        "void A(){\n Nested();\n count+=2;\n}\n"
        "void B(){\n count+=10;\n}\n"
        "void Run(fn()->void task){\n"
        " coroutine<fn()->void> c=coroutine.create(task);\n"
        " coroutine.resume(c);\n"
        "}\n";
    for (bool saved : {false, true}) for (bool keep : {false, true})
    {
        const std::string source = prelude + (keep
            ? "coroutine<fn()->void> a=coroutine.create(A);\ncoroutine.resume(a);\nRun(B);\ncoroutine.resume(a);\n"
            : "Run(A);\nRun(B);\n");
        Error error;
        auto program = DebugProgram(runtime, source.c_str(), file, saved, error);
        Check(bool(program), "compile or load coroutine step out: " + error.message);
        if (!program) continue;
        auto instance = program->CreateInstance(error);
        Check(instance && debugger.Attach(*instance, error) &&
            debugger.SetBreakpoints(*instance, {Point(file, 4)}, error), "break on nested yield");
        if (!instance) continue;
        Result result = instance->Run();
        Check(result.suspended() && listener.reason == DebugStopReason::Breakpoint && listener.location.line == 4,
            "stop inside Nested");
        Check(debugger.StepOut(*instance), "step out across yield");
        result = instance->Resume();
        if (keep)
        {
            Check(result.suspended() && listener.reason == DebugStopReason::Step && listener.location.line == 9,
                "step out waits for the original coroutine to return from Nested");
            Check(debugger.Continue(*instance), "continue original coroutine");
            result = instance->Resume();
        }
        Check(result.ok() && !result.suspended() && instance->ReadGlobal("count").value.asInt() == (keep ? 13 : 10),
            "a new coroutine cannot inherit a discarded step out");
    }
}

// Step Out과 Step Over는 대기 중인 조상이 닫혀도 요청한 위치를 기준으로 복귀할 곳을 찾는다.
void CheckStepAfterClose(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger, const Listener& listener)
{
    using namespace NeoCore;
    const char* file = "close-resumer.nc";
    // 자식이 대기 중인 부모나 그 위의 조상을 닫는다. 두 줄을 고정해 정지 위치를 비교한다.
    const struct CloseCase
    {
        const char* closed;
        const char* actions;
        int afterChild, afterParent, count;
    } cases[] = {
        {"none", "\n\n", 14, 18, 1111},
        {"parent", " coroutine.close(parent);\n\n", 18, 18, 1101},
        {"outer", " coroutine.close(outer);\n\n", 14, 23, 1011},
        {"parent+outer", " coroutine.close(parent);\n coroutine.close(outer);\n", 23, 23, 1001},
        {"outer+parent", " coroutine.close(outer);\n coroutine.close(parent);\n", 23, 23, 1001}
    };
    for (bool saved : {false, true}) for (const CloseCase& test : cases)
    for (const char* finish : {"return;", "yield;", ""})
    {
        const std::string source = std::string(
            "import coroutine;\n"
            "export int count=0;\n"
            "coroutine<fn()->void> parent=null;\n"
            "coroutine<fn()->void> outer=null;\n"
            "void Child(){\n"
            " count+=1;\n") + test.actions +
            " " + finish + "\n}\n"
            "coroutine<fn()->void> child=coroutine.create(Child);\n"
            "void Parent(){\n coroutine.resume(child);\n count+=10;\n}\n"
            "void Outer(){\n coroutine.resume(parent);\n count+=100;\n}\n"
            "parent=coroutine.create(Parent);\n"
            "outer=coroutine.create(Outer);\n"
            "coroutine.resume(outer);\n"
            "count+=1000;\n";
        const std::string label = std::string(saved ? "image" : "source") + " closed=" +
            test.closed + " exit=" + (*finish ? finish : "implicit");
        Error error;
        auto program = DebugProgram(runtime, source.c_str(), file, saved, error);
        Check(bool(program), label + " compile: " + error.message);
        if (!program) continue;
        const struct Step { int line; bool over; int expected; } steps[] = {
            {6, false, test.afterChild},
            {13, true, test.afterChild}, {13, false, test.afterParent},
            {17, true, test.afterParent}, {17, false, 23}
        };
        for (const Step& step : steps)
        {
            const std::string where = label + (step.over ? " over " : " out ") + std::to_string(step.line);
            auto instance = program->CreateInstance(error);
            Check(instance && debugger.Attach(*instance, error) &&
                debugger.SetBreakpoints(*instance, {Point(file, step.line)}, error), where + " attach");
            if (!instance) continue;
            Result result = instance->Run();
            Check(result.suspended() && listener.reason == DebugStopReason::Breakpoint &&
                listener.location.line == step.line, where + " breakpoint");
            Check(step.over ? debugger.StepOver(*instance) : debugger.StepOut(*instance), where + " resume");
            result = instance->Resume();
            Check(result.suspended() && listener.reason == DebugStopReason::Step &&
                listener.location.line == step.expected, where + " expected line " + std::to_string(step.expected) +
                (result.suspended() ? ", got " + std::to_string(listener.location.line) : ", execution ended"));
            if (result.suspended())
            {
                Check(debugger.Continue(*instance), where + " continue");
                result = instance->Resume();
            }
            Check(result.ok() && !result.suspended() && instance->ReadGlobal("count").value.asInt() == test.count,
                where + " complete only the surviving calls");
        }
    }
}

// 생략 안내는 값 노드가 아니다. 재귀적으로 실제 값만 세어 프레임 전체의 상한을 검사한다.
std::size_t SnapshotValues(const std::vector<NeoCore::DebugVariable>& vars)
{
    std::size_t count = 0;
    for (const auto& var : vars)
        if (var.type != "omitted") count += 1 + SnapshotValues(var.children);
    return count;
}

void CheckSnapshotBudget(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    const char* file = "snapshot-budget.nc";
    const char* source =
        "struct Game { list<list<int>> grid; int gold; string hero; list<int> small; };\n"
        "int score=-1; string label=\"ready\";\n"
        "void Step(int turn,string player){\n"
        " list<list<int>> board=[]; list<list<int>> other=[]; Game game=Game([],turn,player,[42]);\n"
        " for(int y in 0,16){list<int> r=[];r.resize(64,y);board.append(r);other.append(r.clone());game.grid.append(r.clone());}\n"
        " int score=turn*2;\n"
        " print(1/(score-18));\n"
        "}\n"
        "Step(9,\"unit\");\n";
    for (bool saved : {false, true})
    {
        Error error;
        auto program = DebugProgram(runtime, source, file, saved, error);
        Check(bool(program), "compile snapshot budget: " + error.message);
        if (!program) continue;
        auto instance = program->CreateInstance(error);
        Check(instance && debugger.Attach(*instance, error) &&
            debugger.SetBreakpoints(*instance, {Point(file, 7)}, error), "arm snapshot breakpoint");
        if (!instance) continue;
        Result result = instance->Run();
        // 예외 시에는 스택을 정리한 뒤에도 같은 변수와 자식 값을 볼 수 있어야 한다.
        for (bool fault : {false, true})
        {
            std::vector<DebugVariable> vars;
            Check((fault ? !result.ok() : result.suspended()) &&
                debugger.GetFrameVariables(*instance, 0, vars), "read paused and saved fault variables");
            int scalars = 0, boards = 0;
            bool game = false;
            for (const auto& var : vars)
            {
                if (var.name == "turn" && var.value == "9" && var.scope == DebugVariableScope::Argument) ++scalars;
                if (var.name == "player" && var.value == "\"unit\"" && var.scope == DebugVariableScope::Argument) ++scalars;
                if (var.name == "score" && var.value == "18" && var.scope == DebugVariableScope::Local) ++scalars;
                if (var.name == "game" && var.children.size() == 4)
                {
                    const auto& fields = var.children;
                    game = fields[0].name == "grid" && !fields[0].children.empty() &&
                        fields[0].children.back().type == "omitted" &&
                        fields[1].name == "gold" && fields[1].value == "9" &&
                        fields[2].name == "hero" && fields[2].value == "\"unit\"" &&
                        fields[3].name == "small" && fields[3].children.size() == 1 && fields[3].children[0].value == "42";
                }
                if ((var.name == "board" || var.name == "other") && var.value == "list(16)" &&
                    !var.children.empty() && var.children.back().type == "omitted" &&
                    !var.children.front().children.empty() && var.children.front().children.front().value == "0") ++boards;
            }
            Check(vars.size() == 6 && scalars == 3, "only visible locals precede elements");
            Check(game, "a large first field leaves room for scalar fields and a small list");
            DebugVariable value;
            Check(debugger.GetVariable(*instance, 0, "score", value) && value.scope == DebugVariableScope::Local &&
                value.value == "18", "local shadows the global even after an exception");
            const bool available = debugger.GetVariable(*instance, 0, "label", value);
            Check(fault ? !available : available && value.scope == DebugVariableScope::Global &&
                value.value == "\"ready\"", "read a global only while the instance is paused");
            Check(boards == 2 && SnapshotValues(vars) == 1024, "struct fields and other locals share one frame budget");
            if (fault) break;
            Check(debugger.Continue(*instance), "continue into snapshot fault");
            result = instance->Resume();
        }
    }
}

// 이웃 보드가 처음 배분된 몫을 넘는 시점과 전체 한도를 넘는 시점을 모두 검사한다.
void CheckNestedSnapshotBudget(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    const char* file = "nested-budget.nc";
    const char* source = R"(struct Bag { list<int> slots; list<int> stash; list<int> gems; };
struct Player { string name; int hp; Bag bag; };
void Inspect(Player hero, list<list<int>> board){
 print(hero.hp);
}
for(int n in 0,33){
 list<list<int>> grid=[];
 for(int y in 0,n){list<int> row=[];row.resize(32,y);grid.append(row);}
 Player p=Player("Ada",77,Bag([],[],[4,5]));
 p.bag.slots.resize(3+n,7);
 p.bag.stash.resize(12,8);
 Inspect(p,grid);
})";
    for (bool saved : {false, true})
    {
        Error error;
        auto program = DebugProgram(runtime, source, file, saved, error);
        Check(bool(program), "compile nested budget: " + error.message);
        if (!program) continue;
        auto instance = program->CreateInstance(error);
        Check(instance && debugger.Attach(*instance, error) &&
            debugger.SetBreakpoints(*instance, {Point(file, 4)}, error), "arm nested budget breakpoint");
        if (!instance) continue;
        Result result = instance->Run();
        for (int n = 0; n <= 32; ++n)
        {
            std::vector<DebugVariable> vars;
            Check(result.suspended() && debugger.GetFrameVariables(*instance, 0, vars), "read nested budget");
            // 플레이어와 가방은 24+n칸, 보드는 루트 한 칸과 행마다 33칸을 쓴다.
            const int total = (24 + n) + (1 + 33 * n);
            Check(SnapshotValues(vars) == static_cast<std::size_t>(total < 1024 ? total : 1024),
                "nested snapshot at row count " + std::to_string(n));
            if (!debugger.Continue(*instance)) break;
            result = instance->Resume();
        }
        Check(result.ok() && !result.suspended(), "finish nested budget cases");
    }
}

// 파일 전역이 지역 예산보다 많아도 정지한 인스턴스에서 요청한 슬롯 하나만 관찰한다.
void CheckRequestedGlobals(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    const char* file = "requested-globals.nc";
    std::string source =
        "list<int> rows=[11,22]; int n=10;\n"
        "export void Inspect(int delta){\n"
        " int old=n;\n"
        " n+=delta;\n"
        " rows[0]=n;\n"
        " print(old);\n"
        "}\n";
    for (int i = 0; i < 1100; ++i)
        source += "int g" + std::to_string(i) + "=" + std::to_string(i) + ";\n";
    for (bool saved : {false, true})
    {
        Error error;
        auto program = DebugProgram(runtime, source.c_str(), file, saved, error);
        Check(bool(program), "compile requested globals: " + error.message);
        if (!program) continue;
        auto instance = program->CreateInstance(error);
        Check(instance && debugger.Attach(*instance, error) &&
            debugger.SetBreakpoints(*instance, {Point(file, 4), Point(file, 6)}, error), "attach requested globals");
        if (!instance) continue;
        DebugVariable value;
        Check(!debugger.GetVariable(*instance, 0, "n", value), "no globals before a stop");
        Result result = instance->Call("Inspect", {Scalar::Int(7)});
        for (int n : {10, 17})
        {
            std::vector<DebugVariable> vars;
            Check(result.suspended() && debugger.GetFrameVariables(*instance, 0, vars) && vars.size() == 2,
                "global declarations do not consume local slots");
            Check(debugger.GetVariable(*instance, 0, "g0", value) && value.value == "0" &&
                debugger.GetVariable(*instance, 0, "g1099", value) && value.value == "1099", "both ends of the global index");
            Check(debugger.GetVariable(*instance, 0, "n", value) && value.value == std::to_string(n),
                "requested global tracks the latest stop");
            Check(debugger.GetVariable(*instance, 0, "rows", value) && value.type == "list<int>" &&
                value.children.size() == 2 && value.children[0].value == (n == 10 ? "11" : "17"), "global children");
            Check(!debugger.GetVariable(*instance, 99, "n", value) && value.children.empty() &&
                !debugger.GetVariable(*instance, 0, "unknown", value), "reject missing frames and names");
            Check(debugger.Continue(*instance) && !debugger.GetVariable(*instance, 0, "n", value),
                "continued instance no longer exposes globals");
            result = instance->Resume();
        }
        Check(result.ok() && !result.suspended(), "finish requested globals");
    }
}

void CheckDistantFrames(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    Error error;
    const char* file = "distant-frames.nc";
    std::string source = "int First(int x){\nreturn x+1;\n}\n";
    for (int i = 0; i < 257; ++i)
        source += "int F" + std::to_string(i) + "(){return " + std::to_string(i) + ";}\n";
    source += "export int Last(){\nreturn First(F128());\n}\n";
    std::vector<std::uint8_t> image;
    Check(runtime.CompileImage(source, image, error, file, true), "compile distant frames: " + error.message);
    if (image.empty()) return;
    auto loaded = runtime.LoadImage(image, error);
    Check(loaded != nullptr, "load distant frames: " + error.message);
    if (!loaded) return;
    auto instance = loaded->CreateInstance(error);
    Check(instance && debugger.Attach(*instance, error) && debugger.SetBreakpoints(*instance, {Point(file, 2)}, error),
        "break at first function");
    if (!instance) return;
    Result result = instance->Call("Last");
    std::vector<DebugStackFrame> frames;
    Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 2 &&
        frames[0].functionName == "First" && frames[0].location.line == 2 &&
        frames[1].functionName == "Last" && frames[1].location.line == 262, "resolve distant callee and caller");
    Check(debugger.Continue(*instance), "resume distant frames");
    result = instance->Resume();
    Check(result.ok() && result.value.asInt() == 129, "return to distant caller");

    // 저장한 이미지에서도 호출 줄의 중단점을 지운 뒤 StepOut으로 같은 줄에 복귀한다.
    Check(debugger.SetBreakpoints(*instance, {Point(file, 262)}, error), "break before nested calls");
    result = instance->Call("Last");
    Check(result.suspended() && debugger.SetBreakpoints(*instance, {}, error) && debugger.StepInto(*instance),
        "clear caller breakpoint and enter first call");
    result = instance->Resume();
    Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 2 &&
        frames[0].functionName == "F128", "enter inner call in saved image");
    Check(debugger.StepOut(*instance), "step out of inner call");
    result = instance->Resume();
    DebugLocation location;
    Check(result.suspended() && debugger.GetLocation(*instance, location) &&
        location.sourceName == file && location.line == 262, "stop before outer call in saved image");
    if (!result.suspended()) return;
    Check(debugger.StepOver(*instance), "step over the remainder of the return expression");
    result = instance->Resume();
    Check(result.ok() && !result.suspended() && result.value.asInt() == 129, "finish the outer call once");
}

void CheckSavedCallerScopes(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    Error error;
    const char* file = "caller-scopes.nc";
    const char* source =
        "int Probe(int value){\n"
        "return value;\n"
        "}\n"
        "export int Caller(){\n"
        "int n=10;int sum=0;\n"
        "{int n=Probe(n+10);int left=2;sum+=Probe(n+left);} "
        "{int n=30;int right=3;sum+=Probe(n+right);} sum+=Probe(n);\n"
        "return sum;}\n";
    std::vector<std::uint8_t> image;
    auto compiled = runtime.Compile(source, error, file, true);
    Check(compiled && runtime.CompileImage(source, image, error, file, true), "save caller scope metadata: " + error.message);
    if (image.empty()) return;
    compiled.reset();
    auto loaded = runtime.LoadImage(image, error);
    Check(loaded != nullptr, "reload caller scope metadata: " + error.message);
    if (!loaded) return;
    auto instance = loaded->CreateInstance(error);
    Check(instance && debugger.Attach(*instance, error) && debugger.SetBreakpoints(*instance, {Point(file, 2)}, error),
        "break inside Probe in the loaded image");
    if (!instance) return;

    Result result = instance->Call("Caller");
    for (int n : {10, 20, 30, 10})
    {
        std::vector<DebugStackFrame> frames;
        Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 2 &&
            frames[0].functionName == "Probe" && frames[1].functionName == "Caller" && frames[1].location.line == 6,
            "inspect the caller at four call instructions on the same source line");
        if (frames.size() != 2) return;
        std::vector<DebugVariable> locals;
        Check(debugger.GetFrameVariables(*instance, frames[1].frameId, locals), "read the selected caller frame");
        int matches = 0;
        bool left = false, right = false;
        for (const DebugVariable& local : locals)
        {
            if (local.name == "n")
            {
                ++matches;
                Check(local.type == "int" && local.value == std::to_string(n), "caller exposes the active n");
            }
            if (local.name == "left") left = true;
            if (local.name == "right") right = true;
        }
        Check(matches == 1 && left == (n == 20) && right == (n == 30), "caller exposes only its current block");
        Check(debugger.Continue(*instance), "continue to the next call");
        result = instance->Resume();
    }
    Check(result.ok() && !result.suspended() && result.value.asInt() == 65, "both inner blocks and the outer value executed");
}

// 열거형의 선언 이름과 값은 원본 소스가 없는 이미지의 중단점에서도 표시해야 한다.
void CheckSavedEnums(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    const char* file = "enum-debug.nc";
    const char* source =
        "enum Mode { Idle, Active = -7 };\n"
        "export Mode Probe(Mode unknown){\n"
        "Mode current = Mode.Active;\n"
        "map<Mode, Mode> states = {current: unknown};\n"
        "return states[current];\n"
        "}\n";
    Error error;
    std::vector<std::uint8_t> image;
    auto compiled = runtime.Compile(source, error, file, true);
    Check(compiled && runtime.CompileImage(source, image, error, file, true), "save enum debugger metadata: " + error.message);
    if (image.empty()) return;
    compiled.reset();
    auto loaded = runtime.LoadImage(image, error);
    Check(loaded != nullptr, "reload enum debugger metadata: " + error.message);
    if (!loaded) return;
    auto instance = loaded->CreateInstance(error);
    Check(instance && debugger.Attach(*instance, error) && debugger.SetBreakpoints(*instance, {Point(file, 5)}, error),
        "break before reading an enum map");
    if (!instance) return;
    Result result = instance->Call("Probe", {Scalar::Int(999)});
    std::vector<DebugStackFrame> frames;
    Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && !frames.empty(), "inspect enum frame");
    if (frames.empty()) return;
    std::vector<DebugVariable> locals;
    Check(debugger.GetFrameVariables(*instance, frames[0].frameId, locals), "read enum locals");
    bool known = false, unknown = false, nested = false;
    for (const DebugVariable& local : locals)
    {
        if (local.name == "current") known = local.type == "Mode" && local.value == "Mode.Active (-7)";
        if (local.name == "unknown") unknown = local.type == "Mode" && local.value == "Mode(999)";
        if (local.name == "states" && local.children.size() == 1)
            nested = local.children[0].name == "[Mode.Active (-7)]" && local.children[0].value == "Mode(999)";
    }
    Check(known && unknown && nested, "debugger displays names and numbers for enums and map entries");
    Check(debugger.Continue(*instance), "continue enum probe");
    result = instance->Resume();
    Check(result.ok() && !result.suspended() && result.value.asInt() == 999, "enum inspection preserves unknown values");
}

// 원본 소스 없이 복원해도 슬롯 순서와 무관하게 캡처의 선언과 현재 값을 보여 준다.
void CheckVariableScopes(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    const char* file = "scopes.nc";
    const char* script =
        "Vector3 player=Vector3(1,2,3);\n"
        "Quaternion rotation=Quaternion();\n"
        "export int Inspect(int amount){\n"
        " int hp=42;\n"
        " fn()->int read=fn()->int{amount+=1;return amount;};\n"
        " array<Vector2> points=array<Vector2>(1,Vector2(4,5));\n"
        " return hp+read();\n}\n";
    Error error;
    auto program = runtime.Compile(script, error, file, true);
    std::vector<std::uint8_t> image;
    Check(program && runtime.CompileImage(script, image, error, file, true), "compile scopes: " + error.message);
    if (image.empty()) return;
    program = runtime.LoadImage(image, error);
    if (!program) { Check(false, "load scopes: " + error.message); return; }
    auto instance = program->CreateInstance(error);
    if (!instance || !debugger.Attach(*instance, error) ||
        !debugger.SetBreakpoints(*instance, {Point(file, 7)}, error))
    { Check(false, "attach scopes: " + error.message); return; }
    Result result = instance->Call("Inspect", {Scalar::Int(3)});
    std::vector<DebugVariable> vars;
    Check(result.suspended() && debugger.GetFrameVariables(*instance, 0, vars), "read scoped values");
    bool argument = false, local = false, global = false, element = false;
    for (const auto& v : vars)
    {
        if (v.name == "amount") argument = v.scope == DebugVariableScope::Argument && v.value == "3";
        if (v.name == "hp") local = v.scope == DebugVariableScope::Local && v.symbolId != 0;
        if (v.name == "player") global = true;
        if (v.name == "points") element = v.children.size() == 1 && v.children[0].children.size() == 2 &&
            v.children[0].children[1].value == "5";
    }
    Check(argument, "captured parameter appears as an argument");
    Check(local, "local declaration identity");
    DebugVariable player;
    Check(!global && debugger.GetVariable(*instance, 0, "player", player) &&
        player.scope == DebugVariableScope::Global && player.symbolId != 0 && player.children.size() == 3 &&
        player.children[0].name == "x" && player.children[0].scope == DebugVariableScope::Child &&
        player.children[2].name == "z" && player.children[2].value == "3", "request global vector with named components");
    DebugVariable rotation;
    Check(debugger.GetVariable(*instance, 0, "rotation", rotation) && rotation.type == "Quaternion" &&
        rotation.value == "(1, 0, 0, 0)" && rotation.children.size() == 4 &&
        rotation.children[0].name == "w" && rotation.children[0].value == "1" &&
        rotation.children[1].name == "x" && rotation.children[1].value == "0" &&
        rotation.children[2].name == "y" && rotation.children[3].name == "z",
        "saved image preserves the component names of the identity quaternion");
    Check(element, "array vector children");
    debugger.Detach(*instance);
}

// 한 줄에 선언과 람다 본문이 함께 있으면 선언 시 한 번, 실제 호출 시 한 번 멈춘다.
// 두 번째 정지의 호출자 줄을 확인해 선언 중에 실행되는 생성 함수와 람다 본문을 구별한다.
void CheckLambdaStops(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    const char* file = "lambda-stops.nc";
    const char* source =
        "export int Main(int n){\n"
        " fn()->int f=fn()->int { return 21/n; };\n"
        " return f();\n"
        "}\n";
    Error error;
    for (bool saved : {false, true})
    {
        auto program = DebugProgram(runtime, source, file, saved, error);
        Check(bool(program), "compile or load lambda stops: " + error.message);
        if (!program) return;
        auto instance = program->CreateInstance(error);
        Check(instance && debugger.Attach(*instance, error), "attach for lambda stops");
        if (!instance) return;

        for (auto resume : {&Debugger::Continue, &Debugger::StepOver, &Debugger::StepInto})
        {
            Check(debugger.SetBreakpoints(*instance, {Point(file, 2)}, error), "break on lambda declaration and body");
            Result result = instance->Call("Main", {Scalar::Int(3)});
            std::vector<DebugStackFrame> frames;
            Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 1 &&
                frames[0].functionName == "Main" && frames[0].location.line == 2, "stop at declaration in Main");
            if (!result.suspended()) return;
            // StepInto만 중단점을 지워 순수한 단계 실행을 검사한다. StepOver 중에는 자식 중단점이 유효하다.
            if (resume == &Debugger::StepInto)
                Check(debugger.SetBreakpoints(*instance, {}, error), "clear breakpoint before stepping into lambda");
            Check((debugger.*resume)(*instance), "resume from declaration");
            result = instance->Resume();
            if (resume != &Debugger::Continue)
            {
                Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 1 &&
                    frames[0].location.line == 3, "step past the factory to the call in Main");
                if (!result.suspended()) return;
                Check((debugger.*resume)(*instance), "step at the lambda call");
                result = instance->Resume();
            }
            Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 2 &&
                frames[0].location.line == 2 && frames[1].functionName == "Main" && frames[1].location.line == 3,
                "enter the user lambda only from its call");
            if (!result.suspended()) return;
            Check(debugger.Continue(*instance), "continue after lambda body stop");
            result = instance->Resume();
            Check(result.ok() && !result.suspended() && result.value.asInt() == 7, "no extra stops during lambda execution");
            if (result.suspended()) return;
        }
        Check(debugger.SetBreakpoints(*instance, {}, error), "clear breakpoints before lambda error");
        const Result failure = instance->Call("Main", {Scalar::Int(0)});
        Check(!failure.ok() && failure.error.sourceName == file && failure.error.line == 2,
            "keep the lambda body location for exceptions");
        debugger.Detach(*instance);
    }
}

void CheckSavedCaptures(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    const char* file = "saved-captures.nc";
    const char* source =
        "import system;\n"
        "enum Mode{Idle,Busy=3};\n"
        "fn()->int Make(int count,Mode mode){\n"
        " set<Mode> active=set<Mode>([mode]);\n"
        " return fn()->int{if(active.contains(mode))count+=1;return count;};\n"
        "}\n"
        "export int Probe(){\n"
        " fn()->int next=Make(7,Mode.Busy);\n"
        " int first=next();\n"
        " return first*10+next();\n"
        "}\n";
    Error error;
    std::vector<std::uint8_t> image;
    auto program = runtime.Compile(source, error, file, true);
    Check(program && runtime.CompileImage(source, image, error, file, true), "save captured values: " + error.message);
    if (image.empty()) return;
    program.reset();
    program = runtime.LoadImage(image, error);
    Check(bool(program), "reload captured values: " + error.message);
    if (!program) return;
    auto instance = program->CreateInstance(error);
    Check(instance && debugger.Attach(*instance, error) && debugger.SetBreakpoints(*instance, {Point(file, 10)}, error),
        "break after updating a capture");
    if (!instance) return;
    Result result = instance->Call("Probe");
    std::vector<DebugVariable> locals;
    Check(result.suspended() && debugger.GetFrameVariables(*instance, 0, locals), "inspect saved closure");
    bool counter = false, mode = false, active = false;
    for (const auto& local : locals)
        if (local.name == "next")
            for (const auto& capture : local.children)
            {
                if (capture.name == "count") counter = capture.type == "int" && capture.value == "8";
                if (capture.name == "mode") mode = capture.type == "Mode" && capture.value == "Mode.Busy (3)";
                if (capture.name == "active" && capture.children.size() == 1)
                    active = capture.type == "set<Mode>" && capture.children.front().value == "Mode.Busy (3)";
            }
    Check(counter && mode && active, "saved closure exposes updated scalar, enum and set of enums");
    Check(debugger.Continue(*instance), "resume after capture inspection");
    result = instance->Resume();
    Check(result.ok() && !result.suspended() && result.value.asInt() == 89, "inspection preserves captured state");
}

void CheckSavedModuleGlobals(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& source, Error&) {
        if (name != "child") return false;
        source.sourceName = "modules/child.nc";
        source.source =
            "int offset=300;\n"
            "int captured=1000;\n"
            "public int Read(int captured){\n"
            "fn()->int query=fn()->int{\n"
            "return offset+captured;\n"
            "};return query();}\n";
        return true;
    };
    const char* source =
        "import child;\n"
        "int offset=9;list<list<int>> entryRows=[];\n"
        "for(int row in 0,40){list<int> cells=[];for(int i in 0,40) cells.append(i);entryRows.append(cells);}\n"
        "export int Probe(){return child.Read(7);}\n";
    Error error;
    auto compiled = runtime.Compile(source, error, "entry.nc", true, options);
    std::vector<std::uint8_t> image;
    Check(compiled && runtime.CompileImage(source, image, error, "entry.nc", true, options), "save module debugger metadata: " + error.message);
    if (image.empty()) return;
    compiled.reset();
    auto loaded = runtime.LoadImage(image, error);
    Check(loaded != nullptr, "load module debugger metadata without source: " + error.message);
    if (!loaded) return;
    auto instance = loaded->CreateInstance(error);
    Check(instance && instance->Run().ok() && debugger.Attach(*instance, error) &&
        debugger.SetBreakpoints(*instance, {Point("modules/child.nc", 5)}, error), "break inside imported closure");
    if (!instance) return;
    Result result = instance->Call("Probe");
    std::vector<DebugStackFrame> frames;
    Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && !frames.empty() &&
        frames[0].location.sourceName == "modules/child.nc" && frames[0].location.line == 5,
        "imported closure stops on the saved module's return line");
    if (frames.empty()) return;
    std::vector<DebugVariable> vars;
    Check(debugger.GetFrameVariables(*instance, frames[0].frameId, vars), "read imported closure frame");
    int captures = 0;
    for (const auto& var : vars)
    {
        Check(var.scope != DebugVariableScope::Global, "no global in closure locals");
        if (var.name == "captured" && var.value == "7") ++captures;
    }
    DebugVariable value;
    const int frame = frames[0].frameId;
    Check(captures == 1 && debugger.GetVariable(*instance, frame, "captured", value) && value.value == "7",
        "capture shadows the module global");
    Check(debugger.GetVariable(*instance, frame, "offset", value) && value.value == "300",
        "imported closure reads its own module global");
    Check(!debugger.GetVariable(*instance, frame, "entryRows", value), "foreign entry collection stays hidden");
    Check(debugger.Continue(*instance), "continue imported closure");
    result = instance->Resume();
    Check(result.ok() && !result.suspended() && result.value.asInt() == 307, "closure uses the displayed values");
}

// 디버그 위치는 (파일, 그 파일 안의 줄)이다. 줄 번호가 같은 두 모듈의 중단점은 서로 섞이지 않아야 하고,
// 원본 소스 없이 읽은 이미지에서도 같은 파일 이름과 줄이 나와야 한다.
void CheckModuleLocations(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& source, Error&) {
        if (name != "left" && name != "right") return false;
        source.sourceName = "modules/" + name + ".nc";
        source.source = std::string("int base=") + (name == "left" ? "100" : "200") + ";\n"
            "public int Read(int v){\n"
            "int sum=base+v;\n"
            "return sum;\n"
            "}\n";
        return true;
    };
    const char* source =
        "import left;\n"
        "import right;\n"
        "int base=1;\n"
        "export int Probe(){\n"
        "int a=right.Read(1);\n"
        "int b=left.Read(2);\n"
        "return a+b+base;\n"
        "}\n";
    const char* left = "modules/left.nc";
    const char* right = "modules/right.nc";
    Error error;
    auto program = runtime.Compile(source, error, "entry.nc", true, options);
    Check(program != nullptr, "compile two modules with the same line numbers: " + error.message);
    if (!program) return;
    for (int image = 0; image != 2; ++image)
    {
        const std::string label = image ? " (loaded image)" : " (compiled)";
        std::vector<DebugLocation> locations;
        Check(debugger.GetExecutableLocations(*program, locations), "list executable locations" + label);
        int leftLines = 0, rightLines = 0, entryLines = 0, foreign = 0;
        std::string listed;
        for (const DebugLocation& location : locations)
        {
            listed += " " + location.sourceName + ":" + std::to_string(location.line);
            const bool body = location.line == 3 || location.line == 4;
            if (location.sourceName == left) leftLines += body ? 1 : 0;
            else if (location.sourceName == right) rightLines += body ? 1 : 0;
            else if (location.sourceName == "entry.nc") entryLines += location.line >= 5 && location.line <= 7 ? 1 : 0;
            else ++foreign;
            // 묶음의 줄 번호였다면 진입 파일의 마지막 줄(파일 끝의 9)보다 큰 값이 나온다.
            if (location.line < 1 || location.line > 9) ++foreign;
        }
        Check(leftLines == 2 && rightLines == 2 && entryLines == 3 && foreign == 0,
            "executable locations use each file's own lines" + label + ":" + listed);
        std::vector<std::string> files;
        Check(debugger.GetSourceFiles(*program, files) && files.size() == 3, "three source files are listed" + label);

        auto instance = program->CreateInstance(error);
        Check(instance && instance->Run().ok() && debugger.Attach(*instance, error), "attach to the module program" + label);
        if (!instance) return;

        // 왼쪽 모듈에만 건 중단점은 먼저 실행되는 오른쪽 모듈의 같은 줄에서 서지 않는다.
        Check(debugger.SetBreakpoints(*instance, {Point(left, 4)}, error), "break in the left module only" + label);
        Result result = instance->Call("Probe");
        std::vector<DebugStackFrame> frames;
        Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 2 &&
            frames[0].location.sourceName == left && frames[0].location.line == 4 &&
            frames[1].location.sourceName == "entry.nc" && frames[1].location.line == 6,
            "the left breakpoint skips the same line of the right module" + label);
        if (frames.size() == 2)
        {
            std::vector<DebugVariable> vars;
            Check(debugger.GetFrameVariables(*instance, frames[0].frameId, vars), "read the left module frame" + label);
            for (const DebugVariable& var : vars)
                Check(var.name != "base", "the module global is absent from Locals" + label);
            DebugVariable value;
            Check(debugger.GetVariable(*instance, frames[0].frameId, "base", value) && value.value == "100" &&
                value.scope == DebugVariableScope::Global, "selected module global" + label);
            Check(debugger.GetVariable(*instance, frames[1].frameId, "base", value) && value.value == "1",
                "same global name in caller module" + label);
        }
        Check(debugger.Continue(*instance), "continue from the left module" + label);
        result = instance->Resume();
        Check(result.ok() && !result.suspended() && result.value.asInt() == 304, "probe result after one stop" + label);

        // 세 파일에 건 중단점은 실행 순서대로 각자의 파일에서 선다.
        Check(debugger.SetBreakpoints(*instance, {Point(left, 4), Point(right, 4), Point("entry.nc", 7)}, error),
            "break in every file" + label);
        result = instance->Call("Probe");
        const struct Stop { const char* file; int line; const char* base; } stops[] = {
            {right, 4, "200"}, {left, 4, "100"}, {"entry.nc", 7, "1"}};
        for (const Stop& stop : stops)
        {
            frames.clear();
            Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && !frames.empty() &&
                frames[0].location.sourceName == stop.file && frames[0].location.line == stop.line,
                std::string("stop at ") + stop.file + label);
            if (frames.empty()) return;
            std::vector<DebugVariable> vars;
            Check(debugger.GetFrameVariables(*instance, frames[0].frameId, vars), std::string("read frame in ") + stop.file + label);
            DebugVariable value;
            Check(debugger.GetVariable(*instance, frames[0].frameId, "base", value) && value.value == stop.base,
                std::string("requested global in ") + stop.file + label);
            for (const auto& var : vars) Check(var.name != "base", "requests never populate Locals" + label);
            Check(debugger.Continue(*instance), "continue to the next file" + label);
            result = instance->Resume();
        }
        Check(result.ok() && !result.suspended() && result.value.asInt() == 304, "probe result after three stops" + label);

        // 한 단계 실행은 호출을 따라 모듈 파일로 들어가고 호출한 파일로 돌아온다.
        Check(debugger.SetBreakpoints(*instance, {Point("entry.nc", 5)}, error), "break before the first module call" + label);
        result = instance->Call("Probe");
        bool entered = false, returned = false;
        for (int step = 0; step != 12 && result.suspended(); ++step)
        {
            frames.clear();
            if (!debugger.GetStackTrace(*instance, frames) || frames.empty()) break;
            if (frames[0].location.sourceName == right && frames[0].location.line == 3) entered = true;
            if (entered && frames[0].location.sourceName == "entry.nc" && frames[0].location.line == 6) { returned = true; break; }
            if (!debugger.StepInto(*instance)) break;
            result = instance->Resume();
        }
        Check(entered && returned, "stepping enters the module file and returns to the entry file" + label);
        Check(debugger.SetBreakpoints(*instance, {}, error) && debugger.Continue(*instance), "clear module breakpoints" + label);
        result = instance->Resume();
        Check(result.ok() && !result.suspended() && result.value.asInt() == 304, "probe result after stepping" + label);
        debugger.Detach(*instance);

        if (image == 0)
        {
            std::vector<std::uint8_t> bytes;
            Check(runtime.CompileImage(source, bytes, error, "entry.nc", true, options), "save module locations: " + error.message);
            program = runtime.LoadImage(bytes, error);
            Check(program != nullptr, "load module locations without source: " + error.message);
            if (!program) return;
        }
    }
}

// 모든 실행 줄에 중단점을 걸었을 때와 첫 줄에서 한 줄씩 실행할 때 정지 순서가 같아야 한다.
void CheckControlFlowStops(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger, const Listener& listener)
{
    using namespace NeoCore;
    const char* file = "branches.nc";
    struct Case
    {
        const char* name;
        const char* body;
        std::vector<int> lines;
        int hits;
    };
    const Case cases[] = {
        {"separate else if", "if (a) {\n hits++;\n}\nelse if (b) {\n hits+=10;\n}\n", {1,2,3,4,8}, 1},
        {"shared brace", "if (a) {\n hits++;\n} else if (b) {\n hits+=10;\n}\n", {1,2,3,4,7}, 1},
        {"nested false", "if (a) {\n if (b)\n  hits++;\n}\nelse\n{\n hits+=10;\n}\n", {1,2,3,5,10}, 0},
        {"single then", "if (a)\n hits++;\nelse\n hits+=10;\n", {1,2,3,6}, 1},
        {"taken else if", "if (b)\n hits++;\nelse if (a)\n hits+=2;\nelse\n hits+=10;\n", {1,2,4,5,8}, 2},
        {"taken else", "if (b) {\n hits++;\n}\nelse\n hits+=3;\n", {1,2,6,7}, 3},
        {"empty then", "if (a)\n ;\nelse\n hits++;\n", {1,2,6}, 0},
        {"empty loop", "foreach (int n in empty)\n hits+=n;\n", {1,2,4}, 0},
        {"two elements", "foreach (int n in pair)\n hits+=n;\n", {1,2,3,2,3,2,4}, 3},
        {"break", "foreach (int n in pair)\n break;\n", {1,2,3,4}, 0},
        {"braced loop", "foreach (int n in pair) {\n hits+=n;\n}\n", {1,2,3,2,3,2,4,5}, 3},
        {"braced break", "foreach (int n in pair) {\n break;\n}\n", {1,2,3,4,5}, 0},
        {"braced empty", "foreach (int n in empty) {\n hits+=n;\n}\n", {1,2,4,5}, 0},
    };
    const std::string prelude = "export int hits=0; bool a=true; bool b=false; list<int> empty=[]; list<int> pair=[1,2];\n";
    for (bool saved : {false, true}) for (const Case& test : cases)
    {
        const std::string label = std::string(saved ? "image: " : "source: ") + test.name;
        Error error;
        auto program = DebugProgram(runtime, (prelude + test.body + "hits+=100;\n").c_str(), file, saved, error);
        Check(bool(program), label + " compile: " + error.message);
        if (!program) continue;
        std::vector<DebugLocation> locations;
        Check(debugger.GetExecutableLocations(*program, locations), label + " list locations");
        if (std::string(test.name) == "empty then")
            for (const auto& location : locations)
                Check(location.line != 3, label + " no breakpoint on the generated jump");
        for (bool step : {false, true})
        {
            auto instance = program->CreateInstance(error);
            if (!instance || !debugger.Attach(*instance, error) ||
                !debugger.SetBreakpoints(*instance, step ? std::vector<DebugLocation>{Point(file, 1)} : locations, error))
            { Check(false, label + " attach: " + error.message); continue; }
            Result result = instance->Run();
            std::vector<int> lines;
            while (result.suspended() && debugger.IsPaused(*instance) && lines.size() < 32)
            {
                lines.push_back(listener.location.line);
                if (!(step ? debugger.StepOver(*instance) : debugger.Continue(*instance))) break;
                result = instance->Resume();
            }
            std::string actual;
            for (int line : lines) actual += " " + std::to_string(line);
            Check(lines == test.lines, label + (step ? " step:" : " breakpoints:") + actual);
            Check(result.ok() && !result.suspended() && instance->ReadGlobal("hits").value.asInt() == test.hits + 100,
                label + " run the selected statements");
            debugger.Detach(*instance);
        }
    }
}

// 한 파일의 65,535 번째 줄 이후는 줄을 적지 못한다. 그 구간은 실행 가능 위치에 나오지 않고 중단점도 걸리지 않으며,
// 그 안에서 멈춘 프레임은 파일 이름과 DebugLineUnknown 을 준다.
void CheckSavedSwitch(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    const char* file = "selector.nc";
    const char* source =
        "int base=2;\n"
        "export int Probe(int n){\n"
        "switch (\n"
        " 10/n\n"
        "){case 5:return base;}\n"
        "return 0;}\n";
    Error error;
    std::vector<std::uint8_t> image;
    auto program = runtime.Compile(source, error, file, true);
    Check(program && runtime.CompileImage(source, image, error, file, true), "save switch locations: " + error.message);
    if (image.empty()) return;
    program = runtime.LoadImage(image, error);
    Check(program != nullptr, "reload switch locations: " + error.message);
    if (!program) return;
    auto instance = program->CreateInstance(error);
    Check(instance && debugger.Attach(*instance, error) &&
        debugger.SetBreakpoints(*instance, {Point(file, 3), Point(file, 4)}, error), "break on both switch lines");
    if (!instance) return;
    Result result = instance->Call("Probe", {Scalar::Int(2)});
    for (int line : {3, 4})
    {
        std::vector<DebugStackFrame> frames;
        Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && !frames.empty() &&
            frames[0].location.sourceName == file && frames[0].location.line == line, "stop once at each switch location");
        if (!result.suspended()) return;
        Check(debugger.Continue(*instance), "continue past switch location");
        result = instance->Resume();
    }
    Check(result.ok() && !result.suspended() && result.value.asInt() == 2, "resume past both stops");
    debugger.Detach(*instance);
    result = instance->Call("Probe", {Scalar::Int(0)});
    Check(!result.ok() && result.error.line == 4, "selector errors keep their original line after loading");
}

void CheckUnknownLines(NeoCore::Runtime& runtime, NeoCore::Debugger& debugger)
{
    using namespace NeoCore;
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& source, Error&) {
        if (name != "tall") return false;
        source.sourceName = "modules/tall.nc";
        source.source = "\npublic int Near(int z){\nreturn Far(z);\n}\n" + std::string(65995, '\n') +
            "int Far(int z){\nint a=7;\nreturn 100/z+a;\n}\n";
        return true;
    };
    const char* tall = "modules/tall.nc";
    Error error;
    auto program = runtime.Compile("import tall;\nexport int Probe(){\nreturn tall.Near(4);\n}\n", error, "entry.nc", true, options);
    Check(program != nullptr && program->CompileWarnings().size() == 1, "compile a module with code past line 65534: " + error.message);
    if (!program) return;
    std::vector<DebugLocation> locations;
    Check(debugger.GetExecutableLocations(*program, locations), "list locations of the tall module");
    bool near = false, unknown = false;
    for (const DebugLocation& location : locations)
    {
        if (location.sourceName == tall && location.line == 3) near = true;
        if (location.line >= DebugLineUnknown) unknown = true;
    }
    Check(near && !unknown, "lines without numbers are not executable locations");
    auto instance = program->CreateInstance(error);
    Check(instance && instance->Run().ok() && debugger.Attach(*instance, error), "attach to the tall module program");
    if (!instance) return;

    // 구간 안의 줄에 건 중단점은 받아들이되 걸리지 않는다.
    Check(debugger.SetBreakpoints(*instance, {Point(tall, 66001), Point(tall, 66002), Point(tall, DebugLineUnknown)}, error),
        "breakpoints past the limit are accepted");
    Result result = instance->Call("Probe");
    Check(result.ok() && !result.suspended() && result.value.asInt() == 32, "breakpoints past the limit never stop");

    Check(debugger.SetBreakpoints(*instance, {Point(tall, 3), Point(tall, 66001)}, error), "break before entering the region");
    result = instance->Call("Probe");
    std::vector<DebugStackFrame> frames;
    Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 2 &&
        frames[0].location.sourceName == tall && frames[0].location.line == 3, "stop on the numbered line of the tall module");
    // 한 단계 들어가면 구간 안에서 멈춘다. 구간 전체가 한 줄로 보인다.
    Check(debugger.StepInto(*instance), "step into the region");
    result = instance->Resume();
    frames.clear();
    Check(result.suspended() && debugger.GetStackTrace(*instance, frames) && frames.size() == 3 &&
        frames[0].functionName == "Far" && frames[0].location.sourceName == tall && frames[0].location.line == DebugLineUnknown &&
        frames[1].location.sourceName == tall && frames[1].location.line == 3 &&
        frames[2].location.sourceName == "entry.nc" && frames[2].location.line == 3,
        "a frame inside the region reports its file and an unknown line");
    if (frames.size() == 3)
    {
        std::vector<DebugVariable> vars;
        Check(debugger.GetFrameVariables(*instance, frames[0].frameId, vars), "read locals inside the region");
        bool parameter = false;
        for (const DebugVariable& var : vars) if (var.name == "z" && var.value == "4") parameter = true;
        Check(parameter, "locals are readable inside the region");
    }
    Check(debugger.StepOver(*instance), "step within the region");
    result = instance->Resume();
    frames.clear();
    std::string after = result.suspended() ? "suspended" : "finished";
    if (debugger.GetStackTrace(*instance, frames))
        for (const DebugStackFrame& frame : frames) after += " " + frame.functionName + "@" + frame.location.sourceName + ":" + std::to_string(frame.location.line);
    // 두 줄짜리 본문이 한 줄로 보이므로, 한 줄 함수에서 한 단계 넘어갈 때와 같은 곳(호출을 마친 진입 파일의 줄)에서 멈춘다.
    Check(result.suspended() && frames.size() == 1 && frames[0].functionName == "Probe" &&
        frames[0].location.sourceName == "entry.nc" && frames[0].location.line == 3,
        "a step runs the whole region as one line: " + after);
    Check(debugger.SetBreakpoints(*instance, {}, error) && debugger.Continue(*instance), "leave the tall module");
    result = instance->Resume();
    Check(result.ok() && !result.suspended() && result.value.asInt() == 32, "tall module result after stepping");
    debugger.Detach(*instance);
}
}

int main()
{
    using namespace NeoCore;
    Error error;
    auto runtime = Runtime::Create(error);
    Check(runtime != nullptr, "create shared runtime"); if (!runtime) return 1;
    CheckHandlerIsolation(false);
    CheckHandlerIsolation(true);
    CheckPathCase(*runtime);
    const std::string source = "export int Step(int v){\nint value=v+1;\nreturn value+3;\n}\n";
    auto first = runtime->Compile(source, error, "first.nc", true);
    auto second = runtime->Compile(source, error, "second.nc", true);
    Check(first && second, "compile two programs in one runtime: " + error.message); if (!first || !second) return 1;
    auto one = first->CreateInstance(error); auto peer = first->CreateInstance(error); auto two = second->CreateInstance(error);
    Check(one && peer && two, "create arbitrary instances"); if (!one || !peer || !two) return 1;
    Debugger* debugger = runtime->GetDebugger(); Listener listener;
    Check(debugger != nullptr, "runtime owns debugger"); if (!debugger) return 1;
    debugger->SetListener(&listener);
    Check(debugger->Attach(*one, error) && debugger->Attach(*peer, error) && debugger->Attach(*two, error), "attach across programs and peer instances");
    Check(debugger->SetBreakpoints(*one, {Point("first.nc",3)}, error), "first breakpoint");
    Check(debugger->SetBreakpoints(*two, {Point("second.nc",3)}, error), "second breakpoint");
    listener.debugger = debugger; listener.peer = peer.get();
    Result result = one->Call("Step", {Scalar::Int(42)});
    Check(result.suspended() && one->IsSuspended() && debugger->IsPaused(*one), "typed Call retains pending return at breakpoint");
    Check(listener.stopped == one.get() && listener.location.sourceName == "first.nc" && listener.location.line == 3, "stop identity and source location");
    Check(listener.inspection && listener.reentryRejected, "listener inspects snapshot but cannot reenter this runtime");
    std::vector<DebugStackFrame> frames; std::vector<DebugVariable> values;
    Check(debugger->GetStackTrace(*one, frames) && !frames.empty() && frames[0].functionName == "Step", "typed stack frame");
    Check(debugger->GetFrameVariables(*one, 0, values), "typed variables available");
    bool found = false; for (const auto& value : values) if (value.name == "value" && value.type == "int" && value.value == "43") found = true;
    Check(found, "source variable and static type");
    bool arg = false;
    for (const auto& value : values) if (value.name == "v" && value.scope == DebugVariableScope::Argument) arg = true;
    Check(arg, "argument scope");
    const int stops = listener.count;
    result = peer->Call("Step", {Scalar::Int(1)});
    Check(result.ok() && !result.suspended() && result.value.asInt() == 5 && listener.count == stops, "peer instance has no inherited breakpoint");
    Check(debugger->Continue(*one), "continue first instance"); result = one->Resume();
    Check(result.ok() && !result.suspended() && result.value.asInt() == 46 && !one->IsSuspended(), "typed Resume preserves final return value");
    result = two->Call("Step", {Scalar::Int(7)});
    Check(result.suspended() && listener.stopped == two.get() && listener.location.sourceName == "second.nc", "second program identity is separate");
    debugger->Detach(*two); result = two->Resume();
    Check(result.ok() && result.value.asInt() == 11, "detach releases paused instance without losing typed return");
    Check(!debugger->GetStackTrace(*two, frames), "detached snapshot unavailable");
    std::vector<DebugLocation> locations; std::vector<std::string> files;
    Check(debugger->GetExecutableLocations(*first, locations) && !locations.empty(), "public executable source locations");
    Check(debugger->GetSourceFiles(*second, files) && files.size() == 1 && files[0] == "second.nc", "public source files");
    Check(one->Reset(error), "reset attached instance");
    Check(!debugger->GetStackTrace(*one, frames) && !debugger->Continue(*one), "reset clears attachment and snapshot");
    Check(debugger->Attach(*one, error), "reattach after reset");
    result = one->Call("Step", {Scalar::Int(2)});
    Check(result.ok() && !result.suspended() && result.value.asInt() == 6, "old breakpoint not resurrected after reset");
    Check(debugger->SetBreakpoints(*one, {Point("first.nc",3)}, error), "restore breakpoint before cancellation");
    result = one->Call("Step", {Scalar::Int(10)});
    Check(result.suspended() && one->Cancel(error), "cancel paused typed call");
    Check(!debugger->GetStackTrace(*one, frames) && !debugger->IsPaused(*one), "cancel hides old stopped snapshot");
    Check(debugger->SetBreakpoints(*one, {}, error), "clear breakpoint after cancellation");
    result = one->Call("Step", {Scalar::Int(3)});
    Check(result.ok() && !result.suspended() && result.value.asInt() == 7, "fresh call after cancellation returns new value");
    auto initialProgram = runtime->Compile("int initial=1;\ninitial+=2;\nexport int Value(){return initial;}", error, "initial.nc", true);
    Check(initialProgram != nullptr, "compile global initialization program");
    if (initialProgram)
    {
        auto initial = initialProgram->CreateInstance(error);
        Check(initial && debugger->Attach(*initial, error) && debugger->Pause(*initial), "arm pause before Run");
        if (initial)
        {
            result = initial->Run();
            Check(result.suspended() && initial->IsSuspended() && debugger->IsPaused(*initial), "Run retains initialization at initial pause");
            Check(debugger->Continue(*initial), "continue paused initialization");
            result = initial->Resume();
            Check(result.ok() && !result.suspended() && !initial->IsSuspended(), "Resume completes typed initialization");
            result = initial->Call("Value");
            Check(result.ok() && result.value.asInt() == 3, "initialization executes exactly once after pause");
        }
    }
    auto faultProgram = runtime->Compile("export int Fault(int v){return 3/v;}", error, "fault.nc", true);
    Check(faultProgram != nullptr, "compile fault program");
    if (faultProgram)
    {
        auto fault = faultProgram->CreateInstance(error);
        Check(fault && debugger->Attach(*fault, error), "attach fault instance");
        if (fault)
        {
            result = fault->Call("Fault", {Scalar::Int(0)});
            Check(!result.ok() && listener.reason == DebugStopReason::Exception, "typed exception result and listener");
            Check(debugger->GetStackTrace(*fault, frames) && !frames.empty() && frames[0].location.sourceName == "fault.nc", "fault snapshot survives unwinding");
            Check(!debugger->Continue(*fault), "fault cannot resume");
            result = fault->Call("Missing");
            Check(!result.ok() && debugger->GetStackTrace(*fault, frames), "rejected call preserves prior fault snapshot");
            Check(fault->Cancel(error) && !debugger->GetStackTrace(*fault, frames), "cancel clears retained fault snapshot");
            result = fault->Call("Fault", {Scalar::Int(0)});
            Check(!result.ok() && debugger->GetStackTrace(*fault, frames), "subsequent failure captures a fresh fault snapshot");
            result = fault->Call("Fault", {Scalar::Int(1)});
            Check(result.ok() && result.value.asInt() == 3 && !debugger->GetStackTrace(*fault, frames), "new successful call clears prior fault snapshot");
            Check(fault->Reset(error) && !debugger->IsPaused(*fault), "fault reset clears pause");
            fault.reset();
        }
    }
    auto nestedSortProgram = runtime->Compile(
        "bool Inner(int a,int b){list<int> pairSum=[a+b];return pairSum[1]<b;}\n"
        "bool Outer(int a,int b){list<int> inner=[a+b,5];inner.sort(Inner);return a<b;}\n"
        "export void Sort(int seed){list<int> items=[seed,2];items.sort(Outer);}\n",
        error, "nested-sort.nc", true);
    Check(nestedSortProgram != nullptr, "compile nested sort fault: " + error.message);
    if (nestedSortProgram)
    {
        auto sort = nestedSortProgram->CreateInstance(error);
        Check(sort && debugger->Attach(*sort, error), "attach to nested sort");
        if (sort)
        {
            for (bool breakBeforeSort : {false, true})
            {
                const int seed = breakBeforeSort ? 19 : 7;
                int before = listener.count;
                if (breakBeforeSort)
                    Check(debugger->SetBreakpoints(*sort, {Point("nested-sort.nc", 3)}, error), "break before nested sort");
                result = sort->Call("Sort", {Scalar::Int(seed)});
                if (breakBeforeSort)
                {
                    Check(result.suspended() && listener.reason == DebugStopReason::Breakpoint, "nested sort reaches breakpoint");
                    before = listener.count;
                    Check(debugger->Continue(*sort), "continue from nested sort breakpoint");
                    result = sort->Resume();
                }
                Check(!result.ok() && listener.reason == DebugStopReason::Exception,
                    "nested comparator reports a failed execution");
                Check(listener.count == before + 1,
                    "nested comparator fault notifies the listener exactly once");
                Check(debugger->GetStackTrace(*sort, frames) && frames.size() == 3 &&
                    frames[0].functionName == "Inner" && frames[1].functionName == "Outer" && frames[2].functionName == "Sort",
                    "nested comparator fault preserves both native callback boundaries");
                if (frames.empty()) continue;
                Check(debugger->GetFrameVariables(*sort, frames.front().frameId, values), "read unwound comparator locals");
                bool found = false;
                for (const DebugVariable& value : values)
                    if (value.name == "pairSum" && value.children.size() == 1)
                        found = value.children.front().value == std::to_string(seed + 7);
                Check(found, "fault snapshot owns the comparator's collection contents for this call");
            }
        }
    }
    CheckDetachDuringStop(*runtime, *debugger, listener);
    CheckGlobalGetter(*runtime, *debugger, listener);
    CheckStepLifetime(*runtime, *debugger, listener);
    CheckCoroutineStepOver(*runtime, *debugger, listener);
    CheckCoroutineStepOut(*runtime, *debugger, listener);
    CheckStepAfterClose(*runtime, *debugger, listener);
    CheckSnapshotBudget(*runtime, *debugger);
    CheckNestedSnapshotBudget(*runtime, *debugger);
    CheckRequestedGlobals(*runtime, *debugger);
    CheckDistantFrames(*runtime, *debugger);
    CheckSavedCallerScopes(*runtime, *debugger);
    CheckSavedModuleGlobals(*runtime, *debugger);
    CheckModuleLocations(*runtime, *debugger);
    CheckControlFlowStops(*runtime, *debugger, listener);
    CheckSavedSwitch(*runtime, *debugger);
    CheckUnknownLines(*runtime, *debugger);
    CheckSavedEnums(*runtime, *debugger);
    CheckVariableScopes(*runtime, *debugger);
    CheckLambdaStops(*runtime, *debugger);
    CheckSavedCaptures(*runtime, *debugger);
    auto alienRuntime = Runtime::Create(error);
    auto budgetProgram = runtime->Compile(
        "export int Sum(){int sum=0;for(int i in 0,1000){sum+=i;}return sum;}"
        "export bool Match(){return \"abc\".regex_match(\"abc\");}"
        "export bool MatchLater(){Sum();return Match();}", error, "budget.nc", true);
    Check(budgetProgram != nullptr, "compile budgeted function");
    if (budgetProgram)
    {
        auto budgeted = budgetProgram->CreateInstance(error);
        Check(budgeted && budgeted->Run().ok() && debugger->Attach(*budgeted, error) && debugger->SetSliceBudget(*budgeted, 16), "set debugger default slice budget");
        if (budgeted)
        {
            result = budgeted->Call("Sum");
            Check(result.suspended() && !debugger->IsPaused(*budgeted), "default debugger budget yields typed Call");
            result = budgeted->Resume();
            Check(result.suspended() && !debugger->IsPaused(*budgeted), "default debugger budget also yields Resume");
            result = budgeted->Resume(0.0, 100000);
            Check(result.ok() && !result.suspended() && result.value.asInt() == 499500, "explicit Resume budget overrides debugger default and preserves return");
            result = budgeted->Call("Match");
            Check(result.ok() && !result.suspended() && result.value.asBool(), "debugger slice permits synchronous operations in typed Call");
            ExecutionLimits limits;
            limits.instructionBudget = 16;
            result = budgeted->Call("Match", {}, limits);
            Check(!result.ok() && result.error.message.find("time-limited execution") != std::string::npos,
                "explicit Call budget equal to the debugger slice still restricts synchronous operations");
            result = budgeted->Call("MatchLater");
            Check(result.suspended(), "yield before regex in typed Call");
            result = budgeted->Resume(0.0, 100000);
            Check(!result.ok() && result.error.message.find("time-limited execution") != std::string::npos,
                "explicit Resume budget still restricts synchronous operations");
            debugger->Detach(*budgeted);
            result = budgeted->Call("Sum");
            Check(result.ok() && !result.suspended() && result.value.asInt() == 499500, "detach clears default debugger budget");
        }
    }
    auto alienProgram = alienRuntime->Compile(source, error, "alien.nc", true);
    auto alien = alienProgram->CreateInstance(error);
    Check(!debugger->Attach(*alien, error), "reject instance from another runtime");
    one.reset(); peer.reset(); two.reset();
    auto replacement = first->CreateInstance(error);
    Check(replacement && debugger->Attach(*replacement, error), "destroyed instance is not retained and replacement attaches");
    debugger->SetListener(nullptr);
    std::printf("NeoCore debugger: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
