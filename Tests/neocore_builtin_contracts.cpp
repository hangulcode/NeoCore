#include "NeoCore.h"
#include "NeoCoreApi.h"
#include "NeoCoreCompiler.h"
#include "NeoStringLimits.h"

#include <clocale>
#include <cmath>
#include <cstdio>
#include <string>
#include <set>
#include <vector>
#if defined(_WIN32) && defined(_DEBUG)
#include <crtdbg.h>
#endif

namespace
{
int checks = 0, failures = 0;
void Check(bool condition, const std::string& text)
{
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", text.c_str()); }
}

// 선언에서 풀린 매개변수 타입으로 인자 식을 만든다. 등록부의 모든 서명을 같은 방법으로 검사한다.
std::string Argument(const NeoCore::TypeRegistry& types, NeoCore::TypeId type)
{
    const NeoCore::TypeDesc& description = types.Get(type);
    switch (description.kind)
    {
    case NeoCore::TypeKind::Int:
    case NeoCore::TypeKind::Float: return "integer";
    case NeoCore::TypeKind::Bool: return "true";
    case NeoCore::TypeKind::String: return "\"a\"";
    case NeoCore::TypeKind::Vector2: return "Vector2(1,2)";
    case NeoCore::TypeKind::Vector3: return "Vector3(1,2,3)";
    case NeoCore::TypeKind::Vector4: return "Vector4(1,2,3,4)";
    case NeoCore::TypeKind::Quaternion: return "Quaternion()";
    case NeoCore::TypeKind::BuiltinObject: return description.name == "TimeSpan" ? "span" : "null";
    case NeoCore::TypeKind::Function:
    {
        std::string text = "fn(";
        for (std::size_t i = 0; i < description.parameters.size(); ++i)
            text += (i ? "," : "") + types.DisplayName(description.parameters[i]) + " p" + std::to_string(i);
        const NeoCore::TypeKind result = types.Get(description.returnType).kind;
        return text + ")->" + types.DisplayName(description.returnType)
            + (result == NeoCore::TypeKind::Bool ? "{return true;}" : result == NeoCore::TypeKind::Void ? "{}" : "{return 0;}");
    }
    default: return "null";
    }
}

std::string Prefix()
{
    return "import jobs;import math;import system;JobPool pool=null;int integer=1;string text=\"abc\";"
        "TimeSpan span=system.time_span_ms(1);Stopwatch watch=system.stopwatch();"
        "AsyncRequest request=system.async_create();"
        "list<int> ints=[1];array<int> nums=array<int>(1);array32<int> small=array32<int>(1);"
        "map<string,int> table={\"a\":1};set<int> unique=set<int>();";
}

// 소유자마다 수신자 변수 하나를 쓴다. 타입 변수(T, K, V)는 그 수신자 타입으로 풀린다.
struct Receiver { const char* owner; const char* variable; NeoCore::TypeId type; };

std::string Call(const NeoCore::TypeRegistry& types, const NeoCore::ApiDeclaration& declaration,
    const NeoCore::ApiCallSignature& signature, const std::string& receiver, std::size_t count, bool badType = false)
{
    std::string call = receiver + "." + declaration.name + "(";
    for (std::size_t i = 0; i < count; ++i)
    {
        if (i) call += ",";
        const NeoCore::TypeId type = i < signature.parameters.size() ? signature.parameters[i] : types.Int();
        // Out 매개변수에는 같은 타입의 변수를 out 표식과 함께 넘긴다. 틀린 타입은 다른 타입의 변수로 만든다.
        if (signature.Mode(i) == NeoCore::ApiParameterMode::Out)
            call += std::string("out ") + ((type == types.String()) != (badType && i + 1 == count) ? "text" : "integer");
        else
            call += badType && i + 1 == count ? (type == types.String() ? "true" : "\"wrong\"") : Argument(types, type);
    }
    return call + ");";
}

void Signatures()
{
    NeoCore::TypeRegistry types;
    types.DeclareJobTypes();
    const Receiver receivers[] = {
        {"string", "text", types.String()}, {"list", "ints", types.ListOf(types.Int())},
        {"array", "nums", types.ArrayOf(types.Int())}, {"array", "small", types.Array32Of(types.Int())},
        {"map", "table", types.MapOf(types.String(), types.Int())}, {"set", "unique", types.SetOf(types.Int())},
        {"TimeSpan", "span", types.LookupNamed("TimeSpan")}, {"Stopwatch", "watch", types.LookupNamed("Stopwatch")},
        {"AsyncRequest", "request", types.LookupNamed("AsyncRequest")},
        {"jobs", "jobs", NeoCore::InvalidType}, {"JobPool", "pool", types.LookupNamed("JobPool")},
        {"math", "math", NeoCore::InvalidType}, {"system", "system", NeoCore::InvalidType}
    };
    std::size_t covered = 0;
    for (const NeoCore::ApiDeclaration& declaration : NeoCore::CoreApi())
    {
        std::set<std::string> names;
        for (const auto& parameter : declaration.parameters)
        {
            const auto& name = parameter.name;
            const bool numbered = name.compare(0, 3, "arg") == 0 && name.size() > 3 &&
                name.find_first_not_of("0123456789", 3) == std::string::npos;
            Check(!name.empty() && !numbered && names.insert(name).second, declaration.key + " parameter name: " + name);
        }
        // 서명만으로 정해지지 않는 선언은 전용 규칙의 회귀 시험이 따로 있다.
        if (declaration.Is(NeoCore::ApiCustom)) continue;
        bool found = false;
        for (const Receiver& receiver : receivers)
        {
            if (declaration.owner != receiver.owner) continue;
            found = true;
            const NeoCore::ApiCallSignature signature = NeoCore::ResolveApiSignature(types, declaration, receiver.type);
            const std::string label = NeoCore::FormatApiDeclaration(declaration) + " on " + receiver.variable;
            const std::size_t minimum = signature.minimum, maximum = signature.parameters.size();
            NeoCore::StaticCompileResult result;
            Check(NeoCore::CompileStaticSource(Prefix() + Call(types, declaration, signature, receiver.variable, minimum), result),
                label + " accepts its minimum arity: " + result.errorMessage);
            if (maximum != minimum)
                Check(NeoCore::CompileStaticSource(Prefix() + Call(types, declaration, signature, receiver.variable, maximum), result),
                    label + " accepts optional arguments: " + result.errorMessage);
            Check(!NeoCore::CompileStaticSource(Prefix() + Call(types, declaration, signature, receiver.variable, maximum + 1), result),
                label + " rejects extra arguments");
            Check(result.errorMessage.find(declaration.key) != std::string::npos, label + " names the API in the diagnostic: " + result.errorMessage);
            if (minimum)
            {
                Check(!NeoCore::CompileStaticSource(Prefix() + Call(types, declaration, signature, receiver.variable, minimum - 1), result),
                    label + " rejects missing arguments");
                Check(!NeoCore::CompileStaticSource(Prefix() + Call(types, declaration, signature, receiver.variable, minimum, true), result),
                    label + " rejects the wrong argument type");
            }
        }
        Check(found, declaration.key + " has a receiver in this test");
        ++covered;
    }
    Check(covered > 100, "the registry exposes the built-in API set");
    // 등록부에 없는 이름은 수신자 타입마다 컴파일 오류다.
    NeoCore::StaticCompileResult result;
    for (const Receiver& receiver : receivers)
        Check(!NeoCore::CompileStaticSource(Prefix() + receiver.variable + ".no_such_api();", result),
            std::string(receiver.variable) + " rejects an unregistered method");
    // 연결 이름은 소유자와 이름으로 유일하다.
    for (const NeoCore::ApiDeclaration& declaration : NeoCore::CoreApi())
        Check(NeoCore::FindCoreApiIndex(declaration.key) == static_cast<int>(declaration.index), declaration.key + " resolves to its own index");
}

void Runtime(const std::string& source, bool success, bool debug, const char* reason = nullptr)
{
    NeoCore::Error error;
    auto program=NeoCore::Program::Compile(source,error,"contracts.nc",debug);
    Check(bool(program),"compile runtime case: "+error.message+" source: "+source);
    if (!program) return;
    const auto result=program->Call("Probe");
    Check(result.ok()==success && !result.suspended(),"runtime result: "+result.error.message+" source: "+source);
    if (reason) Check(result.error.message.find(reason)!=std::string::npos,
        std::string("expected '")+reason+"', got: "+result.error.message+" source: "+source);
    if (!success && debug) Check(result.error.line>0,"runtime failure keeps its source location");
}

// 버퍼를 실제로 할당하지 않고 연결 직전의 바이트 수와 글자 수로 한도를 확인한다.
void ConcatLimits()
{
    using NeoScript::CheckedConcatChars;
    Check(CheckedConcatChars(INT_MAX-1,INT_MAX-1,"x",1,1)==INT_MAX,"concat at the byte limit");
    Check(CheckedConcatChars(3,1,"x",1,1)==2,"concat counts characters separately from bytes");
    Check(CheckedConcatChars(1,1,"\x80",1,1)==-1,"concat recounts a split UTF-8 sequence");
    bool rejected=false;
    try { CheckedConcatChars(INT_MAX,INT_MAX,"x",1,1); }
    catch (const std::length_error& e) { rejected=std::string(e.what())=="string byte length exceeds limit"; }
    Check(rejected,"reject a byte beyond the limit before adding character counts");
}

// 소스 리터럴로 나타낼 수 없는 NUL도 호스트 인자로 전달해 전송기 없이 검사한다.
void HttpHeaders(bool debug)
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(
        "import system; export void Probe(string name, string value) {\n"
        "  AsyncRequest r=system.async_create();\n"
        "  r.add_header(name,value);\n"
        "}", error, "headers.nc", debug);
    Check(bool(program), "compile HTTP header checks: " + error.message);
    if (!program) return;
    const auto probe = [&](const std::string& name, const std::string& value, const char* failure) {
        const auto result = program->Call("Probe", {NeoCore::Scalar::String(name), NeoCore::Scalar::String(value)});
        Check(!result.suspended() && (failure
            ? !result.ok() && result.error.message.find(failure) != std::string::npos && (!debug || result.error.line == 3)
            : result.ok()), std::string("HTTP header expected ") + (failure ? failure : "success") + ", got " + result.error.message);
    };
    const char* badName = "AsyncRequest.add_header: invalid HTTP header name";
    const char* badValue = "AsyncRequest.add_header: invalid HTTP header value";
    probe("", "ok", badName);
    probe(u8"X-\uD55C", "ok", badName);
    probe("X-Test", "", nullptr);
    probe("X-Test", u8"one\t\uD55C two", nullptr);
    const std::string token = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!#$%&'*+-.^_`|~";
    for (int i = 0; i <= 127; ++i)
    {
        const std::string text = std::string("A") + char(i) + "B";
        probe(text, "ok", token.find(char(i)) == std::string::npos ? badName : nullptr);
        probe("X-Test", text, (i < 32 && i != 9) || i == 127 ? badValue : nullptr);
    }
}

