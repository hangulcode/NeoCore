#include "NeoCore.h"
#include "NeoCoreHost.h"
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
void Require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

void CompleteInt(const NeoCore::Result& result, std::int64_t expected, const char* label)
{
    Require(result.ok() && result.status == NeoCore::ExecutionStatus::Completed &&
        result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == expected,
        std::string(label) + ": " + result.error.message);
}

void Suspended(const NeoCore::Result& result, const char* label)
{
    Require(result.ok() && result.suspended(), std::string(label) + ": " + result.error.message);
}

std::unique_ptr<NeoCore::Program> Compile(const std::string& source, bool debug,
    const NeoCore::CompileOptions& options = NeoCore::CompileOptions())
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, "options.nc", debug, options);
    Require(program && error.ok(), "compile: " + error.sourceName + ":" + std::to_string(error.line) + ": " + error.message);
    return program;
}

void CheckBudgets(bool debug)
{
    std::unique_ptr<NeoCore::Program> program = Compile(
        "int invocations = 0;\n"
        "export int Work(int limit) {\n"
        "    invocations += 1;\n"
        "    int sum = 0;\n"
        "    for (int i in 0, limit) sum += i;\n"
        "    return sum;\n"
        "}\n"
        "export int Count() { return invocations; }\n", debug);
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Instance> peer = program->CreateInstance(error);
    Require(peer && error.ok(), "budget peer instance");
    NeoCore::ExecutionLimits limits;
    limits.instructionBudget = 7;
    NeoCore::Result result = program->Call("Work", {NeoCore::Scalar::Int(1000)}, limits);
    Suspended(result, "initial instruction budget yields");
    Require(program->IsSuspended(), "yielded budget is tracked");
    const NeoCore::Result busy = program->Call("Count");
    Require(!busy.ok() && program->IsSuspended(), "busy call preserves budget suspension");
    CompleteInt(peer->Call("Work", {NeoCore::Scalar::Int(5)}), 10, "peer runs during budget suspension");
    Suspended(program->Resume(0.0, 1), "Resume applies its explicit instruction budget");
    unsigned slices = 0;
    do
    {
        result = program->Resume(0.0, 17);
        Require(result.ok(), "budget resume: " + result.error.message);
        ++slices;
    } while (result.suspended() && slices < 10000);
    CompleteInt(result, 499500, "sliced return retained");
    Require(slices > 1 && !program->IsSuspended(), "multiple slices finish");
    CompleteInt(program->Call("Count"), 1, "budget resume does not repeat entry effects");
    CompleteInt(program->Call("Work", {NeoCore::Scalar::Int(1000)}), 499500,
        "later unlimited Call does not inherit a previous instruction budget");
    CompleteInt(program->Call("Count"), 2, "second call enters exactly once");
    Suspended(program->Call("Work", {NeoCore::Scalar::Int(1000)}, limits), "second budgeted call");
    CompleteInt(program->Resume(), 499500, "default Resume clears the previous slice budget");
    Require(!program->Resume().ok(), "completed call cannot be resumed again");
}

void CheckTopLevelLimits(bool debug, bool image)
{
    const std::string source = R"(
export int seed = 7;
export int n = 0;
export int calls = 0;
int Load() {
    for (int i in 0, 2000) { n++; }
    return seed + n;
}
export int result = Load();
for (int j in 0, 2000) { n++; }
export int tail = 3;
export int Read() { calls++; return result; }
)";
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program;
    if (image)
    {
        std::vector<std::uint8_t> bytes;
        Require(NeoCore::Program::CompileImage(source, bytes, error, "top.nc", debug), error.message);
        program = NeoCore::Program::LoadImage(bytes, error);
    }
    else program = Compile(source, debug);
    Require(bool(program), error.message);
    auto instance = program->CreateInstance(error);
    Require(bool(instance), error.message);
    const auto prepared = [&]() {
        Require(!instance->IsSuspended(), "variable initialization must finish synchronously");
        CompleteInt(instance->ReadGlobal("seed"), 7, "constant before the dynamic declaration");
        CompleteInt(instance->ReadGlobal("tail"), 3, "constant after the top-level loop");
        CompleteInt(instance->ReadGlobal("result"), 0, "dynamic declaration starts at its type default");
        CompleteInt(instance->ReadGlobal("n"), 0, "no user code during variable initialization");
    };
    prepared();
    NeoCore::ExecutionLimits limits;
    limits.timeoutMs = -2;
    Require(!instance->Run(limits).ok(), "invalid Run timeout");
    prepared();
    Require(instance->WriteGlobal("seed", NeoCore::Scalar::Int(42)).ok(), "override prepared seed");

    limits.timeoutMs = -1;
    limits.instructionBudget = 64;
    Suspended(instance->Run(limits), "slice the function called by a dynamic declaration");
    Suspended(instance->Run(), "another Run cannot resume a suspended entry");
    Require(!instance->Call("Read").ok() && instance->IsSuspended(), "busy Call rejected");
    // 같은 프로그램의 다른 인스턴스는 독립적이다. 첫 Call의 예산은 함수에만 적용한다.
    CompleteInt(program->Call("Read", {}, limits), 2007, "implicit entry has no host limit");
    Suspended(instance->Resume(0, 1), "explicit next budget");
    auto done = instance->Resume();
    Require(done.ok() && !done.suspended(), "default Resume clears the instruction budget");
    Require(instance->Run(limits).status == NeoCore::ExecutionStatus::Completed, "completed entry stays complete");
    CompleteInt(instance->ReadGlobal("n"), 4000, "entry executed once");
    CompleteInt(instance->ReadGlobal("calls"), 0, "rejected Call was not queued");
    CompleteInt(instance->Call("Read"), 2042, "dynamic declaration used the host override");

    Require(instance->Reset(error), error.message);
    prepared();
    Suspended(instance->Run(limits), "limited entry after reset");
    Require(instance->Cancel(error), error.message);
    const auto partial = instance->ReadGlobal("n");
    Require(partial.ok() && partial.value.asInt() > 0 && partial.value.asInt() < 2000,
        "cancel retains partial effects inside Load");
    CompleteInt(instance->ReadGlobal("result"), 0, "cancelled initializer never assigned");
    Require(!instance->Call("Read").ok(), "cancelled entry needs reset");

    // 시간 0은 첫 주기 검사에서 양보한다. 실제 경과 시간이나 CPU 속도에 의존하지 않는다.
    limits.instructionBudget = 0;
    limits.timeoutMs = 0;
    Require(program->Reset(error), error.message);
    Suspended(program->Run(limits), "program Run time slice");
    Suspended(program->Resume(), "time limit persists on resume");
    Require(program->Reset(error), error.message);
    Require(program->Run().status == NeoCore::ExecutionStatus::Completed, "reset removes prior timeout");
    CompleteInt(program->Call("Read"), 2007, "unlimited Run after reset");
}

