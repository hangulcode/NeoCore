#include "NeoCore.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreModules.h"
#include "NeoCoreHost.h"
#include "NeoCoreHostSchema.h"
#include "NeoCoreHostSchemaIO.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

namespace
{
int checks = 0, failures = 0;
void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label.c_str()); }
}

void Defines(bool debug)
{
    using namespace NeoCore;
    CompileOptions options;
    options.defines = {
        {"COUNT", CompileDefineKind::Int, "42"},
        {"NEG", CompileDefineKind::Int, "-7"},
        {"MINIMUM", CompileDefineKind::Int, "-9223372036854775808"},
        {"RATE", CompileDefineKind::Float, "2"},
        {"ZERO", CompileDefineKind::Float, "-0.0"},
        {"TEXT", CompileDefineKind::String, "\"COUNT \\u0041\""},
        {"FLAG", CompileDefineKind::Bool, "true"},
        {"NIL", CompileDefineKind::Null, "null"},
        {"ALIAS", CompileDefineKind::Identifier, "counter"},
        {"INTEGER", CompileDefineKind::Identifier, "int"}
    };
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        if (name != "values") return false;
        out.sourceName = "values.nc";
        out.source = "INTEGER ALIAS=COUNT; public int Read(){return ALIAS-NEG;}";
        return true;
    };
    Error error;
    const std::string source =
        "import values as values; // COUNT is not expanded here\n"
        "export int Value(){return values.Read()+COUNT-NEG;}\n"
        "export int Minimum(){return MINIMUM;}\n"
        "export float Rate(){return RATE;}\n"
        "export float Zero(){return ZERO;}\n"
        "export string Text(){return TEXT;}\n"
        "export bool Flag(){return FLAG;}\n"
        "export string Empty(){return NIL;}\n";
    std::unique_ptr<Program> program = Program::Compile(source, error, "defines.nc", debug, options);
    Check(program != nullptr, "define compilation: " + error.message);
    if (!program) return;
    Result result = program->Call("Value");
    Check(result.ok() && result.value.asInt() == 98, "define expansion precedes module-local renaming and preserves unary minus");
    result = program->Call("Minimum");
    Check(result.ok() && result.value.asInt() == (std::numeric_limits<std::int64_t>::min)(), "minimum integer define");
    result = program->Call("Rate");
    Check(result.ok() && result.value.kind() == Scalar::Kind::Float && result.value.asFloat() == 2.0, "integer spelling in float define remains float");
    result = program->Call("Zero");
    Check(result.ok() && result.value.asFloat() == 0.0 && std::signbit(result.value.asFloat()), "negative zero define");
    result = program->Call("Text");
    Check(result.ok() && result.value.asString() == "COUNT A", "string define does not recursively replace its content");
    result = program->Call("Flag"); Check(result.ok() && result.value.asBool(), "boolean define");
    result = program->Call("Empty"); Check(result.ok() && result.value.kind() == Scalar::Kind::Null, "null define");
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(source, image, error, "defines.nc", debug, options), "save resolved define image: " + error.message);
    CompileOptions changed = options;
    changed.defines[0].text = "100";
    std::unique_ptr<Program> loaded = Program::LoadImage(image, error, changed);
    Check(loaded != nullptr, "load resolved define image: " + error.message);
    if (loaded) { result = loaded->Call("Value"); Check(result.ok() && result.value.asInt() == 98, "image retains compiled define values"); }
    program = Program::Compile(source, error, "changed.nc", debug, changed);
    Check(program && program->Call("Value").value.asInt() == 214,
        "a new compilation uses its own define table in both entry and imported sources");
    CompileOptions digits;
    digits.defines.emplace_back("VALUE", CompileDefineKind::Int, "10");
    for (const char* literal : {"0xVALUE", "0XVALUE", "1eVALUE", "1E+VALUE", "1e-VALUE"})
    {
        const std::string source = std::string("\nprint(") + literal + ");";
        program = Program::Compile(source, error, "number.nc", debug, digits);
        const char* expected = literal[0] == '0' ? "expected hexadecimal digits" : "expected exponent digits";
        Check(!program && error.sourceName == "number.nc" && error.line == 2 && error.column == 7 &&
            error.message.find(expected) != std::string::npos, std::string("reject define inside ") + literal);
    }
    for (const char* expression : {"0x1VALUE", "1e2VALUE", "VALUE.25"})
    {
        program = Program::Compile(std::string("print(") + expression + ");", error, "number.nc", debug, digits);
        Check(!program && error.sourceName == "number.nc", std::string("preserve token boundaries in ") + expression);
    }
    program = Program::Compile("export float Probe(){return 0x10 + 1e+2 + VALUE;}", error, "number.nc", debug, digits);
    Check(program && program->Call("Probe").value.asFloat() == 126.0, "complete numeric literals and a separate define");
    StaticCompileResult staticResult;
    Check(CompileStaticSource("export int Read(){return COUNT-NEG;}", staticResult, nullptr, &options.defines), "direct frontend accepts defines");
    Check(staticResult.loweredSource.find("COUNT") == std::string::npos && staticResult.loweredSource.find("NEG") == std::string::npos, "direct frontend lowers resolved defines");
    CompileOptions wrong;
    wrong.defines.push_back(CompileDefine("BAD", CompileDefineKind::String, "\"longer text\""));
    program = Program::Compile("\nexport int Invalid(){return BAD;}", error, "diagnostic.nc", debug, wrong);
    Check(!program && error.sourceName == "diagnostic.nc" && error.line == 2 && error.column == 29, "define diagnostic retains original source location: " + std::to_string(error.column));
    const CompileDefine invalid[] = {
        {"COUNT", CompileDefineKind::Int, "9223372036854775808"},
        {"COUNT", CompileDefineKind::Int, "1+2"},
        {"COUNT", CompileDefineKind::Float, "0x10"},
        {"COUNT", CompileDefineKind::String, "\"\\uD800\""},
        {"COUNT", CompileDefineKind::String, "\"\\0\""},
        {"COUNT", CompileDefineKind::Bool, "1"},
        {"COUNT", CompileDefineKind::Null, "false"},
        {"int", CompileDefineKind::Int, "1"},
        {"bad name", CompileDefineKind::Int, "1"}
    };
    for (const CompileDefine& define : invalid)
    {
        wrong.defines.assign(1, define);
        program = Program::Compile("export int Read(){return 0;}", error, "invalid.nc", debug, wrong);
        Check(!program && !error.ok(), "unused invalid define is rejected: " + define.name + "=" + define.text);
    }
    wrong.defines.assign(1, CompileDefine("TOO_BIG", CompileDefineKind::Float, "-1.7976931348623159e308"));
    program = Program::Compile("export int Read(){return 0;}", error, "invalid.nc", debug, wrong);
    Check(!program && error.message.find("TOO_BIG") != std::string::npos &&
        error.message.find("binary64 range") != std::string::npos, "reject unused overflowing float define by name");
    std::string reason;
    Check(!PrepareSymbols(wrong.defines, {}, reason) && reason.find("TOO_BIG") != std::string::npos &&
        reason.find("binary64 range") != std::string::npos, "prepared symbols reject overflowing float define by name");
    wrong.defines.assign(2, CompileDefine("DUP", CompileDefineKind::Int, "1"));
    program = Program::Compile("export int Read(){return 0;}", error, "duplicate.nc", debug, wrong);
    Check(!program && error.message.find("duplicate") != std::string::npos, "duplicate defines rejected");
}