// 호스트에서 길이를 지정해 넘긴 문자열의 NUL과 그 뒤의 글자가 반환값에도 남는지 확인한다.
void EmbeddedNulStrings(bool debug)
{
    const std::string nul(1, '\0');
    const std::string first = u8"\uD55C";
    const std::string content = first + nul + "aB" + nul;
    const std::string input = " " + content + " ";
    const std::string replacement = "!" + nul;
    struct Case { const char* name; const char* expression; std::string expected; };
    const Case cases[] = {
        {"Slice", "s.sub(1, 5)", content},
        {"SliceNul", "s.sub(5, 1)", nul},
        {"Upper", "s.upper()", " " + first + nul + "AB" + nul + " "},
        {"Lower", "s.lower()", " " + first + nul + "ab" + nul + " "},
        {"Trim", "s.trim()", content},
        {"TrimLeft", "s.ltrim()", content + " "},
        {"TrimRight", "s.rtrim()", " " + content},
        {"Replace", "s.replace(key, value)", " " + first + replacement + "aB" + nul + " "},
        {"ReplaceAll", "s.replaceAll(key, value)", " " + first + replacement + "aB" + replacement + " "},
        {"SplitAtNul", "s.split(key)[1]", "aB"},
        {"SplitKeepsNul", "s.split(\"B\")[0]", " " + first + nul + "a"},
        {"RegexCapture", "s.regex_search(key)[0]", nul},
        {"RegexReplace", "s.regex_replace(key, value)", " " + first + replacement + "aB" + replacement + " "}
    };
    std::string source = "export int Find(string s, string key){return s.find(key);}\n";
    for (const Case& entry : cases)
        source += std::string("export string ") + entry.name + "(string s, string key, string value){return "
            + entry.expression + ";}\n";
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(source, error, "embedded-nul.nc", debug);
    Check(bool(program), "compile embedded-NUL string methods: " + error.message);
    if (!program) return;
    using NeoCore::Scalar;
    const auto sourceValue = Scalar::String(input);
    for (const Case& entry : cases)
    {
        const auto result = program->Call(entry.name, {sourceValue, Scalar::String(nul), Scalar::String(replacement)});
        Check(result.ok() && result.value.kind() == Scalar::Kind::String && result.value.asString() == entry.expected,
            std::string(entry.name) + " preserves all bytes: " + result.error.message);
    }
    const auto found = program->Call("Find", {sourceValue, Scalar::String(nul + " ")});
    Check(found.ok() && found.value.kind() == Scalar::Kind::Int && found.value.asInt() == 5,
        "find returns the character index of the entire matching needle");
    const auto missing = program->Call("Find", {sourceValue, Scalar::String(nul + "C")});
    Check(missing.ok() && missing.value.kind() == Scalar::Kind::Int && missing.value.asInt() == -1,
        "find rejects a needle differing after NUL");
}