void CheckDeferredLimits(bool debug)
{
    std::unique_ptr<NeoCore::Program> program = Compile(
        "int initialized = 0;\n"
        "sleep(0); initialized += 1;\n"
        "int calls = 0;\n"
        "export int Work(int count) {\n"
        "    calls += 1; int sum = 0;\n"
        "    for (int i in 0, count) sum += i;\n"
        "    return initialized * 1000000 + calls * 10000 + sum;\n"
        "}\n", debug);
    NeoCore::ExecutionLimits limits;
    limits.instructionBudget = 7;
    std::vector<NeoCore::Scalar> arguments(1, NeoCore::Scalar::Int(100));
    Suspended(program->Call("Work", arguments, limits), "top-level code suspends before deferred call");
    arguments[0] = NeoCore::Scalar::Int(2);
    limits.instructionBudget = 0;
    Suspended(program->Resume(), "deferred call retains its original instruction budget");
    CompleteInt(program->Resume(), 1014950, "deferred arguments and entry effects survive suspension");
    CompleteInt(program->Call("Work", {NeoCore::Scalar::Int(2)}), 1020001,
        "completed top-level code is not replayed and later call is unlimited");
}

void CheckTimeouts(bool debug)
{
    std::unique_ptr<NeoCore::Program> program = Compile(
        "int entered = 0;\n"
        "export void Spin() { entered = 0; while (entered < 20000) { entered += 1; } }\n"
        "export int Probe() { return entered; }\n", debug);
    NeoCore::ExecutionLimits limits;
    limits.timeoutMs = -2;
    const NeoCore::Result invalid = program->Call("Spin", {}, limits);
    Require(!invalid.ok() && !invalid.suspended(), "invalid negative timeout rejected");
    CompleteInt(program->Call("Probe"), 0, "invalid timeout has no function effects");
    limits.timeoutMs = 0;
    NeoCore::Result timedOut = program->Call("Spin", {}, limits);
    Suspended(timedOut, "zero timeout yields a cooperative time slice");
    unsigned slices = 0;
    do { timedOut = program->Resume(); ++slices; }
    while (timedOut.ok() && timedOut.suspended() && slices < 10000);
    Require(timedOut.ok() && !timedOut.suspended() && timedOut.value.kind() == NeoCore::Scalar::Kind::Void,
        "time slices eventually complete and preserve void result");
    Require(slices > 1, "Resume preserves the active call's time slice");
    CompleteInt(program->Call("Probe"), 20000, "time-sliced effects are not repeated");
    const NeoCore::Result unlimited = program->Call("Spin");
    Require(unlimited.ok() && !unlimited.suspended(), "later unlimited Call does not inherit timeout");

    program = Compile("sleep(0); export int Spin() { int i = 0; while (i < 20000) { i += 1; } return i; }", debug);
    Suspended(program->Call("Spin", {}, limits), "timeout-bearing deferred call yields in top-level code");
    NeoCore::Result deferredTimeout = program->Resume();
    Suspended(deferredTimeout, "deferred call retains timeout after top-level code");
    slices = 0;
    do { deferredTimeout = program->Resume(); ++slices; }
    while (deferredTimeout.ok() && deferredTimeout.suspended() && slices < 10000);
    CompleteInt(deferredTimeout, 20000, "deferred time-sliced result retained");
}

void Location(const NeoCore::Result& result, const std::string& source, int line, const char* label)
{
    Require(!result.ok() && result.status == NeoCore::ExecutionStatus::Failed &&
        result.error.sourceName == source && result.error.line == line,
        std::string(label) + ": " + result.error.sourceName + ":" + std::to_string(result.error.line) + ": " + result.error.message);
}

void CheckModuleDiagnostics()
{
    std::map<std::string, std::string> sources;
    sources["leaf"] =
        "public int Crash() {\n"
        "    int zero = 0;\n"
        "    return 9 / zero;\n"
        "}\n"
        "public int Later() { sleep(0); return Crash(); }\n";
    sources["middle"] = "import leaf;\npublic int Direct() { return leaf.Crash(); }\npublic int Later() { return leaf.Later(); }\n";
    sources["init"] = "int zero = 0;\nint broken = 1 / zero;\npublic int Read() { return broken; }\n";
    sources["resumeinit"] = "int zero = 0;\nsleep(0);\nint broken = 1 / zero;\npublic int Read() { return broken; }\n";
    sources["closure"] = "public int FromLambda() {\n"
        "    fn()->int callback = fn()->int {\n"
        "        list<int> values = [1];\n"
        "        return values[9];\n"
        "    };\n"
        "    return callback();\n"
        "}\n";
    NeoCore::CompileOptions options;
    options.moduleLoader = [&sources](const std::string& name, const std::string& importer,
        NeoCore::ModuleSource& source, NeoCore::Error& error) {
        Require(!importer.empty(), "loader receives importing source name");
        const std::map<std::string, std::string>::const_iterator found = sources.find(name);
        if (found == sources.end()) { error.message = "missing fixture module"; return false; }
        source.source = found->second;
        source.sourceName = "modules/" + name + ".nc";
        return true;
    };
    std::unique_ptr<NeoCore::Program> program = Compile(
        "int prefix = 1;\nimport middle;\n"
        "export int Direct() { return middle.Direct(); }\n"
        "export int Later() { return middle.Later(); }\n"
        "export int Root() { int zero = 0; return prefix / zero; }\n", true, options);
    Location(program->Call("Direct"), "modules/leaf.nc", 3, "direct imported function runtime location");
    Suspended(program->Call("Later"), "nested module call suspends");
    Location(program->Resume(), "modules/leaf.nc", 3, "resumed imported function runtime location");
    Location(program->Call("Root"), "options.nc", 5, "root runtime location after inserted modules");

    program = Compile("import init;\nexport int Read() { return init.Read(); }", true, options);
    Location(program->Run(), "modules/init.nc", 2, "imported top-level runtime location");
    Location(program->Call("Read"), "modules/init.nc", 2, "cached initialization error retains original module location");

    program = Compile("import resumeinit;\nexport int Read() { return resumeinit.Read(); }", true, options);
    Suspended(program->Call("Read"), "imported initialization suspends");
    Location(program->Resume(), "modules/resumeinit.nc", 3, "resumed imported initialization runtime location");
    Location(program->Call("Read"), "modules/resumeinit.nc", 3, "cached resumed initialization error location");

    program = Compile("int before = 1;\nimport closure;\nexport int Read() { return closure.FromLambda(); }", true, options);
    Location(program->Call("Read"), "modules/closure.nc", 4,
        "lambda helper line remap composes with original module source mapping");

    sources["bad"] = "public int Bad() {\n    return \"wrong\";\n}\n";
    NeoCore::Error error;
    program = NeoCore::Program::Compile("import bad;", error, "options.nc", true, options);
    Require(!program && error.sourceName == "modules/bad.nc" && error.line == 2 && error.column == 12,
        "CompileOptions loader type diagnostic maps directly without caller translation: " + error.sourceName +
        ":" + std::to_string(error.line) + ":" + std::to_string(error.column) + ": " + error.message);
}

