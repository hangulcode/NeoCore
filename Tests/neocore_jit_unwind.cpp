#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "NeoCore.h"
#include "NeoCoreHost.h"
#include <cstdio>
#include <cstring>

namespace
{
using namespace NeoCore;

constexpr DWORD ProbeException = 0xe0420123;
unsigned expectedFrames = 0;
bool walked = false;

// 처리기 실행과 별개로 실제 호스트 스택의 모든 JIT 프레임을 확인한다.
bool CheckFrames()
{
    CONTEXT context = {};
    RtlCaptureContext(&context);
    unsigned found = 0;
    for (unsigned i = 0; i < 64 && context.Rip; ++i)
    {
        const DWORD64 pc = context.Rip;
        DWORD64 base = 0;
        const auto entry = RtlLookupFunctionEntry(pc, &base, nullptr);
        if (!entry) return false;
        MEMORY_BASIC_INFORMATION memory = {};
        if (!VirtualQuery(reinterpret_cast<void*>(pc), &memory, sizeof(memory))) return false;
        if (memory.Type == MEM_PRIVATE)
        {
            if (pc < base + entry->BeginAddress || pc >= base + entry->EndAddress ||
                base != reinterpret_cast<DWORD64>(memory.AllocationBase)) return false;
            ++found;
        }
        else if (found) break;
        void* data = nullptr;
        DWORD64 frame = 0;
        KNONVOLATILE_CONTEXT_POINTERS saved = {};
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, pc, entry, &context, &data, &frame, &saved);
        // 최적화 코드가 실제로 XMM6을 저장하고 복원하는지도 검사한다.
        if (memory.Type == MEM_PRIVATE && expectedFrames == 1 && !saved.FloatingContext[6]) return false;
    }
    std::printf("JIT frames: %u/%u\n", found, expectedFrames);
    std::fflush(stdout);
    return found == expectedFrames;
}

void* Resolve(void* data, TypeId, ObjectHandle) { return data; }

bool Probe(HostCall&)
{
    walked = CheckFrames();
    RaiseException(ProbeException, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    return false;
}

// 각 검사는 별도 프로세스에서 실행한다. 예외를 일으킨 VM으로 복귀하지 않는다.
LONG WINAPI GlobalFilter(EXCEPTION_POINTERS* exception)
{
    if (exception->ExceptionRecord->ExceptionCode != ProbeException) return EXCEPTION_CONTINUE_SEARCH;
    ExitProcess(walked ? 0 : 11);
}

__declspec(noinline) int Invoke(Program* program)
{
    const auto result = program->Call("Run");
    std::fprintf(stderr, "Missing SEH exception: %s\n", result.error.message.c_str());
    return 12;
}

int InvokeWithHandler(Program* program)
{
    __try { return Invoke(program); }
    __except (GetExceptionCode() == ProbeException ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        ExitProcess(walked ? 0 : 13);
    }
}
}

int main(int argc, char** argv)
{
    if (argc != 3) return 1;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    const char* script;
    if (!std::strcmp(argv[1], "nested"))
    {
        expectedFrames = 3;
        script = "int Inner(){return Host.Probe();} int Middle(){return Inner();}"
            "export int Run(){return Middle();}";
    }
    else if (!std::strcmp(argv[1], "recursive"))
    {
        expectedFrames = 10;
        script = "int Recur(int n){if(n==0)return Host.Probe();return 1+Recur(n-1);}"
            "export int Run(){return Recur(8);}";
    }
    else if (!std::strcmp(argv[1], "optimized"))
    {
        expectedFrames = 1;
        script = "export int Run(){int x=Host.Probe();return (x*3+1)*x;}";
    }
    else return 2;

    HostSchema schema;
    const auto id = schema.AddObject("Tester");
    const auto method = schema.AddMethod(id, "Probe", schema.Types().Int(), {});
    if (!schema.AddGlobal("Host", id)) return 3;
    HostBindings host(schema, &Resolve, &schema);
    if (!host.Bind(method, &Probe) || !host.BindGlobal("Host", ObjectHandle(1))) return 4;
    Error error;
    CompileOptions options;
    options.enableJit = true;
    auto program = Program::Compile(script, host, error, "unwind.nc", false, options);
    if (!program) { std::fprintf(stderr, "%s\n", error.message.c_str()); return 5; }
    if (expectedFrames == 1 && program->GetJitStats().optimizedFunctions != 1) return 6;
    if (!std::strcmp(argv[2], "local")) return InvokeWithHandler(program.get());
    if (std::strcmp(argv[2], "global")) return 7;
    SetUnhandledExceptionFilter(&GlobalFilter);
    return Invoke(program.get());
}
