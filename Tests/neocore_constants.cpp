#include "NeoCore.h"
#include "NeoCoreCompiler.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace
{
int checks = 0;
int failures = 0;
void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label.c_str()); }
}

void Value(const std::string& source, const NeoCore::Scalar& expected, bool debug, const char* label = nullptr)
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(source, error, "constants.nc", debug);
    Check(bool(program), "compile: " + error.message + " source: " + (label ? label : source));
    if (!program) return;
    for (int image = 0; image != 2; ++image)
    {
        const NeoCore::Result result = program->Call("Probe");
        bool matches = result.ok() && !result.suspended() && result.value.kind() == expected.kind();
        if (matches && expected.kind() == NeoCore::Scalar::Kind::Int)
            matches = result.value.asInt() == expected.asInt();
        if (matches && expected.kind() == NeoCore::Scalar::Kind::Float)
            matches = result.value.asFloat() == expected.asFloat() &&
                (expected.asFloat() != 0 || std::signbit(result.value.asFloat()) == std::signbit(expected.asFloat()));
        Check(matches, "constant value: " + result.error.message + " source: " + (label ? label : source));
        if (image == 0)
        {
            std::vector<std::uint8_t> bytes;
            Check(NeoCore::Program::CompileImage(source, bytes, error, "constants.nc", debug), "save constants: " + error.message);
            program = NeoCore::Program::LoadImage(bytes, error);
            Check(bool(program), "load constants: " + error.message);
            if (!program) return;
        }
    }
}

void Matrix(bool debug)
{
    const struct Integer { const char* expression; std::int64_t value; } integers[] = {
        {"(3 + 5) * 7 - 4", 52}, {"17 / -3", -5}, {"-17 % 3", -2},
        {"~0", -1}, {"(1 << 40) | 3", 1099511627779LL}, {"-8 >> 2", -2},
        {"1 << 63", (std::numeric_limits<std::int64_t>::min)()},
        {"-1 >> 63", -1}, {"0xffffffffffffffff ^ 0x7fffffffffffffff", (std::numeric_limits<std::int64_t>::min)()},
        {"9223372036854775807 + 1", (std::numeric_limits<std::int64_t>::min)()},
        {"-9223372036854775808 - 1", (std::numeric_limits<std::int64_t>::max)()},
        {"0x4000000000000000 * 4", 0}, {"-(-9223372036854775808)", (std::numeric_limits<std::int64_t>::min)()}
    };
    for (const Integer& item : integers)
    {
        const std::string expression = item.expression;
        Value("const int C=" + expression + ";struct S{int value=" + expression + ";};"
            "export int Probe(){S s;if(s.value!=C)return 12345;switch(C){case " + expression +
            ":return C;default:return 54321;}}", NeoCore::Scalar::Int(item.value), debug);
    }
    const struct Floating { const char* expression; double value; } floating[] = {
        {"1", 1.0}, {"1.0 / 2", 0.5}, {"-0.0", -0.0}, {"-1.25 * 4", -5.0},
        {"9007199254740993 + 0.0", 9007199254740992.0}, {"0.1 + 0.2", 0.30000000000000004}
    };
    for (const Floating& item : floating)
    {
        const std::string expression = item.expression;
        Value("const float C=" + expression + ";struct S{float value=" + expression + ";};"
            "export float Probe(){S s;if(s.value!=C)return 12345.0;return C;}",
            NeoCore::Scalar::Float(item.value), debug);
    }
    Value("const float ONE=1;const float HALF=ONE/2;struct S{float a=HALF;float b=ONE/2;};"
        "export float Probe(){S s;return s.a+s.b;}", NeoCore::Scalar::Float(1), debug);
    Value("const string LABEL=\"a\\tb\";struct S{string name=LABEL;bool on=true;};"
        "export int Probe(){S s;if(!s.on)return 0;switch(s.name){case \"a\\tb\":return 7;default:return 0;}}",
        NeoCore::Scalar::Int(7), debug);
    Value("const string EMPTY=null;export int Probe(){if(EMPTY==null)return 1;return 0;}",
        NeoCore::Scalar::Int(1), debug);
    Value("struct S{Vector3 v=Vector3(3.4028235e38,0,0);Quaternion q=Quaternion();};"
        "export float Probe(){S s;if(s.q.w!=1)return 0.0;return s.v.x;}",
        NeoCore::Scalar::Float((std::numeric_limits<float>::max)()), debug);
    Value("import system;const int N=1<<5;struct S{int n=N;float ratio=1.0/2;};"
        "export float Probe(){S s=system.jsonDecodeLenient<S>(\"{}\");return float(s.n)+s.ratio;}",
        NeoCore::Scalar::Float(32.5), debug);
    std::string chain = "const int A0=0;";
    for (int i = 1; i <= 100; ++i)
        chain += "const int A" + std::to_string(i) + "=A" + std::to_string(i - 1) + "+1;";
    Value(chain + "struct S{int n=A100;};export int Probe(){S s;switch(s.n){case A100:return s.n;default:return 0;}}",
        NeoCore::Scalar::Int(100), debug);
}

