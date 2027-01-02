#include "NeoCore.h"
#include "NeoCoreHost.h"
#include "NeoCoreImage.h"
#include "NeoCoreDebugger.h"
#include "NeoCoreDebugAccess.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
int checks = 0;

void Require(bool condition, const std::string& label)
{
    ++checks;
    if (!condition) throw std::runtime_error(label);
}

void Int(const NeoCore::Result& result, std::int64_t expected, const char* label)
{
    Require(result.ok() && result.status == NeoCore::ExecutionStatus::Completed &&
        result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == expected,
        std::string(label) + ": " + result.error.message);
}

// 여러 IR 묶음과 중첩 블록을 지나도 이름, 기본 인자, 캡처, 반환값을 같은 위치에서 복원해야 한다.
void StreamedBodies(bool debug)
{
    std::string source =
        "export int Probe(){\n"
        "  int x=Later();\n"
        "  Vector2 v=Vector2(1,2);\n"
        "  if(x==7){\n";
    for (int i = 0; i < 512; ++i) source += "    x+=2;\n";
    source +=
        "    { int y=x; x=y+1; }\n"
        "  } else { x=0; }\n"
        "  v.x+=3;\n"
        "  fn()->int get=fn()->int {return x;};\n"
        "  return get()+(v.x==4 ? 10 : 0);\n"
        "}\n"
        "const int baseValue=7;\n"
        "int Later(int value=baseValue){return value;}\n";
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(source, error, "stream.nc", debug);
    Require(bool(program), "streamed function: " + error.message);
    Int(program->Call("Probe"), 1042, "streamed result");
    std::vector<std::uint8_t> saved;
    Require(NeoCore::Program::CompileImage(source, saved, error, "stream.nc", debug), "compile typed image: " + error.message);
    std::vector<std::uint8_t> direct;
    Require(NeoCore::Program::CompileImage(source, direct, error, "stream.nc", debug), "streamed direct image");
    Require(saved == direct, "repeated image compilation agrees");
    auto loaded = NeoCore::Program::LoadImage(direct, error);
    Require(bool(loaded), "load streamed program");
    Int(loaded->Call("Probe"), 1042, "reloaded streamed result");

    const auto offset = source.find("int y=x;");
    source.replace(offset, 8, "int y=missing;");
    Require(!NeoCore::Program::Compile(source, error, "stream.nc", debug) &&
        error.line == 517 && error.column == 13 && error.message.find("missing") != std::string::npos,
        "late statement diagnostic: " + error.message);
}

