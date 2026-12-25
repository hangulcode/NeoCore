#include "NeoCore.h"
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
void Require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}
void CompleteInt(const NeoCore::Result& result, std::int64_t expected, const char* context)
{
    Require(result.ok() && result.status == NeoCore::ExecutionStatus::Completed &&
        result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == expected,
        std::string(context) + ": " + result.error.message);
}
void Suspended(const NeoCore::Result& result, const char* context)
{
    Require(result.ok() && result.suspended(), std::string(context) + ": " + result.error.message);
}
std::unique_ptr<NeoCore::Program> Compile(const std::string& source, bool debug)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> result = NeoCore::Program::Compile(source, error, "instances.nc", debug);
    Require(result && error.ok(), "compile: " + error.message);
    return result;
}
void TestStackGrowth(bool debug)
{
    const auto poolBytes = [] { return NeoCore::GetAllocationStats().poolBytes; };
    auto program = Compile(R"NC(
        import coroutine;
        export int Pause(int n) { sleep(0); return n; }
        export int Walk(int n) {
            list<int> saved = [n];
            if (n == 0) { sleep(0); return 0; }
            int result = Walk(n - 1);
            return result + saved[0];
        }
        int total = 0;
        void Descend(int n) {
            list<int> saved = [n];
            if (n == 0) yield;
            else Descend(n - 1);
            total += saved[0];
        }
        export int ResumeChild() {
            coroutine<fn(int)->void> child = coroutine.create(Descend);
            coroutine.resume(child, 128);
            sleep(0);
            coroutine.resume(child, 128);
            return total;
        }
        int Depth(int n) { if (n == 0) return 0; return 1 + Depth(n - 1); }
        export int Sort() {
            int offset = 3;
            list<int> values = [3, 1, 2];
            values.sort(fn(int a, int b)->bool { return a + Depth(128) + offset < b + 131; });
            return values[0] * 100 + values[1] * 10 + values[2];
        }
        export int Overflow() { return Depth(51200); }
    )NC", debug);
    NeoCore::Error error;
    Require(program->Run().ok(), "initialize dynamic stack fixture");
    program->CollectGarbage(true);
    const auto baseline = poolBytes();
    std::vector<std::unique_ptr<NeoCore::Instance>> peers;
    for (int i = 0; i < 33; ++i) {
        auto peer = program->CreateInstance(error);
        Require(peer && error.ok(), error.message);
        Suspended(peer->Call("Pause", {NeoCore::Scalar::Int(i)}), "many shallow sleeping instances");
        peers.emplace_back(std::move(peer));
    }
    // 얕은 실행은 최대 크기의 값 스택 한 개보다도 적게 사용해야 한다.
    const auto sleeping = poolBytes();
    Require(sleeping > baseline && sleeping - baseline < 400 * 1024, "shallow contexts allocate small stacks");
    for (std::size_t i = 1; i < peers.size(); ++i)
        Require(peers[i]->Cancel(error), "return sleeping context");
    peers.resize(1);
    program->CollectGarbage(true);
    Require(poolBytes() < sleeping, "release idle stacks while a peer is sleeping");
    CompleteInt(peers[0]->Resume(), 0, "preserve peer across pool trim");
    peers.clear();
    program->CollectGarbage(true);
    Require(poolBytes() == baseline, "release all unused execution stacks and pages");

    Suspended(program->Call("Walk", {NeoCore::Scalar::Int(1024)}), "grow with owned locals");
    program->CollectGarbage(true);
    CompleteInt(program->Resume(), 524800, "restore every frame after growth and collection");
    Suspended(program->Call("Walk", {NeoCore::Scalar::Int(256)}), "reuse grown stack");
    Require(program->Cancel(error), "cancel recursive call");
    program->CollectGarbage(true);
    Suspended(program->Call("ResumeChild"), "yield inside a grown coroutine");
    program->CollectGarbage(true);
    CompleteInt(program->Resume(), 8256, "resume child and parent across collection");
    program->CollectGarbage(true);
    CompleteInt(program->Call("Sort"), 123, "grow in a captured comparator and restore native arguments");
    const auto overflow = program->Call("Overflow");
    Require(!overflow.ok() && overflow.error.message.find("call stack overflow") != std::string::npos,
        "growth preserves the configured stack limit");
    CompleteInt(program->Call("Sort"), 123, "reuse after stack overflow");
}
void TestInstances(bool debug)
{
    std::unique_ptr<NeoCore::Program> program = Compile(
        "int count = 0;\n"
        "export int Step() { count += 1; return count; }\n"
        "export int Wait(int value) { count += 1; sleep(0); count += value; return count; }\n"
        "export string Text(string value) { sleep(0); return value; }\n"
        "export float Number(float value) { sleep(0); return value; }\n"
        "export bool Flag(bool value) { sleep(0); return value; }\n"
        "export void Pause(int duration) { sleep(duration); }\n"
        "export int Broken() { sleep(0); int zero = 0; return 5 / zero; }\n", debug);
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Instance> first = program->CreateInstance(error);
    Require(first && error.ok(), "create first");
    std::unique_ptr<NeoCore::Instance> second = program->CreateInstance(error);
    Require(second && error.ok(), "create second");
    CompleteInt(program->Call("Step"), 1, "default instance first step");
    CompleteInt(first->Call("Step"), 1, "first independent globals");
    CompleteInt(second->Call("Step"), 1, "second independent globals");
    Suspended(first->Call("Wait", {NeoCore::Scalar::Int(5)}), "first yields");
    Require(first->IsSuspended(), "pending first");
    const NeoCore::Result busy = first->Call("Step");
    Require(!busy.ok() && busy.status == NeoCore::ExecutionStatus::Failed && first->IsSuspended(), "busy call rejected");
    CompleteInt(second->Call("Step"), 2, "other instance remains runnable");
    Require(!first->Resume(-1.0).ok() && first->IsSuspended(), "negative frame delta preserves pending call");
    Require(!first->Resume((std::numeric_limits<double>::quiet_NaN)()).ok() && first->IsSuspended(), "NaN frame delta rejected");
    Require(!first->Resume((std::numeric_limits<double>::infinity)()).ok() && first->IsSuspended(), "infinite frame delta rejected");
    CompleteInt(first->Resume(), 7, "resume returns retained int");
    Require(!first->IsSuspended() && !first->Resume().ok(), "resume requires pending execution");
    CompleteInt(first->Call("Step"), 8, "busy call had no effects");
    Suspended(program->Call("Wait", {NeoCore::Scalar::Int(4)}), "default instance yields");
    Require(program->IsSuspended(), "default pending status");
    CompleteInt(program->Resume(), 6, "default instance resumes");

    // 팩토리 수명과 인스턴스 수명은 독립적이고 반환 문자열도 호출 프레임을 빌리지 않는다.
    program.reset();
    Suspended(first->Call("Text", {NeoCore::Scalar::String("retained text")}), "string yields");
    const NeoCore::Result text = first->Resume();
    Require(text.ok() && !text.suspended() && text.value.asString() == "retained text", "resumed string copied");
    CompleteInt(first->Call("Step"), 9, "execution after factory destruction");
    Require(text.value.asString() == "retained text", "copied string survives another call");
    Suspended(first->Call("Number", {NeoCore::Scalar::Float(1.25)}), "float yields");
    const NeoCore::Result number = first->Resume();
    Require(number.ok() && number.value.asFloat() == 1.25, "resumed float");
    Suspended(first->Call("Flag", {NeoCore::Scalar::Bool(true)}), "bool yields");
    const NeoCore::Result flag = first->Resume();
    Require(flag.ok() && flag.value.asBool(), "resumed bool");
    Suspended(first->Call("Pause", {NeoCore::Scalar::Int(-1)}), "negative duration clamps to cooperative zero");
    const NeoCore::Result pause = first->Resume();
    Require(pause.ok() && !pause.suspended() && pause.value.kind() == NeoCore::Scalar::Kind::Void, "void resume");
    Require(!first->Call("Pause", {NeoCore::Scalar::Int(2147483648LL)}).ok(), "sleep duration upper bound");
    CompleteInt(first->Call("Step"), 10, "error does not poison later calls");
    Suspended(first->Call("Broken"), "error function yields first");
    const NeoCore::Result failure = first->Resume();
    Require(!failure.ok() && failure.status == NeoCore::ExecutionStatus::Failed && !first->IsSuspended(), "resumed runtime error");
    Require(failure.error.message.find("zero") != std::string::npos, "resumed error message preserved");
    if (debug) Require(failure.error.line == 8, "resumed error source line preserved");
    CompleteInt(first->Call("Step"), 11, "call after resumed runtime error");
    Suspended(second->Call("Pause", {NeoCore::Scalar::Int(2147483647LL)}), "long sleep returns without blocking");
    Suspended(second->Resume(86400.0), "frame delta does not advance real sleep timer");
    second.reset();
    CompleteInt(first->Call("Step"), 12, "destroying suspended peer preserves runtime");
}
// 생성과 재설정은 변수의 시작값만 준비한다. 함수 호출, 일반 대입과 변수 참조는
// Run 시점에 소스 순서대로 한 번 실행되며, 그 전까지 호스트가 전역을 읽고 쓸 수 있다.
void TestGlobalPreparation(bool debug)
{
    using namespace NeoCore;
    const std::string source =
        "const int BASE = 10; struct State { int score = 9; string name = \"init\"; };\n"
        "export int x=7; export int calls; export int sum=BASE*3; export string text=\"abc\";\n"
        "export Vector2 pos=Vector2(1,2); export Quaternion rotation; export State state;\n"
        "int Load(){calls+=1;sleep(0);return x+1;} export int loaded=Load();\n"
        "export int total=x+loaded; export list<int> items=[x,loaded];\n"
        "int seed=1; void Add(){seed+=2;} Add(); export int after=seed;\n"
        "export int assigned=3; assigned=10; pos.x+=1; state.score+=1;\n"
        "State Make(){return State(x,\"after\");} export State other=Make();\n"
        "Vector2 Pos(){return Vector2(5,6);} export Vector2 moving=Pos();moving.y+=2;\n"
        "Quaternion Rot(){return Quaternion(2,0,0,0);} export Quaternion q=Rot();\n"
        "export int Read(){return x;}\n";
    Error error;
    auto program = Compile(source, debug);
    std::vector<std::uint8_t> image;
    Require(Program::CompileImage(source, image, error, "globals.nc", debug), "compile two-phase image " + error.message);
    for (int pass = 0; pass != 2; ++pass)
    {
        if (pass) program = Program::LoadImage(image, error);
        Require(bool(program), "reload two-phase image " + error.message);
        auto instance = program->CreateInstance(error);
        Require(bool(instance), "create two-phase instance");
        const auto checkDefaults = [&]() {
            CompleteInt(instance->ReadGlobal("x"), 7, "read before Run does not execute Load");
            CompleteInt(instance->ReadGlobal("sum"), 30, "folded constant available");
            CompleteInt(instance->ReadGlobal("assigned"), 3, "ordinary assignment waits for Run");
            CompleteInt(instance->ReadGlobal("calls"), 0, "no user calls during preparation");
            CompleteInt(instance->ReadGlobal("loaded"), 0, "function initializer starts at zero");
            CompleteInt(instance->ReadGlobal("total"), 0, "dependent expression starts at zero");
            Require(instance->ReadGlobal("text").value.asString() == "abc", "prepared string");
            Require(instance->ReadGlobal("items").value.kind() == Scalar::Kind::Null, "list allocation waits");
            Require(instance->ReadGlobal("pos").value.asVector()[0] == 1, "prepared boxed vector");
            Require(instance->ReadGlobal("rotation").value.asVector()[0] == 1, "identity quaternion");
            Require(instance->ReadGlobal("state").value.At(0).asInt() == 9, "declared struct defaults");
            Require(instance->ReadGlobal("other").value.At(1).asString() == "init", "dynamic struct starts with field defaults");
            Require(instance->ReadGlobal("moving").value.asVector()[0] == 0, "dynamic boxed vector starts at zero");
            Require(instance->ReadGlobal("q").value.asVector()[0] == 1, "dynamic quaternion starts at identity");
        };
        checkDefaults();
        Require(instance->WriteGlobal("x", Scalar::Int(42)).ok() &&
            instance->WriteGlobal("loaded", Scalar::Int(99)).ok() && !instance->IsSuspended(), "pre-run writes");
        CompleteInt(instance->ReadGlobal("loaded"), 99, "host value until dynamic assignment");
        Suspended(instance->Run(), "Load suspends in Run");
        Require(!instance->ReadGlobal("x").ok() && !instance->WriteGlobal("x", Scalar::Int(1)).ok(), "busy checks");
        const auto done = instance->Resume();
        Require(done.ok() && !done.suspended(), "resume top-level code");
        CompleteInt(instance->ReadGlobal("x"), 42, "host override survives constant declaration");
        CompleteInt(instance->ReadGlobal("loaded"), 43, "dynamic declaration overwrites host value");
        CompleteInt(instance->ReadGlobal("total"), 85, "dependent expression observes host input");
        CompleteInt(instance->ReadGlobal("assigned"), 10, "ordinary assignment ran");
        CompleteInt(instance->ReadGlobal("after"), 3, "interleaved statements preserve order");
        Require(instance->ReadGlobal("items").value.At(1).asInt() == 43, "list populated at Run");
        Require(instance->ReadGlobal("pos").value.asVector()[0] == 2, "boxed vector updated");
        Require(instance->ReadGlobal("state").value.At(0).asInt() == 10, "struct updated");
        Require(instance->ReadGlobal("other").value.At(0).asInt() == 42, "dynamic struct assignment");
        Require(instance->ReadGlobal("moving").value.asVector()[1] == 8, "dynamic boxed vector assignment");
        Require(instance->ReadGlobal("q").value.asVector()[0] == 2, "dynamic quaternion assignment");
        Require(instance->Run().ok(), "repeat Run");
        CompleteInt(instance->ReadGlobal("calls"), 1, "no replay");
        Require(instance->Reset(error), "reset after completion");
        checkDefaults();
        Suspended(instance->Call("Read"), "implicit Run suspends");
        Require(instance->Cancel(error), "cancel pending call");
        CompleteInt(instance->ReadGlobal("x"), 7, "prepared globals survive cancellation");
        Require(instance->Reset(error), "reset after cancellation");
        checkDefaults();
        Suspended(instance->Call("Read"), "deferred Call after reset");
        CompleteInt(instance->Resume(), 7, "deferred Call completes");
    }
}

