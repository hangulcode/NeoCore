#include "NeoCore.h"
#include "NeoCoreDebugger.h"
#include "NeoCoreHost.h"

#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
using namespace NeoCore;
int checks = 0;

void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition) throw std::runtime_error(label);
}

void Completed(const Result& result, const char* label)
{
    Check(result.ok() && result.status == ExecutionStatus::Completed,
        std::string(label) + ": " + result.error.message);
}

void Integer(const Result& result, std::int64_t expected, const char* label)
{
    Completed(result, label);
    Check(result.value.kind() == Scalar::Kind::Int && result.value.asInt() == expected, label);
}

void Boolean(const Result& result, const char* label)
{
    Completed(result, label);
    Check(result.value.kind() == Scalar::Kind::Bool && result.value.asBool(), label);
}

const char* RoundTripSource = R"NC(import system;
struct Header { int id; string label; };
struct Payload {
    Header meta;
    list<int> scores;
    string missing;
    array32<float> weights;
    Vector3 point;
    Quaternion rotation;
    map<string, list<int>> groups;
    set<int> tags;
};
string fixture = "{\"meta\":{\"id\":9007199254740993,\"label\":\"roundtrip\"},\"scores\":[1,2,3],\"missing\":null,\"weights\":[1.25,2.5],\"point\":[1,2,3],\"rotation\":[1,0,0,0],\"groups\":{\"a\":[4,5]},\"tags\":[7,7,8]}";
list<int> state = system.jsonDecode<list<int>>("[1]");
export int Step() { state[0] += 1; return state[0]; }
export string Encode() {
    Payload value = system.jsonDecode<Payload>(fixture);
    return system.jsonEncode(value, true);
}
export bool RoundTrip() {
    Payload value = system.jsonDecode<Payload>(Encode());
    list<int> group = value.groups["a"];
    return value.meta.id == 9007199254740993 && value.meta.label == "roundtrip"
        && value.scores[1] == 2 && value.missing == null && value.weights[0] == 1.25
        && value.point.z == 3.0 && value.rotation.w == 1.0
        && group[1] == 5 && value.tags.len() == 2 && value.tags.contains(8);
}
export int Nested() {
    map<string, list<array<int>>> data = system.jsonDecode<map<string, list<array<int>>>>("{\"values\":[[1,2],[3]]}");
    list<array<int>> values = data["values"];
    return values[0][1] + values[1][0];
}
export bool Storage() {
    array<bool> flags = system.jsonDecode<array<bool>>("[true,false]");
    array<float> numbers = system.jsonDecode<array<float>>("[1,2.5]");
    array32<int> compact = system.jsonDecode<array32<int>>("[-2147483648,2147483647]");
    Vector2 v2 = system.jsonDecode<Vector2>("[2,3]");
    Vector4 v4 = system.jsonDecode<Vector4>("[1,2,3,4]");
    string missing = system.jsonDecode<string>("null");
    string present = system.jsonDecode<string>("\"7\"");
    list<int> absent = system.jsonDecode<list<int>>("null");
    return flags[0] && !flags[1] && numbers[1] == 2.5
        && compact[0] == -2147483648 && compact[1] == 2147483647
        && v2.y == 3.0 && v4.w == 4.0 && missing == null && present == "7" && absent == null
        && system.jsonEncode(missing) == "null";
}
export string Sorted() {
    map<string, int> values = {"z":2, "a":1};
    return system.jsonEncode(values, true);
}
export bool StringSets() {
    set<string> a = system.jsonDecode<set<string>>("[\"x\",\"x\",\"y\"]");
    set<string> b = system.jsonDecode<set<string>>(system.jsonEncode(a));
    set<string> c = set<string>(["x","y","x"]);
    set<string> d = b.clone();
    d.remove("y");
    set<string> joined = b.union(d);
    set<string> common = b.intersection(d);
    set<string> remaining = b.difference(d);
    return a.len() == 2 && b.len() == 2 && !b.contains(null) && !b.remove(null)
        && c.len() == 2 && joined.len() == 2 && common.len() == 1 && remaining.len() == 1;
}
)NC";

void RoundTrips(bool debug)
{
    Error error;
    auto program = Program::Compile(RoundTripSource, error, "json-roundtrip.nc", debug);
    Check(program && error.ok(), "compile JSON roundtrip: " + error.message);
    Boolean(program->Call("RoundTrip"), "struct JSON roundtrip");
    Integer(program->Call("Nested"), 5, "nested generic decode target");
    Boolean(program->Call("Storage"), "null reference, compact, vector and typed array decoding");
    Boolean(program->Call("StringSets"), "string set decoding, constructors, operations and encoding");
    Scalar stringSet = program->CreateValue("set<string>", error);
    Check(error.ok(), "create host string set");
    bool rejectedNull = false;
    try { stringSet.Append(Scalar::Null()); } catch (const std::invalid_argument&) { rejectedNull = true; }
    Check(rejectedNull && stringSet.Count()==0, "C++ string set rejects null without mutation");
    Check(!stringSet.Contains(Scalar::Null()) && !stringSet.Remove(Scalar::Null()), "null set queries do not insert");
    stringSet.Append(Scalar::String("x"));
    const std::string setJson = program->ToJson(stringSet, error);
    Check(error.ok() && setJson=="[\"x\"]", "C++ string set encoding");
    Scalar decodedSet = program->ParseJson("set<string>", setJson, error);
    Check(error.ok() && decodedSet.Count()==1 && decodedSet.Contains(Scalar::String("x")), "C++ string set roundtrip");
    program->ParseJson("set<string>", "[\"x\",null]", error);
    Check(!error.ok() && error.message.find("$[1]: set element cannot be null")!=std::string::npos,
        "JSON string set rejects null at its path");
    Scalar intSet = program->CreateValue("set<int>", error);
    Check(error.ok(), "create host int set");
    rejectedNull = false;
    try { intSet.Append(Scalar::Null()); } catch (const std::invalid_argument&) { rejectedNull = true; }
    Check(rejectedNull && intSet.Count()==0, "C++ int set rejects null");
    program->ParseJson("set<int>", "[null]", error);
    Check(!error.ok(), "JSON int set rejects null");
    const Result encoded = program->Call("Encode");
    Completed(encoded, "encoded struct");
    Check(encoded.value.asString().find("\"meta\":{\"id\":9007199254740993,\"label\":\"roundtrip\"}") != std::string::npos,
        "structs encode named fields instead of positional backend lists");
    Check(encoded.value.asString().find("\"missing\":null") != std::string::npos,
        "null reference field remains present during encoding");
    const Result sorted = program->Call("Sorted");
    Completed(sorted, "sorted object");
    Check(sorted.value.asString() == "{\"a\":1,\"z\":2}", "sortKeys orders object keys");
    auto one = program->CreateInstance(error);
    auto two = program->CreateInstance(error);
    Check(one && two && error.ok(), "JSON instances");
    Integer(one->Call("Step"), 2, "first instance decoded global");
    Integer(two->Call("Step"), 2, "second instance has independent decoded storage");
    Integer(one->Call("Step"), 3, "first instance retains own decoded state");
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(RoundTripSource, image, error, "json-roundtrip.nc", debug), "save JSON image: " + error.message);
    program.reset();
    auto loaded = Program::LoadImage(image, error);
    Check(loaded && error.ok(), "load JSON image: " + error.message);
    Boolean(loaded->Call("RoundTrip"), "image restores JSON type contracts");
    Boolean(loaded->Call("StringSets"), "image restores non-null string set behavior");
    Integer(loaded->Call("Nested"), 5, "image restores nested generic decode contract");
}