// 전역 셀 판정은 디버그 심볼 없이도 동일해야 한다. 일반 목록도 VM에서는 List 슬롯이다.
void GlobalMetadata(bool debug)
{
    using namespace NeoCore;
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& module, Error&) {
        if (name != "child") return false;
        module.sourceName = "lib/child.nc";
        module.source = "public int Add(int x){ return x+1; }\n";
        return true;
    };
    const std::string source =
        "import child;\n"
        "export Vector2 pos=Vector2(1,2);\n"
        "export Vector2 dir=Vector2(3,4);\n"
        "export list<Vector2> points=[Vector2(5,6)];\n"
        "export int Move(){pos.x+=1;return child.Add(int(pos.x+dir.y+points[0].x));}\n";
    Error error;
    auto runtime = Runtime::Create(error);
    Require(bool(runtime), "metadata runtime");
    auto program = runtime->Compile(source, error, "main.nc", debug, options);
    Require(bool(program), "compile global metadata: " + error.message);
    std::vector<std::uint8_t> image;
    Require(runtime->CompileImage(source, image, error, "main.nc", debug, options), "compile typed image: " + error.message);
    Require(image[8] == 7, "version 7 container");
    std::vector<std::uint8_t> direct;
    Require(Program::CompileImage(source, direct, error, "main.nc", debug, options) && direct == image,
        "direct and runnable images retain the same metadata");
    for (int pass = 0; pass < 2; ++pass)
    {
        if (pass) program = runtime->LoadImage(image, error);
        Require(bool(program), "reload global metadata: " + error.message);
        std::vector<std::string> names;
        Require(runtime->GetDebugger()->GetSourceFiles(*program, names) &&
            names == std::vector<std::string>({"main.nc", "lib/child.nc"}), "ordered files without duplicates");
        NeoScript::IRuntime* backend = nullptr;
        NeoScript::ProgramHandle handle;
        NeoScript::InstanceHandle instance;
        const StaticCompileResult* checked = nullptr;
        const ModuleBundle* bundle = nullptr;
        Require(DebugAccess::Get(*program, backend, handle, instance, checked, bundle), "inspect runtime metadata");
        Require(checked->debugSymbols.empty() == !debug && bundle->lines.empty() == !debug &&
            bundle->columns.empty() && (debug || checked->hostWriteSourceLines.empty()), "retain only requested debug data");
        for (const auto& line : bundle->lines)
            Require(!line.firstColumn && !line.columnCount, "no stale column offsets");
        auto actor = program->CreateInstance(error);
        Require(bool(actor), "create global metadata instance");
        Int(actor->Call("Move"), 12, "initial vector state");
        const auto pos = actor->ReadGlobal("pos");
        const auto dir = actor->ReadGlobal("dir");
        Require(pos.ok() && dir.ok() && pos.value.kind() == Scalar::Kind::Vector2 &&
            pos.value.asVector()[0] == 2 && dir.value.kind() == Scalar::Kind::Vector2 &&
            dir.value.asVector()[1] == 4, "direct and boxed vector reads");
        Require(actor->WriteGlobal("pos", dir.value).ok() && actor->WriteGlobal("dir", pos.value).ok(),
            "direct and boxed vector writes");
        Int(actor->Call("Move"), 12, "cell survives host write");
        const auto updated = actor->ReadGlobal("pos");
        Require(updated.ok() && updated.value.kind() == Scalar::Kind::Vector2 && updated.value.asVector()[0] == 4,
            "host write updated the shared cell");
    }
    Image::Data changed;
    Require(Image::Read(image, nullptr, changed, error), "read global metadata");
    for (auto& global : changed.checked.globals) if (global.name == "pos") global.type = changed.checked.types.Int();
    Require(Image::Write(changed, nullptr, direct, error), "rebuild wrong global type");
    Require(!runtime->LoadImage(direct, error) && error.message.find("global contract") != std::string::npos,
        "reject global declaration and storage mismatch");
}

// 모듈 로더가 호스트의 파일 목록을 늘리면 컴파일에 넘긴 두 문자열의 참조가 모두 무효가 된다.
void RelocatedEntryFile(bool debug)
{
    using namespace NeoCore;
    const std::string entry = "scripts/main.nc";
    std::vector<ModuleSource> files(1);
    files[0].sourceName = entry;
    bool failLoad = false;
    CompileOptions options;
    options.moduleLoader = [&](const std::string& name, const std::string& importer, ModuleSource& module, Error&) {
        if (name != "child" || importer != entry) return false;
        files.reserve(files.capacity() + 1); // 표준 라이브러리의 증가 정책과 무관하게 재할당한다.
        if (failLoad) throw std::runtime_error("child unavailable");
        files.push_back({"public int Answer(){return 42;}", "scripts/child.nc"});
        module = files.back();
        return true;
    };

    Error error;
    files[0].source = "import child;\nexport int Probe(){\n    return missing;\n}";
    auto invalid = Program::Compile(files[0].source, error, files[0].sourceName, debug, options);
    Require(!invalid && error.sourceName == entry && error.line == 3 && error.column == 12 &&
        error.message.find("missing") != std::string::npos, "entry diagnostic after file cache growth");
    Require(!error.diagnostics.empty() && error.diagnostics.front().sourceName == entry &&
        error.diagnostics.front().line == 3 && error.diagnostics.front().column == 12,
        "original entry location in diagnostic list");

    files[0].source = "import child;\nexport int Probe(){return child.Answer();}";
    std::vector<std::uint8_t> image;
    Require(Program::CompileImage(files[0].source, image, error, files[0].sourceName, debug, options),
        "compile image after file cache growth");
    Image::Data data;
    Require(Image::Read(image, nullptr, data, error) && data.sourceName == entry && data.debug == debug,
        "image retains original entry name and debug mode");
    auto loaded = Program::LoadImage(image, error);
    Require(bool(loaded), "reload image after file cache growth: " + error.message);
    Int(loaded->Call("Probe"), 42, "reloaded image calls imported function");

    failLoad = true;
    auto runtime = Runtime::Create(error);
    Require(bool(runtime), "create runtime for loader exceptions");
    auto failed = runtime->Compile(files[0].source, error, files[0].sourceName, debug, options);
    Require(!failed && error.sourceName == entry && error.message == "module loader failed: child unavailable",
        "compile reports loader exception at original entry");
    auto prepared = runtime->Prepare(files[0].source, error, files[0].sourceName, debug, options);
    Require(!prepared && error.sourceName == entry && error.message == "module loader failed: child unavailable",
        "prepare reports loader exception at original entry");
}