void CheckIndirectHostEffects(bool debug)
{
    NeoCore::HostSchema schema;
    const NeoCore::TypeId type = schema.AddObject("ReviewHost");
    schema.AddGlobal("Host", type);
    const NeoCore::HostBindingId swap = schema.AddMethod(type, "Swap", schema.Types().Int(), {});
    int calls = 0;
    NeoCore::HostBindings bindings(schema,
        [](void* data, NeoCore::TypeId, NeoCore::ObjectHandle object) -> void* {
            return object.value == 1 ? data : nullptr;
        }, &calls);
    Require(bindings.BindGlobal("Host", NeoCore::ObjectHandle(1)), "bind review host");
    Require(bindings.Bind(swap, [&calls](NeoCore::HostCall& call) {
        ++calls;
        const NeoCore::Result nested = call.CallScript("Swap");
        if (!nested.ok() || nested.suspended()) return false;
        call.ReturnInt(4);
        return true;
    }), "bind host reentry operation");
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(
        "struct S { int value; };\n"
        "S original = S(3);\n"
        "int First(S item, int argument) { return item.value * 100 + argument; }\n"
        "int Replacement(S item, int argument) { return 9000; }\n"
        "fn(S,int)->int callback = First;\n"
        "export void Swap() { callback = Replacement; original.value = 9; }\n"
        "export int Probe() { int value = callback(original, Host.Swap()); return value * 10 + original.value; }\n",
        bindings, error, "indirect-host.nc", debug);
    Require(program && error.ok(), "compile indirect host effects: " + error.message);
    CompleteInt(program->Call("Probe"), 3049,
        "indirect callee and struct argument are captured before later host reentry effects");
    Require(calls == 1, "indirect argument invokes host exactly once");
}

class RecordingTransport : public NeoCore::IHttpTransport
{
public:
    NeoCore::HttpResponse Send(const NeoCore::HttpRequest& request) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        requests_.push_back(request);
        NeoCore::HttpResponse response;
        response.success = !request.IsCancelled();
        response.body = request.method == "POST" ? request.body : "mock reply";
        if (!response.success) response.error = "cancelled fixture request";
        return response;
    }

    std::vector<NeoCore::HttpRequest> Requests()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

private:
    std::mutex mutex_;
    std::vector<NeoCore::HttpRequest> requests_;
};

// 완료를 기다리는 테스트만 재개한다. 중간 상태를 검증하는 테스트는 직접 한 단계씩 진행한다.
template<class Host>
NeoCore::Result FinishHttp(Host& host, NeoCore::Result result)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (result.suspended() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        result = host.Resume();
    }
    return result;
}

// 결과 본문과 전송 성공 여부만으로는 HTTP 상태를 구분할 수 없다.
void CheckHttpStatus(bool debug)
{
    class Transport : public NeoCore::IHttpTransport
    {
    public:
        NeoCore::HttpResponse Send(const NeoCore::HttpRequest& request) override
        {
            if (request.url == "exception") throw std::runtime_error("no response");
            NeoCore::HttpResponse response;
            response.success = request.url != "partial";
            response.body = "same";
            response.error = "body interrupted";
            if (request.url == "missing") response.statusCode = 404;
            if (request.url == "partial") response.statusCode = 503;
            if (request.method == "POST") response.statusCode = 201;
            return response;
        }
    };
    NeoCore::CompileOptions options;
    options.httpTransport = std::make_shared<Transport>();
    auto program = Compile(R"NC(
        import system;
        int calls = 0;
        bool correct = true;
        export int Verify() {
            AsyncRequest first = system.async_create();
            AsyncRequest alias = first;
            if (first.status_code() != 0) return -1;
            first.get(-1, "missing", fn(bool ok,string text)->void {
                correct = correct && ok && text == "same" && alias.status_code() == 404;
                calls++;
            });
            AsyncRequest second = system.async_create();
            second.post(-1, "created", "body", fn(bool ok,string text)->void {
                correct = correct && ok && text == "same" && second.status_code() == 201;
                calls++;
            });
            if (!second.wait() || !first.wait() || !first.wait()) return -2;
            first.close();
            if (!correct || calls != 2 || first.status_code() != 404 || alias.status_code() != 404 ||
                second.status_code() != 201) return -3;
            for (int i in 0, 3) {
                AsyncRequest r = system.async_create();
                if (r.status_code() != 0) return -4;
                string url = i == 0 ? "partial" : (i == 1 ? "exception" : "unspecified");
                r.get(-1, url, fn(bool ok,string text)->void {
                    correct = correct && (ok == (i == 2)) && r.status_code() == (i == 0 ? 503 : 0);
                    calls++;
                });
                if (!r.wait() || r.status_code() != (i == 0 ? 503 : 0)) return -5;
            }
            return correct ? calls : -6;
        }
    )NC", debug, options);
    CompleteInt(FinishHttp(*program, program->Call("Verify")), 5, "HTTP status in callbacks, aliases and repeated waits");
}

