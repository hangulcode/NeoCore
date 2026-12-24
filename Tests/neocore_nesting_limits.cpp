#include "NeoCore.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

// 컴파일러의 중첩·연쇄 한계에 닿는 소스가 스택을 넘기지 않고 컴파일되거나 진단으로 끝나는지 확인한다.
// 한계는 재귀 횟수로 세므로, 컴파일러 함수의 프레임이 커지면 같은 한계에서도 스택이 모자랄 수 있다.
// 최적화하지 않는 빌드에서 이 시험이 프로세스 종료(스택 넘침)로 실패하면 프레임을 줄이거나 한계를 낮춘다.
namespace
{
int checks = 0, failures = 0;

void Check(bool value, const std::string& label)
{
    ++checks;
    if (!value) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label.c_str()); }
}

std::string Repeat(const std::string& text, int count)
{
    std::string result;
    result.reserve(text.size() * static_cast<std::size_t>(count > 0 ? count : 0));
    for (int i = 0; i < count; ++i) result += text;
    return result;
}

std::string Join(const std::string& term, const std::string& separator, int count)
{
    std::string result = term;
    for (int i = 1; i < count; ++i) result += separator + term;
    return result;
}

void Accept(const std::string& label, const std::string& source)
{
    NeoCore::Error error;
    const auto program = NeoCore::Program::Compile(source, error, "nesting.nc", false);
    Check(bool(program), label + ": " + error.message);
}

void Reject(const std::string& label, const std::string& source, const char* expected)
{
    NeoCore::Error error;
    const auto program = NeoCore::Program::Compile(source, error, "nesting.nc", false);
    Check(!program && error.message.find(expected) != std::string::npos, label + ": " + (program ? "compiled" : error.message));
}

// 실행 결과까지 본다. 반복 처리로 바꾼 연쇄가 재귀로 만들던 것과 같은 분기를 고르는지 확인한다.
void Result(const std::string& label, const std::string& source, std::int64_t expected)
{
    NeoCore::Error error;
    const auto program = NeoCore::Program::Compile(source, error, "nesting.nc", false);
    Check(bool(program), label + ": " + error.message);
    if (!program) return;
    const NeoCore::Result result = program->Call("Probe");
    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == expected,
        label + " result: " + result.error.message);
}

const char* const NestingLimit = "source nesting exceeds compiler limit";
const char* const ChainLimit = "expression chain exceeds compiler limit";
const char* const ElseIfLimit = "else-if chain exceeds compiler limit";

std::string Calls(int depth) { return "int F(int v) { return v + 1; }\nint r = " + Repeat("F(", depth) + "0" + Repeat(")", depth) + ";\n"; }
std::string Parentheses(int depth) { return "int a = 1;\nint r = " + Repeat("(", depth) + "a" + Repeat(")", depth) + ";\n"; }
std::string ParenthesizedSums(int depth) { return "int a = 1;\nint r = " + Repeat("(a + ", depth) + "a" + Repeat(")", depth) + ";\n"; }
std::string Indexes(int depth) { return "list<int> l = [0];\nint r = " + Repeat("l[", depth) + "0" + Repeat("]", depth) + ";\n"; }
std::string Conditionals(int depth) { return "int a = 1;\nint r = " + Repeat("(a == 1 ? ", depth) + "a" + Repeat(" : 0)", depth) + ";\n"; }
std::string MethodArguments(int depth) { return "string t = \"x\";\nstring r = " + Repeat("t.replace(\"a\", ", depth) + "\"b\"" + Repeat(")", depth) + ";\n"; }
std::string VectorSums(int depth) { return "Vector3 v = Vector3(1, 2, 3);\nVector3 r = " + Repeat("(v + ", depth) + "v" + Repeat(")", depth) + ";\n"; }
std::string Constructors(int depth)
{
    return "struct P { float x; float y; };\nfloat F(P p) { return p.x; }\nfloat r = " + Repeat("F(P(1.0, ", depth) + "2.0" + Repeat("))", depth) + ";\n";
}
std::string ListTypes(int depth) { return Repeat("list<", depth) + "int" + Repeat(">", depth) + " l = " + Repeat("[", depth) + "1" + Repeat("]", depth) + ";\n"; }
std::string Lambdas(int depth)
{
    std::string source = "int r = 0;\n";
    for (int i = 0; i < depth; ++i) source += "fn()->void f" + std::to_string(i) + " = fn()->void {\n";
    return source + "r = 1;\n" + Repeat("};\n", depth);
}
std::string Ifs(int depth) { return "int a = 1;\nint r = 0;\n" + Repeat("if (a == 1) {\n", depth) + "r = 1;\n" + Repeat("}\n", depth); }
std::string Whiles(int depth) { return "int a = 1;\nint r = 0;\n" + Repeat("while (a == 1) {\n", depth) + "r = 1; a = 2;\n" + Repeat("}\n", depth); }
std::string Blocks(int depth) { return "int r = 0;\n" + Repeat("{\n", depth) + "r = 1;\n" + Repeat("}\n", depth); }
std::string IfsWithCalls(int depth)
{
    return "int F(int v) { return v + 1; }\nint a = 1;\nint r = 0;\n" + Repeat("if (a == 1) {\n", depth)
        + "r = " + Repeat("F(", depth) + "0" + Repeat(")", depth) + ";\n" + Repeat("}\n", depth);
}
std::string Unary(int count) { return "int a = 1;\nint r = " + Repeat("~", count) + "a;\n"; }
std::string ConditionalChain(int count)
{
    std::string source = "int a = 1;\nint r = ";
    for (int i = 0; i < count; ++i) source += "a == " + std::to_string(i + 2) + " ? " + std::to_string(i) + " : ";
    return source + "7;\n";
}
std::string Logical(const char* operation, int terms) { return "int a = 1;\nbool r = " + Join("a == 1", std::string(" ") + operation + " ", terms) + ";\n"; }
std::string Concat(int terms) { return "string s = \"a\";\nstring r = " + Join("s", " .. ", terms) + ";\n"; }
std::string Sum(int terms) { return "int a = 1;\nint r = " + Join("a", " + ", terms) + ";\n"; }
std::string Methods(int count) { return "string t = \" x \";\nstring r = t" + Repeat(".trim()", count) + ";\n"; }
std::string VectorChain(int terms) { return "Vector3 v = Vector3(1, 2, 3);\nVector3 r = " + Join("v", " + ", terms) + ";\n"; }
std::string Assignments(int count) { return "int a = 0;\n" + Repeat("a = ", count) + "1;\n"; }
std::string Members(int count) { return "struct Node { int tag; list<Node> links; };\nNode n;\nint r = n" + Repeat(".links[0]", count) + ".tag;\n"; }