void DirectStorage(bool debug)
{
    Error error;
    auto runtime = Runtime::Create(error);
    Check(runtime && error.ok(), "create JSON storage runtime");
    const std::string imageSource = R"NC(import system;
struct Child { string name = "default"; Vector3 offset = Vector3(1,2,3); };
struct Row {
    string title; array<Vector3> points; array<bool> bits; list<string> labels;
    map<string,list<int>> groups; set<string> names; Child child; Quaternion q; array32<int> ids;
};
export bool ReuseText(string text) {
    string saved = text;
    text = system.jsonDecode<string>(text);
    return text == "line\nbreak" && system.jsonDecode<string>(saved) == text;
}
export int CheckDefaults(string text) {
    list<Row> rows = system.jsonDecodeLenient<list<Row>>(text);
    return int(rows[0].child.offset.z) + int(rows[1].q.w);
}
export string CheckFallback(string text) {
    list<Row> rows = system.jsonDecodeLenientOr<list<Row>>(text, []);
    return system.jsonError();
}
)NC";
    auto program = runtime->Compile(imageSource, error, "json-direct.nc", debug);
    Check(program && error.ok(), "compile direct storage fixture: " + error.message);
    std::vector<std::uint8_t> image;
    runtime->CompileImage(imageSource, image, error, "json-direct.nc", debug);
    Check(error.ok() && !image.empty(), "save direct storage fixture");
    auto loaded = runtime->LoadImage(image, error);
    Check(loaded && error.ok(), "load direct storage fixture: " + error.message);
    const std::string good = R"({"ids":[4,5],"q":[1,0,0,0],"title":null,"names":["x","x","z"],"child":{"name":"n","offset":[1,2,3]},"points":[[4,5,6],[7,8,9]],"groups":{"a":[false],"b":[2],"a":null,"c":null,"c":[9]},"bits":[true,false,true],"labels":[null,"v"],"ids":[-3,8]})";
    const std::string bad = R"({"title":"x","points":[[1,2,3]],"bits":[true],"labels":["s"],"groups":{"a":[1,2]},"names":["a"],"child":{"name":"n","offset":[1,2,3]},"q":[1,0,0,0],"ids":[1,2147483648]})";
    for (auto* owner : {program.get(), loaded.get()}) {
        Boolean(owner->Call("ReuseText", {Scalar::String(R"("line\nbreak")")}), "decoding leaves aliased input untouched");
        Integer(owner->Call("CheckDefaults", {Scalar::String("[{},{}]")}), 4, "nested record and quaternion defaults");
        const auto rejected = owner->Call("CheckFallback", {Scalar::String("[" + good + "," + bad + "]")});
        Check(rejected.ok() && rejected.value.asString() == "$[1].ids[1]: integer outside int32 range",
            "failure discards earlier rows and preserves the nested path");
        auto row = owner->ParseJson("Row", good, error);
        Check(error.ok() && row.Count() == 9, "out-of-order record with heap fields: " + error.message);
        Check(row.At(1).At(1).asVector()[2] == 9 && !row.At(2).At(1).asBool() && row.At(2).At(2).asBool(),
            "vector and boolean array contents");
        auto groups = row.At(4);
        Check(groups.Count() == 3 && groups.Contains(Scalar::String("a")) &&
            groups.Get(Scalar::String("a")).kind() == Scalar::Kind::Null &&
            groups.Get(Scalar::String("c")).At(0).asInt() == 9, "last duplicate wins including explicit null");
        Check(row.At(5).Count() == 2 && row.At(8).At(0).asInt() == -3, "set uniqueness and repeated field");
        const auto snapshot = [&]() {
            runtime->CollectGarbage(true);
            return GetAllocationStats();
        };
        const auto before = snapshot();
        for (int i = 0; i < 100; ++i) {
            owner->ParseJson("Row", bad, error);
            Check(error.message == "$.ids[1]: integer outside int32 range", "late record failure");
        }
        const auto after = snapshot();
        Check(before.strings == after.strings && before.maps == after.maps && before.lists == after.lists &&
            before.sets == after.sets && before.vectors == after.vectors && before.arrays == after.arrays &&
            before.bufferBytes == after.bufferBytes, "partial records release every owned slot while the runtime lives");
        owner->ParseJson("Row", R"({"title":42,"child":{"bad\u0000":0},"child":null})", error);
        Check(error.message == R"($.child["bad\u0000"]: NUL in key)", "key validation precedes conversion even in overwritten values");
        owner->ParseJson("Row", R"({"names":false,"title":42})", error);
        Check(error.message == "$.title: expected string", "first declared invalid field wins");
    }
}

void FreshJsonOwnership(bool debug)
{
    Error error;
    auto runtime = Runtime::Create(error);
    Check(runtime && error.ok(), "fresh JSON runtime");
    auto program = runtime->Compile(R"NC(
        import system;
        struct Row { int x; };
        list<Row> rows = system.jsonDecode<list<Row>>("[{\"x\":7}]");
        export int Read() { return rows[0].x; }
    )NC", error, "fresh-json.nc", debug);
    Check(program && program->Run().ok(), "script JSON result");
    Check(!runtime->GetCollectionStats().HasPendingWork(), "fresh script root has no temporary ticket");
    Integer(program->Call("Read"), 7, "transferred script root");
    runtime->CollectGarbage(true);
    const auto before = runtime->GetCollectionStats();
    std::string json = "[";
    for (int i = 0; i < 8192; ++i) {
        if (i) json += ',';
        json += R"({"x":3})";
    }
    auto rows = program->ParseJson("list<Row>", json + "]", error);
    Check(error.ok() && rows.Count() == 8192, "transferred host root");
    runtime->CollectGarbage();
    const auto after = runtime->GetCollectionStats();
    Check(!after.HasPendingWork() && after.slots == before.slots && after.candidates == before.candidates,
        "host result needs no graph scan");
    Check(rows.At(8191).At(0).asInt() == 3, "host owns last row");
}

