#include "NeoCoreCompiler.h"
#include "NeoCore.h"
#include "NeoScript.h"
#include "NeoVMProgram.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace NeoScript;


static int checks = 0;
static int failures = 0;

static void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition && ++failures <= 60)
        std::fprintf(stderr, "FAIL: %s\n", label.c_str());
}

struct Outcome
{
    bool valid = false;
    RunStatus status = RunStatus::Failed;
    ValueType type = ValueType::None;
    std::int64_t integer = 0;
    double number = 0;
    bool boolean = false;
    std::string text;
};

static Outcome Int(std::int64_t value)
{
    Outcome result; result.valid = true; result.status = RunStatus::Completed;
    result.type = ValueType::Int; result.integer = value; return result;
}

static Outcome Float(double value)
{
    Outcome result; result.valid = true; result.status = RunStatus::Completed;
    result.type = ValueType::Float; result.number = value; return result;
}

static Outcome Bool(bool value)
{
    Outcome result; result.valid = true; result.status = RunStatus::Completed;
    result.type = ValueType::Bool; result.boolean = value; return result;
}

// 명령 수가 달라도 오류의 종류·원본 줄·호출 스택은 같아야 한다.
static std::string NormalizeIP(std::string text)
{
    std::size_t at = 0;
    while ((at = text.find("IP(", at)) != std::string::npos)
    {
        const std::size_t end = text.find(')', at);
        if (end == std::string::npos) break;
        text.replace(at + 3, end - at - 3, "*");
        at += 5;
    }
    return text;
}

static bool Same(const Outcome& left, const Outcome& right)
{
    if (!left.valid || !right.valid || left.status != right.status) return false;
    if (left.status != RunStatus::Completed)
        return NormalizeIP(left.text) == NormalizeIP(right.text);
    if (left.type != right.type) return false;
    if (left.type == ValueType::Int) return left.integer == right.integer;
    if (left.type == ValueType::Bool) return left.boolean == right.boolean;
    if (left.type == ValueType::String) return left.text == right.text;
    if (left.type == ValueType::Float)
    {
        if (std::isnan(left.number) || std::isnan(right.number))
            return std::isnan(left.number) && std::isnan(right.number);
        return std::memcmp(&left.number, &right.number, sizeof(double)) == 0;
    }
    return left.type == ValueType::None;
}

static Outcome Invoke(IRuntime* runtime, InstanceHandle instance, const char* name)
{
    Outcome result;
    auto call = runtime->Call(instance, name);
    result.status = call.invoke();
    result.valid = true;
    if (result.status != RunStatus::Completed)
    {
        result.text = call.error().message;
        return result;
    }
    result.type = call.retType();
    if (result.type == ValueType::Int) result.integer = call.retInt();
    else if (result.type == ValueType::Float) result.number = call.retFloat();
    else if (result.type == ValueType::Bool) result.boolean = call.retBool();
    else if (result.type == ValueType::String) result.text = call.retString().str();
    return result;
}

static std::vector<SVMOperation> Operations(const std::vector<uint8_t>& image)
{
    std::vector<SVMOperation> result;
    if (image.size() < sizeof(SNeoVMHeader)) return result;
    SNeoVMHeader header;
    std::memcpy(&header, image.data(), sizeof(header));
    if (header._iCodeSize % sizeof(SVMOperation) != 0 ||
        static_cast<std::size_t>(header._iCodeSize) > image.size() - sizeof(header))
        return result;
    result.resize(static_cast<std::size_t>(header._iCodeSize) / sizeof(SVMOperation));
    if (!result.empty()) std::memcpy(result.data(), image.data() + sizeof(header), header._iCodeSize);
    return result;
}

static int CountTyped(const std::vector<SVMOperation>& operations, OperationCode only = NOP_NONE)
{
    int count = 0;
    for (const auto& operation : operations)
        if (GetTypedOpInfo(operation.Code()) && (only == NOP_NONE || only == operation.Code())) ++count;
    return count;
}

static std::string DescribeOperations(const std::vector<SVMOperation>& operations)
{
    std::string result;
    for (std::size_t i = 0; i < operations.size(); ++i)
    {
        const SVMOperation& operation = operations[i];
        const TypedOpInfo* info = GetTypedOpInfo(operation.Code());
        result += " " + std::to_string(i) + ":" + (info ? info->name : std::to_string(operation.Code())) +
            "[" + std::to_string(operation.n1) + "," + std::to_string(operation.n2) + "," +
            std::to_string(operation.n3) + ";flags=" + std::to_string(operation.argFlag) + "]";
    }
    return result;
}

static Outcome RunChecked(IRuntime* runtime, const std::string& source,
    bool debug, bool image, const std::string& label)
{
    NeoCore::StaticCompileResult checked;
    const bool accepted = NeoCore::CompileStaticSource(source, checked);
    Check(accepted, label + " frontend: " + checked.errorMessage);
    if (!accepted) return Outcome();
    Check(!checked.backendIntrinsicPrefix.empty(), label + " typed backend is required");
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.sourceName = "typed-ops.nc";
    desc.includeDebugInfo = debug;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    Error error;
    ProgramHandle program;
    if (image)
    {
        std::vector<uint8_t> bytes;
        error = runtime->CompileToBytecode(desc, bytes);
        if (error.ok()) program = runtime->LoadProgram(bytes, &error);
    }
    else
    {
        const CompileResult compiled = runtime->Compile(desc);
        program = compiled.program;
        error = compiled.error;
    }
    Check(bool(program) && error.ok(), label + " backend compile/load: " + error.message);
    if (!program) return Outcome();
    InstanceHandle instance = runtime->CreateInstance(program);
    Check(bool(instance), label + " instance");
    Outcome result;
    if (instance)
    {
        result = Invoke(runtime, instance, "Probe");
        Check(result.status == RunStatus::Completed || result.status == RunStatus::Failed,
            label + " terminal result");
        const Outcome recovery = Invoke(runtime, instance, "Recovery");
        Check(Same(recovery, Int(29)), label + " subsequent call works");
        runtime->DestroyInstance(instance);
    }
    runtime->DestroyProgram(program);
    return result;
}

static void Compare(IRuntime* runtime, const std::string& source, const Outcome& expected,
    const char* reason, int sourceLine, bool debug, const std::string& label)
{
    const std::string complete = source + "\nexport int Recovery(){return 29;}";
    for (bool image : {false, true})
    {

        const Outcome typed = RunChecked(runtime, complete, debug, image, label + " typed");

        if (reason)
        {
            Check(typed.valid && typed.status == RunStatus::Failed && typed.text.find(reason) == 0,
                label + " expected error: " + typed.text);
            if (debug && sourceLine > 0)
                Check(typed.text.find("Line(" + std::to_string(sourceLine) + ")") != std::string::npos,
                    label + " original source line: " + typed.text);
        }
        else Check(Same(typed, expected), label + " expected scalar value and representation");
    }
}

static void Arithmetic(IRuntime* runtime, bool debug)
{
    struct Case
    {
        const char* source;
        Outcome expected;
        const char* label;
    };
    const std::int64_t minimum = (std::numeric_limits<std::int64_t>::min)();
    const std::int64_t maximum = (std::numeric_limits<std::int64_t>::max)();
    const Case cases[] = {
        {"export int Probe(){int a=9223372036854775807;int b=1;return a+b;}", Int(minimum), "integer addition wraps"},
        {"export int Probe(){int a=-9223372036854775808;int b=1;return a-b;}", Int(maximum), "integer subtraction wraps"},
        {"export int Probe(){int a=9223372036854775807;int b=2;return a*b;}", Int(-2), "integer multiplication wraps"},
        {"export int Probe(){int a=-7;int b=3;return a/b;}", Int(-2), "integer division truncates"},
        {"export int Probe(){int a=-9223372036854775808;return -a;}", Int(minimum), "integer negation wraps minimum"},
        {"export float Probe(){float a=0.0;return -a;}", Float(-0.0), "float negation creates negative zero"},
        {"export float Probe(){float a=-0.0;return -a;}", Float(0.0), "float negation restores positive zero"},
        {"export bool Probe(){bool a=false;return !a;}", Bool(true), "logical not remains bool"},
        {"export bool Probe(){bool a=true;return !a;}", Bool(false), "logical not reverses true"},
        {"export int Probe(){int a=-9223372036854775808;int b=1;return a/b;}", Int(minimum), "minimum division boundary"},
        {"export int Probe(){int a=0;int b=-1;return a/b;}", Int(0), "zero integer quotient"},
        {"export float Probe(){float a=7.5;float b=2.0;return a+b;}", Float(9.5), "float addition"},
        {"export float Probe(){float a=7.5;float b=2.0;return a-b;}", Float(5.5), "float subtraction"},
        {"export float Probe(){float a=7.5;float b=2.0;return a*b;}", Float(15.0), "float multiplication"},
        {"export float Probe(){float a=7.5;float b=2.0;return a/b;}", Float(3.75), "float division"},
        {"export float Probe(){float a=-0.0;float b=2.0;return a*b;}", Float(-0.0), "multiplication preserves signed zero"},
        {"export float Probe(){float a=0.0;float b=-2.0;return a/b;}", Float(-0.0), "division preserves signed zero"},
        {"export float Probe(){float a=1.0;float b=0.0;return a/b;}", Float((std::numeric_limits<double>::infinity)()), "float positive infinity"},
        {"export float Probe(){float a=0.0;return a/a;}", Float((std::numeric_limits<double>::quiet_NaN)()), "float NaN"},
        {"export float Probe(){int a=9007199254740993;return float(a);}", Float(9007199254740992.0), "integer promotion rounds binary64"},
        {"export float Probe(){int a=5;float b=0.5;return a+b;}", Float(5.5), "mixed operation widens input"},
        {"export int Probe(){float a=7.75;return int(a);}", Int(7), "explicit float conversion truncates"},
        {"export int Probe(){float a=-7.75;return int(a);}", Int(-7), "negative float conversion truncates"},
        {"export int Probe(){float a=1e300;return int(a);}", Int(maximum), "positive conversion saturates"},
        {"export int Probe(){float a=-1e300;return int(a);}", Int(minimum), "negative conversion saturates"},
        {"export int Probe(){float z=0.0;return int(z/z);}", Int(0), "NaN conversion is zero"},
        {"export int Probe(){float z=0.0;return int(1.0/z);}", Int(maximum), "infinity conversion saturates"},
        {"export int Probe(){int a=7;int b=3;a=a-b;b=a*b;return b;}", Int(12), "destination aliases inputs"},
        // 곱의 반올림을 건너뛰면 결과가 -1이 된다. 덧셈은 저장된 중간값을 다시 읽어야 한다.
        {"float Sum(float a,float b,float c){return a*b+c;}"
         "export float Probe(){return Sum(134217729.0,134217727.0,-18014398509481984.0);}",
            Float(0.0), "multiply rounds before add"},
        {"float Apply(float a,float b,float c){a=a*b+c;b=c*a+b;return a*b+c;}"
         "export float Probe(){return Apply(2,3,4);}", Float(434.0), "consecutive multiply and add with aliases"},
        {"export float Probe(){float a=7.5;float b=2.0;a=b+a;b=a/b;return b;}", Float(4.75), "float destination aliases inputs"},
        {"int x=1;int Change(){x=5;return 2;}export int Probe(){int value=x+Change();return value*10+x;}", Int(35), "left operand snapshot"},
        {"int x=3;int Change(){x=8;return 2;}int Pair(int a,int b){return a*10+b;}export int Probe(){return Pair(x,Change());}", Int(32), "argument snapshot before global mutation"},
        {"int count=0;bool Bump(){count=count+1;return true;}export bool Probe(){bool a=false&&Bump();bool b=true||Bump();return count==0&&!a&&b;}", Bool(true), "short circuit excludes typed operations"},
        {"struct S{int x;};S s=S(3);int Change(){s=S(8);return 2;}export int Probe(){int value=s.x+Change();return value*10+s.x;}", Int(58), "field value snapshot before struct replacement"},
        {"export int Probe(){list<int> a=[3];int x=a[0];return x*4+1;}", Int(13), "collection read feeds typed arithmetic"},
        {"int __neocore_iadd=3;export int Probe(){int a=2;return __neocore_iadd+a;}", Int(5), "source identifier does not hijack intrinsic prefix"}
    };
    for (const auto& item : cases)
        Compare(runtime, item.source, item.expected, nullptr, 0, debug, item.label);

    Compare(runtime,
        "int saved=11;export int Probe(){int zero=0;saved=7/zero;return saved;}",
        Outcome(), "integer division by zero", 0, debug, "integer zero divisor");
    Compare(runtime,
        "export int Probe(){int a=-9223372036854775808;int b=-1;return a/b;}",
        Outcome(), "integer division overflow", 0, debug, "integer division overflow");
    Compare(runtime,
        "int zero=0;\nexport int Probe(){\nreturn 1 +\n  (8 / zero);\n}",
        Outcome(), "integer division by zero", 4, debug, "multiline operator error position");
}