void RoundTrip(bool debug)
{
    int moduleLoads = 0;
    NeoCore::CompileOptions options;
    options.moduleLoader = [&moduleLoads](const std::string& name, const std::string&, NeoCore::ModuleSource& source, NeoCore::Error&) {
        ++moduleLoads;
        if (name != "child") return false;
        source.sourceName = "modules/child.nc";
        source.source =
            "public int Add(int x) { return x + 4; }\n"
            "public int Broken() {\n"
            "    int zero = 0;\n"
            "    return 1 / zero;\n"
            "}\n";
        return true;
    };
    NeoCore::Error error;
    const std::string imageSource = "import child;\n"
        "struct Point { float x; float y; };\n"
        "struct Config { int limit = 7; string tag = \"t\"; Vector3 up = Vector3(0, 1, 0); };\n"
        "Point point = Point(1.5, 2.5);\n"
        "list<int> values = [2, 3];\n"
        "export int count = 10;\n"
        "export int Step(int amount) { count += amount; return child.Add(count); }\n"
        "export int Check() { fn(int)->int twice = fn(int x)->int { return x * 2; }; return twice(values[0]) + int(point.x + point.y); }\n"
        "export int Wait(int x) { sleep(0); return x + count; }\n"
        "export int Broken() { return child.Broken(); }\n"
        "export string Echo(string text) { return text; }\n"
        "export int Pick(int state) { switch (state) { case 1, 2: return 20; case 3: return 30; default: return 90; } }\n"
        "export int Defaults() { Config c; return c.limit * 100 + c.tag.len() * 10 + int(c.up.y); }\n";
    std::unique_ptr<NeoCore::Program> original = NeoCore::Program::Compile(
        imageSource, error, "image.nc", debug, options);
    Require(original && error.ok(), "compile typed image fixture: " + error.message);
    Require(moduleLoads == 1, "source imports resolved once before saving");
    Int(original->Call("Step", {NeoCore::Scalar::Int(1)}), 15, "original program executes");
    std::vector<std::uint8_t> image;
    Require(NeoCore::Program::CompileImage(imageSource, image, error, "image.nc", debug, options), "compile typed image: " + error.message);
    std::vector<std::uint8_t> again;
    Require(NeoCore::Program::CompileImage(imageSource, again, error, "image.nc", debug, options), "compile typed image: " + error.message);
    Require(image == again, "repeated image writes are deterministic");
    original.reset();
    options.moduleLoader = [&moduleLoads](const std::string&, const std::string&, NeoCore::ModuleSource&, NeoCore::Error&) {
        ++moduleLoads;
        throw std::runtime_error("image loading must not request source modules");
        return false;
    };
    std::unique_ptr<NeoCore::Program> loaded = NeoCore::Program::LoadImage(image, error, options);
    Require(loaded && error.ok(), "load typed image: " + error.message);
    Require(moduleLoads == 3, "load bypasses source/module compilation");
    Int(loaded->Call("Check"), 8, "struct, collection and function type metadata survives");
    Int(loaded->Call("Pick", {NeoCore::Scalar::Int(2)}), 20, "switch jump table survives image reload");
    Int(loaded->Call("Pick", {NeoCore::Scalar::Int(3)}), 30, "switch table second entry after reload");
    Int(loaded->Call("Pick", {NeoCore::Scalar::Int(7)}), 90, "switch default after reload");
    Int(loaded->Call("Defaults"), 711, "struct field defaults survive image reload");
    Int(loaded->Call("Step", {NeoCore::Scalar::Int(2)}), 16, "loaded image initializes fresh globals");
    Require(!loaded->Call("Step", {NeoCore::Scalar::String("wrong")}).ok(), "loaded signature rejects invalid argument");
    Int(loaded->Call("Step", {NeoCore::Scalar::Int(0)}), 16, "rejected image call has no script effects");
    NeoCore::Result wait = loaded->Call("Wait", {NeoCore::Scalar::Int(7)});
    Require(wait.ok() && wait.suspended(), "loaded invocation suspends");
    Int(loaded->Resume(), 19, "loaded pending signature survives suspension");
    const NeoCore::Result failure = loaded->Call("Broken");
    Require(!failure.ok(), "loaded program reports runtime error");
    if (debug) Require(failure.error.sourceName == "modules/child.nc" && failure.error.line == 4,
        "loaded image preserves original module source location: " + failure.error.sourceName + ":" + std::to_string(failure.error.line));
    const NeoCore::Result text = loaded->Call("Echo", {NeoCore::Scalar::String("owned image result")});
    Require(text.ok() && text.value.asString() == "owned image result", "loaded string return");
    std::unique_ptr<NeoCore::Instance> peer = loaded->CreateInstance(error);
    Require(peer && error.ok(), "loaded program creates independent instances");
    loaded.reset();
    Int(peer->Call("Step", {NeoCore::Scalar::Int(1)}), 15, "instance retains loaded program after factory disposal");
}