void SharedSymbols(bool debug)
{
    using namespace NeoCore;
    Error error;
    std::string why;
    CompileOptions options;
    {
        std::vector<CompileDefine> defs = {
            {"LIMIT", CompileDefineKind::Int, "-5"},
            {"TYPE_ALIAS", CompileDefineKind::Identifier, "KeyCode"},
            {"LONG_CONSTANT_NAME_123456", CompileDefineKind::String, "\"LIMIT\""}
        };
        std::vector<CompileEnum> enums = {{"KeyCode", {{"None", 0}, {"Enter", 13}, {"Space", 32}}}};
        options.symbols = PrepareSymbols(defs, enums, why);
        Check(options.symbols != nullptr, "prepare symbols: " + why);
    }
    if (!options.symbols) return;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        out.sourceName = name + ".nc";
        out.source = "public KeyCode Read(){return TYPE_ALIAS.Space;} public int Add(){return LIMIT;}";
        return true;
    };
    auto runtime = Runtime::Create(error);
    const std::string source =
        "import values as v;\n"
        "export int Value(){KeyCode k=v.Read();return int(k)+v.Add()+LIMIT;}\n"
        "export string Text(){return string(KeyCode.Enter) .. LONG_CONSTANT_NAME_123456;}\n";
    auto program = runtime->Compile(source, error, "main.nc", debug, options);
    Check(program && program->Call("Value").value.asInt() == 22, "prepared symbols in imports: " + error.message);
    if (!program) return;
    Check(program->Call("Text").value.asString() == "EnterLIMIT", "predefined enum formatting and string boundaries");
    std::vector<std::uint8_t> image;
    Check(runtime->CompileImage(source, image, error, "main.nc", debug, options), "compile referenced enum image: " + error.message);
    auto invalid = runtime->Compile("export bool Bad(){return KeyCode.Space==32;}", error, "bad.nc", debug, options);
    Check(!invalid && error.line == 1, "predefined enum keeps its distinct type");
    invalid = runtime->Compile("\nexport int Bad(){return int(KeyCode.Missing);}", error, "bad.nc", debug, options);
    Check(!invalid && error.line == 2 && error.message.find("Missing") != std::string::npos, "unknown enum member");
    invalid = runtime->Compile("\nenum KeyCode { Other };", error, "bad.nc", debug, options);
    Check(!invalid && error.sourceName == "bad.nc" && error.line == 2 && error.column == 6 &&
        error.message == "enum 'KeyCode' conflicts with a predefined enum",
        "identify the predefined enum at the conflicting declaration: " + error.message);

    // 사전 정의 이름과 충돌한 모듈 멤버를 참조해도 진단에는 원래 이름이 남아야 한다.
    for (bool function : {false, true})
    {
        options.moduleLoader = [function](const std::string& name, const std::string&, ModuleSource& out, Error&) {
            out.sourceName = name + ".nc";
            out.source = function ? "public int KeyCode(){return 4;}" : "public int KeyCode=4;";
            return true;
        };
        invalid = runtime->Compile(function ? "import names as n;\nprint(n.KeyCode());" : "import names as n;\nprint(n.KeyCode);",
            error, "bad.nc", debug, options);
        const char* expected = function ? "unknown or untyped function 'KeyCode'" : "unknown variable 'KeyCode'";
        Check(!invalid && error.sourceName == "names.nc" && error.line == 1 && error.column == 12 &&
            error.message.find("same name as a declared type") != std::string::npos && error.diagnostics.size() == 2 &&
            error.diagnostics[1].sourceName == "bad.nc" && error.diagnostics[1].line == 2 &&
            error.diagnostics[1].message == expected, std::string("module reference should report ") + expected);
    }
    auto field = runtime->Compile("struct Record{int KeyCode;};"
        "export int Probe(){Record r=Record();r.KeyCode=4;return r.KeyCode+int(KeyCode.Enter);}",
        error, "field.nc", debug, options);
    Check(field && field->Call("Probe").value.asInt() == 17, "a struct field may use a predefined enum name: " + error.message);
    ModuleBundle bundle;
    Check(!BundleModules("\nint a=int(KeyCode.Space);", "collision.nc", {}, bundle, error, {"KeyCode"},
        nullptr, 100, nullptr, {}, nullptr, options.symbols.get()) && error.line == 2 &&
        error.message.find("conflicts") != std::string::npos, "host name collision at enum use");

    CompileOptions mixed = options;
    mixed.defines.emplace_back("LIMIT", CompileDefineKind::Int, "44");
    Check(!runtime->Compile("int a=1;", error, "mixed.nc", debug, mixed), "ambiguous definition sources");
    mixed.symbols.reset();
    auto changed = runtime->Compile("export int Value(){return LIMIT;}", error, "next.nc", debug, mixed);
    Check(changed && changed->Call("Value").value.asInt() == 44, "one-off defines remain isolated");

    std::weak_ptr<const StaticDefineTable> lifetime = options.symbols;
    options.symbols.reset();
    Check(lifetime.expired(), "ordinary programs release the shared table at compile return");
    Check(program->Call("Value").value.asInt() == 22, "independent lifetime after caller releases the table");
    auto restored = Program::LoadImage(image, error);
    Check(restored && restored->Call("Text").value.asString() == "EnterLIMIT", "predefined enum image round trip: " + error.message);
    Check(!PrepareSymbols({}, {{"Bad", {{"First", 1}}}}, why), "predefined enum must include zero");
    Check(!PrepareSymbols({}, {{"Bad", {{"First", 0}, {"Next", 0}}}}, why), "duplicate enum value");
    for (const std::string name : {"is", "as", "out"})
    {
        Check(!PrepareSymbols({{name, CompileDefineKind::Int, "1"}}, {}, why) &&
            why.find("reserved") != std::string::npos, "reserved define " + name);
        Check(!PrepareSymbols({}, {{name, {{"First", 0}}}}, why), "reserved enum " + name);
        Check(!PrepareSymbols({}, {{"Mode", {{name, 0}}}}, why), "reserved enum member " + name);
    }
    Check(!PrepareSymbols({}, {{"Bad", {{"int", 0}}}}, why), "reserved enum member");
    Check(!PrepareSymbols({}, {{"int", {{"First", 0}}}}, why), "reserved enum name");
    Check(!PrepareSymbols({{"Limit", CompileDefineKind::Int, "7"}}, {{"Limit", {{"First", 0}}}}, why), "name collision");
    Check(!PrepareSymbols({{"BAD", CompileDefineKind::Int, "1+1"}}, {}, why), "malformed unused define");
    // 사용하지 않은 표는 프로그램 타입·명령어·이미지에 흔적을 남기지 않는다.
    std::vector<CompileDefine> unused;
    std::vector<CompileEnum> types;
    for (int i = 0; i < 1000; ++i)
    {
        unused.emplace_back("UNUSED_CONSTANT_" + std::to_string(i), CompileDefineKind::Int, "1");
        types.push_back(CompileEnum{"UnusedEnum" + std::to_string(i), {{"Zero", 0}, {"Next", 1}}});
    }
    options.symbols = PrepareSymbols(unused, types, why);
    const std::string tiny = "// UnusedEnum15.Next\nexport string Text(){return \"UNUSED_CONSTANT_1\";}";
    std::vector<std::uint8_t> baseline, withTable;
    Check(options.symbols && Program::CompileImage(tiny, baseline, error, "unused.nc", debug) &&
        Program::CompileImage(tiny, withTable, error, "unused.nc", debug, options) && baseline == withTable,
        "unused constant and enum tables leave byte-identical images: " + error.message);
}