class GatedTransport : public NeoCore::IHttpTransport
{
    std::mutex mutex;
    std::condition_variable cv;
    bool open = false;
    int cancelled = 0;
    std::vector<std::pair<std::string, int> > sends;
public:
    NeoCore::HttpResponse Send(const NeoCore::HttpRequest& request) override
    {
        std::unique_lock<std::mutex> lock(mutex);
        sends.emplace_back(request.url, request.timeoutMs);
        cv.notify_all();
        NeoCore::HttpResponse response;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!open && !request.IsCancelled() && std::chrono::steady_clock::now() < deadline)
            cv.wait_for(lock, std::chrono::milliseconds(1));
        if (request.IsCancelled()) ++cancelled;
        if (request.url == "offline") {
            response.success = false;
            response.error = "offline";
            return response;
        }
        response.success = open;
        response.statusCode = 202;
        response.body = "done";
        return response;
    }
    std::vector<std::pair<std::string, int> > Sends()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return sends;
    }
    bool CancelledOnlyFirst()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return sends.size() == 1 && cancelled == 1;
    }
    void WaitForStart(std::size_t n)
    {
        std::unique_lock<std::mutex> lock(mutex);
        Require(cv.wait_for(lock, std::chrono::seconds(5), [&] { return sends.size() >= n; }),
            "mock transport started");
    }
    void Open()
    {
        std::lock_guard<std::mutex> lock(mutex);
        open = true;
        cv.notify_all();
    }
};

// 전송을 호스트가 직접 풀어 주기 전에는 응답이 없다. 시간 측정 없이 대기 중단과 재전송 여부를 검증한다.
void CheckCooperativeHttp(bool debug, bool image)
{
    auto transport = std::make_shared<GatedTransport>();
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    const std::string source = R"NC(
        import system;
        int calls = 0;
        int starts = 0;
        export int Download() {
            AsyncRequest r = system.async_create();
            starts++;
            if (r.wait()) return -2;
            r.post(-1, "post", "payload", fn(bool ok, string body)->void {
                if (ok && body == "done" && r.status_code() == 202) calls++;
                sleep(0);
            });
            if (!r.wait() || !r.wait()) return -1;
            return starts * 10 + calls;
        }
        export int Count() { return calls; }
    )NC";
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program;
    if (image) {
        std::vector<std::uint8_t> bytes;
        Require(NeoCore::Program::CompileImage(source, bytes, error, "wait.nc", debug), error.message);
        program = NeoCore::Program::LoadImage(bytes, error, options);
        Require(program && error.ok(), error.message);
    } else program = Compile(source, debug, options);
    NeoCore::ExecutionLimits limits;
    limits.timeoutMs = image ? 10 : -1;
    Suspended(program->Call("Download", {}, limits), "unfinished HTTP yields even without a host deadline");
    transport->WaitForStart(1);
    Require(!program->Call("Count").ok() && program->IsSuspended(), "wait retains the current invocation");
    for (int i = 0; i < 3; ++i)
        Suspended(program->Resume(), "resume only checks the pending request");
    program->CollectGarbage(true);
    transport->Open();
    CompleteInt(FinishHttp(*program, program->Resume()), 11, "resume POST and its sleeping callback once");
    Require(transport->Sends().size() == 1, "no retry while resuming the same POST");
}

// 전역 실행이 코루틴 안에서 기다리는 동안에도 최초 Call의 인자와 코루틴 복귀 위치를 유지한다.
void CheckTopLevelHttp(bool debug)
{
    auto transport = std::make_shared<GatedTransport>();
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    auto program = Compile(R"NC(
        import system;
        import coroutine;
        int calls = 0;
        void Worker() {
            AsyncRequest r = system.async_create();
            r.get(-1, "global", fn(bool ok, string text)->void { if (ok) calls++; });
            if (r.wait()) calls += 10;
        }
        coroutine<fn()->void> task = coroutine.create(Worker);
        coroutine.resume(task);
        export int Verify(int n) { return calls + n; }
    )NC", debug, options);
    Suspended(program->Call("Verify", {NeoCore::Scalar::Int(31)}), "top-level coroutine waits for HTTP");
    transport->WaitForStart(1);
    Suspended(program->Resume(0, 1), "pending HTTP under a single instruction budget");
    transport->Open();
    CompleteInt(FinishHttp(*program, program->Resume(0, 1)), 42, "resume top-level coroutine and deferred call");
}

// 코드가 없는 전송 실패도 poll로 받고, 콜백이 새로 만든 완료 건은 다음 묶음에서만 처리한다.
void CheckHttpPoll(bool debug)
{
    auto transport = std::make_shared<GatedTransport>();
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    auto program = Compile(R"NC(
        import system;
        AsyncRequest r = system.async_create();
        int trace = 0;
        void Later(bool ok, string text) { if (!ok) trace = trace * 10 + 3; }
        void Done(bool ok, string text) {
            if (!ok && text == "offline" && r.status_code() == 0) trace = 1;
            AsyncRequest later = system.async_create();
            later.get(0, "never", Later);
            sleep(0);
            trace = trace * 10 + 2;
        }
        export void Start() { r.get(-1, "offline", Done); }
        export void Barrier() { r.get(-1, "barrier", Later); }
        export int Tick() { system.async_poll(); return trace; }
        export int Again() { if (!r.wait()) return -1; return trace; }
        export int Nested() {
            AsyncRequest inner = system.async_create();
            inner.get(0, "never", fn(bool ok, string text)->void {
                AsyncRequest next = system.async_create();
                next.get(0, "never", Later);
                system.async_poll();
                trace = trace * 10 + 4;
            });
            return Tick();
        }
    )NC", debug, options);
    NeoCore::Error error;
    auto peer = program->CreateInstance(error);
    Require(peer && error.ok(), error.message);
    CompleteInt(program->Call("Tick"), 0, "poll without a queue");
    Require(program->Call("Start").ok(), "submit failing request");
    transport->WaitForStart(1);
    CompleteInt(program->Call("Tick"), 0, "an unfinished transfer never suspends poll");
    Require(peer->Call("Barrier").ok(), "submit on a different instance");
    transport->Open();
    transport->WaitForStart(2);
    CompleteInt(peer->Call("Tick"), 0, "another instance cannot steal completions");
    Suspended(program->Call("Tick"), "a dispatched callback can sleep");
    CompleteInt(program->Resume(), 12, "poll keeps its original boundary over suspension");
    CompleteInt(program->Call("Tick"), 123, "poll dispatches a queued timeout once");
    CompleteInt(program->Call("Again"), 123, "failed transfer completed without an HTTP status");
    CompleteInt(program->Call("Nested"), 12334, "nested poll returns to its caller");
    CompleteInt(program->Call("Tick"), 12334, "poll never replays consumed callbacks");
    Require(transport->Sends().size() == 2, "poll sends no extra requests");
}