struct Host
{
    int calls = 0;
    std::int64_t value;
    NeoCore::HostSchema schema;
    NeoCore::TypeId type;
    std::unique_ptr<NeoCore::HostBindings> bindings;
    explicit Host(std::int64_t initial, bool mismatch = false) : value(initial)
    {
        type = schema.AddObject("ImageHost");
        const NeoCore::TypeId propertyType = mismatch ? schema.Types().Float() : schema.Types().Int();
        Require(schema.AddProperty(type, "Value", propertyType), "declare image host property");
        Require(schema.AddGlobal("Host", type), "declare image host global");
        bindings.reset(new NeoCore::HostBindings(schema,
            [](void* data, NeoCore::TypeId, NeoCore::ObjectHandle id) -> void* { return id.value == 1 ? data : 0; }, this));
        Require(bindings->BindGlobal("Host", NeoCore::ObjectHandle(1)), "bind image host ID");
        const NeoCore::HostProperty* property = schema.FindProperty(type, "Value");
        Require(bindings->Bind(property->getter, [this, mismatch](NeoCore::HostCall& call) {
            ++calls;
            if (mismatch) call.ReturnFloat(static_cast<double>(value));
            else call.ReturnInt(value);
            return true;
        }), "bind image getter");
        Require(bindings->Bind(property->setter, [this, mismatch](NeoCore::HostCall& call) {
            ++calls;
            value = mismatch ? static_cast<std::int64_t>(call.Float(0)) : call.Int(0);
            return true;
        }), "bind image setter");
    }
};

// 생성 코드의 원본 위치는 모듈 전체의 줄 표를 가리킨다. 파일별 디버그 줄은 여전히 16비트다.
void LargeSourceMappings()
{
    using namespace NeoCore;
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& module, Error&) {
        if (name != "first" && name != "second") return false;
        module.sourceName = name + ".nc";
        module.source = std::string(33000, '\n') + "public int Value(){return 21;}\n";
        return true;
    };
    const std::string source =
        "import first;\n"
        "import second;\n"
        "export int Step(int n){\n"
        "    Host.Value = first.Value() + second.Value();\n"
        "    fn(int)->int divide = fn(int x)->int {\n"
        "        return Host.Value / x;\n"
        "    };\n"
        "    return divide(n);\n"
        "}\n";
    Host host(0);
    Error error;
    std::vector<std::uint8_t> image;
    const bool compiled = Program::CompileImage(source, *host.bindings, image, error, "main.nc", true, options);
    Require(compiled, "compile helpers after merged line 65535: " + error.message);
    auto program = Program::LoadImage(image, *host.bindings, error);
    Require(bool(program), "load helpers after merged line 65535: " + error.message);
    Int(program->Call("Step", {Scalar::Int(2)}), 21, "loaded host write and lambda");
    const Result failure = program->Call("Step", {Scalar::Int(0)});
    Require(!failure.ok() && failure.error.sourceName == "main.nc" && failure.error.line == 6,
        "loaded lambda keeps the file-relative line: " + failure.error.message);
    Require(program->SetHostObject("Host", ObjectHandle(99), error), "invalidate image host");
    const Result write = program->Call("Step", {Scalar::Int(1)});
    Require(!write.ok() && write.error.sourceName == "main.nc" && write.error.line == 4,
        "loaded write keeps the file-relative line: " + write.error.message);

    Image::Data data;
    Require(Image::Read(image, &host.schema, data, error), "read large helper mappings");
    auto& mappings = data.checked.hostWriteSourceLines;
    Require(!mappings.empty() && data.bundle.lines.size() > 65535, "large merged source table");
    mappings.front().second = static_cast<int>(data.bundle.lines.size()) + 1;
    Require(!Image::Write(data, &host.schema, image, error) && error.message == "invalid NeoCore source position",
        "reject helper position past the merged source table on write");
}

