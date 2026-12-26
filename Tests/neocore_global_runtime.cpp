#include "NeoCore.h"

#include <cstdio>
#include <cstdlib>
#include <memory>

namespace
{
void Require(bool ok, const char* stage, const std::string& message)
{
    if (ok) return;
    std::fprintf(stderr, "Global runtime (%s): %s\n", stage, message.c_str());
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}

// 생성자에서 처음 사용한 파서 표가 main 진입 뒤에 덮어써지거나
// 호스트 소멸자보다 먼저 파괴되면 같은 소스를 다시 컴파일할 수 없다.
struct GlobalHost
{
    std::unique_ptr<NeoCore::Runtime> runtime;

    GlobalHost()
    {
        NeoCore::Error error;
        runtime = NeoCore::Runtime::Create(error);
        Require(bool(runtime), "create", error.message);
        Check("constructor");
    }

    void Check(const char* stage)
    {
        NeoCore::Error error;
        auto program = runtime->Compile(
            "import system;\n"
            "export int Compute(int x) {\n"
            "  set<int> values = set<int>(); values.add(x);\n"
            "  if (x >= 1 && values.contains(x)) return 2 + x * 4;\n"
            "  return -1;\n"
            "}\n", error, "global-host.nc");
        Require(bool(program), stage, error.message);
        const auto result = program->Call("Compute", {NeoCore::Scalar::Int(10)});
        Require(result.ok() && !result.suspended() && result.value.kind() == NeoCore::Scalar::Kind::Int &&
            result.value.asInt() == 42, stage, result.ok() ? "expected 42" : result.error.message);
    }

    ~GlobalHost() { Check("destructor"); }
};

GlobalHost host;
}

int main()
{
    host.Check("main");
    return 0;
}