void JsonHashGrowth(bool debug)
{
    Error error;
    auto runtime = Runtime::Create(error);
    Check(runtime && error.ok(), "hash growth runtime");
    auto program = runtime->Compile(
        "export int Count(map<string,int> a,set<int> b){return a.len()+b.len();}",
        error, "hash-growth.nc", debug);
    Check(program && error.ok(), "hash growth types");
    runtime->SetDeferredDestruction(true);
    runtime->CollectGarbage(true);
    for (bool unique : {false, true}) {
        std::string map = "{", set = "[";
        const int n = unique ? 4096 : 65536;
        for (int i = 0; i < n; ++i) {
            if (i) { map += ','; set += ','; }
            const std::string key = std::to_string(unique ? i : 0);
            map += "\"" + key + "\":" + std::to_string(i);
            set += key;
        }
        const std::size_t count = unique ? n : 1;
        {
            auto value = program->ParseJson("map<string, int>", map + "}", error);
            Check(error.ok() && value.Count() == count &&
                value.Get(Scalar::String("0")).asInt() == (unique ? 0 : n - 1), "last map key wins");
            if (unique) Check(value.Get(Scalar::String("4095")).asInt() == 4095, "map growth");
        }
        runtime->CollectGarbage(unique);
        Check(!runtime->GetCollectionStats().HasPendingWork(), "duplicate map fits one slice");
        {
            auto value = program->ParseJson("set<int>", set + "]", error);
            Check(error.ok() && value.Count() == count && value.Contains(Scalar::Int(count - 1)), "set growth");
        }
        runtime->CollectGarbage(unique);
        Check(!runtime->GetCollectionStats().HasPendingWork(), "duplicate set fits one slice");
    }
}

void PartialListCleanup(bool debug)
{
    Error error;
    auto runtime = Runtime::Create(error);
    Check(runtime && error.ok(), "partial list runtime");
    auto program = runtime->Compile(
        "export int Count(list<string> a,list<list<string>> b){return a.len()+b.len();}",
        error, "partial-list.nc", debug);
    Check(program && error.ok(), "partial list types");
    runtime->SetDeferredDestruction(true);
    runtime->CollectGarbage(true);
    const auto before = GetAllocationStats();
    std::string text = "[1";
    for (int i = 1; i < 65536; ++i) text += ",1";
    text += "]";
    program->ParseJson("list<string>", text, error);
    Check(error.message == "$[0]: expected string", "first slot failure");
    runtime->CollectGarbage();
    Check(!runtime->GetCollectionStats().HasPendingWork(), "unwritten tail consumes no slices");
    program->ParseJson("list<list<string>>", R"([["ok"],["partial",1]])", error);
    Check(error.message == "$[1][1]: expected string", "partly built child failure");
    runtime->CollectGarbage(true);
    const auto after = GetAllocationStats();
    Check(before.strings == after.strings && before.lists == after.lists, "release current slot and prefix");
}

void ProgramIsolation(bool debug)
{
    Error error;
    auto runtime = Runtime::Create(error);
    Check(runtime && error.ok(), "JSON shared runtime");
    auto first = runtime->Compile(
        "import system; struct Data{int value;}; export int Read(){Data d=system.jsonDecode<Data>(\"{\\\"value\\\":7}\");return d.value;}",
        error, "json-first.nc", debug);
    Check(first && error.ok(), "first JSON registry: " + error.message);
    auto second = runtime->Compile(
        "import system; struct Padding{bool ok;}; struct Data{string label;}; export string Read(){Data d=system.jsonDecode<Data>(\"{\\\"label\\\":\\\"other\\\"}\");return d.label;}",
        error, "json-second.nc", debug);
    Check(second && error.ok(), "second JSON registry: " + error.message);
    Integer(first->Call("Read"), 7, "first program selects its own JSON target");
    Result text = second->Call("Read");
    Completed(text, "second program JSON target");
    Check(text.value.asString() == "other", "same struct name uses destination program layout");
    Integer(first->Call("Read"), 7, "interleaved program does not replace JSON registry");
}

void ImportedTypes(bool debug)
{
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& source, Error&) {
        if (name != "data") return false;
        source.sourceName = "json-data.nc";
        source.source =
            "import system;\n"
            "struct Record{int value;};\n"
            "public string Encode(){\n"
            "    list<Record> values=system.jsonDecode<list<Record>>(\"[{\\\"value\\\":17}]\");\n"
            "    return system.jsonEncode(values[0],true);\n"
            "}\n"
            "public string Error(){list<Record> v=system.jsonDecodeOr<list<Record>>(\"1\",[]);return system.jsonError();}\n"
            "public int Fail(){Record v=system.jsonDecode<Record>(\"null\");return v.value;}\n";
        return true;
    };
    Error error;
    const std::string imageSource = "import data as alias;export string Read(){return alias.Encode();}"
        "export string Error(){return alias.Error();}export int Fail(){return alias.Fail();}";
    auto program = Program::Compile(imageSource,
        error, "json-import.nc", debug, options);
    Check(program && error.ok(), "module-local JSON target: " + error.message);
    const Result result = program->Call("Read");
    Completed(result, "module JSON roundtrip");
    Check(result.value.asString() == "{\"value\":17}", "module rewriting preserves struct JSON field names");
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(imageSource, image, error, "json-import.nc", debug, options),"save module diagnostic names");
    for(int pass=0;pass<2;++pass)
    {
        if(pass) program=Program::LoadImage(image,error);
        Check(bool(program),"load module diagnostic names: "+error.message);
        const auto failure=program->Call("Error");
        Completed(failure,"module JSON diagnostic value");
        Check(failure.value.asString()=="$: expected an array for list<data.Record>","JSON uses original qualified type name");
        const auto strict=program->Call("Fail");
        Check(!strict.ok() && strict.error.message.find("null is not allowed for data.Record")!=std::string::npos &&
            strict.error.message.substr(0,strict.error.message.find('\n')).find("__ncmodule_")==std::string::npos,
            "strict module JSON errors hide internal type names");
        Scalar record=program->CreateValue("data.Record",error);
        Check(error.ok() && record.typeName()=="data.Record","host values use qualified display names without changing type identity");
    }
}