// 기대 순서를 고정해 두어 비교 구현을 시험 코드 안에서 다시 작성하지 않는다.
static void Comparisons(IRuntime* runtime, bool debug)
{
    enum Order { Less, Equal, Greater, Unordered };
    struct Pair { const char* declarations; Order order; const char* label; };
    const Pair pairs[] = {
        {"int a=-2;int b=3;", Less, "integer less"},
        {"int a=7;int b=7;", Equal, "integer equal"},
        {"int a=3;int b=-2;", Greater, "integer greater"},
        {"int a=-9223372036854775808;int b=9223372036854775807;", Less, "integer limits"},
        {"int a=9007199254740993;int b=9007199254740992;", Greater, "positive integer precision"},
        {"int a=-9007199254740993;int b=-9007199254740992;", Less, "negative integer precision"},
        {"int a=9223372036854775807;int b=9223372036854775806;", Greater, "adjacent maximum integers"},
        {"float a=1.5;float b=2.5;", Less, "float less"},
        {"float a=2.5;float b=1.5;", Greater, "float greater"},
        {"float a=0.0;float b=-0.0;", Equal, "signed zeros compare equal"},
        {"float a=-0.0;float b=0.0;", Equal, "reverse signed zeros"},
        {"float z=0.0;float a=z/z;float b=1.0;", Unordered, "left NaN"},
        {"float z=0.0;float a=1.0;float b=z/z;", Unordered, "right NaN"},
        {"float z=0.0;float a=z/z;float b=z/z;", Unordered, "two NaNs"},
        {"float z=0.0;float a=1.0/z;float b=0.0;", Greater, "positive infinity"},
        {"float z=0.0;float a=-1.0/z;float b=0.0;", Less, "negative infinity"},
        {"float z=0.0;float a=1.0/z;float b=1.0/z;", Equal, "same positive infinities"},
        {"float z=0.0;float a=-1.0/z;float b=-1.0/z;", Equal, "same negative infinities"},
        {"float z=0.0;float a=-1.0/z;float b=1.0/z;", Less, "opposite infinities"},
        {"float a=1.0000000000000002;float b=1.0;", Greater, "adjacent binary64 values"},
        {"int a=9007199254740993;float b=9007199254740992.0;", Equal, "mixed integer rounds to float"},
        {"float a=9007199254740992.0;int b=9007199254740993;", Equal, "reverse mixed rounding"},
        {"int a=9223372036854775807;float b=9223372036854775808.0;", Equal, "mixed maximum integer"},
        {"int a=-9223372036854775808;float b=-9223372036854775808.0;", Equal, "mixed minimum integer"},
        {"int a=-9223372036854775807;float b=-9223372036854775808.0;", Equal, "mixed negative rounding"},
        {"int a=1;float b=1.5;", Less, "mixed integer less"},
        {"float a=1.5;int b=1;", Greater, "mixed float greater"},
        {"float z=0.0;int a=-9223372036854775808;float b=z/z;", Unordered, "mixed NaN"}
    };
    const char* operators[] = {"==", "!=", "<", "<=", ">", ">="};
    const bool expected[4][6] = {
        {false, true, true, true, false, false},
        {true, false, false, true, false, true},
        {false, true, false, false, true, true},
        {false, true, false, false, false, false}
    };
    for (const auto& pair : pairs)
    {
        for (int op = 0; op < 6; ++op)
        {
            const std::string condition = "a" + std::string(operators[op]) + "b";
            const std::string source = "export int Probe(){" + std::string(pair.declarations) +
                "int result=0;bool value=" + condition + ";if(value)result+=32;" +
                "if(" + condition + ")result+=1;else result+=2;" +
                "while(" + condition + "){result+=4;break;}" +
                "if(!(" + condition + "))result+=8;if(!!(" + condition + "))result+=16;return result;}";
            Compare(runtime, source, Int(expected[pair.order][op] ? 53 : 10), nullptr, 0, debug,
                std::string(pair.label) + " " + operators[op] + " values and branches");
            if (&pair == &pairs[0] || &pair == &pairs[1] || &pair == &pairs[2] ||
                &pair == &pairs[7] || &pair == &pairs[9] || &pair == &pairs[11] || &pair == &pairs[21])
                Compare(runtime, "export bool Probe(){" + std::string(pair.declarations) +
                    "return " + condition + ";}", Bool(expected[pair.order][op]), nullptr, 0, debug,
                    std::string(pair.label) + " " + operators[op] + " returns bool");
        }
    }

    // 즉값의 양쪽 경계와 NaN을 함께 사용해 이미 반전된 점프의 조건을 다시 반전하는지 검사한다.
    Compare(runtime,
        "export int Probe(){int a=-32768;int b=32767;int n=0;float z=0.0;float nan=z/z;"
        "if(a!=-32768)n+=1;if(!(a>32767))n+=2;if(a>=-32768)n+=4;"
        "if(b!=0)n+=8;if(b>0)n+=16;if(!(a>=0))n+=32;"
        "if(nan!=nan)n+=64;if(!(nan!=nan))n+=128;return n;}",
        Int(126), nullptr, 0, debug, "inverted immediate integer branches and unordered inequality");

    Compare(runtime,
        "float limit=1.0;float z=0.0;export int Probe(){float nan=z/z;float a=2.0;"
        "if(nan>limit||limit>=nan||!(a>limit))return 0;return !(nan>=limit)&&!(limit>nan)?1:0;}",
        Int(1), nullptr, 0, debug, "reversed float comparisons preserve mixed slots and unordered results");
    Compare(runtime,
        "int trace=0;int A(){trace=trace*10+1;return 3;}int B(){trace=trace*10+2;return 2;}"
        "export int Probe(){bool first=A()>B();bool second=A()>=B();if(!first||!second)return -1;return trace;}",
        Int(1212), nullptr, 0, debug, "reversed comparison preserves call order");
    Compare(runtime,
        "export int Probe(){int x=0;bool first=(x=2)>(x=3);bool second=(x=4)>=(x=5);"
        "if(first||second)return -1;return x;}",
        Int(5), nullptr, 0, debug, "reversed comparison snapshots assignment operands");
    Compare(runtime,
        "int g=3;int Change(){g=1;return 2;}export bool Probe(){return g>Change();}",
        Bool(true), nullptr, 0, debug, "comparison snapshots global before side effect");
    Compare(runtime,
        "list<int> values=[3];int Change(){values[0]=1;return 2;}"
        "export bool Probe(){return values[0]>Change();}",
        Bool(true), nullptr, 0, debug, "comparison snapshots collection element before side effect");
    Compare(runtime,
        "int count=0;bool Bump(){count=count+1;return true;}"
        "export int Probe(){int a=1;int b=2;bool x=a>b&&Bump();bool y=a<b||Bump();"
        "bool z=a<b&&Bump();bool w=a>b||Bump();if(x||!y||!z||!w)return -1;return count;}",
        Int(2), nullptr, 0, debug, "typed comparisons retain short circuit effects");
    Compare(runtime,
        "export bool Probe(){float z=0.0;float nan=z/z;return !(nan<1.0)&&!(nan>=1.0)&&nan!=nan;}",
        Bool(true), nullptr, 0, debug, "negated unordered branches are not opposite comparisons");
    Compare(runtime,
        "export int Probe(){int i=0;int total=0;while(i<4){i=i+1;if(i==2)continue;total=total+i;}return total;}",
        Int(8), nullptr, 0, debug, "comparison backedge and continue target");
    Compare(runtime,
        "int trace=0;int A(){trace=trace*10+1;return 3;}int B(){trace=trace*10+2;return 2;}"
        "export int Probe(){if(A()>B())trace=trace*10+3;return trace;}",
        Int(123), nullptr, 0, debug, "fused reversed branch preserves call order");
    Compare(runtime,
        "export bool Probe(){bool a=true;bool b=false;string x=\"a\";string y=\"b\";string n=null;"
        "return a!=b&&x<y&&n==null;}",
        Bool(true), nullptr, 0, debug, "nonnumeric comparisons remain generic");
    Compare(runtime,
        "export bool Probe(){\nint zero=0;\nreturn (8 / zero) > 1;\n}",
        Outcome(), "integer division by zero", 3, debug, "comparison operand error preserves original line");

    struct RangeCase { const char* values; const char* condition; bool expected; };
    const RangeCase ranges[] = {
        {"float x=nan;float lo=0.0;float hi=1.0;", "!(x<lo)&&!(x>hi)", true},
        {"float x=nan;float lo=0.0;float hi=1.0;", "!(x>=lo)||!(x<=hi)", true},
        {"float x=nan;float lo=0.0;float hi=1.0;", "!(x<lo)&&x<hi", false},
        {"float x=nan;float lo=0.0;float hi=1.0;", "x>lo||!(x>hi)", true},
        {"float x=0.5;float lo=nan;float hi=1.0;", "!(x<lo)&&!(x>hi)", true},
        {"float x=0.5;float lo=0.0;float hi=nan;", "!(x<lo)&&!(x>hi)", true},
        {"float x=0.5;float lo=nan;float hi=nan;", "!(x>=lo)||!(x<=hi)", true},
        {"float x=0.5;float lo=nan;float hi=1.0;", "!(x<lo)&&x<=hi", true},
        {"float x=0.5;float lo=0.0;float hi=nan;", "x>=lo&&!(x>hi)", true},
        {"float x=0.5;float lo=nan;float hi=1.0;", "!(x>=lo)||x>hi", true},
        {"float x=0.5;float lo=0.0;float hi=nan;", "x<lo||!(x<=hi)", true},
        {"float x=0.0;float lo=0.0;float hi=1.0;", "!(x<lo)&&!(x>hi)", true},
        {"float x=1.0;float lo=0.0;float hi=1.0;", "!(x<lo)&&!(x>hi)", true},
        {"float x=2.0;float lo=0.0;float hi=1.0;", "!(x<lo)&&!(x>hi)", false},
        {"float x=nan;float lo=0.0;float hi=1.0;", "x>=lo&&x<=hi", false},
        {"float x=nan;float lo=0.0;float hi=1.0;", "x<lo||x>hi", false},
        {"float x=0.5;float lo=nan;float hi=1.0;", "x>=lo&&x<=hi", false},
        {"float x=0.5;float lo=0.0;float hi=nan;", "x<lo||x>hi", false}
    };
    for (const auto& range : ranges)
    {
        const std::string source = "export int Probe(){float z=0.0;float nan=z/z;" +
            std::string(range.values) + "if(" + range.condition + ")return 1;return 0;}";
        Compare(runtime, source, Int(range.expected ? 1 : 0), nullptr, 0, debug,
            "unordered range: " + std::string(range.condition) + " " + range.values);
    }

    // 괄호를 줄이는 렌더링이 논리 그룹의 경계나 호출 생략 순서를 바꾸면 안 된다.
    struct GroupCase { const char* condition; unsigned trueMask; int traces[8]; };
    const GroupCase groups[] = {
        {"(A()>0||B()>0)&&C()>0", 0xa8, {12, 12, 123, 123, 13, 13, 13, 13}},
        {"A()>0||(B()>0&&C()>0)", 0xf8, {12, 12, 123, 123, 1, 1, 1, 1}},
        {"(A()>0&&B()>0)||C()>0", 0xea, {13, 13, 13, 13, 123, 123, 12, 12}},
        {"A()>0&&(B()>0||C()>0)", 0xe0, {1, 1, 1, 1, 123, 123, 12, 12}},
        {"!(A()>0||B()>0)&&C()>0", 0x02, {123, 123, 12, 12, 1, 1, 1, 1}},
        {"!(A()>0&&B()>0)||C()>0", 0xbf, {1, 1, 1, 1, 12, 12, 123, 123}}
    };
    for (const auto& group : groups)
    {
        for (unsigned values = 0; values < 8; ++values)
        {
            const std::string declarations = "int trace=0;int A(){trace=trace*10+1;return " +
                std::to_string((values >> 2) & 1) + ";}int B(){trace=trace*10+2;return " +
                std::to_string((values >> 1) & 1) + ";}int C(){trace=trace*10+3;return " +
                std::to_string(values & 1) + ";}";
            const int expected = group.traces[values] * 10 + ((group.trueMask >> values) & 1);
            for (bool loop : {false, true})
            {
                const std::string body = loop ? "while(" + std::string(group.condition) + "){chosen=1;break;}"
                    : "if(" + std::string(group.condition) + ")chosen=1;else chosen=0;";
                Compare(runtime, declarations + "export int Probe(){int chosen=0;" + body +
                    "return trace*10+chosen;}", Int(expected), nullptr, 0, debug,
                    std::string(loop ? "while" : "if") + " grouped short circuit " + group.condition +
                    " values=" + std::to_string(values));
            }
        }
    }
    Compare(runtime,
        "int calls=0;bool Step(){calls=calls+1;return true;}export int Probe(){int i=0;"
        "while((i<2||i<4)&&Step()){i=i+1;}return i*10+calls;}",
        Int(44), nullptr, 0, debug, "nested grouped while reevaluates and short circuits at exit");
}

