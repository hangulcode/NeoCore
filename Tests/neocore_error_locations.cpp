#include "NeoCoreDebugger.h"
#include "NeoCoreCompiler.h"
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace
{
int checks = 0, failures = 0;
void Check(bool condition, const std::string& message)
{
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message.c_str()); }
}
struct Listener : NeoCore::IDebugListener
{
    NeoCore::DebugLocation location;
    void OnStopped(NeoCore::Instance&, const NeoCore::DebugLocation& at, NeoCore::DebugStopReason) override
    { location = at; }
};

std::string loggedError;
void CaptureError(const char* message) { loggedError = message; }

void CheckKeyDiagnostic(const std::string& text, const std::string& prefix, const std::string& key,
    const std::string& reason, std::size_t padding, std::size_t width)
{
    const std::size_t end = text.find(reason + " : IP(");
    Check(text.size() <= 1023 && end != std::string::npos && text.compare(0, prefix.size(), prefix) == 0,
        "bounded diagnostic preserves the reason and instruction");
    if (end == std::string::npos || end < prefix.size()) return;
    const std::string shown = text.substr(prefix.size(), end - prefix.size());
    if (prefix.size() + key.size() + reason.size() <= 959) {
        Check(shown == key, "key that fits is unchanged");
        return;
    }
    const std::size_t cut = shown.find("...");
    Check(cut != std::string::npos && cut >= padding && cut + 3 == shown.size()
        && cut < key.size() && key.compare(0, cut, shown, 0, cut) == 0 && (cut - padding) % width == 0,
        "ellipsis follows a complete UTF-8 character from the original key");
}

void FormattedDiagnostics(NeoCore::Program& program, NeoCore::Instance& instance, bool debug)
{
    using namespace NeoCore;
    SetLogHandler(nullptr, CaptureError);
    for (const std::string unit : {u8"\u00e9", u8"\ud55c", u8"\U0001f600"}) {
        for (std::size_t bytes : {12u, 939u, 940u, 941u, 942u, 943u, 944u, 945u, 946u, 947u,
                                  1022u, 1023u, 1024u, 1200u, 4800u}) {
            const std::size_t padding = bytes % unit.size();
            std::string key(padding, 'a');
            while (key.size() < bytes) key += unit;
            for (bool json : {false, true}) {
                loggedError.clear();
                const Result result = json
                    ? instance.Call("Decode", {Scalar::String("{\"" + key + "\":false}")})
                    : instance.Call("Lookup", {Scalar::String(key)});
                Check(!result.ok(), "invalid map key or JSON value returns a script error");
                const std::string prefix = json ? "$." : "map key not found: ";
                const std::string reason = json ? ": expected int" : "";
                CheckKeyDiagnostic(result.error.message, prefix, key, reason, padding, unit.size());
                CheckKeyDiagnostic(loggedError, prefix, key, reason, padding, unit.size());
                if (!json && bytes == 12)
                    Check(loggedError.find("\n  #0 ") != std::string::npos && loggedError.back() == ']',
                        "raw VM log includes the whole frame and argument list when they fit");
                if (!json && bytes == 1023) {
                    const std::string header = "\nScript Call Stack:";
                    const std::size_t stack = loggedError.rfind(header);
                    Check(stack != std::string::npos && loggedError.substr(stack + header.size()) == "\n  ...",
                        "raw VM log marks the omitted frame after the header when a complete frame cannot fit");
                }
                if (debug) Check(result.error.line == (json ? 39 : 40) && result.error.sourceName == "error-locations.nc",
                    "bounded diagnostic retains the source location");
            }
        }
    }
    const std::string longKey(8192, 'k');
    const Result valid = instance.Call("Decode", {Scalar::String("{\"" + longKey + "\":7}")});
    Check(valid.ok() && valid.value.Contains(Scalar::String(longKey)), "valid JSON retains the complete long key");
    const Result sibling = instance.Call("Decode", {Scalar::String("{\"" + longKey + "\":7,\"bad\":false}")});
    Check(!sibling.ok() && sibling.error.message.find("$.bad: expected int") == 0,
        "a sibling error starts with its own JSON path");

    const std::string overflowReason = ": integer outside int64 range";
    const std::string syllable = u8"\uD55C";
    std::string key;
    for (int i = 0; i < 500; ++i) key += syllable;
    const std::string json = "{\"" + key + "\":9223372036854775808}";
    loggedError.clear();
    const Result strict = instance.Call("Decode", {Scalar::String(json)});
    Check(!strict.ok(), "raw integer overflow fails strict decoding");
    CheckKeyDiagnostic(strict.error.message, "$.", key, overflowReason, 0, syllable.size());
    CheckKeyDiagnostic(loggedError, "$.", key, overflowReason, 0, syllable.size());
    if (debug) Check(strict.error.line == 39 && strict.error.sourceName == "error-locations.nc",
        "raw integer overflow retains the script call site");
    const std::string detail = strict.error.message.substr(0, strict.error.message.find(" : IP("));
    const Result fallback = instance.Call("FallbackError", {Scalar::String(json)});
    Check(fallback.ok() && fallback.value.asString() == detail,
        "fallback returns the same bounded path and integer overflow reason");
    Error error;
    program.ParseJson("map<string, int>", json, error);
    Check(!error.ok() && error.message == detail, "host ParseJson returns the same bounded overflow diagnostic");
    program.ParseJson("map<string, int>", "{\"a.b\":9223372036854775808}", error);
    Check(error.message == "$[\"a.b\"]" + overflowReason, "raw JSON retains short quoted key paths");

    std::string malformed = "{\"\\u006deta";
    for (int i = 0; i < 1200; ++i) malformed += "\\ud55c";
    malformed += "\":";
    const std::string syntaxReason = "...: unexpected character, expected a JSON value at byte " + std::to_string(malformed.size());
    malformed += "?}";
    program.ParseJson("map<string, int>", malformed, error);
    const std::string prefix = "$.meta";
    const std::size_t cut = error.message.find(syntaxReason);
    Check(error.message.size() <= 1023 && cut != std::string::npos && cut + syntaxReason.size() == error.message.size()
        && cut >= prefix.size() + syllable.size() && error.message.compare(0, prefix.size(), prefix) == 0
        && key.compare(0, cut - prefix.size(), error.message, prefix.size(), cut - prefix.size()) == 0
        && (cut - prefix.size()) % syllable.size() == 0, "escaped JSON path retains whole characters and the syntax error byte offset");
    const Result syntax = instance.Call("FallbackError", {Scalar::String(malformed)});
    Check(syntax.ok() && syntax.value.asString() == error.message, "fallback exposes the bounded syntax error from the raw parser");
    SetLogHandler(nullptr, nullptr);
}

