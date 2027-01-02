#include "NeoCore.h"
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
void Check(bool ok, const std::string& message)
{
    if (!ok) throw std::runtime_error(message);
}

// 외부 실행기를 지정하면 기본 스레드를 만들지 않고 풀을 열 수 있어야 한다.
class HostExecutor final : public NeoCore::IJobExecutor
{
public:
    unsigned Concurrency() const override { return 1; }
    void Post(std::function<void()>) override { throw std::runtime_error("unexpected job submission"); }
};

void Run(bool debug)
{
    using namespace NeoCore;
    const char* source = R"NC(import system;
import jobs;
AsyncRequest request;
int calls=0;
export string Date(){return system.date("한국 %Y-%m-%d %H:%M:%S %z",0);}
export int Open(){
    JobPool pool=jobs.open("worker",2);
    int count=pool.workers();
    pool.close();
    return count;
}
export void Create(){request=system.async_create();}
export void Get(int ms){
    request.get(ms,"url",fn(bool ok,string body)->void{calls+=(ms==0 && !ok ? 1 : 100);});
}
export void Post(int ms){
    request.post(ms,"url","body",fn(bool ok,string body)->void{calls+=(ms==0 && !ok ? 1 : 100);});
}
export int Finish(){
    if(request.wait())return -1;
    request.close();
    request=null;
    return calls;
}
)NC";
    int loads = 0;
    CompileOptions options;
    options.moduleLoader = [&](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        ++loads;
        out.sourceName = name + ".nc";
        out.source = "export int Value(){return 1;}";
        return true;
    };
    Error error;
    std::vector<std::uint8_t> image;
    const bool compiled = Program::CompileImage(source, image, error, "wasm.nc", debug, options);
    Check(compiled, "compile wasm fixture: " + error.message);
    for (bool reload : {false, true})
    {
        auto program = reload ? Program::LoadImage(image, error, options) :
            Program::Compile(source, error, "wasm.nc", debug, options);
        Check(program && program->Run().ok(), "initialize wasm fixture: " + error.message);
        const auto date = program->Call("Date");
        Check(date.ok() && date.value.asString() == "한국 1970-01-01 00:00:00 +0000", "local calendar under UTC");
#ifndef __EMSCRIPTEN_PTHREADS__
        const auto reject = [&](const Result& result, const char* reason, int line) {
            Check(!result.ok() && !result.suspended() && result.error.message.find(reason) == 0,
                std::string("expected ") + reason + ", got " + result.error.message);
            Check(!debug || (result.error.sourceName == "wasm.nc" && result.error.line == line),
                "error should point to the script call");
        };
        reject(program->Call("Open"), "jobs.open requires thread support", 7);
        Check(loads == 0, "reject the default executor before loading the worker");
        const auto before = program->GetObjectStats();
        int callbacks = 0;
        for (const char* method : {"Get", "Post"})
        {
            Check(program->Call("Create").ok(), "request creation needs no thread");
            const int line = method[0] == 'G' ? 14 : 17;
            reject(program->Call(method, {Scalar::Int(-2)}), "HTTP timeout must be -1 or nonnegative", line);
            for (int ms : {-1, 1000})
            {
                reject(program->Call(method, {Scalar::Int(ms)}), "AsyncRequest requires thread support", line);
                Check(program->GetObjectStats().closures.Outstanding() == before.closures.Outstanding(),
                    "rejected request retained its callback");
            }
            // 전송에 실패한 객체도 즉시 만료되는 요청에 그대로 쓸 수 있다.
            Check(program->Call(method, {Scalar::Int(0)}).ok(), "zero timeout remains available");
            const auto finished = program->Call("Finish");
            ++callbacks;
            Check(finished.ok() && finished.value.asInt() == callbacks, "only the expired request invokes a callback");
        }
        const auto after = program->GetObjectStats();
        Check(after.asyncs.Outstanding() == before.asyncs.Outstanding() &&
              after.closures.Outstanding() == before.closures.Outstanding(), "request or callback leaked");
#endif
    }
    options.jobExecutor = std::make_shared<HostExecutor>();
    auto custom = Program::LoadImage(image, error, options);
    Check(custom && custom->Run().ok(), "initialize host executor");
    const auto opened = custom->Call("Open");
    Check(opened.ok() && opened.value.asInt() == 1 && loads == 1, "custom job executor: " + opened.error.message);
}
}

int main()
{
    try
    {
        Run(false);
        Run(true);
        std::puts("WebAssembly runtime checks passed");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "WebAssembly regression: %s\n", error.what());
        return 1;
    }
}