void LargeIntegerTokens(bool debug)
{
    Error error;
    const std::string imageSource = R"NC(import system;
enum Code { None };
struct Packet { int id; list<map<string,float>> rows; };
export float Number(string s){return system.jsonDecodeOr<float>(s,-1.0);}
export float Nested(string s){Packet p=system.jsonDecode<Packet>(s);return p.rows[0]["a.b"];}
export string IdError(string s){Packet p=system.jsonDecodeLenientOr<Packet>(s,Packet());return system.jsonError();}
export string CodeError(string s){Code c=system.jsonDecodeOr<Code>(s,Code.None);return system.jsonError();}
export float First(string s){return system.jsonDecode<Vector2>(s).x;}
export float Compact(string s){return system.jsonDecode<array32<float>>(s)[0];}
export string LastError(){return system.jsonError();}
)NC";
    auto program = Program::Compile(imageSource, error, "json-numbers.nc", debug);
    Check(bool(program), "compile JSON number targets: " + error.message);
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(imageSource, image, error, "json-numbers.nc", debug), "save JSON number targets");
    for (int pass = 0; pass < 2; ++pass)
    {
        if (pass) program = Program::LoadImage(image, error);
        Check(bool(program), "load JSON number targets: " + error.message);
        const struct Number { const char* text; double expected; } numbers[] = {
            {"9223372036854775808", 9223372036854775808.0}, {"-9223372036854775809", -9223372036854775808.0},
            {"18446744073709551615", 18446744073709551616.0}, {"100000000000000000000", 1e20},
            {"10000000000000000000", 1e19}, {"10000000000000000000.0", 1e19}, {"1e19", 1e19}
        };
        for (const Number& item : numbers)
        {
            const auto value = program->Call("Number", {Scalar::String(item.text)});
            Check(value.ok() && value.value.asFloat() == item.expected, std::string("decode float from ") + item.text);
            Check(program->Call("LastError").value.asString().empty(), "successful widening clears jsonError");
        }
        const auto nested = program->Call("Nested", {Scalar::String(R"({"id":1,"rows":[{"a.b":10000000000000000000}]})")});
        Check(nested.ok() && nested.value.asFloat() == 1e19, "widen a map value in a list in a struct");
        const auto id = program->Call("IdError", {Scalar::String(R"({"rows":[{"a.b":10000000000000000000}],"id":9223372036854775808})")});
        Check(id.ok() && id.value.asString() == "$.id: integer outside int64 range", "check sibling int even in lenient mode");
        const auto code = program->Call("CodeError", {Scalar::String("-9223372036854775809")});
        Check(code.ok() && code.value.asString() == "$: integer outside int64 range", "enum rejects out-of-range integer");
        const std::vector<Scalar> pair = {Scalar::String("[9223372036854775808,0]")};
        for (const char* name : {"First", "Compact"})
        {
            const auto value = program->Call(name, pair);
            Check(value.ok() && value.value.asFloat() == 9223372036854775808.0, "widen before float32 narrowing");
        }
        const auto tooWide = program->Call("Compact", {Scalar::String("[1" + std::string(40,'0') + "]")});
        Check(!tooWide.ok() && tooWide.error.message.find("$[0]: compact array element exceeds finite float32 range") != std::string::npos,
            "widened integer must still fit the compact element");
        const auto large = program->ParseJson("float", "10000000000000000000", error);
        Check(error.ok() && large.asFloat() == 1e19, "typed host float accepts a wide integer");
        program->ParseJson("int", "10000000000000000000", error);
        Check(error.message == "$: integer outside int64 range", "typed host int stays strict");
        const auto overflow = program->Call("Number", {Scalar::String(std::string(400,'9'))});
        Check(overflow.ok() && overflow.value.asFloat() == -1.0 &&
            program->Call("LastError").value.asString() == "$: number outside float64 range", "reject a nonfinite conversion");
    }
}

void EncodeVariants(bool debug)
{
    Error error;
    const std::string imageSource = R"NC(import system;
struct Reading { list<float> values; };
struct Node { int tag; list<Node> links; };
struct Pair { list<Node> left; list<Node> right; };
export string CycleError(){
    list<Node> edges=[]; Node n=Node(7,edges); edges.append(n);
    string encoded=system.jsonEncodeOrNull(n); string reason=system.jsonError();
    edges.clear(); if(encoded!=null) return "accepted cycle"; return reason;
}
export string Shared(){list<Node> edges=[];return system.jsonEncode(Pair(edges,edges),true);}
export string Try(float number){return system.jsonEncodeOrNull(Reading([1.0,number]),true);}
export string Strict(float number){return system.jsonEncode(number);}
export string Error(){return system.jsonError();}
export string Null(){string value=null;return system.jsonEncodeOrNull(value);}
export string Sorted(){map<string,int> value={"z":2,"a":1};return system.jsonEncodeOrNull(value,true);}
)NC";
    auto program=Program::Compile(imageSource,error,"json-encode-variants.nc",debug);
    Check(bool(program),"compile encode variants: "+error.message);
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(imageSource, image, error, "json-encode-variants.nc", debug),"save encode variant image");
    const double infinity = std::numeric_limits<double>::infinity();
    const struct Nonfinite { double number; const char* reason; } rejected[] = {
        {std::numeric_limits<double>::quiet_NaN(), "non-finite float (NaN)"},
        {infinity, "non-finite float (+Infinity)"},
        {-infinity, "non-finite float (-Infinity)"}
    };
    for(int pass=0;pass<2;++pass)
    {
        if(pass) program=Program::LoadImage(image,error);
        Check(bool(program),"load encode variant image: "+error.message);
        const auto cycle = program->Call("CycleError");
        Check(cycle.ok() && cycle.value.asString() == "$.links[0].links: collection contains a cycle",
            "cycle points to the repeated collection");
        const auto shared = program->Call("Shared");
        Check(shared.ok() && shared.value.asString() == R"({"left":[],"right":[]})",
            "sharing a collection between sibling fields is valid");
        auto other=program->CreateInstance(error);
        for(const Nonfinite& item:rejected)
        {
            const auto input=Scalar::Float(item.number);
            const auto value=program->Call("Try",{input});
            Completed(value,"nonfinite encode failure is a value");
            Check(value.value.kind()==Scalar::Kind::Null,"failed encode returns actual null");
            const auto reason=program->Call("Error");
            Completed(reason,"encode error text");
            Check(reason.value.asString()==std::string("$.values[1]: ")+item.reason,
                "encode failure reports path and value: "+reason.value.asString());
            const std::string expected=std::string("$: ")+item.reason;
            const auto strict=program->Call("Strict",{input});
            Check(!strict.ok() && strict.error.message.find(expected)!=std::string::npos,
                "strict encode reports the offending number: "+strict.error.message);
            Check(program->Call("Error").value.asString()==expected,"strict encode records the same reason");
            const auto text=program->ToJson(input,error);
            Check(text.empty() && error.message==expected,"host encoder reports the same reason: "+error.message);
            const auto isolated=other->Call("Error");
            Check(isolated.ok() && isolated.value.asString().empty(),"JSON error state belongs to the caller instance");
        }
        const auto good=program->Call("Try",{Scalar::Float(2.0)});
        Completed(good,"successful encode after failure");
        Check(good.value.asString().find("values")!=std::string::npos,"encode resumes without a partial result");
        Check(program->Call("Error").value.asString().empty(),"successful encode clears jsonError");
        const auto null=program->Call("Null");
        Check(null.ok() && null.value.kind()==Scalar::Kind::String && null.value.asString()=="null","encoded JSON null differs from failed encode");
        const auto sorted=program->Call("Sorted");
        Check(sorted.ok() && sorted.value.asString()=="{\"a\":1,\"z\":2}","OrNull accepts sortKeys");
        const float components[]={1.0f,-std::numeric_limits<float>::infinity(),0.0f};
        const auto vectorText=program->ToJson(Scalar::Vector(Scalar::Kind::Vector3,components),error);
        Check(vectorText.empty() && error.message=="$[1]: non-finite float (-Infinity)",
            "host encoder reports the vector component index: "+error.message);
    }
    for(const char* source:{"system.jsonEncodeOrNull(1);","import system;system.jsonEncodeOrNull();",
        "import system;system.jsonEncodeOrNull(1,1);","import system;system.jsonEncodeOrNull(fn()->int{return 1;});"})
        Check(!Program::Compile(source,error),"invalid encode variant remains a compile error");
}