// 같은 원문에서 탐색, 부분 문자열, 코드 포인트 읽기를 섞는다. 위치는 모두 원문 기준이다.
void StringPositions(bool debug)
{
    using namespace NeoCore;
    Error error;
    auto program = Program::Compile(u8R"NC(
        export int Walk(string s) {
            int count = 0;
            int pos = s.find(",");
            while (pos >= 0) {
                if (pos != count * 3 + 2 || s.sub(pos - 2, 2) != "한😀") return -1;
                if (s.codepoint(pos - 1) != 128512 || s.codepoint(pos) != 44) return -2;
                count++;
                pos = s.find(",", pos + 1);
            }
            for (int i in 0, count) {
                int start = s.len() - 3 * (i + 1);
                if (s.sub(start, 1) != "한" || s.find("😀", start) != start + 1) return -3;
            }
            return count;
        }
        export bool Change() {
            string s = "가" .. "😀나";
            if (s.find("나") != 2) return false;
            s = "AB" .. "다";
            if (s.codepoint(2) != 45796 || s.sub(1) != "B다") return false;
            s = s .. 3;
            string alias = s;
            s = s .. "🦊";
            return s.find("🦊", 2) == 4 && alias.sub(2) == "다3" && alias.codepoint(4) == -1;
        }
        export bool Bytes(string s) {
            return s.len() == 3 && s.sub(2) == "B" && s.find("B", 1) == 2 &&
                s.codepoint(2) == -1 && s.codepoint(1) == -1 && s.codepoint(0) == 65;
        }
        export bool Joined(string left, string right) {
            string s = left .. right;
            return s.len() == 2 && s.codepoint() == 44032 && s.find("b", 1) == 1 && s.sub(1) == "b";
        }
        export int Locate(string s, string needle, int start) { return s.find(needle, start); }
    )NC", error, "positions.nc", debug);
    Check(bool(program), "compile string positions: " + error.message);
    if (!program) return;
    std::string text;
    for (int i = 0; i < 1024; ++i) text += u8"한😀,";
    const auto walk = program->Call("Walk", {Scalar::String(text)});
    Check(walk.ok() && walk.value.asInt() == 1024, "alternate indexed operations in both directions");
    const auto changed = program->Call("Change");
    Check(changed.ok() && changed.value.asBool(), "overwrite, append and alias a previously searched string");
    const auto bad = program->Call("Bytes", {Scalar::String("A\xff" "B")});
    Check(bad.ok() && bad.value.asBool(), "equal byte and character counts do not prove valid ASCII");
    const auto repaired = program->Call("Joined", {Scalar::String("\xea"), Scalar::String("\xb0\x80" "b")});
    Check(repaired.ok() && repaired.value.asBool(), "recount split UTF-8 at a concatenation boundary");
    const std::string nul(1, '\0');
    const auto second = program->Call("Locate", {Scalar::String(nul + u8"한😀" + nul), Scalar::String(nul), Scalar::Int(1)});
    Check(second.ok() && second.value.asInt() == 3, "search after an embedded NUL returns a code point index");
}

void RegexReplacementBoundaries()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(
        "export string Replace(string s,string pattern){return s.regex_replace(pattern,\"#\");}", error);
    Check(bool(program), "compile regex replacement: " + error.message);
    if (!program) return;
    struct Case { const char* input; const char* pattern; const char* expected; };
    const Case cases[] = {{"a", "a*", "##"}, {"a", "a+", "#"}, {"", "a*", "#"}, {"ab", "", "#a#b#"},
        {"A\r\nB", "(*CRLF)(?:)", "#A#\r\n#B#"}, {"\r\n", "(*ANY)(?:)", "#\r\n#"},
        {"\r\n", "(*ANYCRLF)(?:)", "#\r\n#"}, {"\r\n", "(*LF)(?:)", "#\r#\n#"}};
    for (const auto& c : cases)
    {
        auto value = program->Call("Replace", {NeoCore::Scalar::String(c.input), NeoCore::Scalar::String(c.pattern)});
        Check(value.ok() && value.value.asString() == c.expected, std::string("regex replacement: ") + c.pattern);
    }
}