static void Shapes(IRuntime* runtime, bool debug)
{
    struct Shape { const char* body; OperationCode expected; };
    const Shape shapes[] = {
        {"export int Probe(int a,int b){return a+b;}", OP_I64_ADD},
        {"export int Probe(int a,int b){return a-b;}", OP_I64_SUB},
        {"export int Probe(int a,int b){return a*b;}", OP_I64_MUL},
        {"export int Probe(int a,int b){return a/b;}", OP_I64_DIV},
        {"export float Probe(float a,float b){return a+b;}", OP_F64_ADD},
        {"export float Probe(float a,float b){return a-b;}", OP_F64_SUB},
        {"export float Probe(float a,float b){return a*b;}", OP_F64_MUL},
        {"export float Probe(float a,float b){return a/b;}", OP_F64_DIV},
        {"export int Probe(int a){return -a;}", OP_I64_NEG},
        {"export float Probe(float a){return -a;}", OP_F64_NEG},
        {"export float Probe(int a){return float(a);}", OP_I64_TO_F64},
        {"export int Probe(float a){return int(a);}", OP_F64_TO_I64}
    };
    for (const auto& shape : shapes)
    {
        {
            NeoCore::StaticCompileResult checked;
            Check(NeoCore::CompileStaticSource(shape.body, checked), "shape frontend");
            if (!checked.success) continue;
            CompileDesc desc;
            desc.source = checked.loweredSource;
            desc.sourceName = "typed-shape.nc";
            desc.includeDebugInfo = debug;
            desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
            desc.coreTypedIR = &checked.typedIR;
            std::vector<uint8_t> bytes;
            const Error error = runtime->CompileToBytecode(desc, bytes);
            Check(error.ok(), std::string("shape image: ") + error.message);
            if (!error.ok()) continue;
            const auto operations = Operations(bytes);
            Check(CountTyped(operations, shape.expected) == 1 && CountTyped(operations) == 1,
                "typed opcode emitted exactly once");
            Error loadError;
            ProgramHandle loaded = runtime->LoadProgram(bytes, &loadError);
            Check(bool(loaded) && loadError.ok(), "typed opcode image accepted");
            if (loaded) runtime->DestroyProgram(loaded);
            {
                for (std::size_t index = 0; index < operations.size(); ++index)
                {
                    if (operations[index].Code() != shape.expected) continue;
                    for (int change = 0; change < 3; ++change)
                    {
                        std::vector<SVMOperation> altered = operations;
                        if (change == 0) altered[index].argFlag |= NEOS_OP_SUB_MASK;
                        else if (change == 1)
                        {
                            altered[index].argFlag &= ~NEOS_ARG_N1_LOCAL;
                            altered[index].n1 = 0;
                        }
                        else
                        {
                            altered[index].argFlag |= NEOS_ARG_N2_LOCAL;
                            altered[index].n2 = 32767;
                        }
                        std::vector<uint8_t> malformed = bytes;
                        std::memcpy(malformed.data() + sizeof(SNeoVMHeader), altered.data(),
                            altered.size() * sizeof(SVMOperation));
                        Error rejected;
                        ProgramHandle invalid = runtime->LoadProgram(malformed, &rejected);
                        Check(!invalid && !rejected.ok(), "typed image rejects invalid operand metadata");
                        if (invalid) runtime->DestroyProgram(invalid);
                    }
                    break;
                }
            }
        }
    }

    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource("export int Probe(int a,int b){return a+b;}", checked),
        "disabled-intrinsic frontend");
    CompileDesc disabled;
    disabled.source = checked.loweredSource;
    disabled.sourceName = "disabled-intrinsic.ns";
    const CompileResult result = runtime->Compile(disabled);
    Check(!result.program && !result.error.ok(), "ordinary backend cannot call gated numeric intrinsics");
    if (result.program) runtime->DestroyProgram(result.program);
    std::vector<uint8_t> image;
    const Error imageError = runtime->CompileToBytecode(disabled, image);
    Check(!imageError.ok() && image.empty(), "ordinary image compiler rejects gated intrinsics");
}

// 디버거의 슬롯 조회는 정규화한 복사본이 아니라 실제 명령에 연결된다.
static std::string FormatOperation(const SVMOperation& op)
{
    DebugInstructionFormatContext context;
    context.operation = &op;
    context.operand = [&](int index) {
        const int slot = index == 1 ? op.n1 : index == 2 ? op.n2 : op.n3;
        return ((op.argFlag & (NEOS_ARG_N1_LOCAL >> (index - 1))) ? "S" : "G") + std::to_string(slot);
    };
    context.jumpLabel = [](int) { return std::string(); };
    std::string text;
    Check(FormatDebugOperation(context, text), "typed operation disassembly");
    return text;
}

