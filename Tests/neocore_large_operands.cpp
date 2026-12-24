#include "NeoCore.h"
#include "NeoCoreImage.h"
#include "NeoVMProgram.h"
#include "NeoArchive.h"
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
            std::printf("image=%zu backend=%zu code=%u instructions=%u\n",
                bytes.size(), view.size, header._iCodeSize, header._iCodeSize / 8);
        static_assert(sizeof(SVMOperation) == 8, "instruction width");
        int loads = 0, stores = 0, wide = 0;
        for (std::size_t i = 0; i < header._iCodeSize; i += sizeof(SVMOperation))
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

// 여러 함수가 같은 확장 전역을 쓰고, 상수 풀이 찬 뒤에 내장 함수 이름이 처음 나타난다.
void ExpandedFunctions()
{
    std::string source;
    for (int i = 0; i < 32767; ++i) source += "int pad" + std::to_string(i) + ";";
    source += "int total;string suffix;\nstring Key(){string key=\"\";\n";
    for (int i = 0; i < 32770; ++i) source += "key=\"k" + std::to_string(i) + "\";\n";
    source +=
        "return key;}\n"
        "fn()->fn()->int Factory(int value,string label){\n"
        "return fn()->fn()->int{int step=label.len();return fn()->int{\n"
        "value+=step;total+=value;return total+suffix.len();};};}\n"
        "int Select(int x){switch(x){case 1:return total;case 2:return total+1;default:return -1;}}\n"
        "export int Probe(){total=1;suffix=Key();fn()->int f=Factory(2,\"abc\")();\n"
        "int first=f();int second=f();while(total<16){total+=1;}\n"
        "return first*10000+second*100+Select(2);}\n";
    for (bool debug : {false, true})
    {
        NeoCore::Error error;
        std::vector<std::uint8_t> bytes;
        if (!NeoCore::Program::CompileImage(source, bytes, error, "functions.nc", debug))
        { Check(false, "expanded functions compile " + error.message); continue; }
        auto program = NeoCore::Program::LoadImage(bytes, error);
        if (!program) { Check(false, "expanded functions load " + error.message); continue; }
        const auto result = program->Call("Probe");
        Check(result.ok() && result.value.asInt() == 122017,
            "relocated captures, shared globals and switch across functions " + result.error.message);
    }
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

// 상위 비트가 주소에 쓰일 때도 플래그와 예약 비트가 복귀 위치에 섞이지 않아야 한다.
void ReturnFlags()
{
    using namespace NeoScript;
    static_assert(FLAG_CLOSURE == 1 && FLAG_ASYNCWAIT == 2 && IP_MASK == 0xfffffff8u, "return word layout");
    for (u32 offset : {24u, 0x40000008u, 0x80000010u, 0xfffffff8u})
    {
        for (u32 bits = 0; bits < 8; ++bits)
        {
            SCallStack frame = {};
            frame._ReturnIP = offset | bits;
            Check(frame.ReturnOpIndex() == static_cast<int>(offset / sizeof(SVMOperation)),
                "debugger preserves the original return location");
            const u32 expected = (bits & FLAG_ASYNCWAIT) ? 8u : offset;
            Check(frame.ResumeByteOffset() == expected, "resume at an aligned byte offset or IDLE");
        }
    }
}

// 첫 함수의 반환 뒤에 같은 반환 명령을 반복한다. 호출자는 높은 위치에서 낮은 주소의
// Seven을 호출하고, 그 다음 명령으로 돌아와 덧셈까지 마쳐야 한다.
void ReturnOffset(std::uint32_t extra)
{
    using namespace NeoScript;
    using namespace NeoCore;
    NeoCore::Error error;
    std::vector<std::uint8_t> bytes;
    Image::Data data;
    if (!Program::CompileImage("int Seven(){return 7;} export int Probe(){return Seven()+35;}",
            bytes, error, "return-offset.nc", false) || !Image::Read(bytes, nullptr, data, error))
    { Check(false, error.message); return; }
    SNeoVMHeader header;
    std::memcpy(&header, data.bytecode.data(), sizeof(header));
    CNArchive table(data.bytecode.data(), data.bytecode.size());
    table.SetBufferOffset(sizeof(header) + header._iCodeSize);
    const u32 first = 2 * sizeof(SVMOperation);
    u32 second = header._iCodeSize, caller = 0;
    for (int i = 0; i < header._iFunctionCount; ++i)
    {
        int id, locals;
        u32 offset;
        short args, temps;
        FUNCTION_TYPE kind;
        u16 captures;
        table >> id;
        const u32 field = table.GetBufferOffset();
        table >> offset >> args >> temps >> locals >> kind >> captures;
        if (captures) { Check(false, "unexpected capture"); return; }
        if (offset > first)
        {
            second = (std::min)(second, offset);
            offset += extra;
            std::memcpy(data.bytecode.data() + field, &offset, sizeof(offset));
        }
        if (kind == FUNT_EXPORT) caller = offset;
        if (kind != FUNT_NORMAL && kind != FUNT_ANONYMOUS)
        {
            short length;
            table >> length;
            table += length;
        }
    }
    if (caller < extra + second || second >= header._iCodeSize)
    { Check(false, "missing high caller"); return; }
    const std::size_t start = sizeof(header) + second;
    SVMOperation terminal;
    std::memcpy(&terminal, data.bytecode.data() + start - sizeof(terminal), sizeof(terminal));
    if (terminal.op != NOP_RETURN) { Check(false, "expected return at end of first function"); return; }
    const auto size = data.bytecode.size();
    data.bytecode.resize(size + extra);
    auto* code = data.bytecode.data() + start;
    std::memmove(code + extra, code, size - start);
    for (std::size_t i = 0; i < extra; i += sizeof(terminal))
        std::memcpy(code + i, &terminal, sizeof(terminal));
    header._iCodeSize += extra;
    std::memcpy(data.bytecode.data(), &header, sizeof(header));
    if (!Image::Write(data, nullptr, bytes, error)) { Check(false, error.message); return; }
    std::vector<std::uint8_t>().swap(data.bytecode);
    auto program = Program::LoadImage(bytes, error);
    if (!program) { Check(false, "load large code " + error.message); return; }
    const auto result = program->Call("Probe");
    Check(result.ok() && result.value.asInt() == 42, "return to high byte offset " + result.error.message);
    if (!failures && extra > INT32_MAX)
        std::printf("PASS code=%u caller_bytes=%u caller_index=%u result=42\n", header._iCodeSize, caller, caller / 8);
}

// 실제 컴파일 결과에 사용하지 않는 문자열 상수를 더해 컨테이너 크기를 정확히 UINT32_MAX로 맞춘다.
// 큰 소스 텍스트나 수억 개의 구문 노드를 만들지 않고 직렬화, 복원, 실행을 함께 검사한다.
void FullImage()
{
    using namespace NeoScript;
    using namespace NeoCore;
    if (sizeof(std::size_t) < 8) { Check(false, "full image needs a 64-bit process"); return; }
    NeoCore::Error error;
    std::vector<std::uint8_t> bytes;
    Image::Data data;
    if (!Program::CompileImage("export int Probe(){return 42;}", bytes, error, "large-image.nc", true) ||
        !Image::Read(bytes, nullptr, data, error))
    { Check(false, error.message); return; }
    SNeoVMHeader header;
    std::memcpy(&header, data.bytecode.data(), sizeof(header));
    const auto first = header.m_iDebugOffset;
    if (!first || first >= data.bytecode.size()) { Check(false, "debug section missing"); return; }
    std::size_t extra = UINT32_MAX - bytes.size();
    const std::size_t size = data.bytecode.size() + extra;
    const std::vector<std::uint8_t> tail(data.bytecode.begin() + first, data.bytecode.end());
    data.bytecode.reserve(size + 1);
    data.bytecode.resize(size);
    CNArchive writer(data.bytecode.data(), size, size);
    writer.SetBufferOffset(first);
    const std::string text(32767, 'x');
    while (extra)
    {
        const auto record = (std::min)(extra, text.size() + 3);
        const auto length = static_cast<short>(record - 3 - ((extra > record && extra - record < 3) ? 3 : 0));
        writer << VAR_STRING << length;
        writer.Write(text.data(), length);
        extra -= 3 + length;
        ++header._iStaticVarCount;
    }
    header.m_iDebugOffset = writer.GetBufferOffset();
    writer.Write(tail.data(), tail.size());
    Check(writer.GetBufferOffset() == size && header.m_iDebugOffset > INT32_MAX, "32-bit unsigned archive position");
    std::memcpy(data.bytecode.data(), &header, sizeof(header));
    data.bytecode.push_back(0);
    Check(!Image::Write(data, nullptr, bytes, error) && bytes.empty() &&
        error.message.find("4294967295") != std::string::npos, "reject image one byte past maximum");
    data.bytecode.pop_back();
    if (!Image::Write(data, nullptr, bytes, error)) { Check(false, error.message); return; }
    std::vector<std::uint8_t>().swap(data.bytecode);
    Check(bytes.size() == UINT32_MAX, "exact maximum image size");
    std::printf("image=%zu backend=%zu debug_offset=%u\n", bytes.size(), size, header.m_iDebugOffset);
    std::fflush(stdout);
    auto program = Program::LoadImage(bytes, error);
    std::vector<std::uint8_t>().swap(bytes);
    if (!program) { Check(false, "load full image " + error.message); return; }
    const auto result = program->Call("Probe");
    Check(result.ok() && result.value.asInt() == 42, "execute full image " + result.error.message);
    if (!failures) std::puts("PASS UINT32_MAX image, oversized rejection, reload and execution");
}
}

int main(int argc, char** argv)
{
    // 대형 입력은 별도 실행으로 확인해 기본 회귀 검사에서 요구하는 메모리를 줄인다.
    if (argc == 2 && std::string(argv[1]) == "--large-code")
    {
        if (sizeof(std::size_t) < 8) return 1;
        ReturnOffset(3u << 30);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--full-image")
    {
        FullImage();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--million")
    {
        Distribution(1000000, 1000000, false);
        if (!failures) std::puts("PASS 1000000 constants + 1000000 globals, compiled and loaded");
        return failures ? 1 : 0;
    }
    ReturnFlags();
    ReturnOffset(32);
    FunctionLimits();
    ExpandedCode();
    ExpandedFunctions();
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
