#include "NeoCore.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

namespace
{
void Require(bool ok, const char* stage, const std::string& message)
{
    if (ok) return;
    std::fprintf(stderr, "Global runtime (%s): %s\n", stage, message.c_str());
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}

std::atomic<bool> started{false};
std::atomic<bool> delayCallback{false};
void WorkerStarted(const char*)
{
    started.store(true);
    if (delayCallback.load())
    {
        // 생존 확인 간격이 지나도 콜백을 실행 중인 워커를 기다려야 한다.
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        delayCallback.store(false);
    }
}

// 생성자에서 컴파일까지 마치면 표가 호스트보다 오래 살아서 늦게 초기화되는 경우를 놓친다.
// 실행기 역시 풀을 어디에서 여느냐에 따라 전역 객체와의 소멸 순서가 달라진다.
struct GlobalHost
{
    std::unique_ptr<NeoCore::Runtime> runtime;
    std::unique_ptr<NeoCore::Program> jobs;
    std::unique_ptr<NeoCore::Instance> instance;
#ifdef NEOCORE_TEST_HOST_DLL
    // DLL 로드 중에는 스레드를 만들지 않는다. main에서 진입한 뒤 풀을 연다.
    GlobalHost() = default;
#else
    const std::string mode;

    GlobalHost() : mode(std::getenv("NEOCORE_GLOBAL_TEST") ? std::getenv("NEOCORE_GLOBAL_TEST") : "")
    {
        if (mode == "runtime_main" || mode == "pool_main") return;
        if (mode == "pool_ctor") OpenPool();
        else
        {
            Create();
            if (mode.empty()) Check("constructor");
        }
    }
#endif

    void Create()
    {
        NeoCore::Error error;
        runtime = NeoCore::Runtime::Create(error);
        Require(bool(runtime), "create", error.message);
    }

    void OpenPool()
    {
        NeoCore::CompileOptions options;
        options.moduleLoader = [](const std::string&, const std::string&, NeoCore::ModuleSource& out, NeoCore::Error&) {
            out.sourceName = "worker.nc";
            out.source = R"(
                export void Spin(array<float> input, array<float> f, array<int> i) {
                    print("worker-started");
                    int n = 0;
                    while (true) n += 1;
                }
            )";
            return true;
        };
        NeoCore::Error error;
        runtime = NeoCore::Runtime::Create(error, options);
        Require(bool(runtime), "job runtime", error.message);
        jobs = runtime->Compile(R"(
            import jobs;
            JobPool pool = jobs.open("worker", 1);
            export void Start() { pool.post("Spin", array<float>(1)); }
            export void Close() { pool.close(); }
        )", error, "pool.nc", false, options);
        Require(bool(jobs), "job program", error.message);
        instance = jobs->CreateInstance(error);
        Require(bool(instance), "job instance", error.message);
        const auto result = instance->Run();
        Require(result.ok() && !result.suspended(), "open", result.error.message);
    }

    void Start()
    {
        NeoCore::SetLogHandler(WorkerStarted, nullptr);
        const auto result = instance->Call("Start");
        Require(result.ok() && !result.suspended(), "post", result.error.message);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!started.load() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Require(started.load(), "post", "worker did not start");
        // 이전 오류나 명시적 close 없이 main을 끝내야 종료 중 첫 오류 처리를 검증할 수 있다.
    }

    void Check(const char* stage)
    {
        NeoCore::Error error;
        auto program = runtime->Compile(
            "import system;\n"
            "export int Compute(int x) {\n"
            "  list<list<int>> rows = [[x]]; int n = 0; n++;\n"
            "  set<int> values = set<int>(); values.add(rows[0][0]);\n"
            "  if (x >= 1 && values.contains(x)) return n + 1 + x * 4;\n"
            "  return -1;\n"
            "}\n", error, "global-host.nc");
        Require(bool(program), stage, error.message);
        const auto result = program->Call("Compute", {NeoCore::Scalar::Int(10)});
        Require(result.ok() && !result.suspended() && result.value.kind() == NeoCore::Scalar::Kind::Int &&
            result.value.asInt() == 42, stage, result.ok() ? "expected 42" : result.error.message);
    }

    ~GlobalHost() { if (runtime && !instance) Check("destructor"); }
};

GlobalHost host;
}

#ifdef NEOCORE_TEST_HOST_DLL
extern "C" __declspec(dllexport) void RunDllPool(bool start, bool release)
{
    host.OpenPool();
    delayCallback.store(release);
    if (start) host.Start();
    if (release)
    {
        const auto result = host.instance->Call("Close");
        Require(result.ok() && !delayCallback.load(), "close", "pool did not wait for the live callback");
        host.instance.reset();
        host.jobs.reset();
        host.runtime.reset();
    }
}
#else
int main()
{
    if (host.mode == "pool_main") host.OpenPool();
    if (host.instance) host.Start();
    else
    {
        if (!host.runtime) host.Create();
        host.Check("main");
    }
    return 0;
}
#endif
