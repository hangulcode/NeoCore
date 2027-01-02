#include "NeoCoreHostSchemaIO.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreTextFile.h"
#include "NeoJsonVendor.h"
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>

namespace NeoCore
{
namespace
{
const char* KindNames[] = {"Invalid","Void","Int","Float","Bool","String","Null","Vector2","Vector3","Vector4","Quaternion",
    "Array","Array32","List","Map","Set","Function","Struct","Native","BuiltinObject","Coroutine","Enum"};
std::size_t TypeCount(const TypeRegistry& types)
{ TypeId i = 1; while (types.Get(i).kind != TypeKind::Invalid) ++i; return i; }
using Doc = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
using MutDoc = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>;
void Require(bool condition, const std::string& error)
{ if (!condition) throw std::runtime_error(error); }
void Require(bool condition, const char* error)
{ if (!condition) throw std::runtime_error(error); }
bool ExportError(std::string& error, const char* message)
{
    try { error = message; }
    catch (const std::bad_alloc&) { error.clear(); }
    return false;
}
PredefinedSymbols ValidateSymbols(const HostSchemaDocument& document)
{
    std::string error;
    auto symbols = PrepareHostSymbols(document.schema, document.defines, document.enums, error);
    Require(bool(symbols), error);
    return symbols;
}
yyjson_val* Member(yyjson_val* object, const char* name)
{
    yyjson_val* value = yyjson_obj_get(object, name);
    Require(value != nullptr, std::string("missing host schema field: ") + name);
    return value;
}
std::string Text(yyjson_val* value)
{ Require(yyjson_is_str(value), "host schema string expected"); return std::string(yyjson_get_str(value), yyjson_get_len(value)); }
std::uint32_t Integer(yyjson_val* value)
{
    Require(yyjson_is_uint(value) && yyjson_get_uint(value) <= (std::numeric_limits<std::uint32_t>::max)(), "host schema unsigned integer expected");
    return static_cast<std::uint32_t>(yyjson_get_uint(value));
}
bool Flag(yyjson_val* value)
{ Require(yyjson_is_bool(value), "host schema bool expected"); return yyjson_get_bool(value); }
yyjson_val* Array(yyjson_val* value)
{ Require(yyjson_is_arr(value), "host schema array expected"); return value; }
std::string Bits(std::uint64_t bits)
{
    static const char digits[] = "0123456789abcdef";
    std::string text(16, '0');
    for (std::size_t i = text.size(); i > 0; --i)
    {
        text[i - 1] = digits[bits & 0xf];
        bits >>= 4;
    }
    return text;
}
std::uint64_t Bits(yyjson_val* value)
{
    const std::string text = Text(value);
    Require(text.size() == 16, "host schema bit pattern must contain 16 hexadecimal digits");
    std::uint64_t bits = 0;
    for (char c : text)
    {
        const unsigned n = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
        Require(n < 16, "invalid host schema hexadecimal digit"); bits = (bits << 4) | n;
    }
    return bits;
}
void Put(yyjson_mut_doc* doc, yyjson_mut_val* object, const char* name, const std::string& value)
{ Require(yyjson_mut_obj_add_strncpy(doc, object, name, value.data(), value.size()), "cannot write host schema string"); }
void Put(yyjson_mut_doc* doc, yyjson_mut_val* object, const char* name, std::uint32_t value)
{ Require(yyjson_mut_obj_add_uint(doc, object, name, value), "cannot write host schema integer"); }
void Put(yyjson_mut_doc* doc, yyjson_mut_val* object, const char* name, bool value)
{ Require(yyjson_mut_obj_add_bool(doc, object, name, value), "cannot write host schema bool"); }
yyjson_mut_val* AddArray(yyjson_mut_doc* doc, yyjson_mut_val* object, const char* name)
{
    auto* array = yyjson_mut_obj_add_arr(doc, object, name);
    Require(array != nullptr, "cannot add host schema array");
    return array;
}
yyjson_mut_val* AppendObject(yyjson_mut_doc* doc, yyjson_mut_val* array)
{
    auto* object = yyjson_mut_arr_add_obj(doc, array);
    Require(object != nullptr, "cannot append host schema object");
    return object;
}
void Append(yyjson_mut_doc* doc, yyjson_mut_val* array, std::uint32_t value)
{ Require(yyjson_mut_arr_add_uint(doc, array, value), "cannot append host schema integer"); }
void Append(yyjson_mut_doc* doc, yyjson_mut_val* array, const std::string& value)
{ Require(yyjson_mut_arr_add_strncpy(doc, array, value.data(), value.size()), "cannot append host schema string"); }
void WriteTypes(yyjson_mut_doc* doc, yyjson_mut_val* array, const TypeRegistry& types)
{
    const std::size_t count = TypeCount(types);
    for (TypeId id = 0; id < count; ++id)
    {
        const TypeDesc& type = types.Get(id);
        auto* item = AppendObject(doc, array);
        const unsigned kind = static_cast<unsigned>(type.kind);
        Require(kind < sizeof(KindNames)/sizeof(KindNames[0]), "unsupported host schema type kind");
        Put(doc,item,"kind",std::string(KindNames[kind]));
        Put(doc,item,"name",type.name); Put(doc,item,"element",type.element); Put(doc,item,"key",type.key);
        Put(doc,item,"value",type.value); Put(doc,item,"returnType",type.returnType); Put(doc,item,"defined",type.fieldsDefined);
        auto* parameters = AddArray(doc, item, "parameters");
        for (TypeId parameter : type.parameters) Append(doc,parameters,parameter);
        auto* fields = AddArray(doc, item, "fields");
        for (const StructField& field : type.fields)
        {
            auto* f = AppendObject(doc, fields);
            Put(doc,f,"name",field.name); Put(doc,f,"type",field.type); Put(doc,f,"hasDefault",field.hasDefault);
            if (field.hasDefault)
            {
                Require(yyjson_mut_obj_add_sint(doc,f,"integer",field.defaultInteger), "cannot write host schema integer");
                std::uint64_t number; std::memcpy(&number,&field.defaultNumber,sizeof(number));
                Put(doc,f,"numberBits",Bits(number)); Put(doc,f,"text",field.defaultText);
                auto* vector = AddArray(doc, f, "vectorBits");
                for (float component : field.defaultVector)
                { std::uint32_t bits; std::memcpy(&bits,&component,sizeof(bits)); Append(doc,vector,bits); }
            }
        }
    }
}
void ReadTypes(yyjson_val* array, HostSchema& schema, const PredefinedSymbols& symbols, std::uint32_t version)
{
    const std::size_t count = yyjson_arr_size(Array(array)), builtins = TypeCount(schema.Types());
    Require(count >= builtins && count <= (std::numeric_limits<TypeId>::max)(), "invalid host schema type count");
    std::vector<TypeDesc> descriptors;
    std::string typeError;
    // 객체 배열을 인덱스로 읽으면 매번 앞에서부터 가변 길이 항목을 건너뛴다.
    // 순서가 타입 번호를 결정하므로 한 번만 순회하며 앞서 읽은 개수를 사용한다.
    auto typeItems = yyjson_arr_iter_with(array);
    while (auto* item = yyjson_arr_iter_next(&typeItems))
    {
        const auto i = descriptors.size();
        const std::string kind = Text(Member(item,"kind"));
        TypeDesc type;
        unsigned kindIndex = 0;
        while (kindIndex < sizeof(KindNames)/sizeof(KindNames[0]) && kind != KindNames[kindIndex]) ++kindIndex;
        Require(kindIndex < sizeof(KindNames)/sizeof(KindNames[0]), "unknown host schema type kind");
        type.kind = static_cast<TypeKind>(kindIndex); type.name = Text(Member(item,"name"));
        type.element = Integer(Member(item,"element")); type.key = Integer(Member(item,"key"));
        type.value = Integer(Member(item,"value")); type.returnType = Integer(Member(item,"returnType"));
        type.fieldsDefined = Flag(Member(item,"defined"));
        yyjson_val* parameters = Array(Member(item,"parameters"));
        for (std::size_t p = 0; p < yyjson_arr_size(parameters); ++p) type.parameters.push_back(Integer(yyjson_arr_get(parameters,p)));
        yyjson_val* fields = Array(Member(item,"fields"));
        auto fieldItems = yyjson_arr_iter_with(fields);
        while (auto* data = yyjson_arr_iter_next(&fieldItems))
        {
            StructField field(Text(Member(data,"name")), Integer(Member(data,"type")));
            field.hasDefault = Flag(Member(data,"hasDefault"));
            if (field.hasDefault)
            {
                yyjson_val* integer = Member(data,"integer");
                Require(yyjson_is_int(integer) && (!yyjson_is_uint(integer) || yyjson_get_uint(integer) <= INT64_MAX), "invalid host field integer default");
                field.defaultInteger = yyjson_get_sint(integer);
                const std::uint64_t bits = Bits(Member(data,"numberBits"));
                std::memcpy(&field.defaultNumber,&bits,sizeof(bits)); field.defaultText = Text(Member(data,"text"));
                yyjson_val* vector = Array(Member(data,"vectorBits")); Require(yyjson_arr_size(vector)==4,"invalid host vector default");
                for (int c=0;c<4;++c) { const std::uint32_t component = Integer(yyjson_arr_get(vector,c)); std::memcpy(&field.defaultVector[c],&component,sizeof(component)); }
            }
            type.fields.push_back(field);
        }
        TypeId created = InvalidType;
        if (i < builtins) created = static_cast<TypeId>(i);
        else
        {
            switch(type.kind)
            {
            case TypeKind::Array: created = schema.Types().ArrayOf(type.element, &typeError); break;
            case TypeKind::Array32: created = schema.Types().Array32Of(type.element, &typeError); break;
            case TypeKind::List: created = schema.Types().ListOf(type.element); break;
            case TypeKind::Map: created = schema.Types().MapOf(type.key, type.value, &typeError); break;
            case TypeKind::Set: created = schema.Types().SetOf(type.element, &typeError); break;
            case TypeKind::Function: created = schema.Types().FunctionOf(type.returnType,type.parameters); break;
            case TypeKind::Struct: created = schema.AddStruct(type.name); break;
            case TypeKind::Native:
                Require(version >= 5 || type.element == InvalidType, "host inheritance requires schema version 5");
                created = schema.AddObject(type.name, type.element); break;
            case TypeKind::BuiltinObject: created = schema.Types().DeclareBuiltinObject(type.name); break;
            case TypeKind::Coroutine: created = schema.Types().CoroutineOf(type.element); break;
            case TypeKind::Enum:
                Require(version >= 4, "enum type references require host schema version 4");
                created = ImportHostEnum(schema, symbols, type.name);
                break;
            default: break;
            }
        }
        if (!typeError.empty()) throw std::runtime_error(typeError);
        Require(created == i && (i==0 || created!=InvalidType), "invalid or noncanonical host schema type reference");
        const TypeDesc& actual = schema.Types().Get(created);
        Require(actual.kind==type.kind && actual.name==type.name && actual.element==type.element && actual.key==type.key &&
            actual.value==type.value && actual.returnType==type.returnType && actual.parameters==type.parameters,
            "inconsistent host schema type descriptor");
        Require(type.kind==TypeKind::Struct || (!type.fieldsDefined && type.fields.empty()), "fields require a struct type");
        descriptors.push_back(type);
    }
    for (std::size_t i = 0; i < count; ++i)
    {
        const TypeDesc& type = descriptors[i];
        if (type.kind != TypeKind::Struct) continue;
        Require(type.fieldsDefined, "invalid host struct fields");
        if (!schema.DefineStruct(static_cast<TypeId>(i), type.fields))
            throw std::runtime_error(schema.LastError());
    }
}
}

PredefinedSymbols PrepareHostSymbols(const HostSchema& schema, const std::vector<CompileDefine>& defines,
    const std::vector<CompileEnum>& enums, std::string& error)
{
    auto symbols = PrepareSymbols(defines, enums, error);
    if (!symbols || !ValidateHostSymbols(schema, symbols, error)) return {};
    return symbols;
}

TypeId ImportHostEnum(HostSchema& schema, const PredefinedSymbols& symbols, const std::string& name)
{
    const auto* entry = symbols ? symbols->Find(name.data(), name.size()) : nullptr;
    if (!entry || !entry->enumeration || schema.FindGlobal(name) || schema.HasMethodEnumParameter(name))
        return InvalidType;
    auto& types = schema.Types();
    const TypeId id = types.LookupNamed(name);
    if (id == InvalidType) return types.ImportEnum(entry->enumeration);
    const auto& existing = types.Get(id).preparedEnum;
    return existing && existing->Matches(*entry->enumeration) ? id : InvalidType;
}

bool ValidateHostSymbols(const HostSchema& schema, const PredefinedSymbols& symbols, std::string& error)
{
    error.clear();
    if (!symbols) { error = "missing predefined symbols"; return false; }
    for (const auto& named : schema.Types().NamedTypes())
    {
        const auto& desc = schema.Types().Get(named.second);
        const auto* entry = symbols->Find(named.first.data(), named.first.size());
        if (desc.kind == TypeKind::Enum)
        {
            if (!desc.preparedEnum || !entry || !entry->enumeration || !desc.preparedEnum->Matches(*entry->enumeration))
            {
                error = "missing or inconsistent host enum: " + named.first;
                return false;
            }
        }
        else if (entry && entry->enumeration)
        {
            error = "predefined enum conflicts with a host name: " + named.first;
            return false;
        }
    }
    for (const auto& global : schema.Globals())
    {
        const auto* entry = symbols->Find(global.name.data(), global.name.size());
        if (entry && entry->enumeration)
        {
            error = "predefined enum conflicts with a host name: " + global.name;
            return false;
        }
    }
    for (const auto& binding : schema.Bindings())
        for (const auto& name : binding.parameterEnums)
        {
            if (name.empty()) continue;
            // Types()에 직접 등록한 경우에도 다시 읽을 수 없는 스키마를 내보내지 않는다.
            if (schema.Types().LookupNamed(name) != InvalidType)
            {
                error = "invalid or conflicting predefined enum name: " + name;
                return false;
            }
            const auto* entry = symbols->Find(name.data(), name.size());
            if (!entry || !entry->enumeration)
            {
                error = "unknown predefined enum parameter: " + name;
                return false;
            }
        }
    return true;
}

bool HostSchemaDocument::ToJson(std::string& json, std::string& error) const
{
    error.clear();
    try
    {
        Require(schema.CheckStructDefinitions(error) && schema.Validate(error),error);
        ValidateSymbols(*this);
        MutDoc doc(yyjson_mut_doc_new(nullptr),&yyjson_mut_doc_free); Require(bool(doc),"cannot allocate host schema document");
        yyjson_mut_val* root = yyjson_mut_obj(doc.get());
        Require(root != nullptr, "cannot allocate host schema root");
        yyjson_mut_doc_set_root(doc.get(),root);
        bool typedEnums = false;
        for (const auto& named : schema.Types().NamedTypes())
            if (schema.Types().Get(named.second).kind == TypeKind::Enum) typedEnums = true;
        bool defaults = false;
        for (const HostBinding& binding : schema.Bindings()) defaults = defaults || !binding.parameterDefaults.empty();
        bool inheritance = false;
        for (const auto& named : schema.Types().NamedTypes())
            if (schema.Types().NativeBase(named.second) != InvalidType) inheritance = true;
        Put(doc.get(),root,"format",std::string("NeoCore.HostSchema")); Put(doc.get(),root,"version",std::uint32_t(inheritance ? 5 : typedEnums ? 4 : !enums.empty() ? 3 : defaults ? 2 : 1));
        auto* types = AddArray(doc.get(), root, "types");
        WriteTypes(doc.get(), types, schema.Types());
        auto* members = AddArray(doc.get(), root, "members");
        for (const HostBinding& binding : schema.Bindings())
        {
            const HostProperty* property = schema.FindProperty(binding.ownerType,binding.name);
            if(property && binding.id != (property->getter ? property->getter : property->setter)) continue;
            auto* member = AppendObject(doc.get(), members);
            Put(doc.get(),member,"owner",binding.ownerType); Put(doc.get(),member,"name",binding.name);
            if(property)
            {
                Put(doc.get(),member,"kind",std::string("property")); Put(doc.get(),member,"type",property->type);
                Put(doc.get(),member,"readable",property->getter!=0); Put(doc.get(),member,"writable",property->setter!=0);
            }
            else
            {
                Put(doc.get(),member,"kind",std::string(binding.eventName.empty()?"method":"event"));
                Put(doc.get(),member,"returnType",binding.returnType); Put(doc.get(),member,"event",binding.eventName);
                auto* args = AddArray(doc.get(), member, "parameters");
                for(TypeId type:binding.parameters) Append(doc.get(),args,type);
                if(!binding.parameterNames.empty())
                {
                    auto* names = AddArray(doc.get(), member, "parameterNames");
                    for(const std::string& parameterName:binding.parameterNames) Append(doc.get(), names, parameterName);
                }
                if(!binding.parameterDefaults.empty())
                {
                    auto* values = AddArray(doc.get(), member, "parameterDefaults");
                    for(const std::string& value:binding.parameterDefaults) Append(doc.get(), values, value);
                }
                if(!binding.parameterEnums.empty())
                {
                    auto* names = AddArray(doc.get(), member, "parameterEnums");
                    for(const auto& name : binding.parameterEnums) Append(doc.get(), names, name);
                }
                if(!binding.parameterModes.empty())
                {
                    // 0 = in, 1 = out
                    auto* modes = AddArray(doc.get(), member, "parameterModes");
                    for(ApiParameterMode mode:binding.parameterModes) Append(doc.get(),modes,mode==ApiParameterMode::Out?1u:0u);
                }
            }
        }
        auto* globals = AddArray(doc.get(), root, "globals");
        for(const HostGlobal& global:schema.Globals())
        { auto* item = AppendObject(doc.get(), globals); Put(doc.get(),item,"name",global.name); Put(doc.get(),item,"type",global.type); }
        auto* values = AddArray(doc.get(), root, "defines");
        for(const CompileDefine& define:defines)
        { auto* item = AppendObject(doc.get(), values); Put(doc.get(),item,"name",define.name); Put(doc.get(),item,"kind",static_cast<std::uint32_t>(define.kind)); Put(doc.get(),item,"text",define.text); }
        if (!enums.empty())
        {
            auto* enumTypes = AddArray(doc.get(), root, "enums");
            for (const auto& type : enums)
            {
                auto* item = AppendObject(doc.get(), enumTypes); Put(doc.get(),item,"name",type.name);
                auto* entries = AddArray(doc.get(), item, "members");
                for (const auto& member : type.members)
                {
                    auto* entry = AppendObject(doc.get(), entries); Put(doc.get(),entry,"name",member.name);
                    Require(yyjson_mut_obj_add_sint(doc.get(),entry,"value",member.value), "cannot write host schema integer");
                }
            }
        }
        std::size_t length = 0;
        std::unique_ptr<char, decltype(&std::free)> output(
            yyjson_mut_write(doc.get(), YYJSON_WRITE_PRETTY, &length), &std::free);
        Require(output != nullptr, "cannot encode host schema JSON");
        json.assign(output.get(), length);
        return true;
    }
    catch (const std::exception& failure) { return ExportError(error, failure.what()); }
}

bool HostSchemaDocument::FromJson(const std::string& json, HostSchemaDocument& output, std::string& error, PredefinedSymbols* symbols)
{
    error.clear();
    try
    {
        std::string input=json; if(input.compare(0,3,"\xef\xbb\xbf")==0) input.erase(0,3);
        yyjson_read_err failure; Doc doc(yyjson_read_opts(&input[0],input.size(),0,nullptr,&failure),&yyjson_doc_free);
        Require(bool(doc),std::string("invalid host schema JSON: ")+(failure.msg?failure.msg:"parse failed"));
        yyjson_val* root=yyjson_doc_get_root(doc.get());
        const std::uint32_t version = Integer(Member(root,"version"));
        Require(Text(Member(root,"format"))=="NeoCore.HostSchema" && (version==1 || version==2 || version==3 || version==4 || version==5),"unsupported host schema format/version");
        HostSchemaDocument result;
        yyjson_val* values=Array(Member(root,"defines"));
        auto defines = yyjson_arr_iter_with(values);
        while (auto* item = yyjson_arr_iter_next(&defines))
        {
            const std::uint32_t kind=Integer(Member(item,"kind"));
            Require(kind<=static_cast<std::uint32_t>(CompileDefineKind::Null),"invalid compile define kind");
            result.defines.push_back(CompileDefine(Text(Member(item,"name")),static_cast<CompileDefineKind>(kind),Text(Member(item,"text"))));
        }
        if (yyjson_val* types = yyjson_obj_get(root,"enums"))
        {
            Require(version>=3,"predefined enums require host schema version 3");
            auto enums = yyjson_arr_iter_with(Array(types));
            while (auto* item = yyjson_arr_iter_next(&enums))
            {
                CompileEnum type;
                type.name = Text(Member(item,"name"));
                auto* entries = Array(Member(item,"members"));
                auto enumItems = yyjson_arr_iter_with(entries);
                while (auto* entry = yyjson_arr_iter_next(&enumItems))
                {
                    auto* value = Member(entry,"value");
                    Require(yyjson_is_int(value) && (!yyjson_is_uint(value) || yyjson_get_uint(value)<=INT64_MAX),
                        "invalid host enum value");
                    type.members.emplace_back(Text(Member(entry,"name")),yyjson_get_sint(value));
                }
                result.enums.push_back(std::move(type));
            }
        }
        auto prepared = PrepareSymbols(result.defines, result.enums, error);
        Require(bool(prepared), error);
        ReadTypes(Array(Member(root,"types")),result.schema,prepared,version);
        yyjson_val* members=Array(Member(root,"members"));
        auto memberItems = yyjson_arr_iter_with(members);
        while (auto* member = yyjson_arr_iter_next(&memberItems))
        {
            const std::string kind=Text(Member(member,"kind"));
            const TypeId owner=Integer(Member(member,"owner")); const std::string name=Text(Member(member,"name"));
            yyjson_val* enumNames = yyjson_obj_get(member,"parameterEnums");
            Require(!enumNames || (version>=3 && kind=="method"), "enum parameters require a version 3 host method");
            bool ok=false;
            if(kind=="property") ok=result.schema.AddProperty(owner,name,Integer(Member(member,"type")),Flag(Member(member,"readable")),Flag(Member(member,"writable")));
            else
            {
                std::vector<TypeId> parameters; yyjson_val* args=Array(Member(member,"parameters"));
                for(std::size_t p=0;p<yyjson_arr_size(args);++p) parameters.push_back(Integer(yyjson_arr_get(args,p)));
                const TypeId returns=Integer(Member(member,"returnType")); const std::string event=Text(Member(member,"event"));
                if(kind=="method")
                {
                    Require(event.empty(),"ordinary host method has event metadata");
                    // 이름·방향은 선택 필드다. 없는 파일은 모두 이름 없는 입력 매개변수다.
                    std::vector<std::string> parameterNames; std::vector<ApiParameterMode> parameterModes;
                    if(yyjson_val* names=yyjson_obj_get(member,"parameterNames"))
                        for(std::size_t p=0;p<yyjson_arr_size(Array(names));++p) parameterNames.push_back(Text(yyjson_arr_get(names,p)));
                    if(yyjson_val* modes=yyjson_obj_get(member,"parameterModes"))
                        for(std::size_t p=0;p<yyjson_arr_size(Array(modes));++p)
                        {
                            const std::uint32_t mode=Integer(yyjson_arr_get(modes,p)); Require(mode<=1,"invalid host parameter mode");
                            parameterModes.push_back(mode?ApiParameterMode::Out:ApiParameterMode::In);
                        }
                    const HostBindingId method=(parameterNames.empty() && parameterModes.empty()
                        ? result.schema.AddMethod(owner,name,returns,parameters)
                        : result.schema.AddMethod(owner,name,returns,parameters,parameterNames,parameterModes));
                    ok=method!=0;
                    if (ok && enumNames)
                    {
                        Require(yyjson_arr_size(Array(enumNames)) == parameters.size(),"enum parameter count mismatch");
                        for (std::size_t p=0; p<parameters.size() && ok; ++p)
                        {
                            const auto type = Text(yyjson_arr_get(enumNames,p));
                            if (!type.empty()) ok = result.schema.SetMethodEnumParameter(method,p,type);
                        }
                    }
                    if (ok)
                        if (yyjson_val* defaultValues=yyjson_obj_get(member,"parameterDefaults"))
                        {
                            Require(version>=2,"default arguments require host schema version 2");
                            std::vector<std::string> defaults;
                            for(std::size_t p=0;p<yyjson_arr_size(Array(defaultValues));++p)
                                defaults.push_back(Text(yyjson_arr_get(defaultValues,p)));
                            ok=result.schema.SetMethodDefaults(method,defaults);
                        }
                }
                else if(kind=="event")
                { Require(parameters.size()==2 && parameters[0]==result.schema.Types().String() && returns==result.schema.Types().Void(),"invalid host event signature"); ok=result.schema.AddEvent(owner,event,parameters[1],name)!=0; }
            }
            Require(ok,result.schema.LastError().empty()?"unknown host member kind":result.schema.LastError());
        }
        yyjson_val* globals=Array(Member(root,"globals"));
        auto globalItems = yyjson_arr_iter_with(globals);
        while (auto* item = yyjson_arr_iter_next(&globalItems))
            Require(result.schema.AddGlobal(Text(Member(item,"name")),Integer(Member(item,"type"))),result.schema.LastError());
        Require(result.schema.Prepare(error),error);
        Require(ValidateHostSymbols(result.schema, prepared, error),error);
        if (symbols) *symbols = std::move(prepared);
        output=std::move(result); return true;
    }
    catch(const std::exception& failure) { error=failure.what(); return false; }
}
bool HostSchemaDocument::SaveFile(const std::string& path, std::string& error) const
{
    try
    {
        std::string json;
        return ToJson(json, error) && TextFile::Write(path, json, error);
    }
    catch (const std::bad_alloc& failure) { return ExportError(error, failure.what()); }
}
bool HostSchemaDocument::LoadFile(const std::string& path, HostSchemaDocument& output, std::string& error, PredefinedSymbols* symbols)
{
    std::string json;
    if (!TextFile::Read(path, json, error)) return false;
    if (FromJson(json, output, error, symbols)) return true;
    error = path + ": " + error;
    return false;
}
}