void HostEnumInput(bool debug)
{
    using namespace NeoCore;
    HostSchema schema;
    auto& t = schema.Types();
    const auto device = schema.AddObject("Device");
    const auto read = schema.AddMethod(device, "Read", t.Int(), {t.Int(), t.Int()});
    Check(schema.SetMethodEnumParameter(read, 1, "KeyCode"), "annotate second input");
    Check(!schema.SetMethodDefaults(read, {"0"}), "integer defaults cannot bypass the enum contract");
    Check(!schema.SetMethodEnumParameter(read, 2, "KeyCode"), "reject out-of-range annotation");
    Check(schema.AddGlobal("Input", device), "declare enum input receiver");
    int calls = 0;
    HostBindings host(schema, [](void* data, TypeId, ObjectHandle id) -> void* { return id.value == 1 ? data : nullptr; }, &calls);
    Check(host.BindGlobal("Input", ObjectHandle(1)) && host.Bind(read, [&calls](HostCall& call) {
        ++calls;
        call.ReturnInt(call.Int(0) + call.Int(1));
        return true;
    }), "bind enum input");
    CompileOptions options;
    Error error;
    options.symbols = PrepareSymbols({{"KEY_SPACE", CompileDefineKind::Int, "32"}},
        {{"KeyCode", {{"None",0},{"Space",32}}}, {"Other", {{"None",0},{"Space",32}}}}, error.message);
    const auto script = [](const std::string& expression) {
        return "export int Probe(){KeyCode key=KeyCode.Space; int n=32; return Input.Read(1," + expression + ");}";
    };
    for (const char* invalid : {"32", "n", "KEY_SPACE", "Other.Space", "int(key)", "null", "32.0"})
    {
        auto program = Program::Compile(script(invalid), host, error, "key.nc", debug, options);
        Check(!program && error.message.find("KeyCode") != std::string::npos,
            std::string("reject non-enum input ") + invalid + ": " + error.message);
    }
    Check(calls == 0, "invalid inputs never call the host");
    for (const char* valid : {"KeyCode.Space", "key", "KeyCode(n)"})
    {
        auto program = Program::Compile(script(valid), host, error, "key.nc", debug, options);
        Check(program && program->Call("Probe").value.asInt() == 33, "host receives enum code: " + error.message);
        if (!program) continue;
        std::vector<std::uint8_t> bytes;
        Check(Program::CompileImage(script(valid), host, bytes, error, "key.nc", debug, options), "save enum host call");
        auto loaded = Program::LoadImage(bytes, host, error);
        Check(loaded && loaded->Call("Probe").value.asInt() == 33, "restore enum host call: " + error.message);
    }
    Check(calls == 6, "one host invocation per call");
    auto spoof = Program::Compile("enum KeyCode { None, Space=32 }; export int Probe(){return Input.Read(1, KeyCode.Space);}",
        host, error, "spoof.nc", debug);
    Check(!spoof, "local enum cannot stand in for a missing predefined enum");
}