void HostRoundTrip(bool debug)
{
    NeoCore::Error error;
    Host source(40);
    const std::string imageSource = "export int Step() { Host.Value += 2; return Host.Value; }";
    std::unique_ptr<NeoCore::Program> original = NeoCore::Program::Compile(
        imageSource, *source.bindings, error, "host-image.nc", debug);
    Require(original && error.ok(), "compile host image: " + error.message);
    std::vector<std::uint8_t> image;
    Require(NeoCore::Program::CompileImage(imageSource, *source.bindings, image, error, "host-image.nc", debug), "compile typed image: " + error.message);
    original.reset();
    Host replacement(100);
    std::unique_ptr<NeoCore::Program> loaded = NeoCore::Program::LoadImage(image, *replacement.bindings, error);
    Require(loaded && error.ok(), "load matching host schema: " + error.message);
    Int(loaded->Call("Step"), 102, "image reconnects supplied callbacks and object IDs");
    Require(source.calls == 0 && source.value == 40 && replacement.calls == 3, "serialized image contains no old callback pointers");
    Require(!NeoCore::Program::LoadImage(image, error), "host image requires host contract");
    Require(error.message.find("schema") != std::string::npos, "missing schema diagnostic");
    Host wrong(200, true);
    Require(!NeoCore::Program::LoadImage(image, *wrong.bindings, error), "changed property type rejects image");
    Require(error.message.find("schema") != std::string::npos && wrong.calls == 0, "schema rejected before execution");
    Require(loaded->SetHostObject("Host", NeoCore::ObjectHandle(99), error), "replace bound ID after image load");
    const NeoCore::Result invalid = loaded->Call("Step");
    Require(!invalid.ok(), "loaded host access revalidates object liveness");
    if (debug) Require(invalid.error.sourceName == "host-image.nc" && invalid.error.line == 1,
        "loaded host failure preserves source location");
}

