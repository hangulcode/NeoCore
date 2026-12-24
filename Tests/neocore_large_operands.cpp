#include "NeoCore.h"
#include "NeoCoreImage.h"
#include "NeoVMProgram.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
int failures = 0;

void Check(bool condition, const std::string& message)
{
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message.c_str()); }
}

// 첫 전역과 마지막 전역, 직접 참조 경계의 양쪽을 함께 읽고 쓴다.
void Distribution(int constants, int globals, bool debug)
{
    using namespace NeoCore;
    using namespace NeoScript;
    const std::string label = std::to_string(constants) + " constants, " + std::to_string(globals) + " globals";
    const int direct = (std::min)(globals, (std::max)(32767, 65535 - constants));
    const int pool = (std::min)(constants, (std::max)(32768, 65535 - globals));
    const auto global = [](int i) { return "g" + std::to_string(i); };
    std::string source;
    for (int i = 1; i <= globals; ++i)
    {
        if (i == globals) source += "export ";
        source += "int " + global(i) + ";\n";
    }
    source += "int Seven(){return 7;}\nexport int Probe(){string s=\"k0\";\n";
    // Seven의 7과 실패 경로의 0도 반환값 상수다.
    const int strings = constants - 2;
    for (int i = 1; i < strings; ++i) source += "s=\"k" + std::to_string(i) + "\";\n";
    source += "if(s!=\"k" + std::to_string(strings - 1) + "\")return 0;\n";
    source += "g1=Seven();" + global(direct) + "=11;";
    if (globals > direct) source += global(direct + 1) + "=Seven();";
    source += global(globals) + "=Seven();" + global(globals) + "+=g1;";
    source += "return g1+" + global(globals) + ";}";
    NeoCore::Error error;
    const auto run = [&](Program& program) {
        const auto result = program.Call("Probe");
        Check(result.ok() && result.value.asInt() == 21, label + " result " + result.error.message);
        auto instance = program.CreateInstance(error);
        Check(instance && instance->WriteGlobal(global(globals), Scalar::Int(123)).ok() &&
              instance->ReadGlobal(global(globals)).value.asInt() == 123, label + " host access " + error.message);
    };
    auto original = Program::Compile(source, error, "large.nc", debug);
    Check(bool(original), label + " compilation " + error.message);
    if (!original) return;
    run(*original);
    original.reset();
    std::vector<std::uint8_t> bytes;
    if (!Program::CompileImage(source, bytes, error, "large.nc", debug))
    { Check(false, label + " image " + error.message); return; }
    {
        Image::Data data;
        Image::BytecodeView view;
        if (!Image::Read(bytes, nullptr, data, error, &view) || view.size < sizeof(SNeoVMHeader))
        { Check(false, label + " read " + error.message); return; }
        SNeoVMHeader header;
        std::memcpy(&header, view.data, sizeof(header));
        Check(header._iStaticVarCount == constants && header._iGlobalVarCount == globals, label +
            " actual " + std::to_string(header._iStaticVarCount) + "/" + std::to_string(header._iGlobalVarCount));
        if (constants == 1000000)
            std::printf("image=%zu backend=%zu code=%d instructions=%d\n",
                bytes.size(), view.size, header._iCodeSize, header._iCodeSize / 8);
        static_assert(sizeof(SVMOperation) == 8, "instruction width");
        int loads = 0, stores = 0, wide = 0;
        for (int i = 0; i < header._iCodeSize; i += sizeof(SVMOperation))
        {
            SVMOperation op;
            std::memcpy(&op, view.data + sizeof(header) + i, sizeof(op));
            if (op.op == NOP_LOADK) { ++wide; Check(op.n23 >= pool && op.n23 < constants, label + " constant index"); }
            if (op.op == NOP_LOADG || op.op == NOP_STOREG)
            {
                if (op.op == NOP_LOADG) ++loads; else ++stores;
                Check(op.n23 < -direct - 1 && op.n23 >= -globals - 1, label + " global index");
            }
        }
        Check((loads > 0) == (direct < globals) && (stores > 0) == (direct < globals) &&
              (wide > 0) == (pool < constants), label + " extended access");
    }
    auto loaded = Program::LoadImage(bytes, error);
    bytes.clear();
    bytes.shrink_to_fit();
    Check(bool(loaded), label + " load " + error.message);
    if (loaded) run(*loaded);
}

