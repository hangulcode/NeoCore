#include "../Samples/neocore/ConsoleExecution.h"
#include "NeoCoreConsoleAccess.h"
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
std::vector<std::string> messages;
void CapturePrint(const char* text) { messages.emplace_back(text); }

bool CheckPrint()
{
    using namespace NeoCore;
    Error error;
    auto program = Program::Compile(R"nc(
        export int Show(string value) {
            for (int i in 0, 3) print(i, " ");
            print("end");
            print("HTTP status", 200);
            print(true, "");
            print("!");
            print("HTTP status " .. 200);
            print("text " .. value .. "|after");
            print(value, value);
            return value.len();
        }
    )nc", error, "print.nc");
    if (!program) { std::fprintf(stderr, "%s\n", error.message.c_str()); return false; }

    // 원문은 호스트에서 넣는다. 앞뒤와 연속된 NUL도 출력 뒤에 그대로 남아야 한다.
    const std::string raw("\0a\0\0b\0", 6);
    const std::vector<Scalar> args{Scalar::String(raw)};
    std::ostringstream output;
    std::streambuf* previous = std::cout.rdbuf(output.rdbuf());
    const Result console = program->Call("Show", args);
    std::cout.rdbuf(previous);
    std::string debugOutput;
    SetConsoleWriter([](void* context, const char* data, std::size_t length) {
        static_cast<std::string*>(context)->append(data, length);
    }, &debugOutput);
    const Result debug = program->Call("Show", args);
    SetConsoleWriter(nullptr, nullptr);
    messages.clear();
    SetLogHandler(CapturePrint, nullptr);
    const Result host = program->Call("Show", args);
    SetLogHandler(nullptr, nullptr);

    const std::string expected = "0 1 2 end\nHTTP status200true!\nHTTP status 200\ntext " + raw + "|after\n" + raw + raw;
    const std::string replacement = "\xEF\xBF\xBD";
    const std::string visible = replacement + "a" + replacement + replacement + "b" + replacement;
    const std::vector<std::string> logs{"0 ", "1 ", "2 ", "end", "HTTP status200", "true", "!",
        "HTTP status 200", "text " + visible + "|after", visible + visible};
    const bool consoleOK = console.ok() && console.value.asInt() == 6 && output.str() == expected;
    const bool debugOK = debug.ok() && debugOutput == expected;
    const bool hostOK = host.ok() && host.value.asInt() == 6 && messages == logs;
    if (!consoleOK) std::fprintf(stderr, "print: console bytes or line endings differ\n");
    if (!hostOK) std::fprintf(stderr, "print: log contents or callback boundaries differ\n");
    if (!debugOK) std::fprintf(stderr, "print: debugger bytes or line endings differ\n");
    return consoleOK && debugOK && hostOK;
}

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
    return CheckPrint() &&
           Check(false, 30001, false, 30001, ExecutionStatus::Completed) &&
           Check(false, 30001, true, 30001, ExecutionStatus::Failed) &&
           Check(true, 30000, false, 30000, ExecutionStatus::Completed) &&
           Check(true, 30001, false, 30000, ExecutionStatus::Suspended) ? 0 : 1;
}