// 원본 모듈 없이 이미지를 복원해도 멤버 이름, 부호 있는 64비트 값, 선언 기본값이 유지된다.
void EnumRoundTrip(bool debug)
{
    using namespace NeoCore;
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& module, Error&) {
        if (name != "states") return false;
        module.sourceName = "states.nc";
        module.source = "public enum Mode { Idle, Active = -7, Large = 9007199254740993 };";
        return true;
    };
    Error error;
    const std::string imageSource = R"NC(
        import system;
        import states as s;
        struct Record { s.Mode value = s.Mode.Active; };
        struct SaveData {
            array<s.Mode> dense;
            set<s.Mode> flags;
            map<s.Mode, list<s.Mode>> groups;
            Record record;
        };
        export s.Mode current = s.Mode.Idle;
        export s.Mode Identity(s.Mode value) { return value; }
        export s.Mode Default() { return system.jsonDecodeLenient<Record>("{}").value; }
        export string RoundTrip(string json) {
            SaveData data = system.jsonDecode<SaveData>(json);
            return system.jsonEncode(data, true);
        }
        export string ReadError(string json) {
            map<s.Mode, s.Mode> values = system.jsonDecodeOr<map<s.Mode, s.Mode>>(json, {});
            return system.jsonError();
        }
    )NC";
    auto source = Program::Compile(imageSource, error, "enum-image.nc", debug, options);
    Require(source && error.ok(), "compile enum image fixture: " + error.message);
    std::vector<std::uint8_t> bytes;
    Require(Program::CompileImage(imageSource, bytes, error, "enum-image.nc", debug, options), "compile typed image: " + error.message);
    source.reset();
    Image::Data data;
    Require(Image::Read(bytes, nullptr, data, error), "read enum metadata: " + error.message);
    const TypeRegistry& types = data.checked.types;
    const TypeId mode = data.checked.globals.front().type;
    const EnumMember* active = types.FindEnumMember(mode, "Active");
    const EnumMember* large = types.FindEnumMember(mode, INT64_C(9007199254740993));
    Require(active && active->value == -7 && large && large->name == "Large" &&
        types.DiagnosticName(mode) == "states.Mode", "image retains signed values, names and module identity");
    auto program = Program::LoadImage(bytes, error);
    Require(program && error.ok(), "reload enum image deterministically: " + error.message);
    Int(program->Call("Identity", {Scalar::Int(INT64_MIN)}), INT64_MIN, "host supplies an unlisted enum");
    Require(!program->Call("Identity", {Scalar::Float(1)}).ok(), "host enum signature rejects a float");
    Int(program->Call("Default"), -7, "enum field default survives lenient JSON decoding");
    Scalar record = program->CreateValue("Record", error);
    Require(error.ok() && record.At(0).asInt() == -7, "enum default in host-created struct");
    auto instance = program->CreateInstance(error);
    Require(instance && instance->WriteGlobal("current", Scalar::Int(INT64_MAX)).ok(), "write enum global");
    Int(instance->ReadGlobal("current"), INT64_MAX, "read enum global");
    const std::string json = R"({"dense":[-7,0,999],"flags":[9007199254740993],"groups":{"-9223372036854775808":[9223372036854775807],"0":[-7],"9223372036854775807":[-9223372036854775808]},"record":{"value":999}})";
    Result roundTrip = program->Call("RoundTrip", {Scalar::String(json)});
    Require(roundTrip.ok() && roundTrip.value.asString() == json, "script enum JSON round trip: " + roundTrip.error.message);
    Scalar saved = program->ParseJson("SaveData", json, error);
    Require(error.ok() && program->ToJson(saved, error, true) == json && error.ok(), "host enum JSON round trip");
    Require(saved.At(2).Get(Scalar::Int(INT64_MIN)).At(0).asInt() == INT64_MAX, "enum map keys stay numeric in memory");
    const std::int64_t replacement[] = {INT64_MIN, INT64_MAX};
    saved.At(0).WriteArray(replacement, 2);
    Require(saved.At(0).At(0).asInt() == INT64_MIN && saved.At(0).At(1).asInt() == INT64_MAX, "enum arrays use int64 storage");
    // 표기가 다른 키가 같은 정수로 합쳐지거나 범위 밖의 값이 잘리면 안 된다.
    for (const std::string key : {"01", "-0", "+7", "1.0", "9223372036854775808", "-9223372036854775809"})
    {
        Result bad = program->Call("ReadError", {Scalar::String("{\"" + key + "\":1}")});
        Require(bad.ok() && bad.value.asString().find(key) != std::string::npos &&
            bad.value.asString().find("canonical int64 key for states.Mode") != std::string::npos,
            "enum JSON rejects noncanonical key " + key);
    }
    for (const std::string invalid : {"null", "1.0", "\"Active\"", "true", "9223372036854775808"})
    {
        program->ParseJson("states.Mode", invalid, error);
        Require(!error.ok(), "JSON enum rejects non-int64 value " + invalid);
    }
}

void RowLayoutMismatch(bool debug)
{
    using namespace NeoCore;
    Error error;
    // 사용하지 않는 필드만 바꿔 원시 명령 자체는 유효하게 유지한다.
    const auto fixture = [&](const char* field) {
        const std::string imageSource = std::string("struct Row{int hp;") + field +
            " extra;}; export int Read(list<Row> rows,int i){return rows[i].hp;}";
        auto source = Program::Compile(imageSource,
            error, "rows.nc", debug);
        Require(source && error.ok(), "compile row metadata fixture: " + error.message);
        Image::Data data;
        std::vector<std::uint8_t> bytes;
        Require(Program::CompileImage(imageSource, bytes, error, "rows.nc", debug), "compile typed image: " + error.message);
        Require(Image::Read(bytes, nullptr, data, error), "read row metadata fixture");
        return data;
    };
    Image::Data data = fixture("bool");
    data.bytecode = fixture("string").bytecode;
    std::vector<std::uint8_t> rebuilt;
    Require(Image::Write(data, nullptr, rebuilt, error), "write mismatched row metadata fixture");
    Require(!Program::LoadImage(rebuilt, error) && error.message.find("row layout") != std::string::npos,
        "row metadata checked against the public type registry: " + error.message);
}

