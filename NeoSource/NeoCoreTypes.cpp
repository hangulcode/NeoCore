#include "NeoCoreTypes.h"
#include "NeoCoreIR.h"
#include "NeoUtf8.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <set>
#include <utility>

namespace NeoCore
{

std::string QuotedLiteral(const std::string& text)
{
    std::string result = "\"";
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '"' || c == '\\') { result += '\\'; result += static_cast<char>(c); }
        else if (c == '\n') result += "\\n";
        else if (c == '\r') result += "\\r";
        else if (c == '\t') result += "\\t";
        else if (c < 0x20)
        {
            char escape[8];
            std::snprintf(escape, sizeof(escape), "\\u%04x", c);
            result += escape;
        }
        else result += static_cast<char>(c);
    }
    return result + "\"";
}

bool TypeRegistry::Key::operator<(const Key& other) const
{
    if (kind != other.kind) return kind < other.kind;
    if (arguments != other.arguments) return arguments < other.arguments;
    return name < other.name;
}

void TypeRegistry::ShareTypes()
{
    if (prefix_ || types_.empty()) return;
    auto base = std::make_shared<std::deque<TypeDesc>>();
    base->swap(types_);
    prefix_ = base;
}

TypeDesc& TypeRegistry::MutableType(TypeId id)
{
    if (!prefix_) return types_[id];
    if (id >= prefix_->size()) return types_[id - prefix_->size()];
    // 복사본에서 기존 구조체의 기본값을 고칠 때만 선언을 분리한다.
    types_.insert(types_.begin(), prefix_->begin(), prefix_->end());
    prefix_.reset();
    return types_[id];
}

TypeRegistry::TypeRegistry()
{
    static const char* const names[] = {
        "<invalid>", "void", "int", "float", "bool", "string", "null",
        "Vector2", "Vector3", "Vector4", "Quaternion"
    };
    for (TypeId i = 0; i <= static_cast<TypeId>(TypeKind::Quaternion); ++i)
    {
        TypeDesc type;
        type.kind = static_cast<TypeKind>(i);
        type.name = names[i];
        types_.push_back(type);
        if (type.kind != TypeKind::Invalid && type.kind != TypeKind::Null)
        {
            names_.insert(std::make_pair(type.name, i));
            nameIndex_.insert(std::make_pair(type.name, i));
        }
    }
    DeclareBuiltinObject("TimeSpan");
    DeclareBuiltinObject("Stopwatch");
    DeclareBuiltinObject("AsyncRequest");
}

TypeId TypeRegistry::LookupBuiltin(const std::string& name) const
{
    const TypeId id = LookupNamed(name);
    return id <= static_cast<TypeId>(TypeKind::Quaternion) ? id : InvalidType;
}

TypeId TypeRegistry::LookupNamed(const std::string& qualifiedName) const
{
    const auto found = nameIndex_.find(qualifiedName);
    return found == nameIndex_.end() ? InvalidType : found->second;
}

bool TypeRegistry::IsNumeric(TypeId id) const
{
    return id == Int() || id == Float();
}

bool TypeRegistry::CanAssign(TypeId target, TypeId source) const
{
    if (!IsStorable(target) || Get(source).kind == TypeKind::Invalid || source == Void())
        return false;
    if (target == source)
        return true;
    if (target == Float() && source == Int())
        return true;
    if (Get(source).kind == TypeKind::Native && IsNativeSubtype(source, target)) return true;
    if (source == Null())
        return AllowsNull(target);
    // 가변 컬렉션의 원소 승격과 함수 시그니처의 변형은 허용하지 않는다.
    return false;
}

TypeId TypeRegistry::CommonNumericType(TypeId left, TypeId right) const
{
    if (!IsNumeric(left) || !IsNumeric(right))
        return InvalidType;
    return left == Float() || right == Float() ? Float() : Int();
}