// 정규식은 UTF-8 코드 포인트 단위로 일치하며, 유효한 입력에서 깨진 UTF-8을 만들지 않는다.
void RegexUnicode()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(
        "export string Replace(string s,string pattern,string to,bool fold){return s.regex_replace(pattern,to,fold);}\n"
        "export bool Match(string s,string pattern,bool fold){return s.regex_match(pattern,fold);}\n"
        "export string Search(string s,string pattern){return s.regex_search(pattern)[0];}\n"
        "export string Capture(string s,string pattern){return s.regex_search(pattern)[1];}\n"
        R"NC(export bool End(){return "abc\n".regex_search("c$")==null;})NC", error);
    Check(bool(program), "compile regex unicode: " + error.message);
    if (!program) return;
    using NeoCore::Scalar;
    const std::string han = u8"한", acute = u8"é", grave = u8"è", upperAcute = u8"É";
    const std::string emoji = u8"\U0001F600";
    struct ReplaceCase { const char* name; std::string input, pattern, to; bool fold; std::string expected; };
    const ReplaceCase replaces[] = {
        {"empty pattern keeps a character whole", han, "", "-", false, "-" + han + "-"},
        {"empty pattern between characters", han + "a" + emoji, "", "-", false, "-" + han + "-a-" + emoji + "-"},
        {"class member is a character", acute + grave, "[" + acute + "]", "", false, grave},
        {"dot consumes a character", han + "a" + emoji, ".", "#", false, "###"},
        {"optional match advances by character", han + han, "x*", "-", false, "-" + han + "-" + han + "-"},
        {"newline convention with characters", han + "\r\n" + han, "(*CRLF)(?:)", "-", false, "-" + han + "-\r\n-" + han + "-"},
        {"case folding beyond ASCII", upperAcute, acute, "x", true, "x"},
        {"case kept without folding", upperAcute, acute, "x", false, upperAcute},
        {"mixed escapes with captures", han + emoji, "(\\uD55C)(\\x{1F600})", "$2$1", false, emoji + han},
        {"greedy dot gives back the final CR", "one\rtwo\r", R"(.*\R)", "#", false, "#"},
        {"preserve the unmatched suffix", u8"a\u2028b", R"(\N+\R)", "#", false, "#b"},
        {"negated properties leave the separator", u8"1한글 ", R"(\P{N}+\P{Z})", "#", false, "1# "},
        {"group reference", han + "=" + emoji, "(.+)=(.+)", "$2=$1", false, emoji + "=" + han}
    };
    for (const auto& c : replaces)
    {
        auto value = program->Call("Replace", {Scalar::String(c.input), Scalar::String(c.pattern), Scalar::String(c.to), Scalar::Bool(c.fold)});
        Check(value.ok() && value.value.asString() == c.expected, std::string("regex unicode replacement: ") + c.name);
    }
    struct MatchCase { const char* name; std::string input, pattern; bool fold, expected; };
    const MatchCase matches[] = {
        {"dot is one character", acute, "^.$", false, true},
        {"dot is not one byte", acute, "^..$", false, false},
        {"character range", han, u8"[가-힣]", false, true},
        {"range excludes a neighbor block", u8"ㄱ", u8"[가-힣]", false, false},
        {"unicode property", han, "\\p{L}", false, true},
        // 두 부정 속성에 모두 속하는 문자는 앞쪽 반복에서 뒤쪽으로 넘길 수 있어야 한다.
        {"negated scripts", "aa", R"(\P{sc=Hiragana}+\P{sc=Katakana})", false, true},
        {"negated script extensions", "aa", R"(\P{scx=Hiragana}+\P{scx=Katakana})", false, true},
        {"negated categories", u8"한글", R"(\P{N}+\P{Z})", false, true},
        {"first property excludes a number", u8"1글", R"(\P{N}+\P{Z})", false, false},
        {"last property excludes a separator", u8"한 ", R"(\P{N}+\P{Z})", false, false},
        {"overlap requires a second character", "a", R"(\p{Xan}+\P{L&})", false, false},
        {"cased letter cannot end the match", "ab", R"(\p{Xan}+\P{L&})", false, false},
        {"CRLF stays a single newline", "\r\n", R"(\R+\s)", false, false},
        {"ordinary LF", "a\n", R"(.+\R)", false, true},
        {"ordinary CRLF", "a\r\n", R"(\N+\R)", false, true},
        {"CRLF stays atomic before dot", "\r\n", R"(\R+.)", false, false},
        {"explicit possessive dot", "a\r", R"(.++\R)", false, false},
        {"atomic newline repeat", "\r\r", R"((?>\R+).)", false, false},
        {"non-newline with bounded repeat", "a\r", R"(\N{1,3}\R)", false, true},
        {"CR as the newline convention", "a\n", R"((*CR).+\R)", false, true},
        {"ANY excludes CR from dot", "\r\r", R"((*ANY).+\R)", false, false},
        {"BSR restricts newline sequences", u8"a\u2028", R"((*BSR_ANYCRLF).+\R)", false, false},
        {"dot after a bracket class", "xa\r", R"([x].+\R)", false, true},
        {"dot after extended comment", "a\r", "(?x)# \\Q\n.+\\R", false, true},
        {"explicit possessive repeat", "a1", R"(\p{Xan}++\P{L&})", false, false},
        {"explicit atomic group", "a1", R"((?>\p{Xan}+)\P{L&})", false, false},
        {"case folding with a property", "Aa1", R"(a\p{Xan}+\P{L&})", true, true},
        {"quote in a comment before properties", "a1", R"((?#\Q)\p{Xan}+\P{L&})", false, true},
        // 일반 패턴에서 자동 소유 반복을 끄면 a+가 실패할 때마다 되돌아가 한도를 넘는다.
        {"ASCII repeat stays optimized", std::string(200, 'a') + "bc", R"((*LIMIT_MATCH=10)^a+b$)", false, false},
        {"escaped property stays literal", std::string(200, 'a') + "bc", R"((*LIMIT_MATCH=10)^a+b\\p$)", false, false},
        {"quoted property stays literal", std::string(200, 'a') + "bc", R"((*LIMIT_MATCH=10)^a+b\Q\p\E$)", false, false},
        {"commented property stays ignored", std::string(200, 'a') + "bc", R"((*LIMIT_MATCH=10)^a+b(?#\p)$)", false, false},
        // \R과 . 또는 \N이 겹쳐도 앞쪽 a+와 b는 배타적이다. 패턴 전체의
        // 최적화를 끄면 마지막 항목에서 실패한 뒤 a+까지 되돌아가 한도를 넘는다.
        {"dot before newline keeps prefix optimized", std::string(200, 'a') + "bc", R"((*LIMIT_MATCH=10)^a+b.+\R$)", false, false},
        {"non-newline before newline keeps prefix optimized", std::string(200, 'a') + "bc", R"((*LIMIT_MATCH=10)^a+b\N+\R$)", false, false},
        {"newline before dot keeps prefix optimized", std::string(200, 'a') + "b\r", R"((*LIMIT_MATCH=10)^a+b\R+.$)", false, false},
        {"newline before non-newline keeps prefix optimized", std::string(200, 'a') + "b\r", R"((*LIMIT_MATCH=10)^a+b\R+\N$)", false, false},
        {"word class stays ASCII", han, "\\w", false, false},
        {"word class with UCP", han, "(*UCP)\\w", false, true},
        {"BMP escape", han, "\\uD55C", false, true},
        {"hex byte", "A", "\\x41", false, true},
        {"braced BMP", han, "\\x{d55c}", false, true},
        {"braced supplementary", emoji, "\\x{1F600}", false, true},
        {"braced range", han, "[\\x{AC00}-\\x{D7A3}]", false, true},
        {"mixed range", han, "[\\uAC00-\\x{D7A3}]", false, true},
        {"mixed escapes", han + emoji, "\\uD55C\\x{1F600}", false, true},
        {"numeric escape is not a repeat", "xxx", "\\x{3}", false, false},
        {"numeric escape", std::string(1, '\x03'), "\\x{3}", false, true},
        {"zero escape", std::string(1, '\0'), "\\u0000", false, true},
        {"escaped dot stays literal", "a", "\\u002e", false, false},
        {"exactly four hex digits", "Aa", "\\u0041a", false, true},
        {"escaped slash", R"(\u0041)", R"(\\u0041)", false, true},
        {"odd slash count", R"(\A)", R"(\\\u0041)", false, true},
        {"quoted text", R"(\u0041\x{42}C)", R"(\Q\u0041\x{42}\E\u0043)", false, true},
        {"unterminated quote", R"(\u0041)", R"(\Q\u0041)", false, true},
        {"quoted class", "u", R"([\Q\u0041\E])", false, true},
        {"quote inside comment", "A", R"((?#\Q)\u0041)", false, true},
        {"scoped extended comment", "A#B", "(?x:#\\Q\n\\u0041)#\\u0042", false, true},
        {"escaped hash", "#A", R"((?x)\#\u0041)", false, true},
        {"POSIX class with hash", "BA", R"((?x)[[:alpha:]#]\u0041\Q\E)", false, true},
        {"LF comment includes CR", "A", "(?x)#\r\\Q\n\\u0041", false, true},
        {"any newline comment", "A", "(*ANY)(?x)#\\Q\v\\u0041", false, true},
        {"CR comment", "A", "(*CR)(?x)#\\Q\r\\u0041", false, true},
        {"mixed escape folding", "ab", "\\u0041\\x{42}", true, true},
        {"case sensitive cache entry", "ab", "\\u0041\\x{42}", false, false},
        {"backreference after expansion", "Axx", "\\u0041(x)\\1", false, true},
        {"unmatched backreference", "", "(a)|\\1", false, true},
        {"character outside the BMP", emoji, "^.$", false, true},
        {"ASCII folding", "E", "e", true, true}
    };
    for (const auto& c : matches)
    {
        auto value = program->Call("Match", {Scalar::String(c.input), Scalar::String(c.pattern), Scalar::Bool(c.fold)});
        Check(value.ok() && value.value.asBool() == c.expected, std::string("regex unicode match: ") + c.name);
    }
    // 두 클래스에 모두 속하는 마지막 문자를 뒤쪽에 넘겨야 한다. 같은 패턴을 세 API에서
    // 차례로 호출해 캐시된 정규식과 \uHHHH를 바꾼 정규식도 동일하게 동작하는지 확인한다.
    const struct { const char* name; std::string text, pattern; } overlaps[] = {
        {"alphanumeric and uncased", "a1", R"(\p{Xan}+\P{L&})"},
        {"shared script extensions", u8"\u3001\u3001", R"(\p{Hangul}+\p{Common})"},
        {"horizontal space", u8"\u00a0\u00a0", R"(\S+\h)"},
        {"vertical space in reverse order", u8"\u2028\u2028", R"(\v+\S)"},
        {"Unicode newline", u8"\u0085\u0085", R"(\S+\R)"},
        {"newlines and ASCII space", "\r\n\n", R"(\R+\s)"},
        {"Unicode word and mark", u8"e\u0301", R"((*UCP)\w+\p{M})"},
        {"Unicode word and literal mark", u8"e\u0301", R"((*UTF)(*UCP)\w+\u0301)"},
        {"word and connector", u8"x\u203f", R"(\p{Xwd}+\p{Pc})"}
    };
    const auto checkOverlap = [&](const std::string& name, const std::string& text, const std::string& expression)
    {
        const Scalar input = Scalar::String(text), pattern = Scalar::String(expression);
        const auto match = program->Call("Match", {input, pattern, Scalar::Bool(false)});
        Check(match.ok() && match.value.asBool(), "regex overlap match: " + name);
        const auto found = program->Call("Search", {input, pattern});
        Check(found.ok() && found.value.asString() == text, "regex overlap search: " + name);
        const auto replaced = program->Call("Replace", {input, pattern, Scalar::String("#"), Scalar::Bool(false)});
        Check(replaced.ok() && replaced.value.asString() == "#", "regex overlap replacement: " + name);
    };
    for (const auto& c : overlaps) checkOverlap(c.name, c.text, c.pattern);

    // 기본 줄바꿈은 LF다. 나머지 줄바꿈은 . 또는 \N과 \R이 모두 소비할 수 있다.
    const struct { const char* name; std::string text; } breaks[] = {
        {"CR", "\r"}, {"VT", "\v"}, {"FF", "\f"}, {"NEL", u8"\u0085"},
        {"LS", u8"\u2028"}, {"PS", u8"\u2029"}
    };
    for (const auto& br : breaks)
    {
        for (const std::string token : {".", "\\N"})
        {
            checkOverlap(token + " before " + br.name, "a" + br.text, token + "+\\R");
            checkOverlap(token + " after " + br.name, br.text + br.text, "\\R+" + token);
        }
    }
    const auto search = program->Call("Search", {Scalar::String(u8"1한글 "), Scalar::String(R"(\P{N}+\P{Z})")});
    Check(search.ok() && search.value.asString() == u8"한글", "regex search backtracks across negated properties");
    auto capture = program->Call("Capture", {Scalar::String(acute + "a"), Scalar::String("(.)a")});
    Check(capture.ok() && capture.value.asString() == acute, "regex unicode capture is a whole character");
    capture = program->Call("Capture", {Scalar::String(han + emoji), Scalar::String("\\uD55C(\\x{1F600})")});
    Check(capture.ok() && capture.value.asString() == emoji, "mixed escapes in regex search");
    const auto end = program->Call("End");
    Check(end.ok() && end.value.asBool(), "dollar requires the end of the subject by default");

    // 변환된 패턴에서 역참조의 위치가 달라져도 첫 실행과 캐시 재사용 시 같은 예산을 적용한다.
    std::string repeated = "\\u0061(a{4096})";
    for (int i = 0; i < 320; ++i) repeated += "(?!\\1)";
    for (int i = 0; i < 2; ++i)
    {
        const auto limited = program->Call("Match", {Scalar::String(std::string(4097, 'a')),
            Scalar::String(repeated), Scalar::Bool(false)});
        Check(!limited.ok() && limited.error.message.find("work limit") != std::string::npos,
            "charge backreferences after a Unicode escape");
    }
    struct ErrorCase { const char* name; std::string input, pattern; const char* message; };
    const ErrorCase errors[] = {
        {"explicit backtracking limit", std::string(200, 'a') + "bc",
            R"((*NO_AUTO_POSSESS)(*LIMIT_MATCH=10)^a+b$)", "backtracking limit"},
        {"byte escape", acute, "\\C", "invalid regular expression"},
        {"empty code point", "x{}", "\\x{}", "invalid regular expression"},
        {"invalid hex", "x{zz}", "\\x{zz}", "invalid regular expression"},
        {"out of range", "", "\\x{110000}", "invalid regular expression"},
        {"braced surrogate", "", "\\x{D800}", "invalid regular expression"},
        {"BMP surrogate", "", "\\uD800", "invalid regular expression"},
        {"invalid pattern bytes", "a", "\xFF", "invalid regular expression"},
        {"invalid subject bytes", "a\xFF", ".", "not valid UTF-8"},
        {"truncated subject character", han.substr(0, 2), ".", "not valid UTF-8"}
    };
    for (const auto& c : errors)
    {
        auto value = program->Call("Match", {Scalar::String(c.input), Scalar::String(c.pattern), Scalar::Bool(false)});
        Check(!value.ok() && value.error.message.find(c.message) != std::string::npos,
            std::string("regex unicode error: ") + c.name + " -> " + value.error.message);
    }
}

