#include "../Samples/neocore/ConsoleExecution.h"
#include <cstdio>
#include <string>

namespace
{
// 실제 VM에서 sleep(0)을 실행하고 호스트의 대기만 생략해 타이머 해상도에 의존하지 않는다.
bool Check(bool sample, int sleeps, bool fail, int resumes, NeoCore::ExecutionStatus expected)
{
    NeoCore::Error error;
    const std::string source = "for (int i in 0," + std::to_string(sleeps) + ") sleep(0);"
        + (fail ? "int zero=0;print(1/zero);" : "");
    auto program = NeoCore::Program::Compile(source, error, "resume.nc");
    if (!program) { std::fprintf(stderr, "%s\n", error.message.c_str()); return false; }
    int waits = 0;
    const auto result = RunConsoleProgram(*program, sample, [&] { ++waits; });
    if (waits == resumes && result.status == expected &&
        (!fail || result.error.message.find("division by zero") != std::string::npos)) return true;
    std::fprintf(stderr, "%s: %d sleeps, %d resumes, status %d, %s\n", sample ? "--run" : "--file",
        sleeps, waits, static_cast<int>(result.status), result.error.message.c_str());
    return false;
}
}

int main()
{
    using NeoCore::ExecutionStatus;
    return Check(false, 30001, false, 30001, ExecutionStatus::Completed) &&
           Check(false, 30001, true, 30001, ExecutionStatus::Failed) &&
           Check(true, 30000, false, 30000, ExecutionStatus::Completed) &&
           Check(true, 30001, false, 30000, ExecutionStatus::Suspended) ? 0 : 1;
}