void CheckProgram(const std::string& text, int expected, const std::string& label)
{
    NeoCore::Error error;
    std::vector<std::uint8_t> image;
    if (!NeoCore::Program::CompileImage(text, image, error, "boundary.nc", true))
    { Check(false, label + " compile " + error.message); return; }
    auto program = NeoCore::Program::LoadImage(image, error);
    if (!program) { Check(false, label + " load " + error.message); return; }
    const auto result = program->Call("Probe");
    Check(result.ok() && result.value.asInt() == expected, label + " result " + result.error.message);
}

void Reject(const std::string& text, const std::string& message)
{
    NeoCore::Error error;
    std::vector<std::uint8_t> image(5, 0xff);
    const bool ok = NeoCore::Program::CompileImage(text, image, error, "rejected.nc", false);
    Check(!ok && image.empty() && error.message.find(message) != std::string::npos,
        "expected " + message + ", got " + error.message);
}

void FunctionLimits()
{
    std::string fields, parameters, args;
    for (int i = 0; i < 1024; ++i)
    {
        const std::string name = "int p" + std::to_string(i);
        fields += name + ";";
        parameters += (i ? "," : "") + name;
        args += (i ? "," : "") + std::to_string(i);
    }
    CheckProgram("struct Record{" + fields + "};int F(" + parameters + "){return p1023;}"
        "export int Probe(){Record r=Record(" + args + ");return r.p1023+F(" + args + ");}", 2046, "1024 fields and arguments");
    std::string locals, uses;
    for (int i = 0; i < 4097; ++i)
    {
        const auto name = "x" + std::to_string(i);
        locals += "int " + name + "=1;\n";
        uses += "sum+=" + name + ";\n";
        if (i < 4095) continue;
        const auto source = "export int Probe(){" + locals +
            "fn()->int f=fn()->int{int sum=0;\n" + uses + "return sum;};return f();}";
        if (i == 4095) CheckProgram(source, 4096, "4096 captures");
        else Reject(source, "lambda exceeds 4096 captures");
    }
    std::string scalar = "export int Probe(){";
    for (int i = 0; i < 32766; ++i) scalar += "int v" + std::to_string(i) + ";";
    CheckProgram(scalar + "v32765=17;return v32765;}", 17, "largest scalar frame");
    Reject(scalar + "int extra;return 0;}", "local variable slot limit exceeded");
    std::string wide = "export int Probe(){";
    for (int i = 0; i < 16384; ++i) wide += "Vector3 v" + std::to_string(i) + ";";
    Reject(wide + "return 0;}", "function frame cells including calls");
}

void ExpandedCode()
{
    std::string globals;
    for (int i = 0; i < 65534; ++i) globals += "int pad" + std::to_string(i) + ";\n";
    CheckProgram(globals + "Vector3 v;int total;string text;list<int> values;"
        "int Delta(){return 3;} export int Probe(){v=Vector3(1,2,3);v.y+=2;total=Delta();"
        "text=\"ab\";text=text..\"cd\";values=[2,3];values[0]+=1;"
        "while(total<6){total+=1;} if(total>=5 && total<7){total+=2;}"
        "switch(total){case 8:total+=values[0];break;default:return 0;}"
        "return total+int(v.y)+text.len();}", 19, "wide globals and relocated jumps");
    std::string branch = globals + "int n;export int Probe(){if(n==0){";
    for (int i = 0; i < 12000; ++i) branch += "n+=1;";
    Reject(branch + "}return n;}", "jump distance limit");
    std::string body = "void F(){}export int Probe(){";
    for (int i = 0; i < 32769; ++i) body += "F();";
    CheckProgram(body + "string s=\"abc\";return s.len();}", 3, "call plans after many direct calls");
}

}

int main(int argc, char** argv)
{
    // 대형 입력은 별도 실행으로 확인해 기본 회귀 검사에서 요구하는 메모리를 줄인다.
    if (argc == 2 && std::string(argv[1]) == "--million")
    {
        Distribution(1000000, 1000000, false);
        if (!failures) std::puts("PASS 1000000 constants + 1000000 globals, compiled and loaded");
        return failures ? 1 : 0;
    }
    FunctionLimits();
    ExpandedCode();
    Distribution(32768, 32767, false);
    Distribution(32769, 32766, false);
    Distribution(32767, 32768, false);
    Distribution(10000, 55535, false);
    Distribution(32769, 32768, true);
    Distribution(50000, 10000, false);
    Distribution(10000, 90000, false);
    Distribution(100000, 30000, false);
    Distribution(100000, 100000, true);
    return failures ? 1 : 0;
}