void CoroutineResumeDepth(bool debug)
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(R"NC(import coroutine;
        int visits = 0;
        coroutine<fn(int)->void> saved = null;
        void Step(int left) {
            visits += 1;
            if (left > 1) {
                coroutine<fn(int)->void> child = coroutine.create(Step);
                if (visits == 64) { saved = child; sleep(0); }
                coroutine.resume(child, left - 1);
            }
            yield;
        }
        export int Chain(int n) {
            visits = 0;
            coroutine<fn(int)->void> first = coroutine.create(Step);
            coroutine.resume(first, n);
            return visits;
        }
        export int Recover() {
            if (visits != 64 || coroutine.status(saved) != "suspended") return -1;
            coroutine.resume(saved, 1);
            saved = null;
            return visits;
        }
    )NC", error, "depth.nc", debug);
    Check(bool(program), "compile coroutine depth test: " + error.message);
    if (!program) return;
    const auto baseline = NeoCore::GetAllocationStats().coroutines;
    const auto allowed = program->Call("Chain", {NeoCore::Scalar::Int(64)});
    Check(allowed.ok() && !allowed.suspended() && allowed.value.asInt() == 64,
        "64 nested coroutine resumes are allowed: " + allowed.error.message);

    // 65번째 핸들은 생성해 보관할 수 있다. 호스트에 잠시 복귀해도 부모 64개의 깊이는 유지된다.
    const auto paused = program->Call("Chain", {NeoCore::Scalar::Int(65)});
    Check(paused.suspended() && NeoCore::GetAllocationStats().coroutines == baseline + 65,
        "hold a suspended child while 64 coroutines are active");
    if (!paused.suspended()) return;
    const auto rejected = program->Resume();
    Check(!rejected.ok() && !rejected.suspended() &&
        rejected.error.message.find("coroutine resume depth exceeded") != std::string::npos,
        "reject the 65th resume: " + rejected.error.message);
    if (debug) Check(rejected.error.line == 9, "depth error points to the rejected resume");
    program->CollectGarbage(true);
    Check(NeoCore::GetAllocationStats().coroutines == baseline + 1, "unwind the parent chain on error");
    const auto recovered = program->Call("Recover");
    Check(recovered.ok() && recovered.value.asInt() == 65, "resume the unmodified child after unwinding");
    const auto again = program->Call("Chain", {NeoCore::Scalar::Int(64)});
    Check(again.ok() && again.value.asInt() == 64, "reuse all 64 levels after error and yield");
    program->CollectGarbage(true);
    Check(NeoCore::GetAllocationStats().coroutines == baseline, "release all coroutine contexts");
}