// 가지마다 다른 값을 고르는 else-if 연쇄. branches 는 else if 의 수다.
std::string ElseIf(int branches, int selected, const std::string& value = "")
{
    std::string source = "int F(int v) { return v + 1; }\nexport int Probe()\n{\n    int a = " + std::to_string(selected) + ";\n    int r = -1;\n    if (a == 0) r = 1000;\n";
    for (int i = 1; i <= branches; ++i)
        source += "    else if (a == " + std::to_string(i) + ") r = " + (value.empty() ? std::to_string(1000 + i) : value) + ";\n";
    return source + "    else r = -2;\n    return r;\n}\n";
}

void RejectAt(const std::string& source, int line, int column, const std::string& expected)
{
    NeoCore::Error error;
    const auto program = NeoCore::Program::Compile(source, error, "nesting.nc", false);
    Check(!program && error.sourceName == "nesting.nc" && error.line == line && error.column == column &&
        error.message == expected, expected + " at " + std::to_string(line) + ":" + std::to_string(column) +
        ", got " + std::to_string(error.line) + ":" + std::to_string(error.column) + " " + error.message);
}

void CheckLimitLocations()
{
    // 같은 줄의 식이 내부 표식으로 바뀌어도 오류 열은 스크립트의 연산자나 문장을 가리킨다.
    const std::string sum = Sum(129);
    RejectAt(sum, 2, static_cast<int>(sum.rfind('+') - sum.find('\n')), "expression nesting exceeds the compiler limit of 128 levels");
    for (const std::string keyword : {"if", "while"})
    {
        const std::string head = keyword + "(a==1){";
        RejectAt("int a=1;\n" + Repeat(head, 63) + "a+=1;" + Repeat("}", 63), 2,
            1 + 62 * static_cast<int>(head.size()) + static_cast<int>(head.find("a==1")),
            "combined statement and expression nesting exceeds the compiler limit of 128 levels");
    }
    std::string fields = "struct S{\n", arguments = "void F(\n";
    for (int i = 0; i < 1024; ++i)
    {
        const std::string name = "int x" + std::to_string(i);
        fields += name + ";\n";
        arguments += name + ",\n";
    }
    RejectAt(fields + "int extra;\n};", 1026, 5, "struct exceeds 1024 fields");
    RejectAt(arguments + "int extra){}", 1026, 5, "function exceeds 1024 parameters");
    const std::string signature = "fn(\n" + Repeat("int,\n", 1023) + "int";
    Accept("maximum function type", signature + ")->void callback=null;");
    RejectAt(signature + ",\nint)->void callback=null;", 1026, 1, "function type exceeds 1024 parameters");
    std::string path = "struct S0{int x;};\n";
    for (int i = 1; i <= 128; ++i)
        path += "struct S" + std::to_string(i) + "{S" + std::to_string(i - 1) + " x;};\n";
    RejectAt(path + "S128 root;\nint r=root" + Repeat(".x", 129) + ";", 131, 268, "field access exceeds 128 levels");
}