void RuntimeErrors(bool debug)
{
    using namespace NeoCore;
    Error error;
    auto runtime = Runtime::Create(error);
    const std::string imageSource = "map<string,int> numbers={\"ok\":3};\n"
        "map<string,string> texts={\"ok\":\"v\"};\n"
        "string key=null;\n"
        "export void Insert(){\n"
        "numbers[key]=7;\n"
        "}\n"
        "export void StoreNull(){\n"
        "texts[key]=null;\n"
        "}\n"
        "export void Literal(){\n"
        "map<string,int> invalid={key:7};\n"
        "}\n"
        "export int Missing(){\n"
        "return numbers[\"absent\"];\n"
        "}\n"
        "export int Other(){\n"
        "return numbers[\"other\"];\n"
        "}\n"
        "export int Lambda(){\n"
        "fn()->int f=fn()->int{\n"
        "return numbers[\"lambda\"];\n"
        "};\n"
        "return f();\n"
        "}\n"
        "export int LambdaDivide(){\n"
        "fn(int)->int f=fn(int n)->int{\n"
        "return 1/n;\n"
        "};\n"
        "return f(0);\n"
        "}\n"
        "export void Resize(){\n"
        "list<int> items=null;\n"
        "items.resize(3,7);\n"
        "}\n"
        "export int Count(){return numbers.len()*10+texts.len();}\n"
        "import system;\n"
        "struct Data{map<string,float> values;};\n"
        "export string Encode(float value){return system.jsonEncode(Data({\"bad\":value}));}\n"
        "export map<string,int> Decode(string text){return system.jsonDecode<map<string,int>>(text);}\n"
        "export int Lookup(string name){return numbers[name];}\n"
        "export string FallbackError(string text){map<string,int> v=system.jsonDecodeOr<map<string,int>>(text,null);"
        "if(v==null)return system.jsonError();return \"\";}\n";
    auto program = runtime->Compile(
        imageSource,
        error, "error-locations.nc", debug);
    Check(bool(program), "compile error cases: " + error.message);
    if (!program) return;
    for (int image = 0; image != 2; ++image)
    {
        auto instance = program->CreateInstance(error);
        Check(bool(instance), "create error test instance: " + error.message);
        if (!instance) return;
        Debugger* debugger = runtime->GetDebugger();
        Listener listener;
        if (debug) { debugger->SetListener(&listener); Check(debugger->Attach(*instance, error), "attach error debugger"); }
        const struct Case { const char* name; const char* message; int line; } cases[] = {
            {"Insert", "map key cannot be null", 5},
            {"StoreNull", "map key cannot be null", 8},
            {"Literal", "map key cannot be null", 11},
            {"Missing", "map key not found", 14},
            {"Other", "map key not found", 17},
            {"Lambda", "map key not found", 21},
            {"LambdaDivide", "division by zero", 27},
            {"Resize", "", 33}
        };
        for (const auto& test : cases)
        {
            const Result result = instance->Call(test.name);
            Check(!result.ok() && result.error.message.find(test.message) != std::string::npos,
                std::string(test.name) + " must fail: " + result.error.message);
            if (debug)
            {
                Check(result.error.sourceName == "error-locations.nc" && result.error.line == test.line,
                    std::string(test.name) + " user error location: " + result.error.message);
                Check(result.error.message.find("Line(" + std::to_string(test.line) + ")") != std::string::npos,
                    std::string(test.name) + " error header line: " + result.error.message);
                Check(listener.location.line == test.line && listener.location.sourceName == "error-locations.nc",
                    std::string(test.name) + " exception stop location");
                std::vector<DebugStackFrame> frames;
                Check(debugger->GetStackTrace(*instance, frames) && !frames.empty() && frames.front().location.line == test.line,
                    std::string(test.name) + " top user frame");
                Check(result.error.message.find("$neocore_mapread") == std::string::npos,
                    "common helper does not leak into the user stack");
            }
        }
        const Result count = instance->Call("Count");
        Check(count.ok() && count.value.asInt() == 11, "invalid key writes leave existing maps intact");
        const Result json = instance->Call("Encode", {Scalar::Float((std::numeric_limits<double>::infinity)())});
        Check(!json.ok() && json.error.message.find("$.values.bad:") != std::string::npos,
            "nested JSON encode errors include their path: " + json.error.message);
        FormattedDiagnostics(*program, *instance, debug);
        if (debug) { debugger->Detach(*instance); debugger->SetListener(nullptr); }
        instance.reset();
        if (image == 0)
        {
            std::vector<std::uint8_t> bytes;
            Check(runtime->CompileImage(imageSource, bytes, error, "error-locations.nc", debug), "save helper error metadata: " + error.message);
            program = runtime->LoadImage(bytes, error);
            Check(bool(program), "restore helper error metadata: " + error.message);
            if (!program) return;
        }
    }
}