// 코루틴 밖의 yield는 남은 문장을 버린 채 완료로 끝나지 않고 런타임 오류로 멈춘다.
void YieldOutsideCoroutine(bool debug)
{
    const char* const message="yield is not allowed outside a coroutine";
    const char* const exports[]={
        "export int Probe(){yield;return 1;}",
        "void Step(){yield;}export int Probe(){Step();return 1;}",
        "int Value(){yield;return 42;}export int Probe(){return Value();}",
        // 끝난 코루틴이 남긴 상태가 메인의 yield를 허용하지 않는다.
        "import coroutine;void Task(int n){yield;}export int Probe(){coroutine<fn(int)->void> co=coroutine.create(Task);"
            "coroutine.resume(co,1);coroutine.resume(co,1);yield;return 1;}"
    };
    for (const char* source:exports)
    {
        NeoCore::Error error;
        auto program=NeoCore::Program::Compile(source,error,"yield.nc",debug);
        Check(bool(program),std::string("compile yield case: ")+error.message+" source: "+source);
        if (!program) continue;
        const auto result=program->Call("Probe");
        Check(!result.ok() && !result.suspended(),std::string("yield outside a coroutine fails: ")+source);
        Check(result.error.message.find(message)!=std::string::npos,"yield failure names the cause: "+result.error.message);
        if (debug) Check(result.error.line>0,"yield failure keeps its source location");
    }
    {
        // 최상위 코드의 yield는 컴파일 단계에서 거부한다.
        NeoCore::Error error;
        auto program=NeoCore::Program::Compile("int after=0;\nyield;\nafter=1;",error,"yield.nc",debug);
        Check(!program && error.message.find("yield is only allowed in a function")!=std::string::npos,
            "top-level yield is a compile error: "+error.message);
    }
    {
        // 코루틴 안의 yield는 그대로 재개자에게 돌아가고, 중첩 함수의 yield도 코루틴을 멈춘다.
        NeoCore::Error error;
        auto program=NeoCore::Program::Compile(
            "import coroutine;int seen=0;void Park(){yield;}void Task(int n){seen=1;yield;seen=2;Park();seen=n;}"
            "export int Probe(){coroutine<fn(int)->void> co=coroutine.create(Task);int trace=0;"
            "for(int i in 0,3){coroutine.resume(co,7);trace=trace*10+seen;}return trace;}",
            error,"yield.nc",debug);
        Check(bool(program),"compile coroutine yield: "+error.message);
        if (program)
        {
            const auto result=program->Call("Probe");
            Check(result.ok() && result.value.asInt()==127,"yield inside a coroutine returns to its resumer: "+result.error.message);
        }
    }
}

// int(text)·float(text)는 문자열 전체가 문법에 맞을 때만 값을 돌려주고, 그렇지 않으면 런타임 오류다.
// system.intOr·floatOr는 같은 판정으로 오류 대신 기본값을 돌려준다.
void NumericTextConversions(bool debug)
{
    using NeoCore::Scalar;
    NeoCore::Error error;
    auto program=NeoCore::Program::Compile(
        "import system;"
        "int savedInt=0;float savedFloat=0.0;"
        "export void SaveInt(string s){savedInt=int(s);}"
        "export void SaveFloat(string s){savedFloat=float(s);}"
        "export bool Saved(){return savedInt==42 && savedFloat==1.25;}"
        "export int ToInt(string s){return int(s);}"
        "export float ToFloat(string s){return float(s);}"
        "export int IntOr(string s,int d){return system.intOr(s,d);}"
        "export float FloatOr(string s,float d){return system.floatOr(s,d);}"
        "export int NullInt(){string s=null;return int(s);}"
        "export float NullFloat(){string s=null;return float(s);}"
        "export int NullOr(){string s=null;return system.intOr(s,-5)+int(system.floatOr(s,-7.0));}"
        "export int After(){int seen=1;seen=int(\"l00\")+5;return seen;}",
        error,"numeric-text.nc",debug);
    Check(bool(program),"compile numeric text conversions: "+error.message);
    if (!program) return;

    // 변환과 대입을 한 명령으로 합쳐도 오류가 나면 이전 전역값을 유지한다.
    Check(program->Call("SaveInt",{Scalar::String("42")}).ok() &&
        program->Call("SaveFloat",{Scalar::String("1.25")}).ok(),"initialize conversion destinations");
    const Scalar invalidInputs[]={Scalar::String("bad"),Scalar::String("1e400"),Scalar::Null()};
    for (const Scalar& input:invalidInputs)
    {
        Check(!program->Call("SaveInt",{input}).ok(),"reject failed int assignment");
        Check(!program->Call("SaveFloat",{input}).ok(),"reject failed float assignment");
        const auto saved=program->Call("Saved");
        Check(saved.ok() && saved.value.asBool(),"conversion failures preserve both destinations");
    }

    struct IntCase { const char* text; long long value; };
    const IntCase ints[]={
        {"0",0},{"-0",0},{"+7",7},{"-7",-7},{"007",7},{"12345",12345},
        {"9223372036854775807",9223372036854775807LL},{"-9223372036854775808",-9223372036854775807LL-1}
    };
    for (const IntCase& item:ints)
    {
        const auto result=program->Call("ToInt",{Scalar::String(item.text)});
        Check(result.ok() && result.value.asInt()==item.value,std::string("int(text) accepts '")+item.text+"': "+result.error.message);
        const auto fallback=program->Call("IntOr",{Scalar::String(item.text),Scalar::Int(-99)});
        Check(fallback.ok() && fallback.value.asInt()==item.value,std::string("system.intOr reads '")+item.text+"'");
    }
    struct FloatCase { const char* text; double value; };
    const FloatCase floats[]={
        {"0",0.0},{"1.25",1.25},{"-1.25",-1.25},{"+2",2.0},{"1.",1.0},{".5",0.5},{"1e3",1000.0},{"1E3",1000.0},
        {"18446744073709553665.",18446744073709555712.0},{"18446744073709553665.e0",18446744073709555712.0},
        {"000123.4",123.4},{"+000.5",0.5},{"-.5",-0.5},{"1.e-2",0.01},{"000e10",0.0},{"0.e999",0.0},
        {"1.5e-3",0.0015},{"1e+2",100.0},{"12",12.0},{"1e-400",0.0},{"1.7976931348623157e+308",1.7976931348623157e308}
    };
    for (const FloatCase& item:floats)
    {
        const auto result=program->Call("ToFloat",{Scalar::String(item.text)});
        Check(result.ok() && result.value.asFloat()==item.value,std::string("float(text) accepts '")+item.text+"': "+result.error.message);
        const auto fallback=program->Call("FloatOr",{Scalar::String(item.text),Scalar::Float(-99.0)});
        Check(fallback.ok() && fallback.value.asFloat()==item.value,std::string("system.floatOr reads '")+item.text+"'");
    }
    for (const char* text:{"-0","-000","-00.0","-000e+1","-0.e999","-1e-400"})
    {
        const auto negativeZero=program->Call("ToFloat",{Scalar::String(text)});
        Check(negativeZero.ok() && negativeZero.value.asFloat()==0.0 && std::signbit(negativeZero.value.asFloat()),
            std::string("float(text) keeps negative zero for ")+text);
    }

    const std::string nul("12\0" "3",4);
    const std::string invalidInts[]={"","abc","12abc","12.9","1e3","0x10"," 12","12 ","--7","+","-","1 2","1_000","\xEF\xBC\x91",nul};
    for (const std::string& text:invalidInts)
    {
        const auto result=program->Call("ToInt",{Scalar::String(text)});
        Check(!result.ok() && !result.suspended() && result.error.message.find("cannot convert string '")!=std::string::npos
            && result.error.message.find("' to int")!=std::string::npos,"int(text) rejects '"+text+"': "+result.error.message);
        const auto fallback=program->Call("IntOr",{Scalar::String(text),Scalar::Int(-99)});
        Check(fallback.ok() && fallback.value.asInt()==-99,"system.intOr falls back for '"+text+"'");
    }
    const std::string invalidFloats[]={"","abc","1.5abc","1,5","0x10","0x1p3","inf","-inf","infinity","nan","NaN"," 1.5","1.5 ",".","e3","1e","1e+","1.2.3","--1",nul};
    for (const std::string& text:invalidFloats)
    {
        const auto result=program->Call("ToFloat",{Scalar::String(text)});
        Check(!result.ok() && !result.suspended() && result.error.message.find("cannot convert string '")!=std::string::npos
            && result.error.message.find("' to float")!=std::string::npos,"float(text) rejects '"+text+"': "+result.error.message);
        const auto fallback=program->Call("FloatOr",{Scalar::String(text),Scalar::Float(-99.0)});
        Check(fallback.ok() && fallback.value.asFloat()==-99.0,"system.floatOr falls back for '"+text+"'");
    }
    const char* const intRange[]={"9223372036854775808","-9223372036854775809","99999999999999999999999999"};
    for (const char* text:intRange)
    {
        const auto result=program->Call("ToInt",{Scalar::String(text)});
        Check(!result.ok() && result.error.message.find("is out of range for int")!=std::string::npos,
            std::string("int(text) reports the range for '")+text+"': "+result.error.message);
        const auto fallback=program->Call("IntOr",{Scalar::String(text),Scalar::Int(-99)});
        Check(fallback.ok() && fallback.value.asInt()==-99,std::string("system.intOr falls back for '")+text+"'");
    }
    const char* const floatRange[]={"1e400","-1e400","1.8e308"};
    for (const char* text:floatRange)
    {
        const auto result=program->Call("ToFloat",{Scalar::String(text)});
        Check(!result.ok() && result.error.message.find("is out of range for float")!=std::string::npos,
            std::string("float(text) reports the range for '")+text+"': "+result.error.message);
        const auto fallback=program->Call("FloatOr",{Scalar::String(text),Scalar::Float(-99.0)});
        Check(fallback.ok() && fallback.value.asFloat()==-99.0,std::string("system.floatOr falls back for '")+text+"'");
    }
    {
        // null 문자열은 변환에서는 오류이고, 기본값 지정형에서는 기본값이다.
        const auto nullInt=program->Call("NullInt");
        Check(!nullInt.ok() && nullInt.error.message.find("cannot convert a null string to int")!=std::string::npos,
            "int(null string) fails: "+nullInt.error.message);
        const auto nullFloat=program->Call("NullFloat");
        Check(!nullFloat.ok() && nullFloat.error.message.find("cannot convert a null string to float")!=std::string::npos,
            "float(null string) fails: "+nullFloat.error.message);
        const auto nullOr=program->Call("NullOr");
        Check(nullOr.ok() && nullOr.value.asInt()==-12,"fallback forms accept a null string: "+nullOr.error.message);
    }
    {
        // 실패한 변환 뒤의 문장은 실행되지 않고, 디버그 정보가 있으면 위치가 남는다.
        const auto after=program->Call("After");
        Check(!after.ok() && after.error.message.find("cannot convert string 'l00' to int")!=std::string::npos,
            "a failed conversion stops the call: "+after.error.message);
        if (debug) Check(after.error.line>0,"conversion failure keeps its source location");
    }
    {
        // 긴 문자열은 진단에서 잘린다.
        const auto result=program->Call("ToInt",{Scalar::String(std::string(200,'x'))});
        Check(!result.ok() && result.error.message.find(std::string(40,'x')+"...' to int")!=std::string::npos
            && result.error.message.find(std::string(41,'x'))==std::string::npos,"long text is shortened in the diagnostic");
    }
}

