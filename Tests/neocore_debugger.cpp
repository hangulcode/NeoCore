#include "NeoCoreDebugger.h"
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
    void OnStopped(NeoCore::Instance& instance, const NeoCore::DebugLocation& at, NeoCore::DebugStopReason why) override
    {
        stopped = &instance; location = at; reason = why; ++count;
        if (peer)
        {
            std::vector<NeoCore::DebugStackFrame> frames;
            inspection = debugger->GetStackTrace(instance, frames) && !frames.empty();
            const NeoCore::Result run = instance.Run();
            const NeoCore::Result call = instance.Call("Step", {NeoCore::Scalar::Int(0)});
            const NeoCore::Result resume = instance.Resume();
            const NeoCore::Result other = peer->Call("Step", {NeoCore::Scalar::Int(0)});
            reentryRejected = !run.ok() && !call.ok() && !resume.ok() && !other.ok();
            peer = nullptr;
        }
    }
};
NeoCore::DebugLocation Point(const char* file, int line)
{ NeoCore::DebugLocation point; point.sourceName = file; point.line = line; return point; }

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
    Check(compiled && compiled->SaveImage(image, error), "save caller scope metadata: " + error.message);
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
    Check(compiled && compiled->SaveImage(image, error), "save enum debugger metadata: " + error.message);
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
    Check(compiled && compiled->SaveImage(image, error), "save module debugger metadata: " + error.message);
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
    int offsets = 0, captures = 0;
    bool hasEntryRows = false;
    for (const auto& var : vars)
    {
        if (var.name == "offset") { ++offsets; Check(var.value == "300", "closure reads its module global"); }
        if (var.name == "captured") { ++captures; Check(var.value == "7", "capture shadows its module global"); }
        if (var.name == "entryRows") hasEntryRows = true;
    }
    Check(!hasEntryRows, "entry collection is hidden in imported closure");
    Check(offsets == 1 && captures == 1, "frame includes the global and capture once despite the large entry collection");
    Check(debugger.Continue(*instance), "continue imported closure");
    result = instance->Resume();
    Check(result.ok() && !result.suspended() && result.value.asInt() == 307, "closure uses the displayed values");
}
}

int main()
{
    using namespace NeoCore;
    Error error;
    auto runtime = Runtime::Create(error);
    Check(runtime != nullptr, "create shared runtime"); if (!runtime) return 1;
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
    CheckSavedCallerScopes(*runtime, *debugger);
    CheckSavedModuleGlobals(*runtime, *debugger);
    CheckSavedEnums(*runtime, *debugger);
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