TypeId TypeRegistry::Intern(TypeKind kind, const std::vector<TypeId>& arguments, const std::string& name)
{
    Key key;
    key.kind = kind;
    key.arguments = arguments;
    key.name = name;
    const auto found = interned_.find(key);
    if (found != interned_.end())
        return found->second;
    if (TypeCount() >= std::numeric_limits<TypeId>::max())
        return InvalidType;

    TypeDesc desc;
    desc.kind = kind;
    desc.name = name;
    switch (kind)
    {
    case TypeKind::Array:
    case TypeKind::Array32:
    case TypeKind::List:
        desc.element = arguments[0];
        break;
    case TypeKind::Map:
        desc.key = arguments[0];
        desc.value = arguments[1];
        break;
    case TypeKind::Set:
        desc.element = arguments[0];
        break;
    case TypeKind::Function:
        desc.returnType = arguments[0];
        desc.parameters.assign(arguments.begin() + 1, arguments.end());
        break;
    case TypeKind::Struct:
    case TypeKind::Native:
    case TypeKind::BuiltinObject:
        break;
    case TypeKind::Coroutine:
        desc.element = arguments[0];
        break;
    case TypeKind::Enum:
        break;
    default:
        return InvalidType;
    }

    const TypeId id = static_cast<TypeId>(TypeCount());
    // deque가 재할당되어도 기존 타입 기술자를 참조하는 AST는 유효하다.
    types_.push_back(desc);
    interned_.insert(std::make_pair(key, id));
    return id;
}

TypeId TypeRegistry::Unary(TypeKind kind, TypeId element)
{
    if (!IsStorable(element))
        return InvalidType;
    return Intern(kind, std::vector<TypeId>(1, element), std::string());
}

bool TypeRegistry::AllowsNull(TypeId id) const
{
    switch (Get(id).kind)
    {
    case TypeKind::String:
    case TypeKind::Null:
    case TypeKind::Array:
    case TypeKind::Array32:
    case TypeKind::List:
    case TypeKind::Map:
    case TypeKind::Set:
    case TypeKind::Function:
    case TypeKind::Native:
    case TypeKind::BuiltinObject:
    case TypeKind::Coroutine:
        return true;
    default:
        return false;
    }
}

TypeId TypeRegistry::NullableOf(TypeId element)
{
    return AllowsNull(element) && element != Null() ? element : InvalidType;
}

TypeId TypeRegistry::ArrayOf(TypeId element, std::string* error)
{
    if (error) error->clear();
    // 목록과 달리 배열에는 전용 저장 형식이 있는 원소만 담는다. 타입 번호를 만들기 전에
    // 검사해야 스크립트와 호스트가 같은 타입을 허용하고 미사용 선언도 즉시 거부한다.
    if (!IsIntegerStorage(element) && element != Float() && element != Bool() &&
        element != Vector2() && element != Vector3() && element != Vector4() && element != Quaternion())
    {
        if (error) *error = ArrayElementTypeError;
        return InvalidType;
    }
    return Unary(TypeKind::Array, element);
}

TypeId TypeRegistry::Array32Of(TypeId element, std::string* error)
{
    if (error) error->clear();
    if (!IsNumeric(element))
    {
        if (error) *error = Array32ElementTypeError;
        return InvalidType;
    }
    return Unary(TypeKind::Array32, element);
}

TypeId TypeRegistry::ListOf(TypeId element)
{
    return Unary(TypeKind::List, element);
}

TypeId TypeRegistry::MapOf(TypeId key, TypeId value, std::string* error)
{
    if (error) error->clear();
    if (!IsCollectionKey(key))
    {
        if (error) *error = MapKeyTypeError;
        return InvalidType;
    }
    if (!IsStorable(value))
    {
        if (error) *error = MapValueTypeError;
        return InvalidType;
    }
    std::vector<TypeId> arguments;
    arguments.push_back(key);
    arguments.push_back(value);
    return Intern(TypeKind::Map, arguments, std::string());
}

TypeId TypeRegistry::SetOf(TypeId element, std::string* error)
{
    if (error) error->clear();
    if (!IsCollectionKey(element))
    {
        if (error) *error = SetElementTypeError;
        return InvalidType;
    }
    return Intern(TypeKind::Set, std::vector<TypeId>(1, element), std::string());
}