void TrimWhitespace(bool debug)
{
    using namespace NeoCore;
    Error error;
    auto program = Program::Compile(
        "export string Both(string s){return s.trim();}\n"
        "export string Left(string s){return s.ltrim();}\n"
        "export string Right(string s){return s.rtrim();}\n", error, "trim.nc", debug);
    Check(bool(program), "compile whitespace methods: " + error.message);
    if (!program) return;

    const std::string whitespace = " \t\r\n\v\f";
    const std::string content = u8"\u00a0\uD55C" + whitespace + u8"\uAE00\u3000";
    const auto verify = [&](const std::string& input, const std::string& both,
        const std::string& left, const std::string& right) {
        const auto value = Scalar::String(input);
        const auto check = [&](const char* name, const std::string& expected) {
            const auto result = program->Call(name, {value});
            Check(result.ok() && result.value.kind() == Scalar::Kind::String && result.value.asString() == expected,
                std::string(name) + " trims only the requested ASCII whitespace");
        };
        check("Both", both);
        check("Left", left);
        check("Right", right);
    };
    verify("", "", "", "");
    verify(whitespace, "", "", "");
    verify(content, content, content, content);
    verify("\r\nline\r\n", "line", "line\r\n", "\r\nline");
    verify(whitespace + content + whitespace, content, content + whitespace, whitespace + content);
    for (char c : whitespace) verify(c + content + c, content, content + c, c + content);
}

void StringCaseLocales()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(
        "export string Upper(string s){return s.upper();} export string Lower(string s){return s.lower();}",
        error, "string-case.nc");
    Check(bool(program), "compile string case methods: " + error.message);
    if (!program) return;

    const std::string unicode = std::string(1, '\0') + u8"\u00e9\u00df\u0130\u0131\ud55c\U0001f600";
    const auto input = NeoCore::Scalar::String("@aAzZiI[`{" + unicode + "iX");
    const std::string saved = std::setlocale(LC_CTYPE, nullptr);
    const char* locales[] = {"C",
#ifdef _WIN32
        "German_Germany.1252", "Turkish.1254", ".UTF8"
#else
        "de_DE.ISO-8859-1", "tr_TR.ISO-8859-9", "C.UTF-8"
#endif
    };
    for (const char* locale : locales)
    {
        const char* active = std::setlocale(LC_CTYPE, locale);
        if (!active)
        {
            std::printf("String case: %s unavailable\n", locale);
            continue;
        }
        const std::string activeName = active;
        std::printf("String case: testing %s\n", locale);
        const auto upper = program->Call("Upper", {input});
        Check(upper.ok() && upper.value.kind() == NeoCore::Scalar::Kind::String &&
            upper.value.asString() == "@AAZZII[`{" + unicode + "IX", std::string("upper preserves UTF-8 bytes in ") + locale);
        const auto lower = program->Call("Lower", {input});
        Check(lower.ok() && lower.value.kind() == NeoCore::Scalar::Kind::String &&
            lower.value.asString() == "@aazzii[`{" + unicode + "ix", std::string("lower preserves UTF-8 bytes in ") + locale);
        Check(activeName == std::setlocale(LC_CTYPE, nullptr), std::string("string methods preserve host LC_CTYPE ") + locale);
    }
    const char* restored = std::setlocale(LC_CTYPE, saved.c_str());
    Check(restored && saved == restored, "restore original LC_CTYPE");
}