void SetNulls(bool debug)
{
    using namespace NeoCore;
    Error error;
    const std::string imageSource = "import system;\n"
        "set<string> names=set<string>([\"keep\"]);\n"
        "string key=null;\n"
        "export void Add(){\n"
        "names.add(key);\n"
        "}\n"
        "export void Constructor(){\n"
        "set<string> invalid=set<string>([\"x\",key]);\n"
        "}\n"
        "export void SystemConstructor(){\n"
        "list<string> initial=[key];set<string> invalid=system.set(initial);\n"
        "}\n"
        "export void Literal(){\n"
        "names.add(null);\n"
        "}\n"
        "export int Count(){return names.contains(\"keep\") ? names.len() : -1;}\n"
        "export set<string> Decode(string text){return system.jsonDecode<set<string>>(text);}\n";
    auto program = Program::Compile(
        imageSource,
        error, "set-null.nc", debug);
    Check(bool(program), "compile nullable set inputs: " + error.message);
    if (!program) return;
    for (int image = 0; image != 2; ++image)
    {
        const struct Case { const char* name; int line; } cases[] = {
            {"Add", 5}, {"Constructor", 8}, {"SystemConstructor", 11}, {"Literal", 14}
        };
        for (const auto& test : cases)
        {
            const Result result = program->Call(test.name);
            Check(!result.ok() && result.error.message.find("set element cannot be null") != std::string::npos,
                std::string(test.name) + " rejects null set elements: " + result.error.message);
            if (debug) Check(result.error.line == test.line, std::string(test.name) + " retains insertion line");
        }
        const Result count = program->Call("Count");
        Check(count.ok() && count.value.asInt() == 1, "failed null insertion preserves the existing set element");
        const Result decoded = program->Call("Decode", {Scalar::String("[\"x\",null]")});
        Check(!decoded.ok() && decoded.error.message.find("$[1]: set element cannot be null") != std::string::npos,
            "script JSON set decoding reports null element path");
        if (image == 0)
        {
            std::vector<std::uint8_t> bytes;
            Check(Program::CompileImage(imageSource, bytes, error, "set-null.nc", debug), "save set null checks");
            program = Program::LoadImage(bytes, error);
            Check(bool(program), "load set null checks: " + error.message);
            if (!program) return;
        }
    }
}