TypeId TypeRegistry::FunctionOf(TypeId returnType, const std::vector<TypeId>& parameters)
{
    if (returnType != Void() && !IsStorable(returnType))
        return InvalidType;
    std::vector<TypeId> arguments;
    arguments.reserve(parameters.size() + 1);
    arguments.push_back(returnType);
    for (TypeId parameter : parameters)
    {
        if (!IsStorable(parameter))
            return InvalidType;
        arguments.push_back(parameter);
    }
    return Intern(TypeKind::Function, arguments, std::string());
}

TypeId TypeRegistry::DeclareNominal(TypeKind kind, const std::string& qualifiedName)
{
    if (qualifiedName.empty() || qualifiedName == "int32" || qualifiedName == "float32" ||
        qualifiedName == "any" || qualifiedName == "null" || qualifiedName == "var" || qualifiedName == "fun")
        return InvalidType;
    const TypeId previous = LookupNamed(qualifiedName);
    if (previous != InvalidType)
        return Get(previous).kind == kind ? previous : InvalidType;
    const TypeId id = Intern(kind, std::vector<TypeId>(), qualifiedName);
    if (id != InvalidType)
    {
        names_.insert(std::make_pair(qualifiedName, id));
        nameIndex_.insert(std::make_pair(qualifiedName, id));
    }
    return id;
}

TypeId TypeRegistry::CoroutineOf(TypeId function)
{
    if (Get(function).kind != TypeKind::Function || Get(function).returnType != Void()) return InvalidType;
    return Unary(TypeKind::Coroutine, function);
}

TypeId TypeRegistry::DeclareStruct(const std::string& qualifiedName)
{
    return DeclareNominal(TypeKind::Struct, qualifiedName);
}

TypeId TypeRegistry::DeclareEnum(const std::string& qualifiedName)
{
    const TypeId id = DeclareNominal(TypeKind::Enum, qualifiedName);
    if (id != InvalidType) hasEnums_ = true;
    return id;
}

static bool ValidateEnumMembers(const std::vector<EnumMember>& members, std::string* error)
{
    if (members.empty())
    {
        if (error) *error = "enum requires at least one member";
        return false;
    }
    std::set<std::string> names;
    std::set<std::int64_t> values;
    for (const EnumMember& member : members)
    {
        if (member.name.empty() || !names.insert(member.name).second)
        {
            if (error) *error = "invalid or duplicate enum member '" + member.name + "'";
            return false;
        }
        if (!values.insert(member.value).second)
        {
            if (error) *error = "duplicate enum value " + std::to_string(member.value);
            return false;
        }
    }
    // 지역 변수, 필드, 배열이 공유하는 기본값 0에 항상 이름이 있어야 한다.
    if (!values.count(0))
    {
        if (error) *error = "enum requires a member with value 0";
        return false;
    }
    return true;
}

std::shared_ptr<const PreparedEnum> PreparedEnum::Create(const std::string& name,
    const std::vector<EnumMember>& members, std::string& error)
{
    error.clear();
    if (!ValidateEnumMembers(members, &error)) return {};
    std::shared_ptr<PreparedEnum> result(new PreparedEnum);
    result->name_ = name;
    result->members_ = members;
    result->index_.reserve(members.size());
    for (std::size_t i = 0; i < members.size(); ++i) result->index_.emplace(members[i].name, i);
    return result;
}

bool PreparedEnum::Matches(const PreparedEnum& other) const
{
    if (this == &other) return true;
    if (name_ != other.name_ || members_.size() != other.members_.size()) return false;
    for (std::size_t i = 0; i < members_.size(); ++i)
        if (members_[i].name != other.members_[i].name || members_[i].value != other.members_[i].value) return false;
    return true;
}

const EnumMember* PreparedEnum::Find(const std::string& name) const
{
    const auto found = index_.find(name);
    return found == index_.end() ? nullptr : &members_[found->second];
}

TypeId TypeRegistry::ImportEnum(const std::shared_ptr<const PreparedEnum>& definition)
{
    if (!definition || LookupNamed(definition->Name()) != InvalidType) return InvalidType;
    const TypeId id = DeclareEnum(definition->Name());
    if (id != InvalidType) MutableType(id).preparedEnum = definition;
    return id;
}