// 일반 쌍과 반복 점프는 하위 4비트만 다시 쓴다. 원래 위치·반전 비트와 즉값을 포함한 표기를 확인한다.
static void RuntimeGroups(IRuntime* runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "int g=2;int h=5;int calls=0;array<float> data=array<float>(2,3.5);"
        "int Mix(int a,int b){return a*37+b;}int Inc(int x){return x+1;}"
        "int Touch(float x){calls++;return int(x);}"
        "float Delta(float a,float b,float c,float d){return (a-b)+(c-d);}"
        "float DotTerm(float a,float b,float c){return a*b+c;}"
        "export float ProductSum(){return DotTerm(2.5,4,3);}"
        "float xScale=2;float yScale=-3;float zScale=4;"
        "float Dot(float a,float b,float c,float x,float y,float z){return a*x+b*y+c*z;}"
        "float Project(float a,float b,float c){return a*xScale+b*yScale+c*zScale;}"
        "float Mixed(float a,float b,float c){return a*xScale+b*c+c*zScale;}"
        "export float DotLocal(){return Dot(2,3,4,5,6,7);}"
        "export float DotGlobal(){return Project(2,3,4);}"
        "export float DotMixed(){return Mixed(2,3,4);}"
        "export float DotOrder(){return Dot(1e20,-1e20,3,1,1,1);}"
        "export int Locals(){int a=3;int b=4;return Mix(a,b);}"
        "export int Single(){int a=7;return Inc(a);}"
        "export int Globals(){return Mix(g,h);}"
        "int total=0;export int GlobalEnd(){for(int i in 1,h){total+=i;}return total;}"
        "export float Subs(){return Delta(9.5,1.0,5.0,2.0);}"
        "export int SkipOne(){int s=0;for(int i in 0,4){if(i==2)continue;s+=i;}return s;}"
        "export int Ints(){array<int> a=array<int>(3);for(int i in 0,3){a[i]=i;}"
        "int k=1;int s=0;for(int i in 0,3){if(a[i]==k)s+=i+2;}return s;}"
        "export int Equal(){int k=1;int s=0;for(int i in 0,3){int x=7;if(i==k)s+=x;}return s;}"
        "export int Less(){int s=0;for(int i in 0,3){if(float(i)<1.5)s+=i+2;}return s;}"
        "export int Other(){int k=1;int s=0;for(int i in 0,3){if(i!=k)s+=i+2;}"
        "for(int i in 0,3){if(float(i)>1.5)s+=i;}return s;}"
        "export int Flags(){array<bool> a=array<bool>(3,true);a[2]=false;int s=0;"
        "for(int i in 0,3){if(a[i])s+=i+2;}return s;}"
        "export float Two(){int i=0;int j=1;data[j]=4.5;return data[i]-data[j];}"
        "export int Read(){int i=0;return Touch(data[i]);}"
        "export int Bad(){int i=2;return Touch(data[i]);}"
        "export float BadFirst(){int i=2;int j=0;return data[i]-data[j];}\n"
        "export float BadSecond(){int i=0;int j=2;return data[i]-\n"
        "data[j];}\n"
        "export int BadFlag(){array<bool> a=array<bool>(1,true);int i=1;if(a[i])calls++;return calls;}"
        "export int Calls(){return calls;}", checked), "runtime group frontend");
    if (!checked.success) return;
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.sourceName = "runtime-groups.nc";
    desc.includeDebugInfo = debug;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    std::vector<uint8_t> bytes;
    Error error = runtime->CompileToBytecode(desc, bytes);
    Check(error.ok(), "runtime group image: " + error.message);
    if (!error.ok()) return;
    const auto stored = Operations(bytes);
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(program && program->code.size() == stored.size(), "runtime groups keep instruction offsets");
    if (!program) return;
    const int globalEnd = program->FindFunction("GlobalEnd");
    Check(globalEnd >= 0, "global end loop function");
    if (globalEnd >= 0)
    {
        const auto& frame = program->functions[globalEnd];
        Check(frame._localAddCount == 3, "loop needs only the return slot, counter and end");
        const int entry = frame._entryOp;
        const auto& guard = stored[entry + 2];
        const int advance = entry + 2 + guard.n1;
        Check(stored[entry].Code() == OP_MOV_IMM_INT && stored[entry + 1].op == NOP_MOV &&
            guard.Code() == OP_JMP_I64_GE && guard.n2 == stored[entry].n1 && guard.n3 == stored[entry + 1].n1,
            "loop entry checks the two initialized slots directly");
        Check(advance > entry + 2 && advance < frame._endOp && stored[advance].op == NOP_JMP_FOR &&
            stored[advance].n2 == guard.n2 && stored[advance].n3 == guard.n3 &&
            advance + 1 + stored[advance].n1 == entry + 3, "advance reuses the bounds and jumps directly to the body");
        Check(program->code[entry].op == (debug ? NOP_RT_MOVI_L : NOP_RT_CHAIN_MOVI_L_MOVG_JMP_I64_LT),
            "immediate start and global end share the entry jump outside debug mode");
    }
    bool pairs[NEOS_OP_SUB_MASK + 1] = {};
    bool arrayPairs[NOP_MAX] = {};
    int localDots = 0, globalDots = 0;
    bool jump = false, equal = false, less = false;
    for (std::size_t pc = 0; pc < stored.size() && pc < program->code.size(); ++pc)
    {
        const SVMOperation& op = program->code[pc];
        const bool arrayPair = op.op == NOP_RT_PAIR_ARRAY_F64_GET_ARRAY_F64_GET ||
            op.op == NOP_RT_PAIR_ARRAY_BOOL_GET_JMP_FALSE;
        if (!arrayPair && op.op != NOP_RT_PAIR && op.op != NOP_RT_TO_FOR) continue;
        const std::string label = "runtime group at " + std::to_string(pc);
        Check(!debug, label + " disabled for debug images");
        const SVMOperation& original = stored[pc];
        if (arrayPair)
        {
            arrayPairs[op.op] = true;
            Check(op.argFlag == original.argFlag, label + " standalone array pair preserves all flag bits");
        }
        else if (op.op == NOP_RT_PAIR)
        {
            const u8 sub = OperationSubCode(op.Code());
            pairs[sub] = true;
            if (static_cast<PairOp>(sub) == PairOp::F64_DOT3)
            {
                if (op.argFlag & NEOS_ARG_N3_LOCAL) ++localDots;
                else ++globalDots;
            }
            if (static_cast<PairOp>(sub) == PairOp::MOVI_L_JMP_I64_LT)
                Check(pc + 1 < program->code.size() && program->code[pc+1].op == NOP_RT_JMP_I64_LT,
                    label + " immediate pairs with the integer entry comparison");
            if (static_cast<PairOp>(sub) == PairOp::ARRAY_I64_GET_JMP_I64_EQ_TO_FOR)
                Check(pc + 1 < program->code.size() && program->code[pc+1].Code() == OP_RT_JMP_I64_EQ_TO_FOR,
                    label + " integer load pairs only with an equality loop jump");
        }
        else
        {
            jump |= op.Code() == OP_RT_JMP_TO_FOR;
            equal |= op.Code() == OP_RT_JMP_I64_EQ_TO_FOR;
            less |= op.Code() == OP_RT_JMP_F64_LT_TO_FOR;
            const int target = static_cast<int>(pc) + 1 + op.n1;
            Check(target >= 0 && target < static_cast<int>(stored.size()) && stored[target].op == NOP_JMP_FOR,
                label + " jump still targets the loop test");
        }
        SVMOperation restored = op;
        const bool immediate = original.Code() == OP_I64_MUL;
        Check(((op.argFlag ^ original.argFlag) & ~NEOS_OP_SUB_MASK) == 0 &&
            NormalizeRuntimeOp(restored) && restored.op == original.op && restored.argFlag == original.argFlag &&
            restored.n1 == original.n1 && restored.n2 == original.n2 && restored.n3 == (immediate ? 37 : original.n3),
            label + " original operation, flags and operands");
        if (immediate)
            Check(FormatOperation(op).find(", #37") != std::string::npos, label + " multiply immediate");
        else Check(FormatOperation(op) == FormatOperation(original), label + " original disassembly");
    }
    if (!debug)
    {
#define CHECK_RUNTIME_PAIR(NAME, FIRST, SECOND) Check(pairs[static_cast<u8>(PairOp::NAME)], #NAME " pair selected");
        NEOCORE_RUNTIME_PAIRS(CHECK_RUNTIME_PAIR)
#undef CHECK_RUNTIME_PAIR
#define CHECK_ARRAY_PAIR(NAME, FIRST, SECOND) Check(arrayPairs[NOP_RT_PAIR_##NAME], #NAME " pair selected");
        NEOCORE_RUNTIME_ARRAY_PAIRS(CHECK_ARRAY_PAIR)
#undef CHECK_ARRAY_PAIR
        Check(localDots == 1 && globalDots == 1, "group uniform dot operands only");
        Check(jump && equal && less, "all three loop jump subcodes selected");
        // 정의되지 않은 세부 코드를 복원하려 해도 다음 조회에서 다른 명령으로 보이면 안 된다.
        for (eNOperation family : {NOP_RT_PAIR, NOP_RT_TO_FOR})
        {
            SVMOperation invalid = {};
            const OperationCode code = MakeOperation(family, NEOS_OP_SUB_MASK);
            invalid.SetCode(code);
            Check(!NormalizeRuntimeOp(invalid) && invalid.Code() == code, "invalid group remains invalid");
        }
    }

    ProgramHandle handle = runtime->LoadProgram(bytes, &error);
    InstanceHandle instance;
    if (handle) instance = runtime->CreateInstance(handle);
    Check(bool(instance), "runtime group instance: " + error.message);
    if (instance)
    {
        struct Case { const char* name; Outcome expected; };
        const Case cases[] = {
            {"Locals", Int(115)}, {"Single", Int(8)}, {"Globals", Int(79)}, {"GlobalEnd", Int(10)}, {"Subs", Float(11.5)},
            {"SkipOne", Int(4)}, {"Ints", Int(3)}, {"Equal", Int(7)}, {"Less", Int(5)}, {"Other", Int(8)}, {"Flags", Int(5)},
            {"Two", Float(-1.0)}, {"Read", Int(3)}, {"ProductSum", Float(13.0)},
            {"DotLocal", Float(56.0)}, {"DotGlobal", Float(11.0)}, {"DotMixed", Float(32.0)}, {"DotOrder", Float(3.0)}
        };
        for (const Case& c : cases)
            Check(Same(Invoke(runtime, instance, c.name), c.expected), std::string(c.name) + " group result");
        auto controlled = runtime->Call(instance, "DotGlobal");
        Check(controlled.timeout(1000).invoke() == RunStatus::Completed && controlled.retFloat() == 11.0,
            "controlled execution visits every product and sum");
        const Outcome bad = Invoke(runtime, instance, "Bad");
        Check(bad.status == RunStatus::Failed && bad.text.find("array index out of range on read") == 0,
            "paired array read fails before call");
        struct Fault { const char* name; eNOperation first, pair; int offset, line; };
        const Fault faults[] = {
            {"BadFirst", NOP_ARRAY_F64_GET, NOP_RT_PAIR_ARRAY_F64_GET_ARRAY_F64_GET, 0, 1},
            {"BadSecond", NOP_ARRAY_F64_GET, NOP_RT_PAIR_ARRAY_F64_GET_ARRAY_F64_GET, 1, 3},
            {"BadFlag", NOP_ARRAY_BOOL_GET, NOP_RT_PAIR_ARRAY_BOOL_GET_JMP_FALSE, 0, 4}
        };
        for (const Fault& f : faults)
        {
            const std::string label = std::string(f.name) + (debug ? " debug" : " normal");
            const int function = program->FindFunction(f.name);
            Check(function >= 0, label + " export");
            if (function < 0) continue;
            std::size_t pc = program->functions[function]._entryOp;
            while (pc < stored.size() && stored[pc].op != f.first && stored[pc].op != NOP_RETURN) ++pc;
            Check(pc + 1 < program->code.size() && program->code[pc].op == (debug ? f.first : f.pair),
                label + " array read opcode");
            auto call = runtime->Call(instance, f.name);
            Check(call.invoke() == RunStatus::Failed, label + " index error");
            const Error failure = call.error();
            Check(failure.message.find("array index out of range on read") == 0 && !failure.stackTrace.empty() &&
                failure.stackTrace.front().instruction == static_cast<int>(pc) + f.offset, label + " failing instruction");
            if (debug) Check(failure.line == f.line, label + " failing source line");
        }
        Check(Same(Invoke(runtime, instance, "Calls"), Int(1)), "failed array reads skip subsequent calls");
        runtime->DestroyInstance(instance);
    }
    if (handle) runtime->DestroyProgram(handle);
    program->Release();
}

static void InlineCalls(IRuntime* runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    std::string source = R"(
        float scale = 2.0;
        bool enabled = true;
        array<int> data = array<int>(3, 9);
        list<int> indices = [0, 1, 5];
        export int Inc(int x) { return x+7; }
        export float Sum(float x, float y, float a, float b) {
            float dx=x-a; float dy=y-b; return dx*dx+dy*dy;
        }
        export float Scaled(float x) { float s=scale<=0.0 ? 1.0 : scale; return x/s+0.25; }
        export bool Valid(int i) { return enabled && data[indices[i]] == 9; }
        export int Div(int x) { return 20/x; }
        export int Recur(int n) { if (n<=0) return n; return Recur(n-1)+1; }
        export int Owned(string s) { return s.len(); }
        export int Safe() { if (Valid(1)) return Div(2); return -1; }
        export bool BadRead() { return Valid(2); }
        export bool BadIndex() { return Valid(-1); }
        export int BadDivide() { return Div(0); }
        export float Geometry() { return Scaled(Sum(3.0,4.0,0.0,0.0)); }
        export int Slow() { return Recur(5)+Owned("abc"); }
        export bool Skip() { enabled=false; bool v=Valid(-1); enabled=true; return v; }
        export int Many() { int n=0;
    )";
    for (int i=0;i<40;++i) source += "n=Inc(n);";
    source += "return n;}";
    Check(NeoCore::CompileStaticSource(source,checked), "inline call frontend");
    if (!checked.success) { std::fprintf(stderr, "%s\n",checked.errorMessage.c_str()); return; }
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.sourceName = "inline-calls.nc";
    desc.includeDebugInfo = debug;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    std::vector<uint8_t> bytes;
    Error error = runtime->CompileToBytecode(desc,bytes);
    Check(error.ok(), "inline call image: "+error.message);
    if (!error.ok()) return;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(),static_cast<int>(bytes.size()));
    Check(program && program->inlineCode.empty()==debug, "only non-debug images expand calls");
    if (!program) return;
    const auto original = Operations(bytes);
    int expanded = 0, ordinary = 0;
    for (std::size_t pc=0; pc<program->code.size(); ++pc)
    {
        auto op=program->code[pc];
        if (op.op!=NOP_CALL_L) continue;
        Check(op.n23==original[pc].n23 && op.n1==original[pc].n1, "inline keeps target and destination");
        const bool inlined=op.InlineOffset()!=0;
        if (op.n23==program->FindFunction("Inc")) { if(inlined) ++expanded; else ++ordinary; }
        else
        {
            const bool safe=op.n23!=program->FindFunction("Owned") && op.n23!=program->FindFunction("Recur");
            Check(inlined==(!debug && safe),"scalar inline selection at "+std::to_string(pc));
        }
        if (inlined)
            Check(NormalizeRuntimeOp(op) && op.Code()==NOP_CALL_L && op.argFlag==NEOS_ARG_N1_LOCAL,
                "inline flags restore the local call");
    }
    Check(ordinary>0 && expanded+ordinary==40 && (debug ? expanded==0 : expanded>16),
        "inline expansion is bounded and later calls remain valid");
    ProgramHandle handle=runtime->LoadProgram(bytes,&error);
    InstanceHandle instance;
    if (handle) instance=runtime->CreateInstance(handle);
    Check(bool(instance), "inline call instance: "+error.message);
    if (instance)
    {
        Check(Same(Invoke(runtime,instance,"Geometry"),Float(12.75)), "inline multiple float inputs and branch");
        Check(Same(Invoke(runtime,instance,"Many"),Int(280)), "inline paired and ordinary calls");
        Check(Same(Invoke(runtime,instance,"Slow"),Int(8)), "recursive and owned calls");
        Check(Same(Invoke(runtime,instance,"Safe"),Int(10)), "inline list and array reads");
        Check(Same(Invoke(runtime,instance,"Skip"),Bool(false)), "short circuit skips invalid load");
        for (const char* name : {"BadIndex","BadRead","BadDivide"})
        {
            auto fast=runtime->Call(instance,name);
            Check(fast.invoke()==RunStatus::Failed, std::string(name)+" inline fault");
            const Error a=fast.error();
            auto controlled=runtime->Call(instance,name);
            Check(controlled.timeout(1000).invoke()==RunStatus::Failed, std::string(name)+" controlled fault");
            const Error b=controlled.error();
            Check(a.message==b.message && a.stackTrace.size()==2 && b.stackTrace.size()==2 &&
                a.stackTrace[0].instruction==b.stackTrace[0].instruction &&
                a.stackTrace[1].instruction==b.stackTrace[1].instruction,
                std::string(name)+" original callee and caller locations");
            Check(Same(Invoke(runtime,instance,"Geometry"),Float(12.75)), "inline after error recovery");
        }
        runtime->DestroyInstance(instance);
    }
    if(handle) runtime->DestroyProgram(handle);
    program->Release();
}

// 첫 읽기가 색인 칸을 직접 덮는 유효한 이미지를 만든다. 둘째 읽기는 바뀐 색인으로 다시 조회해야 한다.
static void RowPairIndexAlias(IRuntime* runtime, std::vector<uint8_t> bytes, std::size_t pc, bool debug)
{
    SVMOperation ops[3];
    std::memcpy(ops, bytes.data() + sizeof(SNeoVMHeader) + pc * sizeof(SVMOperation), sizeof(ops));
    if (ops[0].op != NOP_ROW_LOAD || ops[1].op != NOP_ROW_LOAD || ops[0].n3 != ops[1].n3 ||
        ops[2].Code() != OP_I64_ADD || ops[2].n2 != ops[0].n1)
    {
        Check(false, "row alias fixture has two loads followed by an addition");
        return;
    }
    ops[0].n1 = ops[2].n2 = ops[0].n3;
    std::memcpy(bytes.data() + sizeof(SNeoVMHeader) + pc * sizeof(SVMOperation), ops, sizeof(ops));
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(program && program->code[pc].op == (debug ? NOP_ROW_LOAD : NOP_RT_PAIR_ROW_LOAD_ROW_LOAD),
        "overwritten index prevents same-row reuse");
    if (program) program->Release();
    Error error;
    ProgramHandle handle = runtime->LoadProgram(bytes, &error);
    Check(bool(handle), "row alias image: " + error.message);
    if (!handle) return;
    InstanceHandle instance = runtime->CreateInstance(handle);
    Check(bool(instance), "row alias instance");
    if (instance)
    {
        Check(Same(Invoke(runtime, instance, "SameRow"), Int(23)), "second load uses row 1 after replacing index 0");
        runtime->DestroyInstance(instance);
    }
    runtime->DestroyProgram(handle);
}