// 생성된 함수의 인자와 지역 변수가 같은 이름의 파일 상수로 치환되면 안 된다.
void HelperNames(bool debug)
{
    Value("const int n=2;struct P{int x=6;};"
        "export int Probe(){list<P> items=[];items.resize(5);return items.len()*10+n;}",
        NeoCore::Scalar::Int(52), debug, "resize count and file constant");

    const char* body = R"(
enum Color{Red,Blue};
struct P{int x=6;};
struct Row{P p;int id;};
export int Probe(){
    list<P> items=[];items.resize(5);items[0].x=8;
    if(items.len()!=5||items[1].x!=6)return -1;
    items.resize(2);items.resize(3,P(7));
    list<P> joined=items.concat([P(9)]);
    if(joined.len()!=4||joined[2].x!=7||joined[3].x!=9)return -2;
    map<int,Row> rows={1:Row(P(11),12)};
    list<Row> copies=rows.values();
    if(copies.len()!=1||copies[0].p.x!=11||copies[0].id!=12)return -3;
    list<int> numbers=[];numbers.resize(4);
    if(numbers.len()!=4||numbers[3]!=0||string(Color.Blue)!="Blue")return -4;
    return 42;
}
)";
    for (bool text : {false, true})
    {
        std::string constants;
        for (const char* name : {"a", "a0", "a1", "b", "fill", "i", "k", "n", "old", "r", "s", "v"})
            constants += text ? std::string("const string ") + name + "=\"x\";" : std::string("const int ") + name + "=9;";
        Value(constants + body, NeoCore::Scalar::Int(42), debug,
            text ? "helper names vs string constants" : "helper names vs integer constants");
    }
}

// 이전 파서로 남긴 식의 상수를 바이트코드 저장·재로딩 뒤에도 확인한다.
void FragmentConstants(bool debug)
{
    const std::string source =
        "import math;const int N=2;const float R=-1.25;const string KEY=\"v\";const bool ON=true;"
        "export int Probe(){list<list<int>> rows=[[3,5],[7,11]];map<string,int> m={};m[KEY]=13;"
        "if(!ON)return 0;return rows[N-1][int(math.abs(R))]+m[KEY]+int(math.abs(R));}";
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), "fragment constants frontend: " + checked.errorMessage);
    int fragments = 0;
    for (const auto& node : checked.typedIR.nodes)
        if (node.op == NeoCore::IROp::LegacyExpression) ++fragments;
    Check(fragments > 0, "constant regression exercises retained expression fragments");
    Value(source, NeoCore::Scalar::Int(25), debug);
    // 서로 다른 프로그램을 반복 컴파일해도 앞선 상수 표의 참조가 남으면 안 된다.
    for (int run = 0; run != 3; ++run)
    {
        std::string many = "import math;";
        for (int i = 0; i != 128; ++i)
            many += "const int K" + std::to_string(i) + "=" + std::to_string(run+i) + ";";
        many += "export int Probe(){list<int> items=[K127,K0];return items[0]+int(math.abs(float(items[1])));}";
        Value(many, NeoCore::Scalar::Int(127+2*run), debug);
    }
    NeoCore::Error error;
    Check(!NeoCore::Program::Compile("export int Probe(){list<int> a=[LATER];return a[0];}const int LATER=3;",
        error, "later.nc", debug), "fragment cannot read a later constant");
    Check(!NeoCore::Program::Compile("const int A=1;const int A=2;export int Probe(){return A;}",
        error, "duplicate.nc", debug), "duplicate constants still rejected");
}

void Reject(const std::string& source, const std::string& message)
{
    NeoCore::StaticCompileResult checked;
    Check(!NeoCore::CompileStaticSource(source, checked) && checked.errorLine > 0 &&
        checked.errorMessage.find(message) != std::string::npos,
        "frontend rejects " + source + ": " + checked.errorMessage);
}