void ModuleErrors()
{
    using namespace NeoCore;
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        if (name != "data") return false;
        out.sourceName = "data.nc";
        out.source = "public int Read(){\nmap<string,int> values={};\nreturn values[\"missing\"];\n}\n";
        return true;
    };
    Error error;
    const std::string imageSource = "import data;\nexport int Probe(){return data.Read();}\n";
    auto program = Program::Compile(imageSource,
        error, "main.nc", true, options);
    Check(bool(program), "compile imported helper caller: " + error.message);
    if (!program) return;
    for (int image = 0; image != 2; ++image)
    {
        const Result result = program->Call("Probe");
        Check(!result.ok() && result.error.sourceName == "data.nc" && result.error.line == 3,
            "imported user function retains its own callsite: " + result.error.message);
        const std::size_t stack = result.error.message.find("\nScript Call Stack:");
        Check(result.error.message.substr(0, stack).find("Line(3)") != std::string::npos,
            "imported helper error text agrees with the structured location: " + result.error.message);
        if (image == 0)
        {
            std::vector<std::uint8_t> bytes;
            Check(Program::CompileImage(imageSource, bytes, error, "main.nc", true, options), "save module helper metadata");
            program = Program::LoadImage(bytes, error);
            Check(bool(program), "load module helper metadata: " + error.message);
            if (!program) return;
        }
    }
}