// 같은 저장 이미지를 기준으로 디버그 실행은 명령별 정지 위치를, 일반 실행은 쌍의 종류와 실패한 명령 위치를 확인한다.
static void RowPairs(IRuntime* runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "struct Row{int next;int value;float weight;bool active;};"
        "list<Row> rows=[Row(1,11,2.5,true),Row(0,22,1.5,false)];"
        "int calls=0;int Touch(int x){calls++;return x;}int Mix(int x,float y){return x*10+int(y);}"
        "export int SameRow(){int i=0;return rows[i].next+rows[i].value;}"
        "export int Different(){int i=0;int j=1;return rows[i].next+rows[j].value;}"
        "export int Other(){list<Row> other=[Row(0,33,0.0,false)];int i=0;return rows[i].next+other[i].value;}"
        "export int Arguments(){int i=0;return Mix(rows[i].value,rows[i].weight);}"
        "export int Single(){int i=1;return Touch(rows[i].value);}"
        "export int Skip(){int s=0;int k=0;for(int i in 0,2){if(rows[i].next==k)s+=i;}return s;}"
        "export int Flags(){int s=0;for(int i in 0,2){if(rows[i].active)s+=i+1;}return s;}"
        "export int Store(){bool b=true;int i=0;rows[i].active=b;if(b)return 1;return 0;}"
        "export int BadFirst(){int i=-1;int j=0;return rows[i].next+rows[j].value;}\n"
        "export int BadSecond(){int i=0;int j=2;return rows[i].next+\n"
        "rows[j].value;}\n"
        "export int BadCall(){int i=2;return Touch(rows[i].value);}"
        "export int BadFlag(){int i=2;if(rows[i].active)return 1;return 0;}"
        "export int BadSkip(){int k=1;int s=0;for(int i in 2,3){if(rows[i].next==k)s+=i;}return s;}"
        "export int Calls(){return calls;}", checked), "row pair frontend");
    if (!checked.success) return;
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.sourceName = "row-pairs.nc";
    desc.includeDebugInfo = debug;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    std::vector<uint8_t> bytes;
    Error error = runtime->CompileToBytecode(desc, bytes);
    Check(error.ok(), "row pair image: " + error.message);
    if (!error.ok()) return;
    const auto stored = Operations(bytes);
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    ProgramHandle handle = runtime->LoadProgram(bytes, &error);
    InstanceHandle instance;
    if (handle) instance = runtime->CreateInstance(handle);
    Check(program && instance, "row pair load and instance: " + error.message);
    if (program && instance)
    {
        struct Case { const char* name; eNOperation pair; int result; int fault; };
        const Case cases[] = {
            {"SameRow", NOP_RT_PAIR_ROW_LOAD_SAME_ROW, 12, -1},
            {"Different", NOP_RT_PAIR_ROW_LOAD_ROW_LOAD, 23, -1},
            {"Other", NOP_RT_PAIR_ROW_LOAD_ROW_LOAD, 34, -1},
            {"Arguments", NOP_RT_PAIR_ROW_LOAD_SAME_ROW, 112, -1},
            {"Single", NOP_RT_PAIR_ROW_LOAD_CALL_L, 22, -1},
            {"Skip", NOP_RT_PAIR_ROW_LOAD_JMP_I64_EQ_TO_FOR, 1, -1},
            {"Flags", NOP_RT_PAIR_ROW_BOOL_LOAD_JMP_FALSE, 1, -1},
            {"Store", NOP_ROW_BOOL, 1, -1},
            {"BadFirst", NOP_RT_PAIR_ROW_LOAD_ROW_LOAD, 0, 0},
            {"BadSecond", NOP_RT_PAIR_ROW_LOAD_ROW_LOAD, 0, 1},
            {"BadCall", NOP_RT_PAIR_ROW_LOAD_CALL_L, 0, 0},
            {"BadFlag", NOP_RT_PAIR_ROW_BOOL_LOAD_JMP_FALSE, 0, 0},
            {"BadSkip", NOP_RT_PAIR_ROW_LOAD_JMP_I64_EQ_TO_FOR, 0, 0}
        };
        for (const Case& c : cases)
        {
            const std::string label = std::string(c.name) + (debug ? " debug" : " normal");
            const int function = program->FindFunction(c.name);
            Check(function >= 0, label + " export");
            if (function < 0) continue;
            std::size_t pc = program->functions[function]._entryOp;
            while (pc < stored.size() && !IsRowOperation(stored[pc].op) && stored[pc].op != NOP_RETURN) ++pc;
            if (pc + 2 >= stored.size() || !IsRowOperation(stored[pc].op))
            {
                Check(false, label + " row instruction");
                continue;
            }
            const SVMOperation& op = program->code[pc];
            Check(op.op == (debug ? stored[pc].op : c.pair), label + " runtime opcode");
            Check(FormatOperation(op) == FormatOperation(stored[pc]), label + " original disassembly");
            if (c.pair == NOP_ROW_BOOL)
                Check((op.argFlag & ROW_BOOL_STORE) && stored[pc+1].op == NOP_JMP_FALSE, "bool store before jump stays separate");
            if (c.fault < 0)
                Check(Same(Invoke(runtime, instance, c.name), Int(c.result)), label + " result");
            else
            {
                auto call = runtime->Call(instance, c.name);
                Check(call.invoke() == RunStatus::Failed, label + " index error");
                const Error failure = call.error();
                Check(failure.message.find("list index out of range on read") == 0 && !failure.stackTrace.empty() &&
                    failure.stackTrace.front().instruction == static_cast<int>(pc) + c.fault, label + " failing instruction");
                if (debug && c.fault == 1) Check(failure.line == 3, label + " second load source line");
            }
            if (std::strcmp(c.name, "SameRow") == 0) RowPairIndexAlias(runtime, bytes, pc, debug);
        }
        Check(Same(Invoke(runtime, instance, "Calls"), Int(1)), "failed row load skips the paired call");
    }
    if (instance) runtime->DestroyInstance(instance);
    if (handle) runtime->DestroyProgram(handle);
    if (program) program->Release();
}

// -32768은 부호를 바꾸면 16비트에 들어가지 않으므로 원래 상수 슬롯을 읽는다.
static void ImmediateSubtraction(IRuntime* runtime, bool debug)
{
    for (int value : {-32768, -32767, 7, 32767, 32768})
    {
        const std::string source = "const int delta=" + std::to_string(value) +
            ";export int Sub(int x){return x-delta;}export int Probe(){return Sub(8);}";
        const std::string label = "subtract literal " + std::to_string(value);
        Compare(runtime, source, Int(8 - value), nullptr, 0, debug, label);
        NeoCore::StaticCompileResult checked;
        Check(NeoCore::CompileStaticSource(source, checked), label + " frontend");
        if (!checked.success) continue;
        CompileDesc desc;
        desc.source = checked.loweredSource;
        desc.sourceName = "subtract.nc";
        desc.includeDebugInfo = debug;
        desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
        desc.coreTypedIR = &checked.typedIR;
        std::vector<uint8_t> bytes;
        Check(runtime->CompileToBytecode(desc, bytes).ok(), label + " image");
        const auto stored = Operations(bytes);
        Check(CountTyped(stored, OP_I64_SUB) == 1, label + " stored subtraction");
        CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
        Check(program && program->code.size() == stored.size(), label + " loaded");
        if (!program) continue;
        for (std::size_t i = 0; i < stored.size() && i < program->code.size(); ++i)
        {
            if (stored[i].Code() != OP_I64_SUB) continue;
            const SVMOperation& op = program->code[i];
            if (value >= -32767 && value <= 32767)
            {
                Check(op.op == NOP_RT_I64_ADD_IMM && op.n3 == -value, label + " negated immediate");
                Check(FormatOperation(op).find("I64_SUB ") == 0 &&
                    FormatOperation(op).find(", #" + std::to_string(value)) != std::string::npos, label + " original text");
            }
            else Check(op.op == NOP_RT_I64_SUB && op.n3 == stored[i].n3, label + " constant slot");
        }
        program->Release();
    }
}

// 반전과 입력 교환은 실행할 때만 적용하고 디버거는 원래의 비교식과 분기 방향을 보여야 한다.
static void CheckComparisonDispatch(const std::vector<uint8_t>& bytes, std::size_t index,
    const SVMOperation& stored, OperationCode relation, bool branch, bool immediate, const std::string& label)
{
    struct Mapping { OperationCode relation; eNOperation value, jump, literal; };
    const Mapping mappings[] = {
        {OP_I64_NE, NOP_RT_I64_EQ, NOP_RT_JMP_I64_EQ, NOP_RT_JMP_I64_EQ_IMM},
        {OP_I64_GT, NOP_RT_I64_LE, NOP_RT_JMP_I64_LE, NOP_RT_JMP_I64_LE_IMM},
        {OP_I64_GE, NOP_RT_I64_LT, NOP_RT_JMP_I64_LT, NOP_RT_JMP_I64_LT_IMM},
        {OP_F64_NE, NOP_RT_F64_EQ, NOP_RT_JMP_F64_EQ, NOP_NONE},
        {OP_F64_GT, NOP_RT_F64_LT, NOP_RT_JMP_F64_LT, NOP_NONE},
        {OP_F64_GE, NOP_RT_F64_LE, NOP_RT_JMP_F64_LE, NOP_NONE}
    };
    for (const auto& mapping : mappings)
    {
        if (mapping.relation != relation) continue;
        std::string error;
        CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()), &error);
        Check(program && index < program->code.size(), label + " comparison dispatch: " + error);
        if (!program) return;
        if (index < program->code.size())
        {
            SVMOperation op = program->code[index];
            const eNOperation expected = immediate ? mapping.literal : branch ? mapping.jump : mapping.value;
            const bool reversed = relation == OP_F64_GT || relation == OP_F64_GE;
            Check(op.op == expected && (((op.argFlag ^ stored.argFlag) & NEOS_OP_COMPARE_INVERT) == 0) == reversed,
                label + " only complemented comparisons toggle the inversion flag");
            if (reversed)
            {
                Check(op.n2 == stored.n3 && op.n3 == stored.n2 &&
                    ((op.argFlag & NEOS_ARG_N2_LOCAL) != 0) == ((stored.argFlag & NEOS_ARG_N3_LOCAL) != 0) &&
                    ((op.argFlag & NEOS_ARG_N3_LOCAL) != 0) == ((stored.argFlag & NEOS_ARG_N2_LOCAL) != 0),
                    label + " operands swap with their location flags");
                Check(FormatOperation(op) == FormatOperation(stored), label + " original comparison text");
            }
            // 즉값은 상수 슬롯 번호 대신 실제 값이 n3에 남는다.
            Check(NormalizeRuntimeOp(op) && op.argFlag == stored.argFlag && op.op == stored.op &&
                op.n1 == stored.n1 && op.n2 == stored.n2 && op.n3 == (immediate ? 7 : stored.n3),
                label + " debugger recovers original comparison and operands");
        }
        program->Release();
        return;
    }
}

