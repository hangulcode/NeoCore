#include "NeoCoreHostSchemaIO.h"
#include "NeoCoreHost.h"
#include "NeoCoreCompiler.h"
#include <cstdio>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <locale>

namespace
{
int checks=0, failures=0;
void Check(bool condition,const std::string& label)
{ ++checks; if(!condition){++failures;std::fprintf(stderr,"FAIL: %s\n",label.c_str());} }
NeoCore::HostSchemaDocument Fixture()
{
    using namespace NeoCore;
    HostSchemaDocument document;
    HostSchema& schema=document.schema;
    TypeRegistry& types=schema.Types();
    const TypeId services=schema.AddObject("Services"), data=schema.AddObject("UserData"), resource=schema.AddObject("Resource"), node=schema.AddObject("GameObject");
    schema.AddGlobal("Services",services); schema.AddGlobal("this",node);
    schema.AddProperty(services,"UserData",data,true,false); schema.AddProperty(services,"Resource",resource,true,false);
    schema.AddMethod(services,"Log",types.Void(),{types.String()});
    schema.AddMethod(data,"SetInt",types.Void(),{types.String(),types.Int()});
    const HostBindingId getInt=schema.AddMethod(data,"GetInt",types.Int(),{types.String(),types.Int()});
    Check(schema.SetMethodDefaults(getInt,{"7"}),"register host default");
    schema.AddMethod(resource,"LoadText",types.String(),{types.String()});
    schema.AddProperty(node,"Id",types.Int(),true,false); schema.AddProperty(node,"Position",types.Vector3());
    schema.AddProperty(node,"Name",types.String());
    schema.AddMethod(node,"FindChildByRID",node,{types.String()});
    schema.AddMethod(node,"Missing",types.Void(),{});
    schema.AddEvent(node,"OnClick",types.FunctionOf(types.Void(),{types.Int()}));
    const TypeId record=schema.AddStruct("HostRecord");
    schema.DefineStruct(record,{{"id",types.Int()},{"weight",types.Float()},{"name",types.String()},{"values",types.ListOf(types.Int())}});
    StructField field("id",types.Int());field.hasDefault=true;field.defaultInteger=(std::numeric_limits<std::int64_t>::max)();
    types.SetStructFieldDefault(record,0,field);
    field=StructField("weight",types.Float());field.hasDefault=true;field.defaultNumber=-0.0;types.SetStructFieldDefault(record,1,field);
    field=StructField("name",types.String());field.hasDefault=true;field.defaultText="a\nb";types.SetStructFieldDefault(record,2,field);
    const TypeId function=types.FunctionOf(record,{types.MapOf(types.String(),types.ListOf(record))});
    schema.AddMethod(services,"Transform",record,{function,types.ArrayOf(types.Float()),types.Array32Of(types.Int()),types.SetOf(types.String())});
    document.defines.push_back(CompileDefine("KEY_TEST",CompileDefineKind::Int,"17"));
    return document;
}

class GroupedNumbers : public std::numpunct<char>
{
    char do_decimal_point() const override { return ','; }
    char do_thousands_sep() const override { return '.'; }
    std::string do_grouping() const override { return "\3"; }
};

void CheckEnumRegistration()
{
    using namespace NeoCore;
    HostSchemaDocument doc = Fixture(), restored;
    doc.enums = {{"Mode", {{"Off",0},{"On",1}}}, {"Tint", {{"None",0},{"Red",1}}}};
    std::string error, json, again;
    const auto symbols = PrepareSymbols(doc.defines, doc.enums, error);
    Check(bool(symbols), "prepare host enums: " + error);
    if (!symbols) return;
    auto& schema = doc.schema;
    auto& types = schema.Types();
    const TypeId owner = types.LookupNamed("Services");
    const auto method = schema.AddMethod(owner, "Apply", types.Void(), {types.Int(), types.Int()});
    Check(schema.SetMethodEnumParameter(method, 0, "Mode") && schema.SetMethodDefaults(method, {"3"}),
        "register a legacy enum input and an ordinary default");

    // 먼저 등록한 방식은 그대로 두고, 같은 이름의 두 번째 등록만 거부한다.
    Check(ImportHostEnum(schema, symbols, "Mode") == InvalidType && types.LookupNamed("Mode") == InvalidType,
        "legacy input blocks a typed import without inserting a type");
    Check(doc.ToJson(json, error) && HostSchemaDocument::FromJson(json, restored, error),
        "a rejected import leaves a readable legacy schema");
    Check(ImportHostEnum(restored.schema, symbols, "Mode") == InvalidType,
        "reloading a legacy input preserves the registration conflict");

    // 타입 레지스트리를 직접 수정해도 잘못된 조합을 파일에 쓰지 않는다.
    HostSchemaDocument conflict = doc;
    const auto mode = symbols->Find("Mode", 4);
    Check(mode && conflict.schema.Types().ImportEnum(mode->enumeration) != InvalidType &&
        !ValidateHostSymbols(conflict.schema, symbols, error) && error.find("Mode") != std::string::npos &&
        !conflict.ToJson(again, error) && error.find("Mode") != std::string::npos,
        "reject conflicting enum registrations at validation and export");

    Check(schema.SetMethodEnumParameter(method, 0, "Tint"), "replace a legacy input name");
    const TypeId id = ImportHostEnum(schema, symbols, "Mode");
    Check(id != InvalidType && ImportHostEnum(schema, symbols, "Mode") == id &&
        schema.AddProperty(owner, "Current", id), "release the old enum name for use as a type");
    Check(!schema.SetMethodEnumParameter(method, 0, "Mode") && schema.LastError().find("Mode") != std::string::npos &&
        ImportHostEnum(schema, symbols, "Tint") == InvalidType, "typed import blocks a legacy input and preserves its old name");

    Check(schema.AddMethod(owner, "ByMode", types.MapOf(id, types.Vector3()), {types.SetOf(id)}) != InvalidHostBinding,
        "accept host enum map keys and set elements");
    // 서로 다른 이름은 함께 쓸 수 있다. 타입·열거형과 상수·기본값 배열도 각각 보존한다.
    Check(doc.ToJson(json, error) && HostSchemaDocument::FromJson(json, restored, error) &&
        restored.ToJson(again, error) && json == again, "round trip typed and legacy inputs with distinct names");
}

void CheckStructDefinitions()
{
    using namespace NeoCore;
    HostSchemaDocument document, restored;
    std::string error, json, original;
    Check(document.ToJson(original, error), "export initial schema");
    const TypeId half = document.schema.AddStruct("Half");
    Check(half != InvalidType && document.schema.Validate(error), "allow forward declarations during registration");
    Check(!document.schema.Prepare(error) && error.find("incomplete host struct 'Half'") != std::string::npos,
        "preparation names the unfinished struct");
    const std::string expected = error;
    json = original;
    Check(!document.ToJson(json, error) && error == expected && document.schema.LastError() == expected,
        "export rejects an unused forward declaration with the same diagnostic");
    Check(json == original, "failed export preserves the previous JSON");
    Check(document.schema.DefineStruct(half, {}), "complete the declaration with no fields");
    Check(document.ToJson(json, error) && error.empty() && HostSchemaDocument::FromJson(json, restored, error),
        "retry export and load an explicitly empty struct");
    const auto& type = restored.schema.Types().Get(half);
    Check(type.kind == TypeKind::Struct && type.fieldsDefined && type.fields.empty(),
        "empty struct is still defined after loading");
}

void CheckInheritedMembers()
{
    using namespace NeoCore;
    const std::string path = "neocore_host_schema_inheritance_test.json";
    HostSchemaDocument base;
    const auto entity = base.schema.AddObject("Entity");
    const auto mover = base.schema.AddObject("Mover", entity);
    auto& types = base.schema.Types();
    const auto jumpType = types.FunctionOf(types.Void(), {types.Int()});
    const auto stopType = types.FunctionOf(types.Void(), {});

    // 자식부터 등록해도 이름이 다른 두 이벤트는 같은 등록 메서드를 공유한다.
    HostSchemaDocument valid = base, loaded;
    const auto jump = valid.schema.AddEvent(mover, "Jump", jumpType, "On");
    const auto stop = valid.schema.AddEvent(entity, "Stop", stopType, "On");
    std::string error;
    Check(jump && stop && valid.schema.Validate(error) && !valid.schema.IsPrepared(),
        "validate inherited events without preparing the schema");
    Check(valid.SaveFile(path, error) && HostSchemaDocument::LoadFile(path, loaded, error),
        "save and reload events sharing On");
    const auto* own = loaded.schema.FindEvent(mover, "On", "Jump");
    const auto* inherited = loaded.schema.FindEvent(mover, "On", "Stop");
    Check(own && own->id == jump && own->ownerType == mover &&
        own->parameters == std::vector<TypeId>{types.String(), jumpType} &&
        inherited && inherited->id == stop && inherited->ownerType == entity &&
        inherited->parameters == std::vector<TypeId>{types.String(), stopType},
        "restore both event bindings with their original owners and callback types");

    const auto bytes = [&]() {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    const std::string original = bytes();
    Check(!original.empty(), "read the original schema bytes");
    const auto reject = [&](HostSchemaDocument& doc, const std::string& expected) {
        std::string validation, encoding, saving, preparation;
        Check(!doc.schema.Validate(validation) && validation == expected && doc.schema.LastError() == expected,
            "validation rejects " + expected);
        std::string json = original;
        Check(!doc.ToJson(json, encoding) && encoding == expected && json == original,
            "preserve the previous JSON on " + expected);
        Check(!doc.SaveFile(path, saving) && saving == expected, "export rejects " + expected);
        Check(bytes() == original, "preserve the previous file on " + expected);
        Check(!doc.schema.Prepare(preparation) && preparation == expected && !doc.schema.IsPrepared(),
            "preparation rejects " + expected);
    };

    HostSchemaDocument methods = base;
    Check(methods.schema.AddMethod(mover, "Stop", types.Void(), {}) &&
        methods.schema.AddMethod(entity, "Stop", types.Void(), {}), "register child method first");
    reject(methods, "inherited method conflict: Mover.Stop");

    HostSchemaDocument properties = base;
    Check(properties.schema.AddProperty(mover, "Speed", types.Int()) &&
        properties.schema.AddProperty(entity, "Speed", types.Int()), "register child property first");
    reject(properties, "inherited property conflict: Mover.Speed");

    HostSchemaDocument events = base;
    Check(events.schema.AddEvent(mover, "Jump", jumpType, "On") &&
        events.schema.AddEvent(entity, "Jump", stopType, "On"), "register child event first");
    reject(events, "inherited event conflict: Jump");

    HostSchemaDocument mixed = base;
    Check(mixed.schema.AddEvent(mover, "Jump", jumpType, "On") &&
        mixed.schema.AddProperty(entity, "On", types.Int()), "register event before parent property");
    reject(mixed, "inherited method conflict: Mover.On");

    HostSchemaDocument reverse = base;
    Check(reverse.schema.AddProperty(mover, "On", types.Int()) &&
        reverse.schema.AddEvent(entity, "Stop", stopType, "On"), "register property before parent event");
    reject(reverse, "inherited property conflict: Mover.On");
    Check(std::remove(path.c_str()) == 0, "remove inheritance test file");
}

void CheckCollectionTypes()
{
    using namespace NeoCore;
    HostSchemaDocument doc = Fixture(), restored;
    std::string original, error;
    if (!doc.ToJson(original, error) || !HostSchemaDocument::FromJson(original, restored, error))
    {
        Check(false, "prepare collection schema: " + error);
        return;
    }
    const auto reject = [&](const char* kind, const char* slot, TypeId replacement, const char* message) {
        std::string json = original;
        const auto start = json.find(std::string("\"kind\": \"") + kind + "\"");
        const auto field = json.find(std::string("\"") + slot + "\": ", start);
        Check(field != std::string::npos && field < json.find('}', start), "locate collection type in schema");
        if (field == std::string::npos) return;
        const auto begin = json.find_first_of("0123456789", field);
        json.replace(begin, json.find_first_not_of("0123456789", begin) - begin, std::to_string(replacement));
        Check(!HostSchemaDocument::FromJson(json, restored, error) && error == message,
            std::string("reject invalid host ") + kind + " at import");
        std::string after;
        Check(restored.ToJson(after, error) && after == original, "rejected collection preserves previous schema");
    };
    reject("Array", "element", doc.schema.Types().String(), "array elements must be non-null int, float, bool, enum, or vector types");
    reject("Array32", "element", doc.schema.Types().Bool(), "array32 elements must be non-null int or float types");
    reject("Map", "key", doc.schema.Types().Quaternion(), "map keys must be int, enum or string");
    reject("Set", "element", doc.schema.Types().Float(), "set elements must be int, enum or string");
}

void CheckFieldDefaults()
{
    using namespace NeoCore;
    HostSchema base;
    TypeRegistry& types = base.Types();
    const TypeId object = base.AddObject("Widget");
    const TypeId nested = base.AddStruct("Nested");
    Check(base.DefineStruct(nested, {{"id", types.Int()}}), "define nested type");
    const TypeId settings = base.AddStruct("Settings");
    const TypeId callback = types.FunctionOf(types.Void(), {});
    const auto reject = [&](StructField field, const std::string& reason) {
        field.hasDefault = true;
        const auto explains = [&](const std::string& message) {
            return message.find("Settings.item") != std::string::npos && message.find(reason) != std::string::npos;
        };
        HostSchema schema = base;
        Check(!schema.DefineStruct(settings, {{"first", types.Int()}, field}) && explains(schema.LastError()),
            "reject invalid default during definition: " + reason);
        Check(!schema.Types().Get(settings).fieldsDefined && schema.Types().Get(settings).fields.empty(),
            "failed definition leaves no fields");
        Check(schema.DefineStruct(settings, {{"item", field.type}}), "retry without an explicit default");
        field.name = "ignored";
        std::string error;
        Check(!schema.Types().SetStructFieldDefault(settings, 0, field, &error) && explains(error),
            "reject invalid update using the declared field name: " + reason);
        const auto* current = schema.Types().FindStructField(settings, "item");
        Check(current && !current->hasDefault, "failed update preserves implicit default");
    };
    for (TypeId type : {object, nested, callback, types.CoroutineOf(callback), types.ArrayOf(types.Int()),
            types.Array32Of(types.Float()), types.ListOf(types.Int()), types.SetOf(types.Int()),
            types.MapOf(types.String(), types.Int())})
        reject(StructField("item", type), "does not support");
    StructField scalar("item", types.Float());
    scalar.defaultNumber = std::numeric_limits<double>::quiet_NaN();
    reject(scalar, "finite");
    scalar.defaultNumber = -std::numeric_limits<double>::infinity();
    reject(scalar, "finite");
    for (TypeId type : {types.Vector2(), types.Vector3(), types.Vector4(), types.Quaternion()})
    {
        StructField vector("item", type);
        const int last = type == types.Vector2() ? 1 : type == types.Vector3() ? 2 : 3;
        vector.defaultVector[last] = std::numeric_limits<float>::infinity();
        reject(vector, "finite");
        vector.defaultVector[last] = 0;
        vector.defaultVector[0] = std::numeric_limits<float>::quiet_NaN();
        reject(vector, "finite");
    }
    StructField flag("item", types.Bool());
    flag.defaultInteger = 2;
    reject(flag, "0 or 1");
    StructField text("item", types.String());
    text.defaultText = std::string("a\0b", 3);
    reject(text, "NUL");
    text.defaultText = "x\xFF";
    reject(text, "UTF-8");
    text.defaultText = std::string(32765, 'a') + "\xEA\xB0\x80";
    reject(text, "32767");

    HostSchemaDocument document;
    HostSchema& schema = document.schema;
    const TypeId record = schema.AddStruct("Settings");
    text.hasDefault = true;
    text.defaultText = "text-marker";
    scalar.name = "weight";
    scalar.hasDefault = true;
    scalar.defaultNumber = 1.25;
    StructField point("point", types.Vector2());
    point.hasDefault = true;
    point.defaultVector[1] = 2.5f;
    point.defaultVector[2] = std::numeric_limits<float>::infinity();
    Check(schema.DefineStruct(record, {text, scalar, point}), "only active vector components matter");
    std::string json, error;
    Check(document.ToJson(json, error), "export valid field defaults");
    HostSchemaDocument restored;
    Check(HostSchemaDocument::FromJson(json, restored, error), "restore valid field defaults");
    const auto invalidJson = [&](const std::string& from, const std::string& to, const std::string& field) {
        const auto pos = json.find(from);
        Check(pos != std::string::npos, "find JSON fixture for " + field);
        if (pos == std::string::npos) return;
        std::string invalid = json;
        invalid.replace(pos, from.size(), to);
        Check(!HostSchemaDocument::FromJson(invalid, restored, error) &&
            error.find("Settings." + field) != std::string::npos, "reject invalid JSON default for " + field);
        std::string after;
        Check(restored.ToJson(after, error) && after == json, "failed import preserves the document");
    };
    invalidJson("3ff4000000000000", "7ff8000000000000", "weight");
    invalidJson("1075838976", "2139095040", "point");
    invalidJson("text-marker", "a\\u0000b", "item");

    text.defaultText = std::string(32764, 'a') + "\xEA\xB0\x80";
    Check(schema.Types().SetStructFieldDefault(record, 0, text, &error), "accept exactly 32767 UTF-8 bytes");
    Check(schema.Prepare(error), "prepare valid defaults");
    StructField invalid = text;
    invalid.defaultText += "b";
    Check(!schema.Types().SetStructFieldDefault(record, 0, invalid, &error), "reject oversized update after prepare");
    HostBindings bindings(schema, [](void* data, TypeId, ObjectHandle) { return data; });
    Error failure;
    auto program = Program::Compile("export string Read(){Settings s;return s.item;}", bindings, failure);
    Check(program && program->Call("Read").value.asString() == text.defaultText,
        "compile with the previous default after a rejected update: " + failure.message);
}

void CheckLargeMemberTable()
{
    using namespace NeoCore;
    HostSchemaDocument input, loaded;
    const auto owner = input.schema.AddObject("Scene");
    const auto type = input.schema.Types().Int();
    for (int i = 0; i < 4096; ++i)
        Check(input.schema.AddMethod(owner, "Read" + std::to_string(i), type, {type}) != InvalidHostBinding,
            "register member in large schema");
    std::string json, encoded, error;
    Check(input.ToJson(json, error) && HostSchemaDocument::FromJson(json, loaded, error) &&
          loaded.schema.Bindings().size() == 4096 && loaded.ToJson(encoded, error) && encoded == json,
          "large member table keeps canonical order and binding IDs");
}

void CheckLocaleRoundTrip()
{
    using namespace NeoCore;
    HostSchemaDocument document;
    const TypeId type = document.schema.AddStruct("Settings");
    StructField density("density", document.schema.Types().Float());
    density.hasDefault = true;
    density.defaultNumber = 1.25;
    Check(document.schema.DefineStruct(type, {density}), "define float default");

    const auto checkImport = [&](const std::string& json) {
        HostSchemaDocument restored;
        std::string error;
        const bool ok = HostSchemaDocument::FromJson(json, restored, error);
        Check(ok, "read schema from the other locale: " + error);
        if (!ok) return;
        const auto& fields = restored.schema.Types().Get(restored.schema.Types().LookupNamed("Settings")).fields;
        Check(fields.size() == 1 && fields[0].hasDefault && fields[0].defaultNumber == density.defaultNumber,
            "restore the exact float default from the other locale");
    };
    const std::locale original = std::locale::global(std::locale::classic());
    std::string classicJson, groupedJson, error;
    Check(document.ToJson(classicJson, error), "export under classic locale");
    std::locale::global(std::locale(std::locale::classic(), new GroupedNumbers));
    Check(document.ToJson(groupedJson, error), "export under grouped locale");
    Check(groupedJson == classicJson && groupedJson.find("\"3ff4000000000000\"") != std::string::npos,
        "export identical canonical hexadecimal bits regardless of locale");
    checkImport(classicJson);
    std::locale::global(std::locale::classic());
    checkImport(groupedJson);
    std::locale::global(original);
}
}

int main(int argc,char** argv)
{
    using namespace NeoCore;
    CheckLargeMemberTable();
    CheckLocaleRoundTrip();
    CheckStructDefinitions();
    if (argc == 1) CheckInheritedMembers();
    CheckCollectionTypes();
    CheckFieldDefaults();
    CheckEnumRegistration();
    HostSchemaDocument document=Fixture(),restored;
    std::string json,error,reencoded;
    Check(document.ToJson(json,error),"encode schema: "+error);
    Check(HostSchemaDocument::FromJson(json,restored,error),"decode schema: "+error);
    Check(restored.ToJson(reencoded,error) && reencoded==json,"canonical schema roundtrip: "+error);
    const auto record=restored.schema.Types().LookupNamed("HostRecord");
    const auto& fields=restored.schema.Types().Get(record).fields;
    Check(fields.size()==4 && fields[0].defaultInteger==(std::numeric_limits<std::int64_t>::max)() && std::signbit(fields[1].defaultNumber)
        && fields[2].defaultText=="a\nb","lossless int64, negative zero and escaped string defaults");
    Check(restored.defines.size()==1 && restored.defines[0].name=="KEY_TEST" && restored.defines[0].text=="17","compile defines survive roundtrip");
    HostSchemaDocument invalidDefines=document;
    invalidDefines.defines.push_back(document.defines[0]);
    std::string invalidJson;
    Check(!invalidDefines.ToJson(invalidJson,error),"reject duplicate compile defines at export");
    std::string invalidDocument=json;
    const std::size_t valuePosition=invalidDocument.find("\"text\": \"17\"");
    if(valuePosition!=std::string::npos) invalidDocument.replace(valuePosition,12,"\"text\": \"no\"");
    Check(valuePosition!=std::string::npos && !HostSchemaDocument::FromJson(invalidDocument,invalidDefines,error),"reject malformed define values at import");
    const char* source="HostRecord value;export int Probe(){return value.id;}";
    StaticCompileResult a,b;
    Check(CompileStaticSource(source,a,&document.schema) && CompileStaticSource(source,b,&restored.schema) && a.loweredSource==b.loweredSource,"original and restored schemas compile identically");
    for(const std::string& invalid:{std::string("{}"),std::string("not json"),std::string("{\"format\":\"NeoCore.HostSchema\",\"version\":999}")})
    {
        Check(!HostSchemaDocument::FromJson(invalid,restored,error) && !error.empty(),"invalid schema is rejected");
        std::string after;Check(restored.ToJson(after,error) && after==json,"failed load preserves the previous schema");
    }
    HostSchemaDocument typed=Fixture();
    typed.enums.push_back(CompileEnum{"Mode",{{"None",0},{"Low",-1},{"High",INT64_MAX}}});
    const TypeId owner=typed.schema.Types().LookupNamed("Services");
    const auto slot=typed.schema.AddMethod(owner,"SetMode",typed.schema.Types().Void(),{typed.schema.Types().Int()});
    Check(typed.schema.SetMethodEnumParameter(slot,0,"Mode"),"declare a predefined enum parameter");
    PredefinedSymbols symbols;
    std::string encoded, again;
    Check(typed.ToJson(encoded,error) && HostSchemaDocument::FromJson(encoded,restored,error,&symbols) && symbols &&
        restored.ToJson(again,error) && encoded==again,"version 3 round trip: "+error);
    typed.enums.clear();
    Check(!typed.ToJson(again,error),"reject a missing enum parameter definition");
    if(argc==3 && std::string(argv[1])=="--write") Check(document.SaveFile(argv[2],error),"write fixture: "+error);
    std::printf("NeoCore host schema IO: %d checks, %d failures\n",checks,failures);
    return failures?1:0;
}