// 디버그 정보의 줄은 파일마다 따로 센다. 묶음 전체가 65,535줄을 넘어도 각 파일이 그 안이면 디버그로 컴파일되고,
// 오류와 호출 스택은 모듈 파일의 줄을 가리킨다. 한 파일의 65,534 번째 줄 뒤에 있는 코드는 줄 없이 파일 이름만 남는다.
const int padding = 39996;
void LargeModuleErrors()
{
    using namespace NeoCore;
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        if (name != "upper" && name != "lower") return false;
        out.sourceName = name + ".nc";
        // 첫 줄 뒤로 빈 줄을 채워 함수 본문이 39,998 번째 줄에 오게 한다.
        out.source = name == "upper" ? "import lower;\n" : "\n";
        out.source.append(static_cast<std::size_t>(padding - 1), '\n');
        out.source += name == "upper" ? "public int Run(int z){\nreturn lower.Div(z);\n}\n"
            : "public int Div(int z){\nreturn 100/z;\n}\n";
        return true;
    };
    for (int debug = 0; debug != 2; ++debug)
    {
        Error error;
        const std::string imageSource = "import upper;\nexport int Probe(int z){\nreturn upper.Run(z);\n}\n";
        auto program = Program::Compile(imageSource,
            error, "main.nc", debug != 0, options);
        Check(bool(program), "compile modules whose bundle exceeds 65535 lines: " + error.message);
        if (!program) continue;
        for (int image = 0; image != 2; ++image)
        {
            const Result good = program->Call("Probe", {Scalar::Int(4)});
            Check(good.ok() && good.value.asInt() == 25, "large bundle runs");
            const Result result = program->Call("Probe", {Scalar::Int(0)});
            Check(!result.ok() && result.error.stackTrace.size() == 3, "large bundle reports three frames: " + result.error.message);
            if (debug && result.error.stackTrace.size() == 3)
            {
                const auto& stack = result.error.stackTrace;
                Check(result.error.sourceName == "lower.nc" && result.error.line == padding + 2,
                    "error past merged line 65535 keeps the module line: " + result.error.message);
                Check(stack[0].sourceName == "lower.nc" && stack[0].line == padding + 2 &&
                    stack[1].sourceName == "upper.nc" && stack[1].line == padding + 2 &&
                    stack[2].sourceName == "main.nc" && stack[2].line == 3,
                    "call stack names each module file and line: " + result.error.message);
                const std::size_t text = result.error.message.find("\nScript Call Stack:");
                Check(result.error.message.substr(0, text).find("Line(" + std::to_string(padding + 2) + ")") != std::string::npos,
                    "error text agrees with the module line: " + result.error.message);
            }
            if (image == 0)
            {
                std::vector<std::uint8_t> bytes;
                Check(Program::CompileImage(imageSource, bytes, error, "main.nc", debug != 0, options), "save large bundle: " + error.message);
                program = Program::LoadImage(bytes, error);
                Check(bool(program), "load large bundle: " + error.message);
                if (!program) break;
            }
        }
    }

    // 한 파일의 65,534 번째 줄까지는 줄이 남는다. 그 뒤의 코드는 컴파일을 막지 않고 파일 이름과 '줄 알 수 없음'으로
    // 남으며, 그런 파일마다 경고를 한 번 낸다.
    const std::string body = "export int Probe(int z){return 100/z;}\n";
    {
        Error error;
        auto last = Program::Compile(std::string(65533, '\n') + body, error, "tall.nc", true);
        Check(bool(last) && last->CompileWarnings().empty(), "code on line 65534 keeps its line without a warning: " + error.message);
        if (last)
        {
            const Result result = last->Call("Probe", {Scalar::Int(0)});
            Check(!result.ok() && result.error.sourceName == "tall.nc" && result.error.line == 65534,
                "line 65534 is reported: " + result.error.message);
        }
        auto blank = Program::Compile(std::string(65533, '\n') + body + "\n  \n\n", error, "tall.nc", true);
        Check(bool(blank) && blank->CompileWarnings().empty(), "blank lines past 65534 give no warning: " + error.message);
    }
    for (int debug = 0; debug != 2; ++debug)
    {
        Error error;
        const std::string imageSource = std::string(65534, '\n') + body;
        auto program = Program::Compile(imageSource, error, "tall.nc", debug != 0);
        Check(bool(program), "code on line 65535 compiles: " + error.message);
        if (!program) continue;
        const std::vector<CompileDiagnostic>& warnings = program->CompileWarnings();
        if (debug)
            Check(warnings.size() == 1 && warnings[0].sourceName == "tall.nc" && warnings[0].line == 65535 && warnings[0].column == 1 &&
                warnings[0].message.find("debug information has no line numbers from line 65535") != std::string::npos,
                "a file with code past line 65534 is reported once");
        else Check(warnings.empty(), "non-debug compile has no debug line warning");
        for (int image = 0; image != 2; ++image)
        {
            const Result good = program->Call("Probe", {Scalar::Int(5)});
            Check(good.ok() && good.value.asInt() == 20, "tall file runs");
            const Result result = program->Call("Probe", {Scalar::Int(0)});
            Check(!result.ok(), "tall file division fails");
            if (debug)
            {
                Check(result.error.sourceName == "tall.nc" && result.error.line == DebugLineUnknown,
                    "an error past line 65534 keeps the file and reports an unknown line: " + result.error.message);
                Check(result.error.stackTrace.size() == 1 && result.error.stackTrace[0].sourceName == "tall.nc" &&
                    result.error.stackTrace[0].line == DebugLineUnknown, "the frame keeps the file with an unknown line");
                Check(result.error.message.find("Line(?)") != std::string::npos &&
                    result.error.message.find("Probe at tall.nc:? [IP(") != std::string::npos,
                    "error text prints '?' for the unknown line: " + result.error.message);
            }
            if (image == 0)
            {
                std::vector<std::uint8_t> bytes;
                Check(Program::CompileImage(imageSource, bytes, error, "tall.nc", debug != 0), "save tall file: " + error.message);
                program = Program::LoadImage(bytes, error);
                Check(bool(program), "load tall file: " + error.message);
                if (!program) break;
                Check(program->CompileWarnings().empty(), "a loaded image carries no compile warnings");
            }
        }
    }

    // 한 호출 스택에 줄이 있는 프레임과 줄을 적지 못한 프레임이 섞인다. 모듈과 진입 파일이 각각 경고를 받는다.
    CompileOptions mixed;
    mixed.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        if (name != "deep") return false;
        out.sourceName = "deep.nc";
        out.source = "\npublic int Near(int z){\nreturn Far(z);\n}\n" + std::string(65995, '\n') +
            "int Far(int z){\nreturn 100/z;\n}\n";
        return true;
    };
    Error error;
    auto program = Program::Compile("import deep;\nexport int Probe(int z){\nreturn deep.Near(z);\n}\n" +
        std::string(65996, '\n') + "export int Late(int z){\nreturn deep.Near(z);\n}\n", error, "main.nc", true, mixed);
    Check(bool(program), "compile a module and an entry file that both pass line 65534: " + error.message);
    if (program)
    {
        const std::vector<CompileDiagnostic>& warnings = program->CompileWarnings();
        Check(warnings.size() == 2 && warnings[0].sourceName != warnings[1].sourceName, "each tall file is reported once");
        for (const CompileDiagnostic& warning : warnings)
            Check((warning.sourceName == "deep.nc" && warning.line == 66000) || (warning.sourceName == "main.nc" && warning.line == 66001),
                "the warning points at the first line with code past the limit: " + warning.sourceName + ":" + std::to_string(warning.line));
        const Result result = program->Call("Late", {Scalar::Int(0)});
        const auto& stack = result.error.stackTrace;
        Check(!result.ok() && stack.size() == 3, "mixed stack has three frames: " + result.error.message);
        if (stack.size() == 3)
        {
            Check(result.error.sourceName == "deep.nc" && result.error.line == DebugLineUnknown, "innermost location is in the module");
            Check(stack[0].sourceName == "deep.nc" && stack[0].line == DebugLineUnknown &&
                stack[1].sourceName == "deep.nc" && stack[1].line == 3 &&
                stack[2].sourceName == "main.nc" && stack[2].line == DebugLineUnknown,
                "frames keep their own files; only frames past the limit lose the line: " + result.error.message);
            Check(result.error.message.find("Far at deep.nc:? [IP(") != std::string::npos &&
                result.error.message.find("Near at deep.nc:3 [IP(") != std::string::npos &&
                result.error.message.find("Late at main.nc:? [IP(") != std::string::npos, "mixed stack text: " + result.error.message);
        }
        const Result near = program->Call("Probe", {Scalar::Int(0)});
        Check(!near.ok() && near.error.stackTrace.size() == 3 && near.error.stackTrace[2].sourceName == "main.nc" &&
            near.error.stackTrace[2].line == 3, "a caller before the limit keeps its line");
    }
}