static void ComparisonShapes(IRuntime* runtime, bool debug)
{
    struct Shape { const char* type; const char* relation; OperationCode op; bool inverted; };
    const Shape shapes[] = {
        {"int", "==", OP_I64_EQ, false}, {"int", "!=", OP_I64_NE, false},
        {"int", "<", OP_I64_LT, false}, {"int", "<=", OP_I64_LE, false},
        {"int", ">", OP_I64_GT, false}, {"int", ">=", OP_I64_GE, false},
        {"float", "==", OP_F64_EQ, false}, {"float", "!=", OP_F64_NE, false},
        {"float", "<", OP_F64_LT, false}, {"float", "<=", OP_F64_LE, false},
        {"float", ">", OP_F64_GT, false}, {"float", ">=", OP_F64_GE, false}
    };
    for (const auto& shape : shapes)
    {
        const TypedOpInfo* valueInfo = GetTypedOpInfo(shape.op);
        Check(valueInfo && valueInfo->comparison && !valueInfo->jump && valueInfo->writes == 1,
            "comparison result descriptor writes bool destination");
        if (!valueInfo) continue;
        const TypedOpInfo* jumpInfo = GetTypedOpInfo(valueInfo->branchOp);
        Check(jumpInfo && jumpInfo->comparison && jumpInfo->jump && jumpInfo->slots == 6 && jumpInfo->writes == 0,
            "comparison branch descriptor treats n1 as offset");
        if (!jumpInfo) continue;

        const bool floating = std::strcmp(shape.type, "float") == 0;
        Check(PrimaryOperation(shape.op) == NOP_NUM_COMPARE &&
            PrimaryOperation(valueInfo->branchOp) == NOP_JMP_NUM_COMPARE &&
            OperationSubCode(shape.op) == OperationSubCode(valueInfo->branchOp) &&
            ((OperationSubCode(shape.op) & NUM_COMPARE_FLOAT) != 0) == floating,
            "value and branch use matching numeric comparison sub-operations");
        const int forms = !floating || shape.op == OP_F64_GT || shape.op == OP_F64_GE ? 8 : 6;
        for (int form = 0; form < forms; ++form)
        {
            const bool branch = form >= 2;
            const bool immediate = form >= 6 && !floating;
            const bool negated = form == 1 || form == 3 || form == 7;
            const std::string label = std::string(shape.type) + " " + shape.relation +
                " form=" + std::to_string(form) + " debug=" + std::to_string(debug);
            std::string condition = "a" + std::string(shape.relation) + (form < 6 ? "b" : immediate ? "7" : "7.0");
            if (negated) condition = "!(" + condition + ")";
            else if (form == 4) condition = "!!(" + condition + ")";
            std::string source = "export " + std::string(branch ? "int" : "bool") + " Probe(" +
                shape.type + " a," + shape.type + " b){";
            if (!branch) source += "return " + condition + ";}";
            else if (form == 5) source += "while(" + condition + "){return 1;}return 0;}";
            else source += "if(" + condition + ")return 1;return 0;}";

            NeoCore::StaticCompileResult checked;
            Check(NeoCore::CompileStaticSource(source, checked), "comparison shape frontend");
            if (!checked.success) continue;
            CompileDesc desc;
            desc.source = checked.loweredSource;
            desc.sourceName = "comparison-shape.nc";
            desc.includeDebugInfo = debug;
            desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
            desc.coreTypedIR = &checked.typedIR;
            std::vector<uint8_t> bytes;
            const Error error = runtime->CompileToBytecode(desc, bytes);
            Check(error.ok(), std::string("comparison shape image: ") + error.message);
            if (!error.ok()) continue;
            const auto operations = Operations(bytes);
            const OperationCode expected = branch ? valueInfo->branchOp : shape.op;
            Check(CountTyped(operations, expected) == 1 && CountTyped(operations) == 1,
                label + " comparison executes as one typed value or fused branch" + DescribeOperations(operations));
            int booleanBranches = 0;
            for (const auto& operation : operations)
                if (operation.Code() == NOP_JMP_FALSE || operation.Code() == NOP_JMP_TRUE) ++booleanBranches;
            Check(booleanBranches == 0, "direct numeric condition has no bool-result branch");

            Error loadError;
            ProgramHandle loaded = runtime->LoadProgram(bytes, &loadError);
            Check(bool(loaded) && loadError.ok(), "typed comparison image accepted");
            if (loaded) runtime->DestroyProgram(loaded);
            for (std::size_t index = 0; index < operations.size(); ++index)
            {
                if (operations[index].Code() != expected) continue;
                CheckComparisonDispatch(bytes, index, operations[index], shape.op, branch, immediate, label);
                const bool invert = (operations[index].argFlag & NEOS_OP_COMPARE_INVERT) != 0;
                // if는 거짓일 때 건너뛰고, while의 뒤쪽 비교는 참일 때 본문으로 돌아간다.
                const bool jumpWhenFalse = branch && form != 5;
                Check(invert == (shape.inverted != (negated != jumpWhenFalse)),
                    label + " branch inversion preserves comparison including unordered values" + DescribeOperations(operations));
                // 비교 조건 6과 7은 두 타입 모두 비어 있다. 타입만 바꾸면 입력 슬롯과 맞지 않는다.
                for (int change = 0; change < (branch ? 7 : 5); ++change)
                {
                    std::vector<SVMOperation> altered = operations;
                    if (change == 0) altered[index].argFlag |= NUM_COMPARE_RELATION_MASK;
                    else if (change == 1)
                    {
                        altered[index].argFlag |= NEOS_ARG_N2_LOCAL;
                        altered[index].n2 = 32767;
                    }
                    else if (change == 2)
                    {
                        if (branch) altered[index].argFlag |= NEOS_ARG_N1_LOCAL;
                        else
                        {
                            altered[index].argFlag &= ~NEOS_ARG_N1_LOCAL;
                            altered[index].n1 = 0;
                        }
                    }
                    else if (change == 3) altered[index].SetCode(MakeOperation(altered[index].op, (floating ? 8u : 0u) | 6u));
                    else if (change == 4) altered[index].argFlag ^= NUM_COMPARE_FLOAT;
                    else altered[index].n1 = change == 5 ? 32767 : -32768;
                    std::vector<uint8_t> malformed = bytes;
                    std::memcpy(malformed.data() + sizeof(SNeoVMHeader), altered.data(),
                        altered.size() * sizeof(SVMOperation));
                    Error rejected;
                    ProgramHandle invalid = runtime->LoadProgram(malformed, &rejected);
                    Check(!invalid && !rejected.ok(), label + " rejects malformed comparison " + std::to_string(change));
                    if (invalid) runtime->DestroyProgram(invalid);
                }
                break;
            }
        }
    }

    const char* genericSources[] = {
        "export bool Probe(bool a,bool b){return a==b;}",
        "export bool Probe(string a,string b){return a<b;}",
        "export bool Probe(list<int> a,list<int> b){return a==null||null!=b;}"
    };
    for (const char* source : genericSources)
    {
        NeoCore::StaticCompileResult checked;
        Check(NeoCore::CompileStaticSource(source, checked), "generic comparison shape frontend");
        if (!checked.success) continue;
        CompileDesc desc;
        desc.source = checked.loweredSource;
        desc.sourceName = "generic-comparison.nc";
        desc.includeDebugInfo = debug;
        desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
        desc.coreTypedIR = &checked.typedIR;
        std::vector<uint8_t> image;
        const Error error = runtime->CompileToBytecode(desc, image);
        Check(error.ok() && CountTyped(Operations(image)) == 0,
            "bool, string and collection null comparisons retain generic operations");
    }

    struct RangeShape { const char* condition; bool fused; };
    const RangeShape ranges[] = {
        {"x>=lo&&x<=hi", true}, {"x<lo||x>hi", true},
        {"!(x<lo)&&!(x>hi)", false}, {"!(x>=lo)||!(x<=hi)", false},
        {"!(x<lo)&&x<=hi", false}, {"x>=lo&&!(x>hi)", false}
    };
    for (const auto& range : ranges)
    {
        const std::string source = "export int Probe(float x,float lo,float hi){if(" +
            std::string(range.condition) + ")return 1;return 0;}";
        NeoCore::StaticCompileResult checked;
        Check(NeoCore::CompileStaticSource(source, checked), "range shape frontend");
        if (!checked.success) continue;
        CompileDesc desc;
        desc.source = checked.loweredSource;
        desc.sourceName = "range-comparison.nc";
        desc.includeDebugInfo = debug;
        desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
        desc.coreTypedIR = &checked.typedIR;
        std::vector<uint8_t> image;
        const Error error = runtime->CompileToBytecode(desc, image);
        Check(error.ok(), "range shape image");
        int rangesFound = 0;
        int typedBranches = 0;
        const auto operations = Operations(image);
        for (const auto& operation : operations)
        {
            if (operation.Code() == OP_JMP_RANGE_INSIDE || operation.Code() == OP_JMP_RANGE_OUTSIDE)
                ++rangesFound;
            const TypedOpInfo* info = GetTypedOpInfo(operation.Code());
            if (info && info->comparison && info->jump) ++typedBranches;
        }
        Check(range.fused ? rangesFound == 1 && typedBranches == 0 : rangesFound == 0 && typedBranches == 2,
            std::string(range.condition) + " debug=" + std::to_string(debug) +
            " ordinary ranges fuse while source-negated bounds retain IEEE-safe branches: ranges=" +
            std::to_string(rangesFound) + " typedBranches=" + std::to_string(typedBranches) + DescribeOperations(operations));
    }
}

// 숫자·참조는 고정 슬롯을 따로 쓴다. 타입을 바꾸는 백엔드 입력은 실행 전에 거부한다.
static void ReferenceCleanup(IRuntime* runtime, bool debug)
{
    for (bool image : {false, true})
    {
        const std::string source = "export int Probe(){float a=1.5;float b=6.8;int last=0;"
            "for(int i in int(a),int(b)){last=i;}return last;}export int Recovery(){return 29;}";
        Check(Same(RunChecked(runtime, source, debug, image, "typed range bounds"), Int(5)),
            "explicit range bounds convert variable begin and end");
    }
    Compare(runtime, "int g=0x7F;export int Probe(){return g;}", Int(127), nullptr, 0, debug, "hexadecimal global initializer");

    // 타입 정보는 유지한 채 잘못된 숫자 쓰기를 넣어 저장형 검사를 확인한다.
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource("export int Probe(){list<int> cell=[3];return cell[0];}", checked),
        "slot conflict fixture");
    std::string conflicting = checked.loweredSource;
    const auto at = conflicting.find("return ");
    const auto declaration = conflicting.find("var ");
    const auto assignment = conflicting.find('=', declaration);
    if (at == std::string::npos || declaration == std::string::npos || assignment >= at)
    {
        Check(false, "slot conflict fixture markers");
        return;
    }
    const std::string cell = conflicting.substr(declaration + 4, assignment - declaration - 4);
    conflicting.insert(at, cell + "=" + checked.backendIntrinsicPrefix + "iadd_L1(7,2);");
    CompileDesc invalid;
    invalid.source = conflicting;
    invalid.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    invalid.coreTypedIR = &checked.typedIR;
    invalid.includeDebugInfo = debug;
    std::vector<uint8_t> rejected;
    const Error invalidError = runtime->CompileToBytecode(invalid, rejected);
    Check(!invalidError.ok() && invalidError.message.find("conflicting compiler slot types") != std::string::npos,
        "reference-to-numeric slot reuse is rejected before execution: " + invalidError.message);

    struct Cleanup { const char* label; const char* declarations; const char* expression; Outcome expected; };
    const Cleanup cases[] = {
        {"iadd", "int a=7;int b=2;", "a+b", Int(12)}, {"isub", "int a=7;int b=2;", "a-b", Int(8)},
        {"imul", "int a=7;int b=2;", "a*b", Int(17)}, {"idiv", "int a=7;int b=2;", "a/b", Int(6)},
        {"fadd", "float a=7;float b=2;", "a+b", Float(12.0)}, {"fsub", "float a=7;float b=2;", "a-b", Float(8.0)},
        {"fmul", "float a=7;float b=2;", "a*b", Float(17.0)}, {"fdiv", "float a=7;float b=2;", "a/b", Float(6.5)},
        {"ineg", "int a=7;", "-a", Int(-4)}, {"fneg", "float a=7;", "-a", Float(-4.0)},
        {"itof", "int a=7;", "float(a)", Float(10.0)}, {"ftoi", "float a=7.9;", "int(a)", Int(10)}
    };
    for (const auto& item : cases)
    {
        const std::string type = item.expected.type == ValueType::Float ? "float" : "int";
        const std::string source = "export " + type + " Probe(){" + item.declarations +
            "list<int> cell=[3];list<int> witness=cell;" + type + " value=0;"
            "for(int i in 0,32){cell=[i];value=" + item.expression +
            ";}return value+witness[0];}export int Recovery(){return 29;}";
        const auto before = NeoCore::GetAllocationStats();
        const Outcome result = RunChecked(runtime, source, debug, true, item.label);
        const auto after = NeoCore::GetAllocationStats();
        Check(Same(result, item.expected), std::string(item.label) + " fixed numeric destination and retained alias");
        Check(before.lists == after.lists && before.maps == after.maps && before.arrays == after.arrays &&
            before.closures == after.closures,
            std::string(item.label) + " overwritten references are released");
    }

    struct CompareCleanup { const char* suffix; bool expected; };
    const CompareCleanup comparisons[] = {
        {"ieq", false}, {"ine", true}, {"ilt", false}, {"ile", false}, {"igt", true}, {"ige", true},
        {"feq", false}, {"fne", true}, {"flt", false}, {"fle", false}, {"fgt", true}, {"fge", true}
    };
    for (const auto& item : comparisons)
    {
        const std::string type = item.suffix[0] == 'i' ? "int" : "float";
        const std::string op(item.suffix + 1);
        const std::string compare = op == "eq" ? "==" : op == "ne" ? "!=" : op == "lt" ? "<" :
            op == "le" ? "<=" : op == "gt" ? ">" : ">=";
        const std::string source = "list<int> witness=[3];export bool Probe(){" + type + " a=3;" + type + " b=2;"
            "list<int> cell=[3];witness=cell;bool value=false;for(int i in 0,32){cell=[i];value=a" +
            compare + "b;}return value;}export int Recovery(){return witness[0]+26;}";
        const auto before = NeoCore::GetAllocationStats();
        const Outcome result = RunChecked(runtime, source, debug, true, item.suffix);
        const auto after = NeoCore::GetAllocationStats();
        Check(Same(result, Bool(item.expected)), std::string(item.suffix) + " stores bool separately from references");
        Check(before.lists == after.lists, std::string(item.suffix) + " comparison releases overwritten references");
    }

    // 나눗셈 실패는 소유 지역을 정리하고 별도 숫자 전역의 이전 값을 보존한다.
    for (bool overflow : {false, true})
    {
        const std::string a = overflow ? "-9223372036854775808" : "7";
        const std::string b = overflow ? "-1" : "0";
        const std::string source = "list<int> witness=[29];int value=29;export int Probe(){list<int> cell=witness;int a=" + a +
            ";int b=" + b + ";value=a/b;return 0;}"
            "export int Recovery(){if(value!=29)return 0;return witness[0];}";
        const auto before = NeoCore::GetAllocationStats();
        const Outcome result = RunChecked(runtime, source, debug, true, "division preserves destination");
        const auto after = NeoCore::GetAllocationStats();
        const char* reason = overflow ? "integer division overflow" : "integer division by zero";
        Check(result.valid && result.status == RunStatus::Failed && result.text.find(reason) == 0,
            "failed typed division preserves numeric destination");
        Check(before.lists == after.lists, "failed typed division releases references on final destruction");
    }
}