// 완료된 요청의 콜백에서 양보한 코루틴은 생성한 워커의 완료 큐에서만 이어갈 수 있다.
void CheckInstanceHandles(bool debug)
{
    auto program = Compile(R"NC(
        import system;
        import coroutine;
        export list<coroutine<fn()->void>> tasks = [];
        export list<AsyncRequest> requests = [];
        export list<list<coroutine<fn()->void>>> groups = [];
        export map<string,list<AsyncRequest>> byName = {};
        int steps = 0;
        int hits = 0;
        void Pause(bool ok, string text) { steps++; yield; steps++; }
        void Count(bool ok, string text) { hits++; }
        void Load() {
            AsyncRequest r = system.async_create();
            r.get(0, "never", Pause);
            r.wait();
        }
        export int Start() {
            tasks.append(coroutine.create(Load));
            requests.append(system.async_create());
            byName["pending"] = requests;
            coroutine.resume(tasks[0]);
            return steps;
        }
        export int Accept(list<coroutine<fn()->void>> values) { return values.len(); }
        export int AcceptMap(map<string,list<AsyncRequest>> values) { return values.len(); }
        export int ContinueTask() { coroutine.resume(tasks[0]); return steps; }
        export void CloseTask() { coroutine.close(tasks[0]); }
        export string Status() { return coroutine.status(tasks[0]); }
        export void Send() { requests[0].get(0, "never", Count); }
        export void Post() { requests[0].post(0, "never", "", Count); }
        export void Header() { requests[0].add_header("X-Test", "one"); }
        export void Wait() { requests[0].wait(); }
        export int Code() { return requests[0].status_code(); }
        export void CloseRequest() { requests[0].close(); }
        export void Queue() {
            AsyncRequest r = system.async_create();
            r.get(0, "never", Count);
        }
        export int Hits() { return hits; }
        export int Poll() { system.async_poll(); return hits; }
    )NC", debug);
    NeoCore::Error error;
    auto owner = program->CreateInstance(error);
    auto peer = program->CreateInstance(error);
    Require(owner && peer && owner->Run().ok() && peer->Run().ok(), "create handle owners");
    const auto tasks = owner->ReadGlobal("tasks");
    const auto requests = owner->ReadGlobal("requests");
    Require(tasks.ok() && requests.ok(), "read empty lists");

    // 먼저 공유한 빈 목록에 나중에 추가한 값은 전달 시점 검사만으로는 잡을 수 없다.
    Require(peer->WriteGlobal("tasks", tasks.value).ok() && peer->WriteGlobal("requests", requests.value).ok(),
        "empty lists can be shared");
    CompleteInt(owner->Call("Start"), 1, "callback yielded");
    const auto byName = owner->ReadGlobal("byName");
    Require(byName.ok(), "read map of request lists");
    CompleteInt(owner->Call("Accept", {tasks.value}), 1, "owner accepts tasks");
    CompleteInt(owner->Call("AcceptMap", {byName.value}), 1, "owner accepts nested requests");
    const auto rejectTransfer = [&](NeoCore::Instance& target) {
        Require(!target.WriteGlobal("tasks", tasks.value).ok() && !target.Call("Accept", {tasks.value}).ok(),
            "foreign task list must be refused");
        Require(!target.WriteGlobal("requests", requests.value).ok() && !target.Call("AcceptMap", {byName.value}).ok(),
            "foreign requests must be refused even in a map");
        const auto groups = target.ReadGlobal("groups");
        Require(groups.ok(), "read target groups");
        bool refused = false;
        try { groups.value.Append(tasks.value); }
        catch (const std::runtime_error&) { refused = true; }
        Require(refused && groups.value.Count() == 0, "append must leave the target unchanged");
    };
    rejectTransfer(*peer);
    Require(peer->Call("Queue").ok(), "queue a separate callback");
    for (const char* name : {"ContinueTask", "Status", "CloseTask", "Send", "Post", "Header", "Wait", "Code", "CloseRequest"})
    {
        const auto refused = peer->Call(name);
        Require(!refused.ok() && refused.error.message.find("instance") != std::string::npos,
            std::string("foreign handle through shared list: ") + name + " " + refused.error.message);
    }
    CompleteInt(peer->Call("Hits"), 0, "foreign task cannot run the peer callback");
    CompleteInt(peer->Call("Poll"), 1, "peer callback is still queued");
    CompleteInt(owner->Call("ContinueTask"), 2, "owner still resumes the callback");
    Require(owner->Call("Send").ok() && owner->Call("Wait").ok(), "owner can still send and wait");
    CompleteInt(owner->Call("Hits"), 1, "owner received its own callback");

    Require(owner->Reset(error) && owner->Run().ok(), "reset handle owner");
    rejectTransfer(*owner);
    Require(owner->ReadGlobal("tasks").value.Count() == 0, "rejected write preserves the new list");
    CompleteInt(owner->Call("Start"), 1, "new handles after reset");
    const auto paused = owner->ReadGlobal("tasks");
    Require(paused.ok() && owner->Reset(error) && owner->Run().ok(), "reset during a yielded HTTP callback");
    Require(!owner->WriteGlobal("tasks", paused.value).ok() && !owner->Call("Accept", {paused.value}).ok(),
        "reset must invalidate even a suspended callback");
    CompleteInt(owner->Call("Start"), 1, "start after discarding the suspended callback");
    CompleteInt(owner->Call("ContinueTask"), 2, "resume after reset");
}

// 취소 후 같은 인스턴스를 다시 실행해도 이전 대기 위치로 돌아가지 않는다.
void CheckCancelHttpWait(bool debug)
{
    auto transport = std::make_shared<GatedTransport>();
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    auto program = Compile(R"NC(
        import system;
        AsyncRequest request = system.async_create();
        int count = 0;
        export void Start() {
            request.get(-1, "slow", fn(bool ok,string body)->void { count++; });
            request.wait();
            count = -1;
        }
        export int Check() { system.async_poll(); return count; }
        export int Finish() { if (!request.wait()) return -2; return count; }
    )NC", debug, options);
    NeoCore::Error error;
    Suspended(program->Call("Start"), "wait before cancellation");
    transport->WaitForStart(1);
    Require(program->Cancel(error) && !program->IsSuspended(), "cancel the suspended script");
    CompleteInt(program->Call("Check"), 0, "the new invocation runs while transport is pending");
    transport->Open();
    CompleteInt(FinishHttp(*program, program->Call("Finish")), 1, "cancel leaves the transport on its original owner");
}