void CheckWideFunctionIds()
{
    using namespace NeoCore;
    // 부호 있는 16비트 경계와 상위 16비트가 필요한 경계를 모두 지난다. 줄 번호 한도와는 독립적으로 검사한다.
    std::string source;
    for (int id = 1; id <= 70000; ++id)
    {
        const int value = id == 32767 ? 1 : id == 32768 ? 2 : id == 65535 ? 3 :
            id == 65536 ? 4 : id == 70000 ? 5 : 0;
        const std::string name = "F" + std::to_string(id);
        if (value) source += "int " + name + "(int x){return x+" + std::to_string(value) + ";}";
        else source += "void " + name + "(){}";
        if (id % 16 == 0) source += '\n';
    }
    source +=
        "struct Box{int value;};\n"
        "export int Probe(){\n"
        "  Box b=Box(F32767(0)+F32768(0)+F65535(0)+F65536(0)+F70000(0));\n"
        "  F70000(5);\n"
        "  fn(int)->int fp=F65536;\n"
        "  list<fn(int)->int> seq=[null];seq[0]=F70000;\n"
        "  map<string,fn(int)->int> m={};m[\"key\"]=F65535;\n"
        "  int cap=8;fn(int)->int f=fn(int x)->int{return cap+F70000(x);};\n"
        "  return b.value+fp(0)+seq[0](0)+m[\"key\"](0)+f(0);\n"
        "}\n";
    for (bool debug : {false, true})
    {
        Error error;
        auto program = Program::Compile(source, error, "functions.nc", debug);
        Check(bool(program), "compile 70000 functions plus generated helpers: " + error.message);
        if (!program) continue;
        for (int pass = 0; pass < 2; ++pass)
        {
            if (pass)
            {
                std::vector<std::uint8_t> image;
                if (!Program::CompileImage(source, image, error, "functions.nc", debug)) { Check(false, "save wide functions: " + error.message); break; }
                program.reset();
                program = Program::LoadImage(image, error);
                Check(bool(program), "reload wide functions: " + error.message);
                if (!program) break;
            }
            const Result result = program->Call("Probe");
            Check(result.ok() && result.value.asInt() == 40, "wide calls, function values and captures: " + result.error.message);
        }
    }
}