#if defined(_WIN32) && defined(_DEBUG)
std::size_t CommittedStack()
{
    const NT_TIB* thread = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    return reinterpret_cast<std::uintptr_t>(thread->StackBase) - reinterpret_cast<std::uintptr_t>(thread->StackLimit);
}
#endif

void CheckSwitchRetry()
{
    const std::string expression = Repeat("(", 60) + "n + " + Repeat(")", 60);
    const std::string prefix = "void F(int n){\n";
    RejectAt(prefix + "if (" + expression + "){}\n}", 2, 69, "expected an expression");
#if defined(_WIN32) && defined(_DEBUG)
    // 새 스레드에서 같은 깊이의 if를 먼저 읽는다. switch 재시도 때 두 번의 스택이 겹치면 거의 두 배가 된다.
    const std::size_t single = CommittedStack();
#endif
    RejectAt(prefix + "switch (" + expression + "){case 1:break;}\n}", 2, 73, "expected an expression");
#if defined(_WIN32) && defined(_DEBUG)
    const std::size_t retry = CommittedStack();
    Check(single && retry && retry <= single + single / 2,
        "switch retry stack: " + std::to_string(single) + " -> " + std::to_string(retry));
#endif
}

void Cases()
{
    CheckSwitchRetry();
    CheckLimitLocations();
    // 중첩: 64단계까지는 컴파일된다. 단계마다 연산자나 문장이 더 끼면 재귀를 더 쓰므로 그만큼 일찍 한계에 닿는다.
    Accept("64 nested calls", Calls(64));
    Accept("64 nested parentheses", Parentheses(64));
    Accept("64 nested indexes", Indexes(64));
    Accept("64 nested method arguments", MethodArguments(64));
    Accept("64 nested list types", ListTypes(64));
    Accept("40 nested parenthesized sums", ParenthesizedSums(40));
    Accept("40 nested conditionals", Conditionals(40));
    Accept("40 nested vector sums", VectorSums(40));
    Accept("24 nested struct constructors", Constructors(24));
    Accept("30 nested lambdas", Lambdas(30));
    Accept("60 nested if statements", Ifs(60));
    Accept("60 nested while statements", Whiles(60));
    Accept("120 nested blocks", Blocks(120));
    Accept("64 nested blocks inside a function", "void F(){\n" + Blocks(64) + "}\n");
    Reject("300 nested blocks inside a function", "void F(){\n" + Blocks(300) + "}\n", NestingLimit);
    Accept("nested expressions inside a function", "void F(){\n" + Parentheses(40) + "}\n");
    Reject("excessive nesting inside a function", "void F(){\n" + Parentheses(300) + "}\n", NestingLimit);
    Accept("30 nested if statements around 30 nested calls", IfsWithCalls(30));

    // 한계를 넘는 중첩은 깊이와 무관하게 진단으로 끝난다.
    for (int depth : { 80, 300, 5000 })
    {
        const std::string size = std::to_string(depth);
        Reject(size + " nested calls", Calls(depth), NestingLimit);
        Reject(size + " nested parentheses", Parentheses(depth), NestingLimit);
        Reject(size + " nested indexes", Indexes(depth), NestingLimit);
        Reject(size + " nested conditionals", Conditionals(depth), NestingLimit);
        Reject(size + " nested vector sums", VectorSums(depth), NestingLimit);
        Reject(size + " nested lambdas", Lambdas(depth), NestingLimit);
        Reject(size + " nested list types", ListTypes(depth), NestingLimit);
    }
    for (int depth : { 300, 5000 })
    {
        const std::string size = std::to_string(depth);
        Reject(size + " nested if statements", Ifs(depth), NestingLimit);
        Reject(size + " nested while statements", Whiles(depth), NestingLimit);
        Reject(size + " nested blocks", Blocks(depth), NestingLimit);
        Reject(size + " unary operators", Unary(depth), NestingLimit);
        Reject(size + " chained conditionals", ConditionalChain(depth), NestingLimit);
    }

    // 연쇄: 중첩 한계와 따로 센다.
    Accept("255-term && chain", Logical("&&", 255));
    Accept("255-term || chain", Logical("||", 255));
    Accept("256-term .. chain", Concat(256));
    Accept("120-term + chain", Sum(120));
    Accept("120 chained method calls", Methods(120));
    Accept("120 unary operators", Unary(120));
    Accept("120 chained conditionals", ConditionalChain(120));
    Accept("120 chained assignments", Assignments(120));
    Accept("120 chained member and index reads", Members(120));
    Accept("43-term vector chain", VectorChain(43));
    Accept("250-term && chain inside 60 parentheses",
        "int a = 1;\nbool r = " + Repeat("(", 60) + Join("a == 1", " && ", 250) + Repeat(")", 60) + ";\n");
    for (int terms : { 300, 5000 })
    {
        const std::string size = std::to_string(terms);
        Reject(size + "-term && chain", Logical("&&", terms), ChainLimit);
        Reject(size + "-term || chain", Logical("||", terms), ChainLimit);
        Reject(size + "-term .. chain", Concat(terms), ChainLimit);
    }

    // 벡터 연산은 항마다 IR 생성과 텍스트 렌더링을 오가며 재귀한다. 식 트리 높이 한계보다 짧아도 진단으로 끝나야 한다.
    for (int terms : { 105, 200, 256, 5000 })
        Reject(std::to_string(terms) + "-term vector chain", VectorChain(terms), ChainLimit);
    // 바깥의 긴 덧셈은 IR 을 만들고 안쪽의 벡터 덧셈은 렌더링으로 들어간다. 두 재귀가 한 예산을 쓴다.
    Reject("vector chain inside a long scalar sum",
        "Vector3 v = Vector3(1, 2, 3);\nint a = 1;\nfloat r = (" + Join("v", " + ", 50) + ").x" + Repeat(" + a", 200) + ";\n", ChainLimit);

    // 연쇄의 맨 앞 피연산자가 검사 중에 종류가 바뀌는 노드(열거형 멤버)여도 한 번만 검사한다.
    Result("enum member at the head of a chain",
        "enum State { Idle, Ready };\nexport int Probe()\n{\n    State s = State.Ready;\n"
        "    bool same = State.Ready == s && true;\n    bool other = State.Idle == s || State.Idle == s && true;\n"
        "    return (same ? 1 : 0) + (other ? 10 : 0);\n}\n", 1);

    // 문장 트리의 높이: else-if 256가지 아래에 식의 높이를 더한다.
    const std::string ladder = "bool b = false;\n" + Repeat("if (b) b = true; else ", 256) + "b = ";
    Accept("statement tree at its height limit", ladder + Join("b", " && ", 126) + ";\n");
    Reject("statement tree over its height limit", ladder + Join("b", " && ", 127) + ";\n", NestingLimit);

    // else-if 연쇄: 256가지까지. 처음·가운데·마지막 가지와 마지막 else 가 맞게 골라지는지 본다.
    Result("else-if chain selects the first branch", ElseIf(256, 0), 1000);
    Result("else-if chain selects a middle branch", ElseIf(256, 131), 1131);
    Result("else-if chain selects the last branch", ElseIf(256, 256), 1256);
    Result("else-if chain selects the final else", ElseIf(256, 9999), -2);
    Result("else-if chain with nested calls in each branch", ElseIf(256, 200, Repeat("F(", 55) + "0" + Repeat(")", 55)), 55);
    Reject("257 else-if branches", ElseIf(257, 0), ElseIfLimit);
    Reject("5000 else-if branches", ElseIf(5000, 0), ElseIfLimit);
}