void RowListMismatch(bool debug)
{
    using namespace NeoCore;
    Error error;
    // 내부 슬롯과 명령은 일치하지만 외부 타입표의 안쪽 목록 원소형만 다른 이미지를 만든다.
    const auto fixture = [&](const char* type) -> Image::Data {
        const std::string imageSource = std::string("struct R{list<") + type +
            "> q;};export void Write(list<R> rows,int i,int j){rows[i].q[j]=1;}";
        auto source = Program::Compile(imageSource, error, "lists.nc", debug);
        Require(source && error.ok(), "compile row list metadata fixture: " + error.message);
        Image::Data data;
        std::vector<std::uint8_t> bytes;
        Require(Program::CompileImage(imageSource, bytes, error, "lists.nc", debug), "compile typed image: " + error.message);
        Require(Program::LoadImage(bytes, error) && error.ok(), "valid row list image: " + error.message);
        Require(Image::Read(bytes, nullptr, data, error), "read row list image");
        return data;
    };
    Image::Data data = fixture("int");
    data.bytecode = fixture("float").bytecode;
    std::vector<std::uint8_t> rebuilt;
    Require(Image::Write(data, nullptr, rebuilt, error), "write mismatched row list image");
    Require(!Program::LoadImage(rebuilt, error) && error.message.find("row list") != std::string::npos,
        "row list image rejects mismatched field metadata: " + error.message);
}

void IncompleteHostStruct()
{
    using namespace NeoCore;
    HostSchema schema;
    const TypeId stats = schema.AddStruct("Stats");
    Error error;
    std::vector<std::uint8_t> bytes;
    const char* source = "export int Read(){ return 1; }";
    const auto explains = [&]() {
        return error.message.find("Stats") != std::string::npos &&
               error.message.find("DefineStruct") != std::string::npos;
    };
    HostBindings incomplete(schema, nullptr);
    Require(!Runtime::Create(incomplete, error) && explains(), "runtime should name the incomplete host struct");
    Require(!Program::Compile(source, incomplete, error) && explains(), "reject missing host fields before compilation");
    Require(!Program::CompileImage(source, incomplete, bytes, error) && explains(), "reject incomplete image schema");
    Require(schema.DefineStruct(stats, {}), "an explicitly empty host struct is complete");
    HostBindings complete(schema, nullptr);
    Require(Program::CompileImage(source, complete, bytes, error), "compile explicitly empty host struct");
    Require(bool(Program::LoadImage(bytes, complete, error)), "load explicitly empty host struct");
}