// 첫 인스턴스가 전송 스레드를 붙들고 있는 동안 다른 인스턴스의 짧은 기한부터 만료된다.
void CheckHttpQueueDeadlines(bool debug)
{
    const auto base = NeoCore::GetAllocationStats();
    auto transport = std::make_shared<GatedTransport>();
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    auto program = Compile(R"NC(
        import system;
        AsyncRequest slow = null;
        AsyncRequest live = null;
        AsyncRequest expired = null;
        AsyncRequest last = null;
        int trace = 0;
        void Record(bool ok, string text) {
            if (ok && text == "done") trace = trace * 10 + 1;
            else if (!ok && text == "HTTP request timed out in queue") trace = trace * 10 + 2;
            else trace = -10000;
        }
        export void Block() {
            slow = system.async_create();
            slow.get(-1, "slow", Record);
        }
        export void Abandon() {
            AsyncRequest r = system.async_create();
            r.post(5, "orphan", "save", fn(bool ok,string text)->void { r.close(); });
        }
        export int Queue() {
            live = system.async_create();
            live.get(5000, "live", Record);
            expired = system.async_create();
            expired.post(25, "never-post", "save", Record);
            last = system.async_create();
            last.get(-1, "last", Record);
            if (expired.wait() || expired.wait() || expired.status_code() != 0 || live.status_code() != 0) return -1;
            return trace;
        }
        export int Zero() {
            AsyncRequest r = system.async_create();
            r.get(0, "never-get", Record);
            if (r.wait() || r.wait() || r.status_code() != 0) return -1;
            return trace;
        }
        export void NoWait() {
            AsyncRequest r = system.async_create();
            r.get(5, "unobserved", fn(bool ok,string text)->void {
                Record(ok, text);
                r.close();
            });
            last = system.async_create();
            last.get(-1, "fence", Record);
        }
        export int Drain() {
            if (!last.wait() || !live.wait() || expired.wait()) return -1;
            return trace;
        }
        export int Finish() {
            if (!slow.wait()) return -1;
            return trace;
        }
    )NC", debug, options);
    NeoCore::Error error;
    auto peer = program->CreateInstance(error);
    Require(peer && error.ok(), error.message);
    Require(program->Call("Block").ok(), "submit unlimited request");
    transport->WaitForStart(1);
    // 기한이 지난 요청의 소유자가 사라져도 먼저 전송 중인 요청을 기다리지 않고 회수한다.
    auto dropped = program->CreateInstance(error);
    Require(dropped && dropped->Call("Abandon").ok(), "submit request before dropping its owner");
    dropped.reset();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    program->CollectGarbage(true);
    const auto retained = NeoCore::GetAllocationStats();
    Require(retained.asyncs == base.asyncs + 1 && retained.closures == base.closures,
        "collect the expired orphan while a different instance is sending");
    CompleteInt(FinishHttp(*peer, peer->Call("Queue")), 2, "expire queued POST once before the first transfer ends");
    CompleteInt(peer->Call("Zero"), 22, "zero budget expires without a send or a repeated callback");
    Require(peer->Call("NoWait").ok(), "submit unobserved request and fence");
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    Require(transport->Sends().size() == 1, "only one transport operation can run at once");
    transport->Open();
    CompleteInt(FinishHttp(*peer, peer->Call("Drain")), 222111, "dispatch expirations and live completions once");
    CompleteInt(FinishHttp(*program, program->Call("Finish")), 1, "callbacks stay on their owning instance");
    const auto sends = transport->Sends();
    Require(sends.size() == 4 && sends[0].first == "slow" && sends[0].second == -1 &&
        sends[1].first == "live" && sends[1].second > 0 && sends[1].second < 5000 &&
        sends[2].first == "last" && sends[2].second == -1 && sends[3].first == "fence",
        "skip expired sends and pass only the remaining timeout in FIFO order");
    peer.reset();
    program.reset();
    const auto after = NeoCore::GetAllocationStats();
    Require(after.asyncs == base.asyncs && after.closures == base.closures,
        "expired requests release self-capturing callbacks");
}

// 호스트가 기한 뒤에 응답해도 이미 시작한 전송의 결과는 한 번만 전달한다.
void CheckActiveHttpDeadline(bool debug)
{
    auto transport = std::make_shared<GatedTransport>();
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    auto program = Compile(R"NC(
        import system;
        AsyncRequest active = null;
        int calls = 0;
        void Done(bool ok, string text) { if (ok && text == "done" && active.status_code() == 202) calls++; else calls = -100; }
        export void Start() {
            active = system.async_create();
            active.post(250, "sending", "save", Done);
        }
        export int Pending() {
            if (active.status_code() != 0 || active.wait() || active.wait() || active.status_code() != 0) return -1;
            active.close();
            return calls;
        }
        export int Finish() {
            AsyncRequest fence = system.async_create();
            fence.get(-1, "fence", fn(bool ok,string text)->void {});
            if (!fence.wait() || !active.wait() || !active.wait() || active.status_code() != 202) return -1;
            return calls;
        }
    )NC", debug, options);
    Require(program->Call("Start").ok(), "start finite transfer");
    transport->WaitForStart(1);
    CompleteInt(FinishHttp(*program, program->Call("Pending")), 0, "a wait timeout cannot complete an active transfer");
    transport->Open();
    CompleteInt(FinishHttp(*program, program->Call("Finish")), 1, "deliver a late transport result exactly once");
    Require(transport->Sends().size() == 2, "a repeated wait never resubmits an active POST");
}