void CheckSizeLimits()
{
    using namespace NeoCore;
    Error error;
    const auto reject = [&](const std::string& source, int line, int column, const std::string& expected, bool debug) {
        const auto program = Program::Compile(source, error, "limits.nc", debug);
        Check(!program && error.sourceName == "limits.nc" && error.line == line && error.column == column &&
            error.message == expected, expected + " at " + std::to_string(line) + ":" + std::to_string(column) +
            ", got " + std::to_string(error.line) + ":" + std::to_string(error.column) + " " + error.message);
    };
    const std::string maximum(32767, 'a');
    std::string escaped, hangul;
    for (int i = 0; i < 10923; ++i) { escaped += "\\u0041"; hangul += "\xEA\xB0\x80"; }
    for (bool debug : {false, true})
    {
        const std::string valid = "string " + maximum + "=\"" + maximum + "\"..\"" + escaped + "\";";
        Check(bool(Program::Compile(valid, error, "limits.nc", debug)), "maximum identifier and decoded literals");
        reject("\nstring x=\"" + maximum + "b\";", 2, 10, "string literal exceeds 32767 UTF-8 bytes", debug);
        reject("\nstring x=\"" + hangul + "\";", 2, 10, "string literal exceeds 32767 UTF-8 bytes", debug);
        reject("\nint " + maximum + "b=1;", 2, 5, "identifier exceeds 32767 UTF-8 bytes", debug);
    }

    std::string body;
    std::string call = "print(";
    for (int i = 0; i < MaxCallArguments; ++i) call += "1,";
    reject(call + "\n1);", 2, 1, "call exceeds " + std::to_string(MaxCallArguments) + " arguments", false);
    for (int i = 0; i < 32764; ++i) body += "c+=1;\n";
    // 조건이 호출과 분기 두 명령이면 바깥 if의 점프가 정확히 32767칸이다.
    const std::string fit = "int calls=0;bool Step(){calls+=1;return calls>=3;}"
        "export int Count(bool run){int c=0;if(run){while(!Step()){}" + body + "}return c;}";
    const auto program = Program::Compile(fit, error, "limits.nc", false);
    Check(bool(program), "negated while fits the maximum forward jump: " + error.message);
    for (int i = 0; i < 4; ++i) body += "c+=1;\n";
    const std::string jump = "branch exceeds the jump distance limit (-32768 to 32767 instructions)";
    reject("int c=0;\n  if(c<1){\n" + body + "}", 2, 3, jump, false);
    reject("int c=0;\nif(c<0){}\nelse if(c<1){\n" + body + "}", 3, 6, jump, true);
    reject("int c=0;\nif(c<0){\n" + body + "}\nelse if(c<1){}", 2, 1, jump, false);
    reject("int c=0;\nfn()->void f=fn()->void{\n  while(c<1){\n" + body + "}};", 3, 3, jump, true);

    // 저장 이미지도 일반 컴파일과 같은 모듈 원본 위치를 사용한다.
    CompileOptions options;
    options.moduleLoader = [&](const std::string&, const std::string&, ModuleSource& module, Error&) {
        module.sourceName = "big.nc";
        module.source = "int c=0;\n  for(int i in 0,2){\n" + body + "}";
        return true;
    };
    std::vector<std::uint8_t> image;
    Check(!Program::CompileImage("import big;", image, error, "main.nc", false, options) && image.empty() &&
        error.sourceName == "big.nc" && error.line == 2 && error.column == 3 && error.message == jump,
        "jump in imported module: " + error.message);
}