bool TypeRegistry::DefineEnumMembers(TypeId id, const std::vector<EnumMember>& members, std::string* error)
{
    if (error) error->clear();
    const TypeDesc& type = Get(id);
    if (type.kind != TypeKind::Enum || !type.EnumMembers().empty())
    {
        if (error) *error = "enum members require an undefined enum type";
        return false;
    }
    if (!ValidateEnumMembers(members, error)) return false;
    MutableType(id).enumMembers = members;
    return true;
}

const EnumMember* TypeRegistry::FindEnumMember(TypeId id, const std::string& name) const
{
    const TypeDesc& type = Get(id);
    if (type.preparedEnum) return type.preparedEnum->Find(name);
    for (const EnumMember& member : type.enumMembers)
        if (member.name == name) return &member;
    return nullptr;
}

const EnumMember* TypeRegistry::FindEnumMember(TypeId id, std::int64_t value) const
{
    for (const EnumMember& member : Get(id).EnumMembers())
        if (member.value == value) return &member;
    return nullptr;
}

TypeId TypeRegistry::DeclareNative(const std::string& qualifiedName, TypeId base)
{
    // 부모를 먼저 등록해야 하므로 순환 참조가 생길 수 없다.
    if (base != InvalidType && Get(base).kind != TypeKind::Native) return InvalidType;
    const TypeId previous = LookupNamed(qualifiedName);
    if (previous != InvalidType)
        return Get(previous).kind == TypeKind::Native && NativeBase(previous) == base ? previous : InvalidType;
    const TypeId id = DeclareNominal(TypeKind::Native, qualifiedName);
    if (id == InvalidType) return id;
    MutableType(id).nativeRoot = base == InvalidType ? id : Get(base).nativeRoot;
    if (base != InvalidType)
    {
        std::shared_ptr<std::vector<std::uint64_t>> bits(new std::vector<std::uint64_t>());
        if (Get(base).nativeAncestors) *bits = *Get(base).nativeAncestors;
        bits->resize(base / 64 + 1);
        (*bits)[base / 64] |= std::uint64_t(1) << (base % 64);
        MutableType(id).nativeAncestors = bits;
        MutableType(id).element = base;
    }
    return id;
}

TypeId TypeRegistry::NativeBase(TypeId type) const
{
    return Get(type).kind == TypeKind::Native ? Get(type).element : InvalidType;
}

bool TypeRegistry::IsNativeSubtype(TypeId actual, TypeId expected) const
{
    const TypeDesc& type = Get(actual);
    if (type.kind != TypeKind::Native) return false;
    if (actual == expected) return true;
    const auto& bits = type.nativeAncestors;
    return bits && expected / 64 < bits->size() && ((*bits)[expected / 64] & (std::uint64_t(1) << (expected % 64))) != 0;
}

bool TypeRegistry::IsJsonType(TypeId id) const
{
    std::vector<TypeId> pending(1, id);
    std::set<TypeId> visited;
    while (!pending.empty())
    {
        const TypeId current = pending.back();
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        const TypeDesc& type = Get(current);
        switch (type.kind)
        {
        case TypeKind::Int:
        case TypeKind::Float:
        case TypeKind::Bool:
        case TypeKind::String:
        case TypeKind::Null:
        case TypeKind::Vector2:
        case TypeKind::Vector3:
        case TypeKind::Vector4:
        case TypeKind::Quaternion:
            break;
        case TypeKind::Array:
        case TypeKind::Array32:
        case TypeKind::List:
        case TypeKind::Set:
            pending.push_back(type.element);
            break;
        case TypeKind::Map:
            if (type.key != String() && Get(type.key).kind != TypeKind::Enum) return false;
            pending.push_back(type.value);
            break;
        case TypeKind::Struct:
            if (!type.fieldsDefined) return false;
            for (const StructField& field : type.fields) pending.push_back(field.type);
            break;
        case TypeKind::Enum:
            break;
        default: return false;
        }
    }
    return true;
}

TypeId TypeRegistry::DeclareBuiltinObject(const std::string& qualifiedName)
{
    return DeclareNominal(TypeKind::BuiltinObject, qualifiedName);
}