void TestInitialization(bool debug)
{
    // 0으로 나누는 일반 초기화 식은 전역 실행문으로 남겨야 한다.
    auto failed = Compile("export int ready=3; export int broken=1/0;", debug);
    NeoCore::Error failure;
    auto actor = failed->CreateInstance(failure);
    Require(bool(actor), "runtime arithmetic failure must not prevent instance creation");
    CompleteInt(actor->ReadGlobal("broken"), 0, "fallible initializer has a default");
    Require(!actor->Run().ok(), "fallible initializer fails in Run");
    CompleteInt(actor->ReadGlobal("ready"), 3, "globals remain accessible after a failed Run");
    std::unique_ptr<NeoCore::Program> program = Compile(
        "int count = 1; sleep(0); count += 2; sleep(0); count += 3;\n"
        "export int Add(int amount) { count += amount; return count; }\n", debug);
    // 최초 Call의 인자와 실행 요청이 초기화 대기를 넘어 보존된다.
    std::vector<NeoCore::Scalar> arguments(1, NeoCore::Scalar::Int(7));
    Suspended(program->Call("Add", arguments), "implicit init yields");
    arguments[0] = NeoCore::Scalar::Int(100);
    Suspended(program->Resume(), "second initialization sleep");
    CompleteInt(program->Resume(), 13, "deferred exported call executes once");
    CompleteInt(program->Call("Add", {NeoCore::Scalar::Int(1)}), 14, "init is not replayed");
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Instance> explicitInit = program->CreateInstance(error);
    Require(explicitInit && error.ok(), "create explicit init instance");
    Suspended(explicitInit->Run(), "explicit init yields");
    Suspended(explicitInit->Run(), "repeated Run keeps pending initialization");
    Suspended(explicitInit->Resume(), "explicit second init yield");
    const NeoCore::Result initialized = explicitInit->Resume();
    Require(initialized.ok() && !initialized.suspended() && initialized.value.kind() == NeoCore::Scalar::Kind::Void, "explicit init completes");
    CompleteInt(explicitInit->Call("Add", {NeoCore::Scalar::Int(1)}), 7, "independent explicit initialization");
    std::unique_ptr<NeoCore::Program> deferredSleep = Compile(
        "sleep(0); export int Work(int x) { sleep(0); return x; }", debug);
    Suspended(deferredSleep->Call("Work", {NeoCore::Scalar::Int(23)}), "deferred request init pending");
    Suspended(deferredSleep->Resume(), "deferred request itself sleeps");
    CompleteInt(deferredSleep->Resume(), 23, "deferred request result retained");
    std::unique_ptr<NeoCore::Program> failedInit = Compile(
        "int zero = 0; sleep(0); int value = 7 / zero; export int Read() { return value; }", debug);
    Suspended(failedInit->Call("Read"), "failing init yields first");
    const NeoCore::Result initError = failedInit->Resume();
    const NeoCore::Result cachedError = failedInit->Call("Read");
    Require(!initError.ok() && !cachedError.ok(), "failed init does not run requested function");
    if (debug) Require(initError.error.line == 1 && cachedError.error.line == 1 &&
        initError.error.sourceName == "instances.nc", "resumed initialization source location cached");
}