void UnicodeEscapeDiagnostics()
{
    using namespace NeoCore;
    const struct Case { const char* escape; const char* reason; } cases[] = {
        {"\\u0000", "NUL escape"},
        {"\\uDC00", "unpaired low surrogate"},
        {"\\uD800", "missing low surrogate"},
        {"\\uD800\\u0041", "invalid low surrogate"},
        {"\\uGGxx", "invalid Unicode escape"},
        {"ab\\u12", "incomplete Unicode escape"}
    };
    const struct Form { const char* before; const char* after; int column; } forms[] = {
        {"\nprint(", ");", 7},
        {"void Run(){\n    string x=", ";\n}", 14},
        {"fn()->string f = fn()->string {\n  return ", ";\n};\nprint(f());", 10}
    };
    std::string source;
    CompileOptions options;
    options.moduleLoader = [&](const std::string&, const std::string&, ModuleSource& module, Error&) {
        module.sourceName = "escapes.nc";
        module.source = source;
        return true;
    };
    for (const auto& test : cases)
    for (const auto& form : forms)
    {
        source = std::string(form.before) + "\"" + test.escape + "\"" + form.after;
        const std::string reason = std::string(test.reason) + " in string literal";
        StaticCompileResult checked;
        const bool accepted = CompileStaticSource(source, checked);
        Check(!accepted && checked.diagnostics.size() == 1 && checked.errorLine == 2 &&
            checked.errorColumn == form.column && checked.errorMessage == reason,
            "frontend locates the original string in " + source + ": " + checked.errorMessage);
        for (bool debug : {false, true})
        {
            Error error;
            const auto program = Program::Compile(source, error, "main.nc", debug);
            Check(!program && error.sourceName == "main.nc" && error.line == 2 && error.column == form.column &&
                error.message == reason, "Unicode escape location in " + source + ": " + error.message);
            std::vector<std::uint8_t> image;
            const bool ok = Program::CompileImage("\n\nimport escapes;", image, error, "main.nc", debug, options);
            Check(!ok && image.empty() && error.sourceName == "escapes.nc" && error.line == 2 && error.column == form.column &&
                error.message == reason, "Unicode escape in imported " + source + ": " + error.message);
        }
    }
    // 이스케이프한 역슬래시 다음의 u는 문자 그대로 남고 올바른 서로게이트 쌍은 한 글자가 된다.
    const char* valid = R"(fn()->string f=fn()->string{return "\\u12\uD83D\uDE80";};
        export int Probe(){string text=f();return text.len()==5 ? text.codepoint(4) : 0;})";
    Error error;
    const auto program = Program::Compile(valid, error, "valid.nc");
    Check(bool(program), "compile escaped backslash and valid Unicode pair in a lambda: " + error.message);
    if (program)
    {
        const Result value = program->Call("Probe");
        Check(value.ok() && value.value.kind() == Scalar::Kind::Int && value.value.asInt() == 0x1f680,
            "escaped backslash and valid Unicode pair retain their values: " + value.error.message);
    }
}

void ConstantDiagnostics()
{
    using namespace NeoCore;
    const struct Case { const char* source; const char* reason; int line; } cases[] = {
        {"int initial=7;\nstruct Data{\nint value=initial;\n};", "non-constant variable 'initial'", 3},
        {"int initial=7;\nstruct Data{\nint value=1+initial;\n};", "non-constant variable 'initial'", 3},
        {"float initial=7;\nstruct Data{\nVector3 value=Vector3(initial,0,0);\n};", "non-constant variable 'initial'", 3},
        {"int Initial(){return 7;}\nstruct Data{\nint value=Initial();\n};", "cannot call this function", 3}
    };
    for (const auto& test : cases)
    {
        StaticCompileResult result;
        Check(!CompileStaticSource(test.source, result) && result.errorLine == test.line &&
            result.errorMessage.find(test.reason) != std::string::npos,
            "field default diagnostic explains its cause: " + result.errorMessage);
    }
}
}

int main()
{
    CheckSizeLimits();
    UnicodeEscapeDiagnostics();
    CheckWideFunctionIds();
    RuntimeErrors(false); RuntimeErrors(true); SetNulls(false); SetNulls(true); ModuleErrors(); LargeModuleErrors(); ConstantDiagnostics();
    std::printf("NeoCore error locations: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