bool TypeRegistry::ContainsStructValue(TypeId value, TypeId structure) const
{
    // 깊은 값 타입 연결도 C++ 호출 스택을 사용하지 않고 검사한다.
    std::vector<TypeId> pending(1, value);
    std::set<TypeId> visited;
    while (!pending.empty())
    {
        const TypeId current = pending.back();
        pending.pop_back();
        if (current == structure) return true;
        if (!visited.insert(current).second) continue;
        const TypeDesc& type = Get(current);
        if (type.kind == TypeKind::Struct)
        {
            for (const StructField& field : type.fields)
                pending.push_back(field.type);
        }
        // 컬렉션과 함수·호스트 객체는 별도 저장소를 가리키므로 인라인 값 순환의 연결이 아니다.
    }
    return false;
}

// jobs를 가져온 프로그램에만 내장 타입을 추가해 기존 이미지의 타입 번호를 보존한다.
bool TypeRegistry::DeclareJobTypes()
{
    if (LookupNamed("JobPool") != InvalidType || LookupNamed("JobResult") != InvalidType) return false;
    DeclareBuiltinObject("JobPool");
    const TypeId result = DeclareStruct("JobResult");
    return DefineStructFields(result, {{"ok", Bool()}, {"error", String()},
        {"floats", ArrayOf(Float())}, {"ints", ArrayOf(Int())}});
}

// 최초 선언과 이후 변경 모두 같은 규칙을 따른다. 오류 위치는 변경 요청의 이름 대신 등록된 필드에서 가져온다.
static bool ValidateFieldDefault(const TypeRegistry& types, const TypeDesc& owner,
    const StructField& field, const StructField& value, std::string* error)
{
    const auto fail = [&](const std::string& reason) {
        if (error) *error = owner.name + "." + field.name + ": " + reason;
        return false;
    };
    if (value.type != field.type) return fail("field default type does not match the field");
    if (!value.hasDefault) return true;

    const TypeKind kind = types.Get(field.type).kind;
    switch (kind)
    {
    case TypeKind::Int:
        return true;
    case TypeKind::Float:
        if (!std::isfinite(value.defaultNumber)) return fail("field default must be a finite number");
        return true;
    case TypeKind::Bool:
        if (value.defaultInteger != 0 && value.defaultInteger != 1) return fail("bool default must be 0 or 1");
        return true;
    case TypeKind::String:
        if (value.defaultText.size() > MaxEncodedBytes)
            return fail("string default exceeds " + std::to_string(MaxEncodedBytes) + " UTF-8 bytes");
        if (value.defaultText.find('\0') != std::string::npos) return fail("string default cannot contain NUL");
        if (NeoScript::ValidUTF8Prefix(value.defaultText) != value.defaultText.size())
            return fail("string default must be valid UTF-8");
        return true;
    case TypeKind::Vector2:
    case TypeKind::Vector3:
    case TypeKind::Vector4:
    case TypeKind::Quaternion:
    {
        const int count = kind == TypeKind::Vector2 ? 2 : kind == TypeKind::Vector3 ? 3 : 4;
        for (int i = 0; i < count; ++i)
            if (!std::isfinite(value.defaultVector[i])) return fail("field default components must be finite");
        return true;
    }
    case TypeKind::Enum:
        return true;
    default:
        return fail("field type does not support an explicit default");
    }
}

bool TypeRegistry::DefineStructFields(TypeId structure, const std::vector<StructField>& fields, std::string* error)
{
    if (error) error->clear();
    if (Get(structure).kind != TypeKind::Struct)
    {
        if (error) *error = "field definitions require a nominal struct type";
        return false;
    }
    if (Get(structure).fieldsDefined)
    {
        if (error) *error = "struct fields are already defined";
        return false;
    }
    std::set<std::string> names;
    for (const StructField& field : fields)
    {
        if (field.name.empty())
        {
            if (error) *error = "a struct field requires a name";
            return false;
        }
        if (!names.insert(field.name).second)
        {
            if (error) *error = "duplicate struct field '" + field.name + "'";
            return false;
        }
        if (!IsStorable(field.type))
        {
            if (error) *error = "struct field '" + field.name + "' requires a storable value type";
            return false;
        }
        if (ContainsStructValue(field.type, structure))
        {
            if (error) *error = "struct field '" + field.name + "' creates a recursive value type";
            return false;
        }
        if (!ValidateFieldDefault(*this, Get(structure), field, field, error)) return false;
    }
    // 검증·복사가 모두 끝난 후 교체하여 실패한 정의가 부분적인 필드를 남기지 않게 한다.
    std::vector<StructField> complete(fields);
    TypeDesc& type = MutableType(structure);
    type.fields.swap(complete);
    type.fieldsDefined = true;
    return true;
}

