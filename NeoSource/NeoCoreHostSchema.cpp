#include "NeoCoreHostSchema.h"
#include "NeoCoreScriptHost.h"
#include <algorithm>
#include <unordered_set>
#include "NeoCoreKeywords.h"
#include "NeoCoreIR.h"

#include <limits>
#include <map>
#include <set>

namespace NeoCore
{

std::string HostMemberPath(const HostSchema& schema, const HostBinding& binding)
{
    std::string path = schema.Types().DisplayName(binding.ownerType) + "." + binding.name;
    if (binding.kind == HostBindingKind::Getter) path += ".get";
    else if (binding.kind == HostBindingKind::Setter) path += ".set";
    else if (!binding.eventName.empty()) path += "." + binding.eventName;
    return path;
}

void ScriptHostCompileConfig::PrepareMembers(HostSchema& schema)
{
    members.clear();
    callbacks.assign(schema.Bindings().size(), InvalidType);
    for (const HostBinding& member : schema.Bindings())
    {
        // 스크립트 함수는 out 인자를 선언할 수 없다. 구현 API 자체도 등록 대상이 아니다.
        if (member.ownerType == apiType ||
            std::find(member.parameterModes.begin(), member.parameterModes.end(), ApiParameterMode::Out) != member.parameterModes.end())
            continue;
        std::vector<TypeId> parameters(1, member.ownerType);
        parameters.insert(parameters.end(), member.parameters.begin(), member.parameters.end());
        callbacks[member.id - 1] = schema.Types().FunctionOf(member.returnType, parameters);
        members.emplace(HostMemberPath(schema, member), member.id);
    }
}

HostBindingId ScriptHostCompileConfig::Resolve(const HostSchema& schema, const std::string& path) const
{
    // 선언 타입의 표준 이름이 전역 경로와 겹치면 표준 이름이 우선이다.
    const auto canonical = members.find(path);
    if (canonical != members.end()) return canonical->second;
    std::size_t dot = path.find('.');
    if (dot == std::string::npos) return InvalidHostBinding;
    const HostGlobal* global = schema.FindGlobal(path.substr(0, dot));
    if (!global || global->type == apiType) return InvalidHostBinding;

    // 가능한 경로를 펼치지 않고 리터럴에 적힌 부분만 읽는다. 기존과 같이 같은
    // 타입을 다시 경유하거나 상속 멤버를 파생 타입의 경로로 등록할 수 없다.
    TypeId owner = global->type;
    std::unordered_set<TypeId> visited;
    while (visited.insert(owner).second)
    {
        const std::size_t next = path.find('.', dot + 1);
        const std::string name = path.substr(dot + 1, next - dot - 1);
        const HostProperty* property = schema.FindProperty(owner, name);
        if (!property)
        {
            // 이벤트 이름 자체에 점이 있을 수 있으므로 메서드 뒤의 나머지를 한 번에 비교한다.
            const HostBinding* method = next == std::string::npos ? schema.FindMethod(owner, name)
                : schema.FindEvent(owner, name, path.substr(next + 1));
            if (!method || method->ownerType != owner || (next == std::string::npos && !method->eventName.empty()) ||
                CallbackType(method->id) == InvalidType) return InvalidHostBinding;
            return method->id;
        }
        const HostBinding* accessor = schema.FindBinding(property->getter ? property->getter : property->setter);
        if (!accessor || accessor->ownerType != owner) return InvalidHostBinding;
        if (next == std::string::npos) return property->setter ? InvalidHostBinding : property->getter;
        if (path.compare(next, std::string::npos, ".get") == 0) return property->getter;
        if (property->setter && path.compare(next, std::string::npos, ".set") == 0) return property->setter;
        if (!property->getter || schema.Types().Get(property->type).kind != TypeKind::Native) return InvalidHostBinding;
        owner = property->type;
        dot = next;
    }
    return InvalidHostBinding;
}

bool HostSchema::Fail(const std::string& message) const
{
    lastError_ = message;
    return false;
}

const HostSchema::Object* HostSchema::FindObject(TypeId type) const
{
    const auto it = objectIndices_.find(type);
    return it == objectIndices_.end() ? nullptr : &objects_[it->second];
}

HostSchema::Object* HostSchema::FindObject(TypeId type)
{
    const auto it = objectIndices_.find(type);
    return it == objectIndices_.end() ? nullptr : &objects_[it->second];
}

const HostSchema::Lookup* HostSchema::Members(TypeId owner) const
{
    if (index_)
    {
        const auto it = index_->find(owner);
        return it == index_->end() ? nullptr : it->second.get();
    }
    const Object* object = FindObject(owner);
    return object ? object->declared.get() : nullptr;
}

void HostSchema::AppendMethod(const HostBinding& binding)
{
    Object& object = *FindObject(binding.ownerType);
    Lookup& lookup = object.Edit();
    bindings_.push_back(binding);
    object.methodIds.push_back(binding.id);
    lookup.methods.emplace(binding.name, binding.id);
    if (!binding.eventName.empty())
        lookup.events.emplace(binding.name + '\0' + binding.eventName, binding.id);
}

bool HostSchema::IsNameAllowed(const std::string& name) const
{
    if (name.empty()) return false;
    for (std::size_t i = 0; i < name.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        if (!letter && (i == 0 || c < '0' || c > '9')) return false;
    }
    // 프런트엔드의 식별자와 내장 이름을 가리지 않도록 등록 시점에 거부한다.
    if (IsReserved(name)) return false;
    static const char* const reserved[] = { "set", "math", "system", "jobs", "JobPool", "JobResult" };
    for (const char* value : reserved)
        if (name == value) return false;
    return types_.LookupBuiltin(name) == InvalidType;
}

bool HostSchema::IsSupportedType(TypeId type, bool allowVoid) const
{
    // list<Node> 같은 간접 순환은 허용하되 타입마다 한 번만 검사한다.
    // 반복 탐색으로 깊은 호스트 타입 그래프도 C++ 호출 스택을 소모하지 않는다.
    std::vector<std::pair<TypeId, bool>> pending(1, std::make_pair(type, allowVoid));
    std::set<std::pair<TypeId, bool>> visited;
    while (!pending.empty())
    {
        const std::pair<TypeId, bool> current = pending.back();
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        const TypeDesc& descriptor = types_.Get(current.first);
        switch (descriptor.kind)
        {
        case TypeKind::Void:
            if (!current.second) return false;
            break;
        case TypeKind::Int:
        case TypeKind::Float:
        case TypeKind::Bool:
        case TypeKind::String:
        case TypeKind::Vector2:
        case TypeKind::Vector3:
        case TypeKind::Vector4:
        case TypeKind::Quaternion:
            break;
        case TypeKind::Array:
        case TypeKind::Array32:
        case TypeKind::List:
            pending.push_back(std::make_pair(descriptor.element, false));
            break;
        case TypeKind::Map:
            pending.push_back(std::make_pair(descriptor.key, false));
            pending.push_back(std::make_pair(descriptor.value, false));
            break;
        case TypeKind::Set:
            pending.push_back(std::make_pair(descriptor.element, false));
            break;
        case TypeKind::Function:
            pending.push_back(std::make_pair(descriptor.returnType, true));
            for (TypeId parameter : descriptor.parameters) pending.push_back(std::make_pair(parameter, false));
            break;
        case TypeKind::Struct:
            if (!descriptor.fieldsDefined) return false;
            for (const StructField& field : descriptor.fields) pending.push_back(std::make_pair(field.type, false));
            break;
        case TypeKind::Native:
        {
            const Object* object = FindObject(current.first);
            if (object == nullptr || object->name != descriptor.name) return false;
            break;
        }
        case TypeKind::Enum:
            if (!descriptor.preparedEnum) return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

TypeId HostSchema::AddObject(const std::string& name, TypeId base)
{
    index_.reset();
    lastError_.clear();
    if (!IsNameAllowed(name))
    {
        Fail("host object name must be a non-reserved identifier");
        return InvalidType;
    }
    if (types_.LookupNamed(name) != InvalidType)
    {
        Fail("host object type name is already declared");
        return InvalidType;
    }
    Object object;
    object.name = name;
    if (base != InvalidType && !FindObject(base))
    {
        Fail("host parent must be an earlier object type");
        return InvalidType;
    }
    object.type = types_.DeclareNative(name, base);
    if (object.type == InvalidType)
    {
        Fail("host object type could not be declared");
        return InvalidType;
    }
    objectIndices_.emplace(object.type, objects_.size());
    objects_.push_back(object);
    return object.type;
}

TypeId HostSchema::AddStruct(const std::string& name)
{
    index_.reset();
    lastError_.clear();
    if(!IsNameAllowed(name) || types_.LookupNamed(name)!=InvalidType)
    { Fail("host struct name must be an unused non-reserved identifier"); return InvalidType; }
    return types_.DeclareStruct(name);
}
bool HostSchema::DefineStruct(TypeId type, const std::vector<StructField>& fields)
{
    index_.reset();
    lastError_.clear();
    if (fields.size() > MaxStructFields) return Fail("host struct exceeds " + std::to_string(MaxStructFields) + " fields");
    for(const auto& field:fields)
        if(!IsNameAllowed(field.name)) return Fail("host struct field must be a non-reserved identifier");
    return types_.DefineStructFields(type,fields,&lastError_);
}

bool HostSchema::CheckMember(TypeId owner, const std::string& name)
{
    if (types_.Get(owner).kind != TypeKind::Native || !IsSupportedType(owner, false))
        return Fail("host member owner must be an object registered by AddObject");
    if (!IsNameAllowed(name))
        return Fail("host member name must be a non-reserved identifier");
    if (FindMethod(owner, name) != nullptr || FindProperty(owner, name) != nullptr)
        return Fail("host member name is already declared; overloads are not supported");
    return true;
}

bool HostSchema::CheckBindingCapacity(std::size_t additional)
{
    const std::size_t maximum = static_cast<std::size_t>(std::numeric_limits<HostBindingId>::max());
    if (additional > maximum || bindings_.size() > maximum - additional)
        return Fail("host binding id capacity exceeded");
    return true;
}

HostBindingId HostSchema::AddMethod(TypeId owner, const std::string& name, TypeId result,
    const std::vector<TypeId>& parameters)
{
    index_.reset();
    lastError_.clear();
    if (!CheckMember(owner, name)) return InvalidHostBinding;
    if (parameters.size() > MaxCallArguments)
    {
        Fail("host method exceeds " + std::to_string(MaxCallArguments) + " parameters");
        return InvalidHostBinding;
    }
    if (!IsSupportedType(result, true))
    {
        Fail("unsupported host method return type");
        return InvalidHostBinding;
    }
    for (TypeId parameter : parameters)
    {
        if (!IsSupportedType(parameter, false))
        {
            Fail("unsupported host method parameter type");
            return InvalidHostBinding;
        }
    }
    if (!CheckBindingCapacity(1)) return InvalidHostBinding;
    HostBinding binding;
    binding.id = static_cast<HostBindingId>(bindings_.size() + 1);
    binding.ownerType = owner;
    binding.name = name;
    binding.kind = HostBindingKind::Method;
    binding.returnType = result;
    binding.parameters = parameters;
    AppendMethod(binding);
    return binding.id;
}

HostBindingId HostSchema::AddMethod(TypeId owner, const std::string& name, TypeId result,
    const std::vector<TypeId>& parameters, const std::vector<std::string>& parameterNames,
    const std::vector<ApiParameterMode>& parameterModes)
{
    index_.reset();
    lastError_.clear();
    if ((!parameterNames.empty() && parameterNames.size() != parameters.size()) ||
        (!parameterModes.empty() && parameterModes.size() != parameters.size()))
    {
        Fail("host method parameter names and modes must match the parameter count");
        return InvalidHostBinding;
    }
    // Out 슬롯은 호출 계획의 32비트 표시로 전달한다. 수신자가 창의 첫 인자를 차지한다.
    for (std::size_t i = 0; i < parameterModes.size(); ++i)
        if (parameterModes[i] == ApiParameterMode::Out && i >= 31)
        {
            Fail("host method out parameters must be among the first 31 parameters");
            return InvalidHostBinding;
        }
    for (const std::string& parameterName : parameterNames)
        if (!parameterName.empty() && !IsNameAllowed(parameterName))
        {
            Fail("invalid host method parameter name");
            return InvalidHostBinding;
        }
    const HostBindingId id = AddMethod(owner, name, result, parameters);
    if (id == InvalidHostBinding) return id;
    bindings_[id - 1].parameterNames = parameterNames;
    bindings_[id - 1].parameterModes = parameterModes;
    return id;
}

bool HostSchema::SetMethodEnumParameter(HostBindingId method, std::size_t index, const std::string& name)
{
    index_.reset();
    lastError_.clear();
    const HostBinding* binding = FindBinding(method);
    if (!binding || binding->kind != HostBindingKind::Method || !binding->eventName.empty() ||
        index >= binding->parameters.size() || binding->parameters[index] != types_.Int() ||
        (index < binding->parameterModes.size() && binding->parameterModes[index] == ApiParameterMode::Out))
        return Fail("an enum parameter requires an ordinary int input slot");
    if (index >= binding->parameters.size() - binding->parameterDefaults.size())
        return Fail("enum parameters cannot have integer defaults");
    if (!IsNameAllowed(name) || types_.LookupNamed(name) != InvalidType || FindGlobal(name))
        return Fail("invalid or conflicting predefined enum name: " + name);
    auto& enums = bindings_[method - 1].parameterEnums;
    if (enums.empty())
    {
        enums.resize(binding->parameters.size());
        enumParameterMethods_.push_back(method);
    }
    enums[index] = name;
    return true;
}

bool HostSchema::HasMethodEnumParameter(const std::string& name) const
{
    // 입력의 열거형은 다시 지정할 수 있으므로 메서드의 현재 이름을 확인한다.
    if (name.empty()) return false;
    for (HostBindingId method : enumParameterMethods_)
        for (const auto& current : bindings_[method - 1].parameterEnums)
            if (current == name) return true;
    return false;
}

HostBindingId HostSchema::AddEvent(TypeId owner, const std::string& eventName, TypeId callbackType,
    const std::string& registrationMethod)
{
    index_.reset();
    lastError_.clear();
    if (types_.Get(owner).kind != TypeKind::Native || !IsSupportedType(owner, false))
    {
        Fail("host event owner must be an object registered by AddObject");
        return InvalidHostBinding;
    }
    if (!IsNameAllowed(registrationMethod) || eventName.empty() || eventName.find('\0') != std::string::npos)
    {
        Fail("host event needs a registration method identifier and a nonempty name without NUL");
        return InvalidHostBinding;
    }
    const HostBinding* member = FindMethod(owner, registrationMethod);
    if (FindProperty(owner, registrationMethod) || (member && member->eventName.empty()))
    {
        Fail("host event registration method conflicts with an existing member");
        return InvalidHostBinding;
    }
    if (FindEvent(owner, registrationMethod, eventName))
    {
        Fail("host event name is already declared for this registration method");
        return InvalidHostBinding;
    }
    if (types_.Get(callbackType).kind != TypeKind::Function || !IsSupportedType(callbackType, false))
    {
        Fail("host event callback must be a function type");
        return InvalidHostBinding;
    }
    if (!CheckBindingCapacity(1)) return InvalidHostBinding;
    HostBinding binding;
    binding.id = static_cast<HostBindingId>(bindings_.size() + 1);
    binding.ownerType = owner;
    binding.name = registrationMethod;
    binding.returnType = types_.Void();
    binding.parameters.push_back(types_.String());
    binding.parameters.push_back(callbackType);
    binding.parameterNames = {"eventName", "callback"};
    binding.eventName = eventName;
    AppendMethod(binding);
    return binding.id;
}

bool HostSchema::AddProperty(TypeId owner, const std::string& name, TypeId type,
    bool readable, bool writable)
{
    index_.reset();
    lastError_.clear();
    if (!CheckMember(owner, name)) return false;
    if (!readable && !writable) return Fail("host property needs a getter or setter");
    if (!IsSupportedType(type, false)) return Fail("unsupported host property type");
    if (!CheckBindingCapacity((readable ? 1 : 0) + (writable ? 1 : 0))) return false;

    HostProperty property;
    property.name = name;
    property.type = type;
    HostBinding getter;
    getter.ownerType = owner;
    getter.name = name;
    getter.kind = HostBindingKind::Getter;
    getter.returnType = type;
    HostBinding setter;
    setter.ownerType = owner;
    setter.name = name;
    setter.kind = HostBindingKind::Setter;
    setter.returnType = types_.Void();
    setter.parameters.push_back(type);

    // 형식 검사는 삽입 전에 끝낸다. 읽기 전용과 쓰기 전용도 동일한 번호 공간을 쓴다.
    if (readable)
    {
        getter.id = static_cast<HostBindingId>(bindings_.size() + 1);
        property.getter = getter.id;
        bindings_.push_back(getter);
    }
    if (writable)
    {
        setter.id = static_cast<HostBindingId>(bindings_.size() + 1);
        property.setter = setter.id;
        bindings_.push_back(setter);
    }
    const std::size_t i = objectIndices_.at(owner);
    Object& object = objects_[i];
    object.Edit().properties.emplace(name, std::make_pair(i, object.properties.size()));
    object.properties.push_back(property);
    return true;
}

bool HostSchema::AddGlobal(const std::string& name, TypeId nativeOrNullable)
{
    index_.reset();
    lastError_.clear();
    if (!IsNameAllowed(name)) return Fail("host global name must be a non-reserved identifier");
    if (FindGlobal(name) != nullptr) return Fail("host global name is already declared");
    const TypeId objectType = nativeOrNullable;
    if (types_.Get(objectType).kind != TypeKind::Native || !IsSupportedType(nativeOrNullable, false))
        return Fail("host global type must be a registered native object");
    HostGlobal global;
    global.name = name;
    global.type = nativeOrNullable;
    globalIndices_.emplace(name, globals_.size());
    globals_.push_back(global);
    return true;
}

bool HostSchema::CheckStructDefinitions(std::string& error) const
{
    // 순방향 선언은 등록 중에만 허용한다. 컴파일, 이미지 로드, 스키마 내보내기 모두
    // 빈 구조체와 필드 정의를 빠뜨린 구조체를 구분해야 한다.
    for (const auto& named : types_.NamedTypes())
    {
        const TypeDesc& type = types_.Get(named.second);
        if (type.kind == TypeKind::Struct && !type.fieldsDefined)
        {
            error = "incomplete host struct '" + named.first + "': call DefineStruct (NcSchemaStructFields in C)";
            return Fail(error);
        }
    }
    return true;
}

bool HostSchema::Prepare(std::string& error)
{
    error.clear();
    if (!CheckStructDefinitions(error)) return false;
    if (index_) return true;
    if (!ValidateDeclarations(error)) return false;
    auto index = std::make_shared<MemberIndex>();
    if (!BuildMemberIndex(*index, error)) return false;
    types_.ShareTypes();
    index_ = index;
    return true;
}

bool HostSchema::BuildMemberIndex(MemberIndex& index, std::string& error) const
{
    for (std::size_t i = 0; i < objects_.size(); ++i)
    {
        const Object& object = objects_[i];
        const TypeId base = types_.NativeBase(object.type);
        // 기반 타입이 없으면 등록 시 만든 표를 그대로 공유한다.
        if (base == InvalidType)
        {
            index.emplace(object.type, object.declared);
            continue;
        }
        auto merged = std::make_shared<Lookup>(*index.at(base));
        Lookup& lookup = *merged;
        for (std::size_t j = 0; j < object.properties.size(); ++j)
        {
            const auto& name = object.properties[j].name;
            if (lookup.methods.count(name) || !lookup.properties.emplace(name, std::make_pair(i, j)).second)
            { error = "inherited property conflict: " + object.name + "." + name; return Fail(error); }
        }
        for (HostBindingId id : object.methodIds)
        {
            const HostBinding& b = bindings_[id - 1];
            const auto old = lookup.methods.find(b.name);
            if (lookup.properties.count(b.name) || (old != lookup.methods.end() &&
                (b.eventName.empty() || FindBinding(old->second)->eventName.empty())))
            { error = "inherited method conflict: " + object.name + "." + b.name; return Fail(error); }
            lookup.methods.emplace(b.name, b.id);
            if (!b.eventName.empty() && !lookup.events.emplace(b.name + '\0' + b.eventName, b.id).second)
            { error = "inherited event conflict: " + b.eventName; return Fail(error); }
        }
        index.emplace(object.type, merged);
    }
    return true;
}

const HostBinding* HostSchema::FindMethod(TypeId owner, const std::string& name) const
{
    while (const Lookup* table = Members(owner))
    {
        const auto it = table->methods.find(name);
        if (it != table->methods.end()) return FindBinding(it->second);
        if (index_) break;
        owner = types_.NativeBase(owner);
    }
    return nullptr;
}

const HostBinding* HostSchema::FindEvent(TypeId owner, const std::string& registrationMethod,
    const std::string& eventName) const
{
    if (eventName.empty()) return nullptr;
    const std::string key = registrationMethod + '\0' + eventName;
    while (const Lookup* table = Members(owner))
    {
        const auto it = table->events.find(key);
        if (it != table->events.end()) return FindBinding(it->second);
        if (index_) break;
        owner = types_.NativeBase(owner);
    }
    return nullptr;
}

const HostProperty* HostSchema::FindProperty(TypeId owner, const std::string& name) const
{
    while (const Lookup* table = Members(owner))
    {
        const auto it = table->properties.find(name);
        if (it != table->properties.end()) return &objects_[it->second.first].properties[it->second.second];
        if (index_) break;
        owner = types_.NativeBase(owner);
    }
    return nullptr;
}

const HostGlobal* HostSchema::FindGlobal(const std::string& name) const
{
    const auto it = globalIndices_.find(name);
    return it == globalIndices_.end() ? nullptr : &globals_[it->second];
}

const HostBinding* HostSchema::FindBinding(HostBindingId id) const
{
    return id != InvalidHostBinding && static_cast<std::size_t>(id) <= bindings_.size() ?
        &bindings_[static_cast<std::size_t>(id) - 1] : nullptr;
}

bool HostSchema::Validate(std::string& error) const
{
    if (!ValidateDeclarations(error)) return false;
    // 부모에 나중에 추가한 멤버도 검사한다. 이미 준비했거나 상속이 없으면 병합할 필요가 없다.
    if (index_ || std::none_of(objects_.begin(), objects_.end(),
        [this](const Object& object) { return types_.NativeBase(object.type) != InvalidType; }))
        return true;
    MemberIndex index;
    return BuildMemberIndex(index, error);
}

bool HostSchema::ValidateDeclarations(std::string& error) const
{
    error.clear();
    lastError_.clear();
    std::set<TypeId> objectTypes;
    std::set<std::string> objectNames;
    for (const Object& object : objects_)
    {
        if (!IsNameAllowed(object.name) || types_.Get(object.type).kind != TypeKind::Native ||
            types_.Get(object.type).name != object.name || !objectTypes.insert(object.type).second ||
            !objectNames.insert(object.name).second)
        {
            error = "host object type registry no longer matches its schema";
            return Fail(error);
        }
        std::set<std::string> names;
        std::map<std::string, std::set<std::string>> eventNames;
        for (HostBindingId id : object.methodIds)
        {
            const HostBinding& binding = bindings_[id - 1];
            // 같은 등록 메서드의 이벤트만 이름별 서명을 갖는다. 일반 오버로드는 허용하지 않는다.
            const bool event = !binding.eventName.empty();
            if ((!event || eventNames.count(binding.name) == 0) && !names.insert(binding.name).second)
            {
                error = "duplicate host method name";
                return Fail(error);
            }
            if (event && !eventNames[binding.name].insert(binding.eventName).second)
            {
                error = "duplicate host event name";
                return Fail(error);
            }
        }
        for (const HostProperty& property : object.properties)
        {
            const HostBinding* getter = FindBinding(property.getter);
            const HostBinding* setter = FindBinding(property.setter);
            if (!IsNameAllowed(property.name) || !IsSupportedType(property.type, false) ||
                !names.insert(property.name).second || (getter == nullptr && setter == nullptr) ||
                (property.getter != InvalidHostBinding && (getter == nullptr ||
                    getter->ownerType != object.type || getter->name != property.name ||
                    getter->kind != HostBindingKind::Getter || getter->returnType != property.type ||
                    !getter->parameters.empty())) ||
                (property.setter != InvalidHostBinding && (setter == nullptr ||
                    setter->ownerType != object.type || setter->name != property.name ||
                    setter->kind != HostBindingKind::Setter || setter->returnType != types_.Void() ||
                    setter->parameters.size() != 1 || setter->parameters[0] != property.type)))
            {
                error = "invalid host property contract";
                return Fail(error);
            }
        }
    }
    for (std::size_t index = 0; index < bindings_.size(); ++index)
    {
        const HostBinding& binding = bindings_[index];
        if (binding.id != index + 1 || types_.Get(binding.ownerType).kind != TypeKind::Native ||
            !IsSupportedType(binding.ownerType, false) || !IsNameAllowed(binding.name) ||
            !IsSupportedType(binding.returnType, true))
        {
            error = "invalid host binding contract";
            return Fail(error);
        }
        for (TypeId parameter : binding.parameters)
            if (!IsSupportedType(parameter, false))
            {
                error = "unsupported host binding parameter type";
                return Fail(error);
            }
        // 이름·방향은 비어 있거나 매개변수와 같은 길이다. Out 은 일반 메서드에만 있을 수 있다.
        bool output = false;
        for (std::size_t i = 0; i < binding.parameterModes.size(); ++i)
            output = output || (binding.parameterModes[i] == ApiParameterMode::Out && i < 31);
        for (std::size_t i = 31; i < binding.parameterModes.size(); ++i)
            if (binding.parameterModes[i] == ApiParameterMode::Out) { error = "invalid host binding parameter modes"; return Fail(error); }
        if ((!binding.parameterNames.empty() && binding.parameterNames.size() != binding.parameters.size()) ||
            (!binding.parameterModes.empty() && binding.parameterModes.size() != binding.parameters.size()) ||
            (output && (binding.kind != HostBindingKind::Method || !binding.eventName.empty())))
        {
            error = "invalid host binding parameter names or modes";
            return Fail(error);
        }
        if (!binding.eventName.empty() && (binding.kind != HostBindingKind::Method ||
            binding.eventName.find('\0') != std::string::npos || binding.returnType != types_.Void() ||
            binding.parameters.size() != 2 || binding.parameters[0] != types_.String() ||
            types_.Get(binding.parameters[1]).kind != TypeKind::Function))
        {
            error = "invalid host event registration contract";
            return Fail(error);
        }
        if (binding.kind != HostBindingKind::Method)
        {
            const HostProperty* property = FindProperty(binding.ownerType, binding.name);
            if (property == nullptr || (binding.kind == HostBindingKind::Getter ?
                property->getter != binding.id : binding.kind != HostBindingKind::Setter ||
                property->setter != binding.id))
            {
                error = "host accessor is not owned by its property";
                return Fail(error);
            }
        }
    }
    std::set<std::string> globalNames;
    for (const HostGlobal& global : globals_)
    {
        const TypeId objectType = global.type;
        if (!IsNameAllowed(global.name) || !globalNames.insert(global.name).second ||
            types_.Get(objectType).kind != TypeKind::Native || !IsSupportedType(global.type, false))
        {
            error = "invalid host global contract";
            return Fail(error);
        }
    }
    return true;
}

}