// 호출 결과를 변수로 직접 받을 때도 일시 정지·실패 중에는 기존 값을 보존한다.
void TestDirectCallWrites(bool debug)
{
    const std::string imageSource = "export int target=9;export string text=\"old\";\n"
        "int Wait(int value){sleep(0);return value;}\n"
        "int Broken(){sleep(0);int zero=0;return 1/zero;}\n"
        "string Delayed(string value){sleep(0);return value;}\n"
        "export int Assign(){target=Wait(target+4);return target;}\n"
        "export int Fail(){target=Broken();return target;}\n"
        "export int Local(int value){value=Wait(value+1);return value;}\n"
        "export string Text(){text=Delayed(text..\"!\");return text;}\n";
    auto program=Compile(
        imageSource,debug);
    NeoCore::Error error;
    std::vector<std::uint8_t> image;
    Require(NeoCore::Program::CompileImage(imageSource, image, error, "instances.nc", debug),"save direct call writes image");
    for(int pass=0;pass<2;++pass)
    {
        if(pass) program=NeoCore::Program::LoadImage(image,error);
        Require(bool(program),"load direct call writes image: "+error.message);
        auto instance=program->CreateInstance(error);
        Require(bool(instance),"create direct call writes instance");
        Suspended(instance->Call("Assign"),"direct call assignment waits");
        Require(instance->Cancel(error),"cancel pending direct assignment");
        CompleteInt(instance->ReadGlobal("target"),9,"cancelled pending call preserves global destination");
        Suspended(instance->Call("Assign"),"direct call assignment waits again");
        CompleteInt(instance->Resume(),13,"direct call stores on return");
        Suspended(instance->Call("Fail"),"failing direct call waits");
        Require(instance->Cancel(error),"cancel pending failing assignment");
        CompleteInt(instance->ReadGlobal("target"),13,"cancelled pending failure preserves global destination");
        Suspended(instance->Call("Fail"),"failing direct call waits again");
        Require(!instance->Resume().ok(),"direct callee failure propagates");
        CompleteInt(instance->ReadGlobal("target"),13,"failed call preserves global destination");
        Suspended(instance->Call("Local",{NeoCore::Scalar::Int(7)}),"parameter call assignment waits");
        CompleteInt(instance->Resume(),8,"parameter destination survives reentry and resume");
        Suspended(instance->Call("Text"),"string call assignment waits");
        Require(instance->Cancel(error),"cancel pending string assignment");
        const auto old=instance->ReadGlobal("text");
        Require(old.ok() && old.value.asString()=="old","cancelled pending call retains the old string");
        Suspended(instance->Call("Text"),"string call assignment waits again");
        const auto text=instance->Resume();
        Require(text.ok() && text.value.asString()=="old!","string call stores owned return value");
    }
}
}
int main()
{
    try
    {
        for (bool debug : {false, true}) {
            TestInstances(debug);
            TestGlobalPreparation(debug);
            TestInitialization(debug);
            TestDirectCallWrites(debug);
            TestStackGrowth(debug);
        }
        NeoCore::Error error;
        Require(!NeoCore::Program::Compile("export void F() { sleep(0.5); }", error), "sleep rejects float");
        Require(!NeoCore::Program::Compile("export void F() { sleep(); }", error), "sleep rejects wrong arity");
        std::puts("NeoCore instance regression passed");
        return 0;
    }
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