static void StringAccumulationShapes(IRuntime* runtime, bool debug)
{
    // 결과만 같고 반복마다 긴 접두사를 복사하는 회귀를 명령의 입출력 슬롯으로 구분한다.
    const char* source = R"NC(
import math;
string g="";
string Name(){return "n";}
export string Probe(list<string> parts, int i, string a){
    string s="";
    s=s..a..(i%10).."x";
    s=s..(parts[i]..",");
    g=g..a.upper();
    g=g..math.fixed(i*0.25,1);
    g=g..a.len();
    g=g..Name();
    return s;
}
)NC";
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), "concat shape frontend: " + checked.errorMessage);
    if (!checked.success) return;
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    desc.includeDebugInfo = debug;
    std::vector<uint8_t> bytes;
    Check(runtime->CompileToBytecode(desc, bytes).ok(), "concat shape image");
    const auto ops = Operations(bytes);
    int local = 0, global = 0, snapshots = 0;
    for (std::size_t i = 0; i < ops.size(); ++i)
    {
        const auto& op = ops[i];
        if (op.op != NOP_STR_ADD) continue;
        if (op.n1 == op.n2 && bool(op.argFlag & NEOS_ARG_N1_LOCAL) == bool(op.argFlag & NEOS_ARG_N2_LOCAL))
        {
            if (op.argFlag & NEOS_ARG_N1_LOCAL) ++local;
            else ++global;
        }
        if (!(op.argFlag & NEOS_OP_CONCAT_SNAPSHOT)) continue;
        ++snapshots;
        auto invalid = bytes;
        SVMOperation changed = op;
        changed.argFlag &= ~NEOS_ARG_N2_LOCAL;
        changed.n2 = changed.n1;
        std::memcpy(invalid.data() + sizeof(SNeoVMHeader) + i * sizeof(op), &changed, sizeof(op));
        Error error;
        auto program = runtime->LoadProgram(invalid, &error);
        Check(!program && !error.ok(), "concat snapshot cannot consume a global");
        if (program) runtime->DestroyProgram(program);
    }
    Check(local == 2, "computed and nested suffixes append once each");
    Check(global == 3 && snapshots == 1, "only the script call preserves the global");
}

static void StringAccumulation(bool debug, bool jit)
{
    using NeoCore::Program;
    const char* source = R"NC(
import math;
enum Step { Ready, Done };
struct Row { string name; int score; };
string g="";
string Name(int i){return "abc";}
string Change(){g="X";return "b";}
int Index(){g="Y";return 0;}
string Echo(){return g;}
export string Branch(){
    string s=""; string a="abc";
    for(int i in 0,64){if(i>0)s=s..",";s=s..a.."x";}
    return s;
}
export string Reads(){
    list<string> parts=["ab"]; map<string,string> m={"k":"c"};
    Step step=Step.Ready; Vector3 v=Vector3(1,2,3);
    string s="";
    for(int i in 0,64){s=s..parts[0];s=s..m["k"];s=s..step;s=s..v.x;}
    return s;
}
export string Global(){
    g="";
    for(int i in 0,64)g=g..Name(i);
    return g;
}
export string Complex(){
    list<Row> rows=[Row("A",7),Row("B",-8)];
    string s=">微";
    for(int i in 0,2)s=s..i..","..rows[i].name..","..rows[i].score.."\n";
    s=s..3..(1+2)..true;
    return s;
}
export string Numbers(){
    int lo=-9223372036854775808;
    int hi=9223372036854775807;
    string s=lo.."/"..hi;
    s=s..":"..0..","..9..","..10..","..99..","..100..","..(-10001);
    return s;
}
export string Aliases(){
    g="A";g=g..Name(0);
    string saved=g;
    g=g..Name(1);
    if(saved!="Aabc")return "alias";
    g=g..Echo();
    string s="x";s=s.."_"..s;
    return g..s;
}
export string Changes(){
    list<string> parts=["p"];
    g="A";g=g..Change();
    g=g..parts[Index()];
    g=g..Change().upper();
    g=g..math.fixed(float(Index()),1);
    g=g..":"..Change()..g;
    return g;
}
export string Nested(){
    list<string> parts=["한",null];
    string s;
    for(int i in 0,2)s=s..(parts[i]..",");
    g=">";g=g..s.upper();g=g..s.len();
    return g;
}
export string Capture(){
    string s="start";
    fn()->string f=fn()->string{s="changed";return "end";};
    s=s.."/"..f();
    return s;
}
export string Fail(){
    list<string> parts=[];
    g="intact";
    g=g.."first"..parts[0];
    return g;
}
export string ReadGlobal(){return g;}
)NC";
    NeoCore::CompileOptions options;
    options.enableJit = jit;
    for (bool image : {false, true})
    {
        NeoCore::Error error;
        std::unique_ptr<Program> program;
        if (image)
        {
            std::vector<std::uint8_t> bytes;
            if (Program::CompileImage(source, bytes, error, "concat.nc", debug, options))
                program = Program::LoadImage(bytes, error, options);
        }
        else program = Program::Compile(source, error, "concat.nc", debug, options);
        Check(program != nullptr, "concat compile/load: " + error.message);
        if (!program) continue;
        Check(program->Run().ok(), "concat initialization");
        const auto expect = [&](const char* name, const std::string& expected, bool singleBuffer)
        {
            const auto before = program->GetObjectStats().strings.created;
            const auto result = program->Call(name);
            const auto created = program->GetObjectStats().strings.created - before;
            Check(result.ok() && result.value.asString() == expected,
                std::string(name) + " concat result: " + (result.ok() ? result.value.asString() : result.error.message));
            if (singleBuffer)
                Check(created == 1, std::string(name) + " reuses accumulator, strings created: " + std::to_string(created));
        };
        std::string branch, reads, global;
        for (int i = 0; i < 64; ++i)
        {
            branch += i ? ",abcx" : "abcx";
            reads += "abcReady1";
            global += "abc";
        }
        expect("Branch", branch, true);
        expect("Reads", reads, !debug);
        expect("Global", global, true);
        expect("Complex", ">微0,A,7\n1,B,-8\n33true", false);
        expect("Numbers", "-9223372036854775808/9223372036854775807:0,9,10,99,100,-10001", false);
        expect("Aliases", "AabcabcAabcabcx_x", false);
        expect("Changes", "AbpB0.0:bX", false);
        expect("Nested", ">NULL한,NULL,11", false);
        expect("Capture", "start/end", false);
        const auto failed = program->Call("Fail");
        Check(!failed.ok() && failed.error.message.find("list index out of range") != std::string::npos,
            "later operand reports its own error");
        expect("ReadGlobal", "intact", false);
    }
}

static void StringConversionShapes(IRuntime* runtime, bool debug)
{
    struct Shape { const char* source; int optimizedConversions; bool appendInteger; };
    const Shape cases[] = {
        {"export string Probe(int x){return \"v\"..string(x);}", 0, true},
        {"export string Probe(int x){return string(x)..\"v\";}", 0, false},
        {"export string Probe(int x){return \"v\"..x;}", 0, true},
        {"export string Probe(int x){return x..\"v\";}", 0, false},
        {"export string Probe(float x){return \"v\"..x;}", 0, false},
        {"export string Probe(bool x){return x..\"v\";}", 0, false},
        {"int x=1;string Change(){x=7;return \"v\";}export string Probe(){return x..Change();}", 1, false},
        {"export string Probe(int x){string s=string(x);return s..\"v\";}", 1, false},
        {"int x=1;string Change(){x=7;return \"v\";}export string Probe(){return string(x)..Change();}", 1, false},
        {"export string Probe(int x,bool test){string s=\"before\";if(test)s=string(x);return s..\"v\";}", 1, false}
    };
    for (const auto& item : cases)
    {
        NeoCore::StaticCompileResult checked;
        Check(NeoCore::CompileStaticSource(item.source, checked), "string conversion shape frontend");
        if (!checked.success) continue;
        CompileDesc desc;
        desc.source = checked.loweredSource;
        desc.sourceName = "string-conversion.nc";
        desc.includeDebugInfo = debug;
        desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
        desc.coreTypedIR = &checked.typedIR;
        std::vector<uint8_t> image;
        const Error error = runtime->CompileToBytecode(desc, image);
        Check(error.ok(), "string conversion shape image");
        int conversions = 0, concatenations = 0;
        for (const auto& operation : Operations(image))
        {
            if (operation.Code() == NOP_TOSTRING) ++conversions;
            if (operation.Code() == NOP_STR_ADD) ++concatenations;
        }
        Check(conversions == (debug ? 1 : item.optimizedConversions) && concatenations == 1,
            std::string(item.source) + " only immediate temporary conversion is folded");
        CNeoVMProgram* program = CNeoVMProgram::Create(image.data(), static_cast<int>(image.size()));
        Check(program != nullptr, "load string conversion image");
        if (!program) continue;
        int specialized = 0;
        for (SVMOperation op : program->code)
        {
            if (op.Code() != OP_STR_ADD_INT) continue;
            ++specialized;
            const u8 flags = op.argFlag & ~NEOS_OP_SUB_MASK;
            Check(NormalizeRuntimeOp(op) && op.Code() == NOP_STR_ADD && op.argFlag == flags,
                "string and integer sub-operation restores the original operand flags");
        }
        Check(specialized == (!debug && item.appendInteger ? 1 : 0),
            std::string(item.source) + " only a string followed by an integer uses the direct path");
        program->Release();
    }
}