void MalformedImages()
{
    NeoCore::Error error;
    const std::string imageSource = "export int Answer() { return 42; }";
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(imageSource, error);
    Require(program && error.ok(), "compile malformed-image fixture");
    std::vector<std::uint8_t> image;
    Require(NeoCore::Program::CompileImage(imageSource, image, error), "compile typed image: " + error.message);
    for (std::size_t length : {std::size_t(0), std::size_t(1), std::size_t(8), std::size_t(23), image.size() / 2, image.size() - 1})
    {
        const std::vector<std::uint8_t> truncated(image.begin(), image.begin() + length);
        Require(!NeoCore::Program::LoadImage(truncated, error) && !error.ok(), "truncated image rejected");
    }
    for (std::size_t offset : {std::size_t(0), std::size_t(8), std::size_t(12), std::size_t(16),
        std::size_t(24), image.size() / 2, image.size() - 1})
    {
        std::vector<std::uint8_t> corrupted = image;
        corrupted[offset] ^= 0x40;
        Require(!NeoCore::Program::LoadImage(corrupted, error) && !error.ok(), "corrupted image rejected");
    }
    // 이전 컨테이너는 메타데이터를 읽기 전에 버전으로 거부한다.
    for (int version : {5, 6})
    {
        std::vector<std::uint8_t> previous = image;
        previous[8] = static_cast<std::uint8_t>(version);
        Require(!NeoCore::Program::LoadImage(previous, error) && error.message.find("container " + std::to_string(version) +
            ", expected 7). Recompile the script.") != std::string::npos,
            "old container rejected: " + error.message);
    }
    std::vector<std::uint8_t> appended = image;
    appended.push_back(0);
    Require(!NeoCore::Program::LoadImage(appended, error), "trailing bytes rejected");
    Int(program->Call("Answer"), 42, "failed loads do not damage existing program");

    NeoCore::Image::Data data;
    Require(NeoCore::Image::Read(image, 0, data, error), "read metadata mutation fixture");
    NeoCore::Image::Data edited = data;
    edited.checked.functions.push_back(edited.checked.functions.front());
    std::vector<std::uint8_t> rebuilt;
    Require(NeoCore::Image::Write(edited, 0, rebuilt, error), "write duplicate signature fixture");
    Require(!NeoCore::Program::LoadImage(rebuilt, error), "duplicate function metadata rejected with valid checksum");
    edited = data;
    edited.checked.functions.front().returnType = NeoCore::InvalidType;
    Require(NeoCore::Image::Write(edited, 0, rebuilt, error), "write invalid return type fixture");
    Require(!NeoCore::Program::LoadImage(rebuilt, error), "invalid return type rejected with valid checksum");
    edited = data;
    edited.checked.functions.front().parameterTypes.push_back(edited.checked.types.Int());
    Require(NeoCore::Image::Write(edited, 0, rebuilt, error), "write mismatched arity fixture");
    Require(!NeoCore::Program::LoadImage(rebuilt, error) && error.message.find("contract") != std::string::npos,
        "image signatures checked against actual bytecode arity");
    edited = data;
    edited.checked.functions.front().name = "Other";
    Require(NeoCore::Image::Write(edited, 0, rebuilt, error), "write mismatched export fixture");
    Require(!NeoCore::Program::LoadImage(rebuilt, error), "image export names checked against actual bytecode");
    edited = data;
    edited.checked.hostPrefix = "user_prefix_";
    Require(NeoCore::Image::Write(edited, 0, rebuilt, error), "write invalid host prefix fixture");
    Require(!NeoCore::Program::LoadImage(rebuilt, error), "internal host prefix validated");
    edited = data;
    edited.bytecode[0] ^= 0x40;
    Require(NeoCore::Image::Write(edited, 0, rebuilt, error), "write invalid backend image fixture");
    Require(!NeoCore::Program::LoadImage(rebuilt, error), "backend bytecode validation still runs");
    // 현재 생성 API로 만들 수 없는 옛 호스트 타입을 메타데이터에만 넣고 정상 체크섬으로 기록한다.
    edited = data;
    auto& types = edited.checked.types;
    const auto rejectCollection = [&](NeoCore::TypeId id, NeoCore::TypeId invalid, const char* diagnostic) {
        auto& descriptor = const_cast<NeoCore::TypeDesc&>(types.Get(id));
        auto& slot = descriptor.kind == NeoCore::TypeKind::Map ? descriptor.key : descriptor.element;
        const auto saved = slot;
        slot = invalid;
        Require(NeoCore::Image::Write(edited, nullptr, rebuilt, error), "write old collection type fixture");
        slot = saved;
        Require(!NeoCore::Program::LoadImage(rebuilt, error) && error.message == diagnostic,
            "reject unsupported collection type in image");
    };
    rejectCollection(types.ArrayOf(types.Int()), types.String(), NeoCore::ArrayElementTypeError);
    rejectCollection(types.Array32Of(types.Int()), types.Bool(), NeoCore::Array32ElementTypeError);
    rejectCollection(types.MapOf(types.Int(), types.Int()), types.Float(), NeoCore::MapKeyTypeError);
    rejectCollection(types.SetOf(types.Int()), types.Vector2(), NeoCore::SetElementTypeError);
    edited = data;
    NeoCore::TypeId deep = edited.checked.types.Int();
    for (unsigned i = 0; i < 260; ++i) deep = edited.checked.types.ListOf(deep);
    Require(NeoCore::Image::Write(edited, 0, rebuilt, error), "write excessive type depth fixture");
    Require(!NeoCore::Program::LoadImage(rebuilt, error), "excessive composite type nesting rejected");
}
}

int main()
{
    try
    {
        for (bool debug : {false, true})
        {
            StreamedBodies(debug);
            GlobalMetadata(debug);
            RelocatedEntryFile(debug);
            RoundTrip(debug);
            HostRoundTrip(debug);
            EnumRoundTrip(debug);
            RowLayoutMismatch(debug);
            RowListMismatch(debug);
        }
        LargeSourceMappings();
        IncompleteHostStruct();
        MalformedImages();
        std::printf("NeoCore image regression passed: %d checks\n", checks);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "NeoCore image regression failed: %s\n", error.what());
        return 1;
    }
}