void Failures(bool debug)
{
    Error error;
    auto runtime = Runtime::Create(error);
    Check(runtime && error.ok(), "JSON failure runtime");
    const char* source =
        "import system;\n"
        "export int completed=0;\n"
        "int Inner(string text)\n"
        "{\n"
        "    list<int> values=system.jsonDecode<list<int>>(text);\n"
        "    completed+=1;\n"
        "    return values[0];\n"
        "}\n"
        "export int Outer(string text){return Inner(text);}\n"
        "export string Encode(float value){return system.jsonEncode(value);}\n"
        "struct Exact{int n;};\n"
        "export int Shape(string text){Exact value=system.jsonDecode<Exact>(text);return value.n;}\n"
        "export string CompactError(string text){array32<int> a=system.jsonDecodeOr<array32<int>>(text,null);return system.jsonError();}\n"
        "export int Compact(string text){array32<int> value=system.jsonDecode<array32<int>>(text);return value[0];}\n"
        "export float Vector(string text){Vector3 value=system.jsonDecode<Vector3>(text);return value.x;}\n"
        "struct Optional{string n;};\n"
        "struct NestedOptional{Optional child;int version;};\n"
        "export string OptionalData(string text){NestedOptional value=system.jsonDecode<NestedOptional>(text);return system.jsonEncode(value,true);}\n";
    auto program = runtime->Compile(source, error, "json-failures.nc", debug);
    Check(program && error.ok(), "compile JSON failures: " + error.message);
    auto instance = program->CreateInstance(error);
    Check(instance && error.ok(), "JSON failure instance");
    Debugger* debugger = runtime->GetDebugger();
    if (debug) Check(debugger->Attach(*instance, error), "attach JSON error debugger");
    for (const char* invalid : {"{", "[1,\"bad\"]", "[9223372036854775808]", "[1.5]"})
    {
        const Result failed = instance->Call("Outer", {Scalar::String(invalid)});
        Check(!failed.ok() && !failed.error.message.empty(), std::string("reject invalid JSON: ") + invalid);
        if (debug)
        {
            Check(failed.error.sourceName == "json-failures.nc" && failed.error.line == 5,
                "JSON error retains source call line: " + failed.error.sourceName + ":" + std::to_string(failed.error.line));
            std::vector<DebugStackFrame> frames;
            Check(debugger->GetStackTrace(*instance, frames), "JSON error retains stack snapshot");
            bool inner = false, outer = false;
            for (const DebugStackFrame& frame : frames)
            {
                inner = inner || frame.functionName == "Inner";
                outer = outer || frame.functionName == "Outer";
            }
            Check(inner && outer, "JSON error stack retains both script callers");
        }
        Integer(instance->ReadGlobal("completed"), 0, "failed decode cannot execute following statement");
    }
    Check(!instance->Call("Outer", {Scalar::String("null")}).ok(), "a decoded null list fails on its first use");
    Integer(instance->Call("Outer", {Scalar::String("[9]")}), 9, "JSON failure leaves fresh calls usable");
    for (const char* invalid : {"{}", "{\"n\":1,\"extra\":2}", "{\"n\":false}", "[7]"})
        Check(!instance->Call("Shape", {Scalar::String(invalid)}).ok(), "struct shape is checked");
    for (const char* input : {"[0,2147483648]", "[0,-2147483649]"})
    {
        const Result strict = instance->Call("Compact", {Scalar::String(input)});
        const Result fallback = instance->Call("CompactError", {Scalar::String(input)});
        const std::string expected = "$[1]: integer outside int32 range";
        Check(!strict.ok() && strict.error.message.find(expected) != std::string::npos, "compact int32 strict error");
        Check(fallback.ok() && fallback.value.asString() == expected, "compact int32 fallback error");
    }
    Integer(instance->Call("Compact", {Scalar::String("[-2147483648,2147483647]")}), INT32_MIN, "compact int32 bounds");
    Check(!instance->Call("Vector", {Scalar::String("[1e100,0,0]")}).ok(), "vector float32 range is checked");
    Check(!instance->Call("Encode", {Scalar::Float(std::numeric_limits<double>::infinity())}).ok(), "nonfinite JSON output is rejected");
    for (const char* text : {"{\"child\":{\"n\":null},\"version\":1}", "{\"child\":{\"n\":\"x\",\"n\":null},\"version\":1}"})
    {
        const Result optional = instance->Call("OptionalData", {Scalar::String(text)});
        Completed(optional, "nested null reference field roundtrip");
        Check(optional.value.asString() == "{\"child\":{\"n\":null},\"version\":1}",
            "explicit null is preserved, including a final duplicate key");
    }
    for (const char* text : {"{\"child\":{},\"version\":1}", "{\"child\":{\"n\":null}}", "{\"child\":null,\"version\":1}"})
        Check(!instance->Call("OptionalData", {Scalar::String(text)}).ok(), "nested fields cannot be omitted or defaulted");
}