static void EnumStorage(IRuntime* runtime, bool debug)
{
    // 열거형의 변환·대입·비교·분기는 같은 정수 상수를 쓴 함수와 명령이 같아야 한다.
    std::vector<OperationCode> baseline;
    for (bool cast : {false, true})
    {
        const char* source = cast
            ? "enum Mode{Idle,Move};Mode Pass(int x){return Mode(x);}"
              "export int Probe(int x){Mode s=Pass(x);if(s==Mode.Idle)return 7;"
              "switch(s){case Mode.Move:return 11;default:return int(s);}}"
            : "int Pass(int x){return x;}"
              "export int Probe(int x){int s=Pass(x);if(s==0)return 7;"
              "switch(s){case 1:return 11;default:return s;}}";
        NeoCore::StaticCompileResult checked;
        const bool ok = NeoCore::CompileStaticSource(source, checked);
        Check(ok, "enum cast frontend: " + checked.errorMessage);
        if (!ok) continue;
        int casts = 0;
        for (const auto& node : checked.typedIR.nodes)
            if (node.op == NeoCore::IROp::EnumCast) ++casts;
        Check(casts == (cast ? 2 : 0), "both explicit conversions survive static type checking");
        CompileDesc desc;
        desc.source = checked.loweredSource;
        desc.sourceName = "enum-storage.nc";
        desc.includeDebugInfo = debug;
        desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
        desc.coreTypedIR = &checked.typedIR;
        std::vector<uint8_t> bytes;
        const Error error = runtime->CompileToBytecode(desc, bytes);
        Check(error.ok(), "enum cast image: " + error.message);
        std::vector<OperationCode> codes;
        for (const auto& operation : Operations(bytes)) codes.push_back(operation.Code());
        if (!cast) baseline = codes;
        else Check(!codes.empty() && codes == baseline, "enum casts, comparison and switch add no VM instructions");
    }

    // 하위 32비트가 같은 세 키가 구별되고 등록되지 않은 값도 원형을 유지해야 한다.
    const std::string mode = "enum Mode{Idle,Move,High=4294967297};";
    Compare(runtime, mode +
        "export bool Probe(){Mode other=Mode(-4294967295);map<Mode,Mode> m={};"
        "m[Mode.Move]=other;m[Mode.High]=Mode.Move;m[other]=Mode.High;"
        "if(m.len()!=3||!m.contains(other)||m[other]!=Mode.High||m[Mode.High]!=Mode.Move)return false;"
        "Mode result=Mode.Idle;if(!m.try_get(Mode.Move,out result)||result!=other)return false;"
        "if(m.try_get(Mode.Idle,out result)||result!=other)return false;"
        "int sum=0;foreach(Mode key,Mode value in m){sum+=int(key)+int(value);}"
        "return sum==6&&int(result)==-4294967295;}",
        Bool(true), nullptr, 0, debug, "enum map keys, out values and iteration preserve int64");
    Compare(runtime, mode +
        "export bool Probe(){list<Mode> states=[Mode.High,Mode.Idle];"
        "array<Mode> a=array<Mode>(2);if(a[0]!=Mode.Idle)return false;"
        "states[1]=Mode(-4294967295);a[0]=states[0];a[1]=states[1];a.append(Mode.Move);"
        "int sum=0;foreach(Mode value in states)sum+=int(value);"
        "foreach(Mode value in a)sum+=int(value);"
        "return sum==5&&int(a[0])==4294967297&&int(a[1])==-4294967295;}",
        Bool(true), nullptr, 0, debug, "enum list and array default, writes and iteration");
    Compare(runtime, "import system;" + mode +
        "export bool Probe(){set<Mode> states=set<Mode>();Mode other=Mode(-4294967295);"
        "if(!states.add(Mode.Move)||!states.add(Mode.High)||!states.add(other)||states.add(other))return false;"
        "int sum=0;foreach(Mode value in states)sum+=int(value);"
        "return sum==3&&states.contains(other)&&states.remove(other)&&!states.contains(other)&&states.len()==2;}",
        Bool(true), nullptr, 0, debug, "enum set keys preserve int64");
    Compare(runtime, mode +
        "struct Item{Mode state;};export int Probe(){map<Mode,Item> m={Mode.High:Item()};"
        "m[Mode.High].state=Mode(-9223372036854775808);return int(m[Mode.High].state);}",
        Int((std::numeric_limits<std::int64_t>::min)()), nullptr, 0, debug, "enum key and enum field preserve int64 minimum");
}

static void StaticProfile(IRuntime* runtime)
{
    CompileDesc dynamic;
    dynamic.source = "export fun Probe(var x){return x+1;}";
    const CompileResult rejected = runtime->Compile(dynamic);
    Check(!rejected.program && !rejected.error.ok() &&
        rejected.error.message.find("backend compilation requires typed IR") != std::string::npos,
        "static backend rejects dynamic arithmetic instead of emitting a generic opcode");
    if (rejected.program) runtime->DestroyProgram(rejected.program);

    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource("export int Probe(){return 1+2;}", checked), "constant static frontend");
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    std::vector<uint8_t> bytes;
    const Error error = runtime->CompileToBytecode(desc, bytes);
    Check(error.ok() && bytes.size() >= sizeof(SNeoVMHeader), "static profile image compilation");
    if (!error.ok() || bytes.size() < sizeof(SNeoVMHeader)) return;
    SNeoVMHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    Check(header._dwNeoVersion == NEO_VER, "static image records its own opcode profile");
    header._dwNeoVersion = ('L' << 24) | ('1' << 16) | ('4' << 8) | '9';
    std::memcpy(bytes.data(), &header, sizeof(header));
    Error loadError;
    ProgramHandle invalid = runtime->LoadProgram(bytes, &loadError);
    Check(!invalid && !loadError.ok(), "static loader rejects legacy opcode-profile images");
    if (invalid) runtime->DestroyProgram(invalid);
}

// 기본 opcode는 같아도 정의되지 않은 세부 연산을 이미지 로더가 받으면 안 된다.
static void SubOperationImages(IRuntime* runtime)
{
    // 실행 루프에는 이미지용 숫자 명령이 없다. 제자리 연산까지 전부 실행 명령으로 연결되어야 한다.
    unsigned numericCount = 0;
    const TypedOpInfo* numeric = TypedOperations(numericCount);
    for (unsigned i = 0; i < numericCount; ++i)
    {
        const OperationCode code = numeric[i].op;
        const OperationCode canonical = CanonicalComparison(code);
        Check(IsRuntimeOpcode(RuntimeOpcode(canonical, false)), "numeric instruction has a runtime opcode");
        if (SupportsArithmeticUpdate(code))
            Check(IsRuntimeOpcode(RuntimeOpcode(canonical, true)), "in-place instruction has a runtime opcode");
    }
    // 마지막 두 명령은 이미지에서 쓰므로 런타임 전용 구간 밖이다.
    Check(!IsRuntimeOpcode(NOP_PREPARE_CALL) && IsRuntimeOpcode(NOP_RT_I64_ADD) &&
        IsRuntimeOpcode(static_cast<eNOperation>(NOP_NONE - 1)) &&
        !IsRuntimeOpcode(NOP_NONE) && !IsRuntimeOpcode(NOP_ERROR) && !IsRuntimeOpcode(NOP_MAX),
        "runtime opcode interval excludes image sentinels");
    const char* source =
        "export int I(int a,int b){return a-b;}"
        "export float F(float a,float b){return a/b;}"
        "export bool C(float a,float b){return a>=b;}"
        "export int J(int a,int b){if(a!=b)return 1;return 0;}"
        "export bool S(string a,string b){return a!=b;}"
        "export int SJ(string a,string b){if(a==b)return 1;return 0;}"
        "export string Append(string s,int x){return s..x;}"
        "export Vector3 V(Vector3 a,float b){return a*b;}"
        "export float Convert(int a){return float(a);}"
        "export int Range(int x,int a,int b){if(x>=a&&x<b)return 1;return 0;}"
        "export int Loop(){int s=0;for(int i in 0,3){s+=i;}list<int> a=[4,5];foreach(int x in a){s+=x;}return s;}"
        "export float Immediate(){float x=1.5;return x;}";
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), "sub-operation image frontend: " + checked.errorMessage);
    if (!checked.success) return;
    CompileDesc desc; desc.source=checked.loweredSource; desc.coreTypedIR=&checked.typedIR;
    desc.coreIntrinsicPrefix=checked.backendIntrinsicPrefix; desc.includeDebugInfo=true;
    std::vector<uint8_t> bytes;
    Check(runtime->CompileToBytecode(desc,bytes).ok(), "sub-operation image compilation");
    const auto operations=Operations(bytes);
    bool sawFor=false, sawForeach=false, sawImmediate=false;
    for (std::size_t i=2;i<operations.size();++i)
    {
        const SVMOperation& op=operations[i];
        sawFor |= op.op==NOP_JMP_FOR; sawForeach |= op.op==NOP_JMP_FOREACH;
        sawImmediate |= op.Code()==OP_MOV_IMM_FLOAT;
        for(unsigned sub=0;sub<16;++sub)
        {
            const OperationCode code=MakeOperation(op.op,sub);
            const bool known=GetTypedOpInfo(code)||GetAggregateOpInfo(code)||
                (op.op==NOP_MOV ? sub<=static_cast<unsigned>(StoragePolicy::Callable) ||
                    sub==MOV_SUB_IMMEDIATE_INT || sub==MOV_SUB_IMMEDIATE_FLOAT || sub==MOV_SUB_BOXED :
                    (op.op==NOP_LOADK||op.op==NOP_VAR_CLEAR) ? sub<=static_cast<unsigned>(StoragePolicy::Callable) || sub==MOV_SUB_BOXED :
                    (op.op==NOP_CLT_ALLOC||op.op==NOP_JMP_RANGE) ? sub<2 :
                    (op.op==NOP_COMPARE||op.op==NOP_JMP_COMPARE) ? sub<6 : sub==0);
            if(known)continue;
            auto malformed=bytes;
            SVMOperation changed=op; changed.SetCode(code);
            Check(changed.op==op.op && changed.n23==op.n23 && changed.n1==op.n1 &&
                (changed.argFlag & ~NEOS_OP_SUB_MASK)==(op.argFlag & ~NEOS_OP_SUB_MASK),
                "setting sub-operation preserves operand addresses and control flags");
            std::memcpy(malformed.data()+sizeof(SNeoVMHeader)+i*sizeof(SVMOperation),&changed,sizeof(changed));
            Error error; auto invalid=runtime->LoadProgram(malformed,&error);
            Check(!invalid&&!error.ok(), "undefined sub-operation rejected");
            if(invalid)runtime->DestroyProgram(invalid);
        }
    }
    Check(sawFor&&sawForeach, "for and foreach retain standalone primary opcodes");
    Check(sawImmediate, "float immediate survives flag layout change");
    Error error; auto program=runtime->LoadProgram(bytes,&error);
    Check(bool(program)&&error.ok(), "sub-operation image round trip");
    if(program)
    {
        auto instance=runtime->CreateInstance(program);
        Check(Same(Invoke(runtime,instance,"Loop"),Int(12)), "for and foreach execute after image round trip");
        runtime->DestroyInstance(instance);runtime->DestroyProgram(program);
    }
}

int main()
{
    IRuntime* runtime = CreateRuntime();
    Check(runtime != nullptr, "runtime creation");
    if (!runtime) return 1;
    runtime->FreezeBindings();
    StaticProfile(runtime);
    SubOperationImages(runtime);
    for (bool debug : {false, true})
    {
        Arithmetic(runtime, debug);
        ImmediateSubtraction(runtime, debug);
        RuntimeGroups(runtime, debug);
        InlineCalls(runtime, debug);
        RowPairs(runtime, debug);
        Comparisons(runtime, debug);
        Shapes(runtime, debug);
        ComparisonShapes(runtime, debug);
        ReferenceCleanup(runtime, debug);
        StringConversionShapes(runtime, debug);
        StringAccumulationShapes(runtime, debug);
        StringAccumulation(debug, false);
        if (!debug && NeoCore::Runtime::IsJitAvailable()) StringAccumulation(false, true);
        EnumStorage(runtime, debug);
    }
    DestroyRuntime(runtime);
    std::printf("NeoCore typed-op regression: %d/%d passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