void CheckOrphanedHttp(bool debug, bool captureRequest, bool late)
{
    auto transport = std::make_shared<GatedTransport>();
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error, options);
    Require(runtime && error.ok(), error.message);
    auto program = runtime->Compile(R"NC(
        import system;
        AsyncRequest barrier = null;
        int calls = 0;
        export void Start(bool capture) {
            AsyncRequest r = system.async_create();
            list<int> data = [42];
            if (capture)
                r.get(5000, "local", fn(bool ok, string text)->void { data[0] += 1; r.close(); });
            else
                r.get(5000, "local", fn(bool ok, string text)->void { data[0] += 1; });
        }
        export void Barrier() {
            barrier = system.async_create();
            barrier.post(5000, "last", "", fn(bool ok, string body)->void { if (ok) calls += 1; });
        }
        export int Count() { return calls; }
        export int Pump() { if (!barrier.wait()) return -1; return calls; }
    )NC", error, "orphan.nc", debug);
    Require(program && error.ok(), error.message);
    auto instance = program->CreateInstance(error);
    Require(instance && error.ok(), error.message);
    const auto base = NeoCore::GetAllocationStats();
    // 첫 자동 수집의 처리량을 넘겨 완료 큐를 나누어 처리하는지 확인한다.
    const int requests = late ? 1025 : 5;
    for (int i = 0; i < requests; ++i)
        Require(instance->Call("Start", {NeoCore::Scalar::Bool(captureRequest)}).ok(), "submit local request");
    transport->WaitForStart(1);
    Require(program->Call("Barrier").ok(), "submit live request");
    if (late) {
        instance.reset();
        runtime->CollectGarbage(true);
        Require(NeoCore::GetAllocationStats().asyncs == base.asyncs + requests + 1, "keep unfinished requests");
    }
    transport->Open();
    // 단일 전송 스레드가 마지막 요청에 진입하면 앞선 요청은 모두 완료 큐에 있다.
    transport->WaitForStart(requests + 1);
    if (late) {
        Require(runtime->GetCollectionStats().HasPendingWork(), "report ready orphan work");
        runtime->CollectGarbage();
        Require(NeoCore::GetAllocationStats().asyncs == base.asyncs + 2, "one orphan and the live request remain");
    } else instance.reset();
    runtime->CollectGarbage(true);
    auto after = NeoCore::GetAllocationStats();
    Require(after.asyncs == base.asyncs + 1 && after.lists == base.lists &&
        !runtime->GetCollectionStats().HasPendingWork(), "collect orphans without another wait");
    CompleteInt(program->Call("Count"), 0, "GC does not dispatch live callbacks");
    CompleteInt(FinishHttp(*program, program->Call("Pump")), 1, "owner retains its completion");
    program.reset();
    runtime->CollectGarbage(true);
    after = NeoCore::GetAllocationStats();
    Require(after.asyncs == base.asyncs && after.closures == base.closures, "release mock HTTP state");
}

void CheckHttpShutdown(bool debug)
{
    // 다른 런타임의 살아 있는 요청까지 전역 집계에서 지우지 않는지 확인한다.
    const auto before = NeoCore::GetAllocationStats();
    auto peer = Compile("import system; AsyncRequest keep = system.async_create();", debug);
    Require(peer->Run().ok(), "retain a request in another runtime");
    const auto base = NeoCore::GetAllocationStats();
    Require(base.asyncs == before.asyncs + 1, "count the other runtime's request");

    for (int count : {1, 3, 33})
    {
        auto transport = std::make_shared<GatedTransport>();
        NeoCore::CompileOptions options;
        options.httpTransport = transport;
        auto program = Compile(R"NC(
            import system;
            export void Start(int n) {
                for (int i in 0, n) {
                    AsyncRequest r = system.async_create();
                    list<int> data = [i];
                    r.get(5000, "local", fn(bool ok, string text)->void { data[0] += 1; r.close(); });
                }
            }
        )NC", debug, options);
        program->SetDeferredDestruction(count == 33);
        Require(program->Call("Start", {NeoCore::Scalar::Int(count)}).ok(), "submit requests before teardown");
        transport->WaitForStart(1);
        Require(NeoCore::GetAllocationStats().asyncs == base.asyncs + count, "count active and queued requests");
        program.reset();
        Require(transport->CancelledOnlyFirst(), "cancel the active request without sending the rest");
        const auto after = NeoCore::GetAllocationStats();
        Require(after.asyncs == base.asyncs, "runtime shutdown releases active and queued requests");
        Require(after.closures == base.closures && after.lists == base.lists && after.bufferBytes == base.bufferBytes,
            "runtime shutdown releases request callbacks and captures");
    }
}

void CheckHttpDispatch(bool debug)
{
    NeoCore::CompileOptions options;
    options.httpTransport = std::make_shared<RecordingTransport>();
    // 첫 콜백에 초기 128슬롯보다 많은 지역값을 배치한다. wait의 반환 위치와
    // 콜백 인자를 쓸 창이 이동해도 일치하고, 다음 콜백은 같은 깊이에서 실행돼야 한다.
    std::string locals, sum;
    for (int i = 0; i < 192; ++i) {
        const std::string name = "item" + std::to_string(i);
        locals += "int " + name + " = count;\n";
        sum += "total += " + name + ";\n";
    }
    auto program = Compile(R"NC(
        import system;
        int count = 0;
        int total = 0;
        bool ordered = true;
        void Got(bool ok, string body) {
    )NC" + locals + sum + R"NC(
            if (!ok || int(body) != count) ordered = false;
            count += 1;
            if (count == 600) sleep(0);
        }
        export int Batch() {
            AsyncRequest last = null;
            for (int i in 0,1200) {
                last = system.async_create();
                last.post(5000, "local", string(i), Got);
            }
            if (!last.wait() || !last.wait() || !ordered || total != 138124800) return -1;
            return count;
        }
        int trace = 0;
        void Outer(bool ok, string body) {
            trace = 1;
            AsyncRequest inner = system.async_create();
            inner.post(5000, "local", "2", fn(bool success, string text)->void {
                if (success) trace = trace * 10 + int(text);
                sleep(0);
            });
            if (inner.wait()) trace = trace * 10 + 3;
        }
        AsyncRequest later = null;
        void First(bool ok, string body) {
            trace = 4;
            later = system.async_create();
            later.get(5000, "later", fn(bool success, string text)->void { trace = 5; });
            sleep(0);
        }
        export int NextBatch() {
            AsyncRequest first = system.async_create();
            first.get(0, "first", First);
            if (first.wait() || trace != 4 || !later.wait()) return -1;
            return trace;
        }
        export int Flush() {
            AsyncRequest fence = system.async_create();
            fence.get(5000, "fence", fn(bool success, string text)->void {});
            if (fence.wait()) return 1;
            return 0;
        }
        export int ClosureWait() {
            int base = 35;
            fn()->int run = fn()->int {
                AsyncRequest request = system.async_create();
                request.post(5000, "local", "7", fn(bool ok, string text)->void {
                    if (ok) trace = int(text);
                    sleep(0);
                });
                if (!request.wait()) return -1;
                return base + trace;
            };
            return run();
        }
        export int Nested() {
            AsyncRequest outer = system.async_create();
            outer.get(5000, "local", Outer);
            if (!outer.wait()) return -1;
            return trace;
        }
    )NC", debug, options);
    Suspended(program->Call("Batch"), "pause within callback batch");
    program->CollectGarbage(true);
    CompleteInt(FinishHttp(*program, program->Resume()), 1200, "FIFO dispatch with bounded stack and repeated wait");
    Suspended(program->Call("Nested"), "pause during nested wait");
    CompleteInt(FinishHttp(*program, program->Resume()), 123, "restore nested callback and wait result");
    Suspended(program->Call("ClosureWait"), "pause in callback dispatched by a closure");
    CompleteInt(FinishHttp(*program, program->Resume()), 42, "restore both a waiting closure and its async continuation");
    NeoCore::Error error;
    auto peer = program->CreateInstance(error);
    Require(peer && error.ok(), error.message);
    Suspended(program->Call("NextBatch"), "submit from a callback");
    CompleteInt(FinishHttp(*peer, peer->Call("Flush")), 1, "later request is ready while outer wait is paused");
    CompleteInt(program->Resume(), 5, "a later arrival belongs to the next wait");
}