// 실패를 값으로 받는 해독, 너그러운 해독, 경로가 붙은 오류 메시지, 필드 기본값 채움.
void DecodeVariants(bool debug)
{
    Error error;
    auto program = Program::Compile(
        "import system;\n"
        "const int NO_TARGET = -1;\n"
        "struct Inventory { int slots = 20; list<int> items; };\n"
        "struct Slot { int version = 3; int gold; int target = NO_TARGET; float best = 999.0; string name; Inventory inventory; Vector3 spawn = Vector3(0, 1, 0); };\n"
        "export string OrError(string text) { Slot s = system.jsonDecodeOr<Slot>(text, Slot()); return system.jsonError(); }\n"
        "export int OrGold(string text) { Slot s = system.jsonDecodeOr<Slot>(text, Slot()); return s.gold; }\n"
        "export int LenientTarget(string text) { Slot s = system.jsonDecodeLenient<Slot>(text); return s.target; }\n"
        "export int LenientSlots(string text) { return system.jsonDecodeLenient<Slot>(text).inventory.slots; }\n"
        "export float LenientSpawnY(string text) { return system.jsonDecodeLenient<Slot>(text).spawn.y; }\n"
        "export string LenientOrError(string text) { Slot s = system.jsonDecodeLenientOr<Slot>(text, Slot()); return system.jsonError(); }\n"
        "export int Strict(string text) { return system.jsonDecode<Slot>(text).gold; }\n"
        "export string MapError(string text) {map<string,int> m=system.jsonDecodeOr<map<string,int>>(text, {});return system.jsonError();}\n"
        "export string NestedError(string text) {map<string,map<string,int>> m=system.jsonDecodeOr<map<string,map<string,int>>>(text, {});return system.jsonError();}\n"
        "export string ListError(string text) { list<int> v = system.jsonDecodeOr<list<int>>(text, []); return system.jsonError(); }\n",
        error, "json-variants.nc", debug);
    Check(program && error.ok(), "compile JSON variants: " + error.message);
    if (!program) return;
    const auto text = [&](const char* function, const char* argument, const char* expected, const char* label)
    {
        const Result result = program->Call(function, {Scalar::String(argument)});
        Completed(result, label);
        if (result.ok()) Check(result.value.asString() == expected, std::string(label) + ": " + result.value.asString());
    };
    const char* ok = "{\"version\":3,\"gold\":120,\"target\":7,\"best\":41.5,\"name\":\"a\",\"inventory\":{\"slots\":5,\"items\":[1,2]},\"spawn\":[1,2,3]}";
    const char* missing = "{\"version\":3,\"gold\":120}";
    const char* extra = "{\"version\":3,\"gold\":120,\"target\":7,\"best\":41.5,\"name\":\"a\",\"inventory\":{\"slots\":5,\"items\":[1,2]},\"spawn\":[1,2,3],\"legacyScore\":77}";
    const char* old = "{\"version\":2,\"gold\":50,\"legacyScore\":77,\"inventory\":{\"items\":[9]}}";
    const char* badType = "{\"version\":2,\"gold\":\"many\"}";
    const char* nestedBad = "{\"version\":3,\"gold\":1,\"target\":7,\"best\":1.0,\"name\":\"a\",\"inventory\":{\"slots\":5,\"items\":[1,\"x\"]},\"spawn\":[1,2,3]}";
    text("OrError", missing, "$.target: missing field", "missing field reports its path");
    text("OrError", R"({"gold":9223372036854775808})", "$.version: missing field",
        "later integer conversion cannot hide a missing declaration");
    text("OrError", R"({"gold":9223372036854775808,"version":true})", "$.version: expected int",
        "earlier declared field wins regardless of object order");
    text("LenientOrError", R"({"name":"a\u0000","gold":true})", "$.gold: expected int",
        "lenient mode checks present fields in declaration order");
    text("LenientOrError", R"({"inventory":{"items":[1e999],"slots":false}})", "$.inventory.slots: expected int",
        "nested field precedes a later element conversion failure");
    text("LenientOrError", R"({"inventory":{"items":[1e999]}})", "$.inventory.items[0]: number outside float64 range",
        "nested scalar conversion errors retain the full path");
    text("ListError", "[false,1e999]", "$[0]: expected int", "an earlier list element wins");
    text("MapError", R"({"a.b":9223372036854775808})", R"($["a.b"]: integer outside int64 range)",
        "deferred conversion uses the original map key");
    text("MapError", R"({"v":9223372036854775808,"v":1})", "", "the last duplicate member replaces its earlier error");
    text("OrError", R"({"version":1,"gold":2,"target":3,"best":0,"name":"","inventory":{"slots":1,"items":[]},"spawn":[0,0,0],"z":1e999,"a":true})",
        "$.z: unknown field", "the first unknown key follows declared fields in strict mode");
    Integer(program->Call("OrGold", {Scalar::String(missing)}), 0, "failed decode returns the fallback, not a partial value");
    text("OrError", extra, "$.legacyScore: unknown field", "strict decode reports unknown fields");
    text("OrError", badType, "$.gold: expected int", "type mismatch reports its path");
    text("OrError", nestedBad, "$.inventory.items[1]: expected int", "nested paths include fields and indices");
    text("MapError", R"({"a.b":false})", R"($["a.b"]: expected int)", "literal dot in key");
    text("NestedError", R"({"a":{"b":false}})", "$.a.b: expected int", "nested keys remain distinct");
    text("MapError", R"({"a[0]":false})", R"($["a[0]"]: expected int)", "bracket in key");
    text("MapError", R"({"a\"\\":false})", R"($["a\"\\"]: expected int)", "escaped quote and slash");
    text("OrError", ok, "", "successful decode clears jsonError");
    Integer(program->Call("LenientTarget", {Scalar::String(old)}), -1, "lenient decode fills a missing field from its declared default");
    Integer(program->Call("LenientSlots", {Scalar::String(old)}), 20, "lenient decode fills nested struct defaults");
    const Result spawn = program->Call("LenientSpawnY", {Scalar::String(old)});
    Completed(spawn, "lenient vector default");
    if (spawn.ok()) Check(spawn.value.asFloat() == 1.0, "lenient decode fills a vector default");
    text("LenientOrError", badType, "$.gold: expected int", "lenient decode still rejects a type mismatch");
    text("LenientOrError", old, "", "lenient decode ignores unknown fields");
    text("LenientOrError", R"({"extra":[{"key\u0000":1}]})", R"($.extra[0]["key\u0000"]: NUL in key)",
        "ignored objects still validate member names");
    const Result malformed = program->Call("LenientOrError", {Scalar::String(R"({"extra":[1,]})")});
    Check(malformed.ok() && !malformed.value.asString().empty(), "ignored fields still require valid JSON");
    const auto nestedExtra = [](int levels) {
        return std::string("{\"extra\":") + std::string(levels, '[') + "0" + std::string(levels, ']') + "}";
    };
    text("LenientOrError", nestedExtra(63).c_str(), "", "root plus 63 ignored containers reaches the depth limit");
    std::string path = "$.extra";
    for (int i = 0; i < 63; ++i) path += "[0]";
    text("LenientOrError", nestedExtra(64).c_str(), (path + ": container depth exceeds 64").c_str(),
        "ignored fields report the first excessive container");
    for (const char* input : {R"({"target":8,"extra":10000000000000000000})",
                              R"({"extra":1e19,"target":8})",
                              R"({"extra":{"old":[1e999,"a\u0000"]},"target":8})",
                              R"({"target":8,"inventory":{"old":[{"value":-9223372036854775809}]}})"})
    {
        text("LenientOrError", input, "", "unknown members do not require VM scalar conversion");
        Integer(program->Call("LenientTarget", {Scalar::String(input)}), 8, "lenient read keeps the declared field");
    }
    text("LenientOrError", R"({"target":10000000000000000000})", "$.target: integer outside int64 range",
        "a declared integer still has a range check");
    const Result strict = program->Call("Strict", {Scalar::String(missing)});
    Check(!strict.ok() && strict.error.message.find("$.target: missing field") != std::string::npos,
        "strict decode fails with the missing field path: " + strict.error.message);
    text("ListError", "[1,\"x\"]", "$[1]: expected int", "list element paths use indices");
    // null 문자열은 해독할 문서가 없는 실패다. 대체값 형태는 멈추지 않고 이유를 남기며, 오류 형태는 같은 이유로 멈춘다.
    const auto nullText = [&](const char* function, const char* label)
    {
        const Result result = program->Call(function, {Scalar::Null()});
        Completed(result, label);
        if (result.ok()) Check(result.value.asString() == "$: text is null", std::string(label) + ": " + result.value.asString());
    };
    text("OrError", ok, "", "a successful decode precedes the null text");
    nullText("OrError", "null text returns the fallback and records the reason");
    Integer(program->Call("OrGold", {Scalar::Null()}), 0, "null text returns the fallback value");
    nullText("LenientOrError", "null text in the lenient fallback form");
    nullText("ListError", "null text for a collection target");
    nullText("MapError", "null text for a map target");
    text("OrError", ok, "", "a successful decode after null text clears jsonError");
    for (const char* function : {"Strict", "LenientTarget"})
    {
        const Result failed = program->Call(function, {Scalar::Null()});
        Check(!failed.ok() && failed.error.message.find("$: text is null") != std::string::npos &&
            failed.error.message.find("internal") == std::string::npos,
            std::string(function) + " stops on null text with its reason: " + failed.error.message);
        if (debug) Check(failed.error.sourceName == "json-variants.nc" && failed.error.line > 0,
            std::string(function) + " null text retains the source line");
    }
    text("OrError", missing, "$.target: missing field", "calls after a null text failure work");
    const struct { const char* input; const char* prefix; } malformedPaths[] = {
        {"{", "$: "}, {R"({"a":1,)", "$: "}, {R"({"a":1,})", "$: "}, {R"({"a":1,"b)", "$: "},
        {R"({"x":{"a":1,?}})", "$.x: "}, {R"({"x":[{"a":1,)", "$.x[0]: "},
        {R"({"speed":1.,"gold":3})", "$.speed: "}, {R"({"a":-,"b":0})", "$.a: "},
        {R"({"x":[{"a":1e,"b":2}]})", "$.x[0].a: "}, {R"({"x":{"a":1e+,}})", "$.x.a: "},
        {R"({"x":{"a":7,  }})", "$.x: "}, {R"({"a":1. ,"b":0})", "$.a: "},
        {R"({"a":  ,})", "$.a: "}, {R"({"a":1,"b":})", "$.b: "}, {R"({"":})", "$[\"\"]: "}, {R"({"a":[0,?]})", "$.a[1]: "}
    };
    for (const auto& test : malformedPaths)
    {
        const Result failure = program->Call("OrError", {Scalar::String(test.input)});
        Check(failure.ok() && failure.value.asString().find(test.prefix) == 0 &&
            failure.value.asString().find(" at byte ") != std::string::npos, std::string("syntax error path for ") + test.input);
    }
    const Result truncated = program->Call("OrError", {Scalar::String("{\"version\":3,\"go")});
    Completed(truncated, "truncated input");
    if (truncated.ok()) Check(truncated.value.asString().find("unexpected end of data") != std::string::npos,
        "truncated input reports the parser position: " + truncated.value.asString());
}