void HostEnumTypes(bool debug)
{
    using namespace NeoCore;
    HostSchemaDocument doc;
    doc.enums = {{"Mode", {{"None", 0}, {"Fast", 7}}}, {"Other", {{"None", 0}, {"Fast", 7}}}};
    Error error;
    CompileOptions options;
    options.symbols = PrepareSymbols({}, doc.enums, error.message);
    auto& schema = doc.schema;
    auto& t = schema.Types();
    const TypeId device = schema.AddObject("Device");
    const TypeId mode = ImportHostEnum(schema, options.symbols, "Mode");
    Check(mode && ImportHostEnum(schema, options.symbols, "Mode") == mode &&
        ImportHostEnum(schema, options.symbols, "Unknown") == InvalidType &&
        t.LookupNamed("Other") == InvalidType, "only signature enums enter the type registry");
    Check(schema.AddGlobal("Input", device) && schema.AddProperty(device, "Current", mode), "enum property");
    const TypeId packet = schema.AddStruct("Packet");
    Check(schema.DefineStruct(packet, {{"Code", mode}}), "enum field");
    const auto read = schema.AddMethod(device, "Read", mode, {mode});
    Check(!schema.SetMethodDefaults(read, {"7"}) && !schema.SetMethodDefaults(read, {"Other.Fast"}) &&
        schema.SetMethodDefaults(read, {"Mode.Fast"}), "typed default: " + schema.LastError());
    const auto visit = schema.AddMethod(device, "Visit", mode, {t.FunctionOf(mode, {mode})});
    const auto fetch = schema.AddMethod(device, "Fetch", t.Bool(), {mode}, {"value"}, {ApiParameterMode::Out});
    const auto* prop = schema.FindProperty(device, "Current");
    if (!prop) return;
    std::string json;
    HostSchemaDocument copy;
    Check(doc.ToJson(json, error.message) && HostSchemaDocument::FromJson(json, copy, error.message, &options.symbols),
        "enum schema round trip: " + error.message);
    if (!options.symbols || copy.schema.Bindings().empty()) return;
    doc.enums[0].members[1].value = 8;
    Check(!doc.ToJson(json, error.message), "reject mismatched enum tables");
    std::int64_t value = 0;
    HostBindings host(copy.schema, [](void* data, TypeId, ObjectHandle) -> void* { return data; }, &value);
    Check(host.BindGlobal("Input", ObjectHandle(1)) &&
        host.Bind(prop->setter, [&](HostCall& c) { value = c.Int(0); return true; }) &&
        host.Bind(prop->getter, [&](HostCall& c) { c.ReturnInt(value); return true; }) &&
        host.Bind(read, [](HostCall& c) { c.ReturnValue(c.Argument(0)); return true; }) &&
        host.Bind(fetch, [&](HostCall& c) { c.OutInt(0, value); c.ReturnBool(true); return true; }) &&
        host.Bind(visit, [&](HostCall& c) {
            const Result r = c.CallScript(c.Argument(0), {Scalar::Int(value)});
            if (!r.ok()) return false;
            c.ReturnInt(r.value.asInt());
            return true;
        }), "enum host adapters");
    for (const char* invalid : {"Input.Current=7;", "Input.Read(7);", "Input.Read(Other.Fast);",
        "int n=Input.Current;", "int n=Input.Read();", "Packet p=Packet(); p.Code=7;",
        "Input.Visit(Wrong);", "Mode m=Other.Fast;", "int v=0; Input.Fetch(out v);"})
    {
        Check(!Program::Compile(std::string("int Wrong(int n){return n;} export void Test(){") + invalid + "}",
            host, error, "bad.nc", debug, options), std::string("reject ") + invalid);
    }
    const std::string imageSource = "Mode Echo(Mode m){return m;} export int Probe(){Packet p=Packet(); p.Code=Input.Read();"
        "Input.Current=p.Code; Mode m=Input.Visit(Echo); Mode v=Mode.None;"
        "Input.Fetch(out v); return int(Input.Current)+int(m)+int(v);}";
    auto program = Program::Compile(
        imageSource,
        host, error, "typed.nc", debug, options);
    Check(bool(program), "compile typed enum host path: " + error.message);
    if (!program) return;
    auto run = [&](Program& p) {
        value = 0;
        const Result r = p.Call("Probe");
        Check(r.ok() && r.value.asInt() == 21 && value == 7, "typed enum runtime: " + r.error.message);
    };
    run(*program);
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(imageSource, host, image, error, "typed.nc", debug, options), "save enum signature image");
    auto loaded = Program::LoadImage(image, host, error);
    Check(bool(loaded), "reload enum signature image: " + error.message);
    if (loaded) run(*loaded);
}