void NumericAndNullable(bool debug)
{
    NeoCore::TypeRegistry types;
    std::string body=Prefix()+"export int Probe(){";
    for (const NeoCore::ApiDeclaration& declaration : NeoCore::CoreApi())
        if (declaration.owner=="math")
        {
            const NeoCore::ApiCallSignature signature=NeoCore::ResolveApiSignature(types,declaration,NeoCore::InvalidType);
            body+=Call(types,declaration,signature,"math",signature.minimum);
        }
    body+="return 1;}";
    Runtime(body,true,debug);
    Runtime("export int Probe(){string s=\"abc\";return s.sub(9223372036854775807,2).len()+s.sub(-3,2).len();}",true,debug);
    const struct Failure { const char* statement; const char* reason; } cases[]={
        {"string s=null;s.sub(0,1);", "cannot call 'string.sub' on a null string"},
        {"string s=null;\"abc\".find(s);", "string.find: argument 'text' cannot be null"},
        {"string s=null;\"abc\".find(s,10);", "string.find: argument 'text' cannot be null"},
        {"string s=null;\"abc\".split(s);", "string.split: argument 'separator' cannot be null"},
        {"string s=null;\"abc\".replace(s,\"x\");", "string.replace: argument 'from' cannot be null"},
        {"string s=null;\"abc\".replace(\"a\",s);", "string.replace: argument 'to' cannot be null"},
        {"string s=null;\"abc\".replaceAll(s,\"x\");", "string.replaceAll: argument 'from' cannot be null"},
        {"string s=null;\"abc\".replaceAll(\"a\",s);", "string.replaceAll: argument 'to' cannot be null"},
        {"string s=null;\"abc\".regex_match(s);", "string.regex_match: argument 'pattern' cannot be null"},
        {"string s=null;\"abc\".regex_search(s);", "string.regex_search: argument 'pattern' cannot be null"},
        {"string s=null;\"abc\".regex_replace(s,\"a\");", "string.regex_replace: argument 'pattern' cannot be null"},
        {"string s=null;\"abc\".regex_replace(\"a\",s,true);", "string.regex_replace: argument 'replacement' cannot be null"},
        {"system.utc_date(null,0);", "system.utc_date: argument 'format' cannot be null"},
        {"system.date(null,0);", "system.date: argument 'format' cannot be null"},
        {"system.utc_parse_ms(null);", "system.utc_parse_ms: argument 'text' cannot be null"},
        {"TimeSpan s=null;system.time_span_ms(1).add(s);", "time_span operation expects a time_span"},
        {"list<int> xs=[2,1];fn(int,int)->bool cmp=null;xs.sort(cmp);", "list.sort: argument 'comparator' cannot be null"},
        {"map<string,int> m={\"a\":1};fn(int,int)->bool cmp=null;m.sort(cmp);", "map.sort: argument 'comparator' cannot be null"},
        {"AsyncRequest r=system.async_create();r.get(-2,\"url\",fn(bool ok,string body)->void{});", "HTTP timeout must be -1 or nonnegative"},
        {"AsyncRequest r=system.async_create();r.post(-2,\"url\",\"x\",fn(bool ok,string body)->void{});", "HTTP timeout must be -1 or nonnegative"},
        {"AsyncRequest request=system.async_create();request.get(1,null,fn(bool ok,string body)->void{});", "AsyncRequest.get: argument 'url' cannot be null"},
        {"AsyncRequest request=system.async_create();fn(bool,string)->void cb=null;request.get(1,\"https://example.invalid\",cb);", "AsyncRequest.get: argument 'callback' cannot be null"},
        {"AsyncRequest request=system.async_create();request.add_header(null,\"x\");", "AsyncRequest.add_header: argument 'name' cannot be null"},
        {"AsyncRequest r=system.async_create();r.add_header(\"key\",null);", "AsyncRequest.add_header: argument 'value' cannot be null"},
        {"AsyncRequest r=system.async_create();r.post(1,null,\"x\",fn(bool ok,string body)->void{});", "AsyncRequest.post: argument 'url' cannot be null"},
        {"AsyncRequest r=system.async_create();r.post(1,\"url\",null,fn(bool ok,string body)->void{});", "AsyncRequest.post: argument 'body' cannot be null"},
        {"AsyncRequest r=system.async_create();r.post(1,\"url\",\"x\",null);", "AsyncRequest.post: argument 'callback' cannot be null"},
        {"coroutine<fn()->void> co=null;coroutine.resume(co);", "coroutine.resume: argument 'task' cannot be null"},
        {"fn()->void f=null;coroutine.create(f);", "coroutine.create: argument 'entry' cannot be null"},
        {"coroutine<fn()->void> co=null;coroutine.status(co);", "coroutine.status: argument 'task' cannot be null"},
        {"coroutine<fn()->void> co=null;coroutine.close(co);", "coroutine.close: argument 'task' cannot be null"},
        {"coroutine<fn()->void> co=coroutine.create(fn()->void{});coroutine.resume(co);coroutine.resume(co);", "cannot resume a dead coroutine"},
        {"array<int> a=array<int>(-1);", "array length cannot be negative"},
        {"list<int> xs=[1];xs.reserve(-1);", "reserve capacity must not be negative"},
        {"array<int> a=array<int>(2147483648,0);", "array length exceeds 2147483647"},
        {"array32<int> a=array32<int>(1,2147483648);", "int32 array value out of range"},
        {"system.time_span(9223372036854775807,0,0,0,0);", "time_span milliseconds overflow int64"},
        {"system.utc_time_ms(1800,1,1,0,0,0,0);", "invalid UTC calendar components"},
        {"array<int> a=array<int>(1);int i=2;print(a[i]);", "array index out of range on read"},
        {"set<string> s=set<string>();s.add(null);", "set element cannot be null"}
    };
    for (const Failure& item:cases)
        Runtime(std::string("import system;import coroutine;export void Probe(){\n")+item.statement+"\n}",false,debug,item.reason);
}
}

int main()
{
#if defined(_WIN32) && defined(_DEBUG)
    _CrtSetReportMode(_CRT_ASSERT,_CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT,_CRTDBG_FILE_STDERR);
#endif
    Signatures();
    NeoCore::StaticCompileResult result;
    Check(!NeoCore::CompileStaticSource("Vector3 v;int i=0;print(v[i]);",result),
        "unsupported dynamic vector indexing remains a compile error");
    ConcatLimits();
    HttpHeaders(false);
    HttpHeaders(true);
    EmbeddedNulStrings(false);
    EmbeddedNulStrings(true);
    StringPositions(false);
    StringPositions(true);
    RegexReplacementBoundaries();
    RegexUnicode();
    YieldOutsideCoroutine(false);
    YieldOutsideCoroutine(true);
    CoroutineResumeDepth(false);
    CoroutineResumeDepth(true);
    NumericTextConversions(false);
    NumericTextConversions(true);
    TrimWhitespace(false);
    TrimWhitespace(true);
    StringCaseLocales();
    NumericAndNullable(false);
    NumericAndNullable(true);
    std::printf("NeoCore builtin contracts: %d checks, %d failures\n",checks,failures);
    return failures?1:0;
}