void ResetJsonError(bool debug)
{
    Error error;
    auto program = Program::Compile(R"NC(import system;
string initial = system.jsonError();
export string Initial() { return initial; }
export string Current() { return system.jsonError(); }
export int Decode() { return system.jsonDecodeOr<int>("false", 17); }
)NC", error, "json-reset.nc", debug);
    Check(program && error.ok(), "compile reset fixture: " + error.message);
    auto instance = program->CreateInstance(error);
    auto peer = program->CreateInstance(error);
    Check(instance && peer && error.ok(), "create JSON reset instances");

    const auto read = [](Instance& target, const char* name) -> std::string {
        const Result result = target.Call(name);
        Completed(result, name);
        Check(result.value.kind() == Scalar::Kind::String, name);
        return result.value.asString();
    };
    Integer(instance->Call("Decode"), 17, "failed decode returns fallback");
    const std::string prior = read(*instance, "Current");
    Check(prior == "$: expected int", "failed decode records its reason");
    const std::string fresh = read(*peer, "Initial");
    Check(fresh.empty() && read(*peer, "Current") == fresh, "fresh peer starts without a JSON error");
    Integer(peer->Call("Decode"), 17, "peer records its own decode failure");

    Check(instance->Reset(error), "reset instance after decode failure");
    Completed(instance->Run(), "run global initialization after reset");
    Check(read(*instance, "Initial") == fresh, "reset initializer sees the same JSON error as a fresh instance");
    Check(read(*instance, "Current") == fresh, "reset clears the instance's current JSON error");
    Check(read(*peer, "Current") == prior, "reset preserves the peer's JSON error");
}