void CompactArrays(bool debug)
{
    using namespace NeoCore;
    Error error;
    const std::string source =
        "export int Read(){array32<int> a=array32<int>(2,5); a[0]+=2; int old=a[0]++; a.append(9); a.reserve(8); a.resize(4); a[3]=3; int sum=0; foreach(int v in a){sum+=v;} return sum+old;}"
        "export float Stored(){array32<float> a=array32<float>(1,16777216.0); float v=(a[0]+=1.0); float old=a[0]++; return v+old+a[0];}"
        "export float Maximum(){array32<float> a=array32<float>(1); a[0]=3.4028235e38; return a[0];}"
        "export int Overflow(){array32<int> a=array32<int>(1,2147483647); a[0]++; return a[0];}"
        "export int AppendOverflow(){array32<int> a=array32<int>(); a.append(2147483648); return a.len();}"
        "export int NewOverflow(){array32<int> a=array32<int>(1,2147483648); return a.len();}";
    std::unique_ptr<Program> program = Program::Compile(source, error, "compact.nc", debug);
    Check(program != nullptr, "compact array compile: " + error.message);
    if (!program) return;
    Result result = program->Call("Read");
    Check(result.ok() && result.value.asInt() == 32, "compact integer methods, typed writes and foreach: " + result.error.message);
    result = program->Call("Stored");
    Check(result.ok() && result.value.asFloat() == 50331648.0, "compact float expressions return stored rounded values: " + result.error.message);
    result = program->Call("Maximum");
    Check(result.ok() && result.value.asFloat() == static_cast<double>((std::numeric_limits<float>::max)()), "compact float maximum rounding");
    for (const char* name : {"Overflow", "AppendOverflow", "NewOverflow"})
    {
        result = program->Call(name);
        Check(!result.ok(), std::string("compact integer range failure: ") + name);
        Check(program->Reset(error), "reset after compact range failure");
    }
    for (const char* type : {"bool", "Vector3", "string", "int32", "float32"})
    {
        const std::string script = "array32<" + std::string(type) + "> a=array32<" + type + ">();";
        program = Program::Compile(script, error, "invalid.nc", debug);
        Check(!program, "reject compact array unsupported type: " + std::string(type));
    }
}
}

int main()
{
    for (bool debug : {false, true}) { Defines(debug); SharedSymbols(debug); HostEnumInput(debug); HostEnumTypes(debug); CompactArrays(debug); }
    std::printf("NeoCore defines and compact arrays: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