// 오류를 처리한 호스트가 같은 요청을 다시 쓰면 앞서 추가한 정상 헤더만 전송되어야 한다.
void CheckHttpHeaderRejection(bool debug)
{
    std::shared_ptr<RecordingTransport> transport(new RecordingTransport());
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    auto program = Compile(
        "import system; AsyncRequest r=system.async_create();\n"
        "void Done(bool ok,string text){}\n"
        "export void Send(){r.get(5000,\"https://fixture.invalid/headers\",Done); r.wait();}\n"
        "export void Prepare(){r.add_header(\"X-Keep\",\"ok\"); r.add_header(\"X-Test\",\"a\\nb\"); Send();}\n",
        debug, options);
    const auto failed = program->Call("Prepare");
    Require(!failed.ok() && failed.error.message.find("invalid HTTP header value") != std::string::npos &&
        transport->Requests().empty(), "invalid header must stop the script before dispatch");
    const auto sent = FinishHttp(*program, program->Call("Send"));
    const auto requests = transport->Requests();
    Require(sent.ok() && !sent.suspended() && requests.size() == 1 && requests[0].headers.size() == 1 &&
        requests[0].headers[0].first == "X-Keep" && requests[0].headers[0].second == "ok",
        "rejected header must leave the pending request unchanged: " + sent.error.message);
}

void CheckHttp(bool debug)
{
    std::shared_ptr<RecordingTransport> transport(new RecordingTransport());
    NeoCore::CompileOptions options;
    options.httpTransport = transport;
    std::unique_ptr<NeoCore::Program> program = Compile(
        "import system;\n"
        "int completed = 0; bool correct = true;\n"
        "void Got(bool ok, string text) { correct = correct && ok && text == \"mock reply\"; completed += 1; }\n"
        "fn(bool,string)->void Captured(string expected) {\n"
        "    return fn(bool ok,string text)->void { correct = correct && ok && text == expected; completed += 1; };\n"
        "}\n"
        "AsyncRequest request = system.async_create();\n"
        "request.get(1234, \"https://fixture.invalid/get\", Got);\n"
        "if (!request.wait()) correct = false;\n"
        "request.close();\n"
        "request = system.async_create();\n"
        "request.add_header(\"Content-Type\", \"text/plain\");\n"
        "request.post(2345, \"https://fixture.invalid/post\", \"mock reply\", Captured(\"mock reply\"));\n"
        "if (!request.wait()) correct = false;\n"
        "request.close();\n"
        "export bool Verify() { return correct && completed == 2; }\n", debug, options);
    const auto result = FinishHttp(*program, program->Call("Verify"));
    Require(result.ok() && !result.suspended() && result.value.kind() == NeoCore::Scalar::Kind::Bool && result.value.asBool(),
        "injected transport and typed callback complete: " + result.error.message);
    const std::vector<NeoCore::HttpRequest> requests = transport->Requests();
    Require(requests.size() == 2, "one transport operation per script request");
    Require(requests[0].method == "GET" && requests[0].url == "https://fixture.invalid/get" &&
        requests[0].timeoutMs > 0 && requests[0].timeoutMs <= 1234 && requests[0].body.empty(), "GET request preserves typed arguments");
    Require(requests[1].method == "POST" && requests[1].url == "https://fixture.invalid/post" &&
        requests[1].timeoutMs > 0 && requests[1].timeoutMs <= 2345 && requests[1].body == "mock reply", "POST request preserves typed arguments");
    bool contentType = false;
    for (const auto& header : requests[1].headers)
        if (header.first == "Content-Type" && header.second == "text/plain") contentType = true;
    Require(contentType, "typed async header reaches injected transport");
}
}

int main()
{
    try
    {
        for (bool debug : {false, true})
        {
            CheckBudgets(debug);
            CheckTopLevelLimits(debug, false);
            CheckTopLevelLimits(debug, true);
            CheckDeferredLimits(debug);
            CheckTimeouts(debug);
            CheckCooperativeHttp(debug, false);
            CheckCooperativeHttp(debug, true);
            CheckTopLevelHttp(debug);
            CheckHttpPoll(debug);
            CheckInstanceHandles(debug);
            CheckCancelHttpWait(debug);
            CheckHttp(debug);
            CheckHttpHeaderRejection(debug);
            CheckHttpStatus(debug);
            CheckHttpDispatch(debug);
            CheckHttpQueueDeadlines(debug);
            CheckActiveHttpDeadline(debug);
            CheckHttpShutdown(debug);
            CheckOrphanedHttp(debug, false, true);
            CheckOrphanedHttp(debug, true, true);
            CheckOrphanedHttp(debug, true, false);
            CheckIndirectHostEffects(debug);
        }
        CheckModuleDiagnostics();
        std::puts("NeoCore runtime options passed: budgets, deferred limits, timeouts, module diagnostics, mock HTTP");
        return 0;
    }
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