void RejectedTypes()
{
    const char* invalid[] = {
        "int x=system.jsonDecode<int>(\"1\");",
        "import system; int x=system.jsonDecode(\"1\");",
        "import system; int x=system.jsonDecode<int>(1);",
        "import system; int x=system.jsonDecode<int><float>(\"1\");",
        "import system; string x=system.jsonEncode(1,1);",
        "import system; string x=system.jsonEncode();",
        "import system; map<int,int> x=system.jsonDecode<map<int,int>>(\"{}\");",
        "import system; map<int,int> x={1:2}; string s=system.jsonEncode(x);",
        "import system; list<fn()->int> x=[]; string s=system.jsonEncode(x);",
        "import system; fn()->int x=system.jsonDecode<fn()->int>(\"null\");",
        "import system; struct Bad{list<map<int,int>> values;}; string s=system.jsonEncode(Bad([]));",
        "import system; Stopwatch x=system.jsonDecode<Stopwatch>(\"{}\");",
        "import system; string s=system.jsonEncode(system.stopwatch());",
        "import system; import coroutine; void F(){} coroutine<fn()->void> c=coroutine.create(F); string s=system.jsonEncode(c);",
        "import system; string s=system.jsonDecode<void>(\"null\");",
        "import system; int x=system.jsonDecodeOr<int>(\"1\");",
        "import system; int x=system.jsonDecodeOr<int>(\"1\",\"a\");",
        "import system; int x=system.jsonDecodeLenient<int>(\"1\",2);",
        "import system; int x=system.jsonDecodeLenientOr(\"1\",2);",
        "import system; string e=system.jsonError(1);",
        "string e=system.jsonError();"
    };
    for (const char* source : invalid)
    {
        Error error;
        auto program = Program::Compile(source, error, "json-rejected.nc");
        Check(!program && !error.ok() && error.line > 0, std::string("reject unsupported JSON contract: ") + source);
    }
    HostSchema schema;
    const TypeId object = schema.AddObject("Entity");
    Check(schema.AddGlobal("Object", object), "JSON rejected native schema");
    HostBindings bindings(schema, [](void*, TypeId, ObjectHandle) -> void* { return nullptr; }, nullptr);
    Check(bindings.BindGlobal("Object", ObjectHandle(1)), "JSON rejected native binding");
    Error error;
    auto program = Program::Compile("import system; string s=system.jsonEncode(Object);", bindings, error, "json-native.nc");
    Check(!program && !error.ok(), "native IDs are not JSON data");
}

void HostDecode(bool debug)
{
    HostSchema schema;
    const TypeId host = schema.AddObject("Resource");
    const TypeId record = schema.AddStruct("Document");
    Check(schema.DefineStruct(record, {StructField("id", schema.Types().Int()),
        StructField("values", schema.Types().ListOf(schema.Types().Float()))}), "JSON host record schema");
    const HostBindingId load = schema.AddMethod(host, "Load", record, {schema.Types().String()});
    Check(load != InvalidHostBinding && schema.AddGlobal("Resource", host), "JSON host method schema");
    TypeId hostType = host;
    HostBindings bindings(schema, [](void* data, TypeId type, ObjectHandle id) -> void* {
        return type == *static_cast<TypeId*>(data) && id.value == 1 ? data : nullptr;
    }, &hostType);
    Check(bindings.BindGlobal("Resource", ObjectHandle(1)), "JSON host global");
    Check(bindings.Bind(load, [](HostCall& call) { return call.ReturnJson(call.String(0)); }), "JSON host load callback");
    Error error;
    auto runtime = Runtime::Create(bindings, error);
    Check(runtime && error.ok(), "JSON host runtime");
    auto program = runtime->Compile(
        "Document initial=Resource.Load(\"{\\\"id\\\":3,\\\"values\\\":[1,2.5]}\");"
        "export int Initial(){return initial.id;}"
        "export float Load(string text){Document d=Resource.Load(text);return float(d.id)+d.values[1];}",
        error, "json-host.nc", debug);
    Check(program && error.ok(), "compile JSON host: " + error.message);
    Integer(program->Call("Initial"), 3, "host JSON during default-instance initialization");
    auto instance = program->CreateInstance(error);
    Check(instance && error.ok(), "host JSON separate instance");
    Integer(instance->Call("Initial"), 3, "host JSON during separate-instance initialization");
    const std::vector<Scalar> args = {Scalar::String("{\"id\":7,\"values\":[1,2.5]}")};
    Result value = program->Call("Load", args);
    Completed(value, "default-instance host JSON");
    Check(value.value.asFloat() == 9.5, "default-instance host JSON uses declared shape");
    value = instance->Call("Load", args);
    Completed(value, "separate-instance host JSON");
    Check(value.value.asFloat() == 9.5, "host JSON return belongs to the actual caller");
    value = instance->Call("Load", {Scalar::String(R"({"id":0,"values":[0,10000000000000000000]})")});
    Check(value.ok() && value.value.asFloat() == 1e19, "host JSON return uses the list element type");
    Check(!instance->Call("Load", {Scalar::String("{\"id\":7}")}).ok(), "host JSON rejects missing fields");
    value = instance->Call("Load", args);
    Completed(value, "host JSON recovery");
}
}

int main()
{
    int failures = 0;
    try
    {
        RejectedTypes();
    }
    catch (const std::exception& error)
    {
        ++failures;
        std::fprintf(stderr, "NeoCore script JSON rejection: %s\n", error.what());
    }
    const struct Test { const char* name; void (*run)(bool); } tests[] = {
        {"fresh ownership", &FreshJsonOwnership}, {"hash growth", &JsonHashGrowth}, {"partial lists", &PartialListCleanup}, {"direct storage", &DirectStorage},
        {"roundtrip", &RoundTrips}, {"program isolation", &ProgramIsolation},
        {"module types", &ImportedTypes}, {"runtime errors", &Failures}, {"host decode", &HostDecode},
        {"large integers", &LargeIntegerTokens},
        {"decode variants", &DecodeVariants}, {"encode variants", &EncodeVariants}, {"reset error", &ResetJsonError}
    };
    for (bool debug : {false, true})
        for (const Test& test : tests)
            try { test.run(debug); }
            catch (const std::exception& error)
            {
                ++failures;
                std::fprintf(stderr, "NeoCore script JSON %s (debug=%d): %s\n", test.name, debug ? 1 : 0, error.what());
            }
    std::printf("NeoCore script JSON: %d checks, %d failing groups\n", checks, failures);
    return failures ? 1 : 0;
}