void Rejections()
{
    const char* invalid[] = {"1/0", "1%0", "-9223372036854775808/-1", "-9223372036854775808%-1", "1<<64", "1>>-1"};
    for (const char* expression : invalid)
    {
        const std::string value = expression;
        Reject("const int C=" + value + ";", "constant");
        Reject("struct S{int n=" + value + ";};", "constant");
        Reject("int n=0;switch(n){case " + value + ":;}", "constant");
    }
    Reject("Vector3 Make(){return Vector3(7,8,9);}struct S{Vector3 v=Make();};", "constant expression");
    Reject("Vector3 Make(float x,float y,float z){return Vector3(x*10,y,z);}struct S{Vector3 v=Make(1,2,3);};", "constant expression");
    Reject("const float X=1.0/0.0;", "division by zero");
    Reject("struct S{float x=1.0/0.0;};", "division by zero");
    Reject("const float X=1e308*2.0;", "non-finite");
    Reject("struct S{float x=1e308*2.0;};", "non-finite");
    Reject("struct S{Vector3 v=Vector3(1e100,0,0);};", "non-finite");
    Reject("const string A=\"a\";string value=A;switch(value){case A:;case \"\\u0061\":;}", "duplicate case");
    Reject("int value=0;switch(value){case 1<<4:;case 16:;}", "duplicate case");
    Reject(R"(const string X="\u1";)", "incomplete Unicode escape in string literal");
    Reject(R"(void Use(string s){} Use("\u1no3");)", "invalid Unicode escape in string literal");
    Reject(R"(string s="x";switch(s){case "\uD800":;})", "missing low surrogate in string literal");
    Reject(R"(const string X="\uD800\u0041";)", "invalid low surrogate in string literal");
    Reject(R"(const string X="\uDC00";)", "unpaired low surrogate in string literal");
    Reject(R"(const string X="\u0000";)", "NUL escape in string literal");
    Reject("const bool X=!false;", "logical");
    Reject("struct S{bool x=!false;};", "logical");
    Reject("const string X=\"a\"..\"b\";", "concatenation");
    Reject("struct S{string x=\"a\"..\"b\";};", "concatenation");
    const char* forms[] = {"const int C=\n1/0;", "struct S{int n=\n1/0;};", "int n=0;switch(n){case\n1/0:;}"};
    for (const char* source : forms)
    {
        NeoCore::StaticCompileResult checked;
        Check(!NeoCore::CompileStaticSource(source, checked) && checked.errorLine == 2,
            "constant failure retains original source line");
    }
}

void Modules(bool debug)
{
    NeoCore::CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, NeoCore::ModuleSource& output, NeoCore::Error&) {
        if (name != "cfg") return false;
        output.sourceName = "cfg.nc";
        output.source = "public const int SIZE=1<<5;public const float HALF=1.0/2;public struct Data{int size=SIZE;float ratio=HALF;};";
        output.source += "public int Count(){list<Data> rows=[];rows.resize(5);return rows.len();}";
        return true;
    };
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile("import cfg;export int Probe(){cfg.Data d;switch(d.size){case cfg.SIZE:return int(d.ratio*100);default:return 0;}}",
        error, "module-constants.nc", debug, options);
    Check(bool(program), "module constants compile: " + error.message);
    if (!program) return;
    const NeoCore::Result result = program->Call("Probe");
    Check(result.ok() && result.value.asInt() == 50, "module constant uses agree");
    program = NeoCore::Program::Compile("import cfg;const int n=9;export int Probe(){return cfg.Count();}",
        error, "module-constants.nc", debug, options);
    Check(bool(program), "module resize compile: " + error.message);
    if (program)
    {
        const auto count = program->Call("Probe");
        Check(count.ok() && count.value.asInt() == 5, "entry constant cannot replace module resize count");
    }
}
}

// 상수 표가 넘치면 실행 중 잘못된 코드가 아니라 컴파일 오류가 난다. 한도 안쪽은 이미지 왕복까지 값이 맞다.
void ConstantLimit(bool debug)
{
    const auto source = [](int count) {
        std::string text = "export int Probe(){int s=0;";
        // 16비트 즉값에 들어가지 않는 서로 다른 정수라 하나마다 상수 표 칸을 쓴다.
        for (int i = 0; i < count; ++i) text += "s+=" + std::to_string(100000 + i) + ";";
        return text + "return s;}";
    };
    for (int count : {15000, 15001, 32768, 32769})
    {
        const std::int64_t sum = (std::int64_t(200000) + count - 1) * count / 2;
        Value(source(count), NeoCore::Scalar::Int(sum), debug, "constant pool boundary");
    }
    std::string full = "string s;";
    for (int i = 0; i < 15000; ++i) full += "s=\"k" + std::to_string(i) + "\";\n";
    const std::string functions = "float Sum(int x,float y){return x+y;}";
    const std::string immediates = "int a=7;float b=1.5;a=8;b=2.5;float c=Sum(3+4,1.5);int d=(a=8);";
    for (bool literalsFirst : {false, true})
    {
        const std::string body = literalsFirst ? immediates + full : full + immediates;
        Value(functions + "export float Probe(){" + body + "return a+b+c+d;}", NeoCore::Scalar::Float(27), debug,
            literalsFirst ? "immediates before full pool" : "immediates after full pool");
    }

}

int main()
{
    for (bool debug : {false, true}) { Matrix(debug); HelperNames(debug); FragmentConstants(debug); Modules(debug); ConstantLimit(debug); }
    Rejections();
    std::printf("NeoCore constants: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