bool TypeRegistry::SetStructFieldDefault(TypeId structure, std::size_t index, const StructField& value, std::string* error)
{
    if (error) error->clear();
    const TypeDesc& type = Get(structure);
    if (type.kind != TypeKind::Struct || !type.fieldsDefined || index >= type.fields.size())
    {
        if (error) *error = "field default requires a defined struct field";
        return false;
    }
    const StructField& field = type.fields[index];
    if (!ValidateFieldDefault(*this, type, field, value, error)) return false;
    // value가 공유 타입 표 안의 필드일 수 있으므로 표를 분리하기 전에 복사한다.
    StructField updated = value;
    updated.name = field.name;
    MutableType(structure).fields[index] = std::move(updated);
    return true;
}

const StructField* TypeRegistry::FindStructField(TypeId structure, const std::string& name, std::size_t* index) const
{
    if (index) *index = InvalidFieldIndex;
    const TypeDesc& type = Get(structure);
    if (type.kind != TypeKind::Struct || !type.fieldsDefined) return nullptr;
    for (std::size_t i = 0; i < type.fields.size(); ++i)
    {
        if (type.fields[i].name != name) continue;
        if (index) *index = i;
        return &type.fields[i];
    }
    return nullptr;
}

std::string TypeRegistry::DisplayName(TypeId id) const
{
    return FormatName(id, false);
}

std::string TypeRegistry::DiagnosticName(TypeId id) const
{
    return FormatName(id, true);
}

const std::string& TypeRegistry::DiagnosticIdentifier(const std::string& name) const
{
    const auto found = diagnosticNames_.find(name);
    return found == diagnosticNames_.end() ? name : found->second;
}

std::string TypeRegistry::FormatName(TypeId id, bool diagnostic) const
{
    const TypeDesc& type = Get(id);
    switch (type.kind)
    {
    case TypeKind::Invalid:
    case TypeKind::Void:
    case TypeKind::Int:
    case TypeKind::Float:
    case TypeKind::Bool:
    case TypeKind::String:
    case TypeKind::Null:
    case TypeKind::Vector2:
    case TypeKind::Vector3:
    case TypeKind::Vector4:
    case TypeKind::Quaternion:
        return type.name;
    case TypeKind::Array:
        return "array<" + FormatName(type.element, diagnostic) + ">";
    case TypeKind::Array32:
        return "array32<" + FormatName(type.element, diagnostic) + ">";
    case TypeKind::List:
        return "list<" + FormatName(type.element, diagnostic) + ">";
    case TypeKind::Map:
        return "map<" + FormatName(type.key, diagnostic) + ", " + FormatName(type.value, diagnostic) + ">";
    case TypeKind::Set:
        return "set<" + FormatName(type.element, diagnostic) + ">";
    case TypeKind::Function:
    {
        std::string result = FormatName(type.returnType, diagnostic) + " function(";
        for (std::size_t i = 0; i < type.parameters.size(); ++i)
        {
            if (i != 0) result += ", ";
            result += FormatName(type.parameters[i], diagnostic);
        }
        return result + ")";
    }
    case TypeKind::Struct:
    case TypeKind::Native:
    case TypeKind::BuiltinObject:
        return diagnostic ? DiagnosticIdentifier(type.name) : type.name;
    case TypeKind::Coroutine:
        return "coroutine<" + FormatName(type.element, diagnostic) + ">";
    case TypeKind::Enum:
        return diagnostic ? DiagnosticIdentifier(type.name) : type.name;
    default:
        return "<invalid>";
    }
}

}