#ifdef _WIN32
unsigned __stdcall Run(void*) { Cases(); return 0; }
#else
void* Run(void*) { Cases(); return nullptr; }
#endif
}

int main(int argc, char** argv)
{
    // Windows 의 기본 주 스레드 스택은 1 MiB 다. 그보다 작은 스택에서 돌려 한계와 스택 사이의 여유를 함께 확인한다.
    // 인자로 KiB 단위 크기를 주면 그 크기로 돌린다(여유를 다시 잴 때 쓴다).
    std::size_t kilobytes = 896;
    if (argc > 1) kilobytes = static_cast<std::size_t>(std::strtoul(argv[1], nullptr, 10));
    bool reduced = true;
#ifdef _WIN32
    const HANDLE thread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, static_cast<unsigned>(kilobytes * 1024), &Run, nullptr,
        STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    if (!thread) { std::fprintf(stderr, "FAIL: cannot start the compile thread\n"); return 1; }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
#else
    // 다른 플랫폼은 프레임 크기가 빌드마다(새니타이저 포함) 크게 달라 크기를 지정했을 때만 줄인다.
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    reduced = argc > 1;
    if (reduced) pthread_attr_setstacksize(&attributes, kilobytes * 1024);
    pthread_t thread;
    if (pthread_create(&thread, &attributes, &Run, nullptr) != 0) { std::fprintf(stderr, "FAIL: cannot start the compile thread\n"); return 1; }
    pthread_join(thread, nullptr);
    pthread_attr_destroy(&attributes);
#endif
    std::printf("NeoCore nesting limits: %d checks, %d failures", checks, failures);
    if (reduced) std::printf(" (stack %u KiB)", static_cast<unsigned>(kilobytes));
    std::printf("\n");
    return failures == 0 ? 0 : 1;
}
