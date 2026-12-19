struct Scalar::BoundValue
{
    NeoScript::IRuntime* runtime = nullptr;
    const TypeRegistry* types = nullptr;
    TypeId type = InvalidType;
    std::shared_ptr<NeoCoreBackend::ValueDomain> lifetime;
    NeoCoreBackend::ValuePtr value;
};

// 스크립트 타입 검사는 선언별로 구분하지만 호스트 스칼라와 배열 버퍼에는 정수 그대로 전달한다.
static TypeId Underlying(const TypeRegistry& types, TypeId type)
{ return types.Get(type).kind == TypeKind::Enum ? types.Int() : type; }

std::string Scalar::typeName() const
{
    if (bound_) return bound_->types->DiagnosticName(bound_->type);
    if (kind_ == Kind::Object) return objectType();
    TypeRegistry types;
    return types.DiagnosticName(ScalarType(types, kind_));
}

bool BoundaryAccess::Accepts(const TypeRegistry& types, TypeId type, const Scalar& value)
{
    if (value.kind() == Scalar::Kind::Void) return type == types.Void();
    if (value.kind() == Scalar::Kind::Null) return types.AllowsNull(type);
    type = Underlying(types, type);
    if (value.bound_) return value.bound_->types->DisplayName(value.bound_->type) == types.DisplayName(type);
    if (value.kind() == Scalar::Kind::Object)
        return types.Get(type).kind == TypeKind::Native && value.objectType() == types.Get(type).name;
    return types.CanAssign(type, ScalarType(types, value.kind()));
}

static NeoCoreBackend::ArrayStorage StorageOf(const TypeRegistry& types, TypeId type)
{
    using NeoCoreBackend::ArrayStorage;
    const TypeDesc& desc = types.Get(type);
    if (desc.kind == TypeKind::Array32)
        return types.Get(desc.element).kind == TypeKind::Int ? ArrayStorage::Int32 : ArrayStorage::Float32;
    switch (types.Get(Underlying(types, desc.element)).kind)
    {
    case TypeKind::Int: return ArrayStorage::Int64;
    case TypeKind::Float: return ArrayStorage::Float64;
    case TypeKind::Bool: return ArrayStorage::Bool;
    case TypeKind::Vector2: return ArrayStorage::Vector2;
    case TypeKind::Vector3: return ArrayStorage::Vector3;
    case TypeKind::Vector4:
    case TypeKind::Quaternion: return ArrayStorage::Vector4;
    default: throw std::invalid_argument("unsupported typed array element");
    }
}

static NeoCoreBackend::ValuePtr NewCollection(NeoScript::IRuntime& runtime,
    const TypeRegistry& types, TypeId type, const std::shared_ptr<NeoCoreBackend::ValueDomain>& lifetime)
{
    using NeoCoreBackend::ValueKind;
    using NeoCoreBackend::ArrayStorage;
    const TypeDesc& desc = types.Get(type);
    ValueKind kind;
    ArrayStorage storage = ArrayStorage::Int64;
    switch (desc.kind)
    {
    case TypeKind::Array:
    case TypeKind::Array32: kind = ValueKind::Array; storage = StorageOf(types,type); break;
    case TypeKind::List: kind = ValueKind::List; break;
    case TypeKind::Map: kind = ValueKind::Map; break;
    case TypeKind::Set: kind = ValueKind::Set; break;
    case TypeKind::Struct: kind = ValueKind::List; break;
    default: throw std::invalid_argument("type is not a collection or struct");
    }
    NeoCoreBackend::ValuePtr result = kind == ValueKind::Array
        ? NeoCoreBackend::MakeCollection(runtime,kind,storage,lifetime)
        : NeoCoreBackend::MakeTypedCollection(runtime,kind,lifetime,types,type);
    if (!result) throw std::runtime_error("could not allocate typed value");
    return result;
}

// 구조체 필드에 선언된 기본값을 호스트 값으로 만든다. 컴파일러의 default 헬퍼와 같은 데이터다.
static Scalar FieldDefaultScalar(const TypeRegistry& types, const StructField& field)
{
    switch (types.Get(Underlying(types, field.type)).kind)
    {
    case TypeKind::Int: return Scalar::Int(field.defaultInteger);
    case TypeKind::Float: return Scalar::Float(field.defaultNumber);
    case TypeKind::Bool: return Scalar::Bool(field.defaultInteger != 0);
    case TypeKind::String: return Scalar::String(field.defaultText);
    case TypeKind::Vector2: return Scalar::Vector(Scalar::Kind::Vector2, field.defaultVector);
    case TypeKind::Vector3: return Scalar::Vector(Scalar::Kind::Vector3, field.defaultVector);
    case TypeKind::Vector4: return Scalar::Vector(Scalar::Kind::Vector4, field.defaultVector);
    case TypeKind::Quaternion: return Scalar::Vector(Scalar::Kind::Quaternion, field.defaultVector);
    default: throw std::invalid_argument("struct field default has an unsupported type");
    }
}

static Scalar DefaultBoundaryValue(NeoScript::IRuntime& runtime, const TypeRegistry& types,
    TypeId type, const std::shared_ptr<NeoCoreBackend::ValueDomain>& lifetime)
{
    const TypeDesc& desc = types.Get(Underlying(types, type));
    float vector[4] = {};
    if (types.AllowsNull(type)) return Scalar::Null();
    switch (desc.kind)
    {
    case TypeKind::Int: return Scalar::Int(0);
    case TypeKind::Float: return Scalar::Float(0);
    case TypeKind::Bool: return Scalar::Bool(false);
    case TypeKind::Vector2: return Scalar::Vector(Scalar::Kind::Vector2,vector);
    case TypeKind::Vector3: return Scalar::Vector(Scalar::Kind::Vector3,vector);
    case TypeKind::Vector4: return Scalar::Vector(Scalar::Kind::Vector4,vector);
    case TypeKind::Quaternion: vector[0] = 1; return Scalar::Vector(Scalar::Kind::Quaternion,vector);
    case TypeKind::Struct:
    {
        const auto result = NewCollection(runtime,types,type,lifetime);
        for (std::size_t i = 0; i < desc.fields.size(); ++i)
        {
            const StructField& field = desc.fields[i];
            Scalar value = field.hasDefault ? FieldDefaultScalar(types, field) : DefaultBoundaryValue(runtime,types,field.type,lifetime);
            if (!NeoCoreBackend::ValueSet(result,i,BoundaryAccess::Copy(runtime,types,field.type,lifetime,value)))
                throw std::runtime_error("could not initialize struct field");
        }
        return BoundaryAccess::Wrap(runtime,types,type,lifetime,result);
    }
    default: throw std::invalid_argument("this type has no default boundary value");
    }
}

NeoCoreBackend::ValuePtr BoundaryAccess::Copy(NeoScript::IRuntime& runtime,
    const TypeRegistry& types, TypeId type, const std::shared_ptr<NeoCoreBackend::ValueDomain>& lifetime, const Scalar& value)
{
    using NeoCoreBackend::ValueKind;
    if (!Accepts(types,type,value)) throw std::invalid_argument("value requires " + types.DiagnosticName(type));
    type = Underlying(types,type);
    if (value.bound_)
    {
        if (value.bound_->runtime != &runtime || value.bound_->lifetime.get() != lifetime.get())
            throw std::invalid_argument("cannot transfer a value between independent programs");
        if (types.Get(type).kind != TypeKind::Struct) return value.bound_->value;
        // 구조체는 필드를 복사하되 내부 컬렉션의 공유 정체성은 유지한다.
        const auto result = NewCollection(runtime,types,type,lifetime);
        const auto& fields = types.Get(type).fields;
        for (std::size_t i = 0; i < fields.size(); ++i)
            if (!NeoCoreBackend::ValueSet(result,i,Copy(runtime,types,fields[i].type,lifetime,
                Wrap(runtime,types,fields[i].type,lifetime,NeoCoreBackend::ValueAt(value.bound_->value,i)))))
                throw std::runtime_error("could not copy struct field");
        return result;
    }
    NeoCoreBackend::ValueData data;
    switch (value.kind())
    {
    case Scalar::Kind::Void: break;
    case Scalar::Kind::Int:
        if (type == types.Float()) { data.kind = ValueKind::Float; data.number = static_cast<double>(value.asInt()); }
        else { data.kind = ValueKind::Int; data.integer = value.asInt(); }
        break;
    case Scalar::Kind::Float: data.kind = ValueKind::Float; data.number = value.asFloat(); break;
    case Scalar::Kind::Bool: data.kind = ValueKind::Bool; data.integer = value.asBool(); break;
    case Scalar::Kind::String: data.kind = ValueKind::String; data.text = value.asString(); break;
    case Scalar::Kind::Null: data.kind = ValueKind::Null; break;
    case Scalar::Kind::Vector2: data.kind = ValueKind::Vector2; std::copy(value.asVector(),value.asVector()+2,data.vector); break;
    case Scalar::Kind::Vector3: data.kind = ValueKind::Vector3; std::copy(value.asVector(),value.asVector()+3,data.vector); break;
    case Scalar::Kind::Vector4:
    case Scalar::Kind::Quaternion: data.kind = ValueKind::Vector4; std::copy(value.asVector(),value.asVector()+4,data.vector); break;
    case Scalar::Kind::Object:
    {
        data.kind = ValueKind::Int;
        const std::uint64_t bits = value.asObject();
        std::memcpy(&data.integer,&bits,sizeof(bits));
        break;
    }
    default: throw std::invalid_argument("unsupported boundary value");
    }
    const auto result = NeoCoreBackend::MakeValue(runtime,data,lifetime);
    if (!result) throw std::runtime_error("could not allocate boundary value");
    return result;
}

Scalar BoundaryAccess::Wrap(NeoScript::IRuntime& runtime, const TypeRegistry& types, TypeId type,
    const std::shared_ptr<NeoCoreBackend::ValueDomain>& lifetime, const NeoCoreBackend::ValuePtr& value)
{
    using NeoCoreBackend::ValueKind;
    NeoCoreBackend::ValueData data;
    if (!value || !NeoCoreBackend::ReadValue(value,data)) throw std::runtime_error("could not read boundary value");
    if (type == types.Void()) return Scalar();
    if (data.kind == ValueKind::Null)
    {
        if (!types.AllowsNull(type)) throw std::runtime_error("script result is null for a type that cannot be null");
        return Scalar::Null();
    }
    type = Underlying(types,type);
    const TypeDesc& desc = types.Get(type);
    Scalar result;
    switch (desc.kind)
    {
    case TypeKind::Int: if(data.kind==ValueKind::Int) return Scalar::Int(data.integer); break;
    case TypeKind::Float: if(data.kind==ValueKind::Float) return Scalar::Float(data.number); break;
    case TypeKind::Bool: if(data.kind==ValueKind::Bool) return Scalar::Bool(data.integer!=0); break;
    case TypeKind::String: if(data.kind==ValueKind::String) return Scalar::String(data.text); break;
    case TypeKind::Vector2: if(data.kind==ValueKind::Vector2) return Scalar::Vector(Scalar::Kind::Vector2,data.vector); break;
    case TypeKind::Vector3: if(data.kind==ValueKind::Vector3) return Scalar::Vector(Scalar::Kind::Vector3,data.vector); break;
    case TypeKind::Vector4: if(data.kind==ValueKind::Vector4) return Scalar::Vector(Scalar::Kind::Vector4,data.vector); break;
    case TypeKind::Quaternion: if(data.kind==ValueKind::Vector4) return Scalar::Vector(Scalar::Kind::Quaternion,data.vector); break;
    case TypeKind::Array:
    case TypeKind::Array32: if(data.kind==ValueKind::Array) result.kind_=Scalar::Kind::Array; break;
    case TypeKind::List: if(data.kind==ValueKind::List) result.kind_=Scalar::Kind::List; break;
    case TypeKind::Map: if(data.kind==ValueKind::Map) result.kind_=Scalar::Kind::Map; break;
    case TypeKind::Set: if(data.kind==ValueKind::Set) result.kind_=Scalar::Kind::Set; break;
    case TypeKind::Function: if(data.kind==ValueKind::Function) result.kind_=Scalar::Kind::Function; break;
    case TypeKind::Struct:
        if(data.kind==ValueKind::List && NeoCoreBackend::ValueSize(value)==desc.fields.size()) result.kind_=Scalar::Kind::Struct;
        break;
    case TypeKind::Native:
        if(data.kind==ValueKind::Int)
        {
            std::uint64_t id;
            std::memcpy(&id,&data.integer,sizeof(id));
            return Scalar::Object(desc.name,id);
        }
        break;
    default: break;
    }
    if (result.kind_==Scalar::Kind::Void) throw std::runtime_error("backend value disagrees with " + types.DiagnosticName(type));
    result.bound_.reset(new Scalar::BoundValue());
    result.bound_->runtime=&runtime;
    result.bound_->types=&types;
    result.bound_->type=type;
    result.bound_->lifetime=lifetime;
    result.bound_->value=value;
    return result;
}

std::size_t Scalar::Count() const
{
    if (!bound_ || kind_ == Kind::Function) throw std::logic_error("value is not a collection or struct");
    return NeoCoreBackend::ValueSize(bound_->value);
}
Scalar Scalar::At(std::size_t index) const
{
    if (!bound_ || index>=Count()) throw std::out_of_range("collection index is out of range");
    const TypeDesc& desc = bound_->types->Get(bound_->type);
    TypeId type = desc.kind==TypeKind::Struct ? desc.fields[index].type : desc.kind==TypeKind::Map ? desc.value : desc.element;
    Scalar result=BoundaryAccess::Wrap(*bound_->runtime,*bound_->types,type,bound_->lifetime,NeoCoreBackend::ValueAt(bound_->value,index));
    if (result.kind_==Kind::Struct)
        return BoundaryAccess::Wrap(*bound_->runtime,*bound_->types,type,bound_->lifetime,BoundaryAccess::Copy(*bound_->runtime,*bound_->types,type,bound_->lifetime,result));
    return result;
}
Scalar Scalar::KeyAt(std::size_t index) const
{
    if (kind_!=Kind::Map || index>=Count()) throw std::out_of_range("map key index is out of range");
    const TypeId type=bound_->types->Get(bound_->type).key;
    return BoundaryAccess::Wrap(*bound_->runtime,*bound_->types,type,bound_->lifetime,NeoCoreBackend::ValueKeyAt(bound_->value,index));
}
Scalar Scalar::Get(const Scalar& key) const
{
    if(kind_!=Kind::Map) throw std::logic_error("value is not a map");
    const TypeDesc& desc=bound_->types->Get(bound_->type);
    const auto storedKey=BoundaryAccess::Copy(*bound_->runtime,*bound_->types,desc.key,bound_->lifetime,key);
    const auto result=NeoCoreBackend::ValueFind(bound_->value,storedKey);
    if(!result) throw std::out_of_range("map key is not present");
    return BoundaryAccess::Wrap(*bound_->runtime,*bound_->types,desc.value,bound_->lifetime,result).Clone();
}
bool Scalar::Contains(const Scalar& key) const
{
    if(kind_!=Kind::Map && kind_!=Kind::Set) throw std::logic_error("value is not a map or set");
    const TypeDesc& desc=bound_->types->Get(bound_->type);
    return NeoCoreBackend::ValueContains(bound_->value,BoundaryAccess::Copy(*bound_->runtime,*bound_->types,
        kind_==Kind::Map?desc.key:desc.element,bound_->lifetime,key));
}
void Scalar::Set(std::size_t index, const Scalar& value) const
{
    if(!bound_ || (kind_!=Kind::List && kind_!=Kind::Array && kind_!=Kind::Struct) || index>=Count())
        throw std::out_of_range("indexed assignment is out of range");
    const TypeDesc& desc=bound_->types->Get(bound_->type);
    TypeId type=kind_==Kind::Struct?desc.fields[index].type:desc.element;
    if(!NeoCoreBackend::ValueSet(bound_->value,index,BoundaryAccess::Copy(*bound_->runtime,*bound_->types,type,bound_->lifetime,value)))
        throw std::runtime_error("could not store collection element");
}
void Scalar::Put(const Scalar& key, const Scalar& value) const
{
    if(kind_!=Kind::Map) throw std::logic_error("value is not a map");
    if(key.kind()==Kind::Null) throw std::invalid_argument("map key cannot be null");
    const TypeDesc& desc=bound_->types->Get(bound_->type);
    const auto storedKey=BoundaryAccess::Copy(*bound_->runtime,*bound_->types,desc.key,bound_->lifetime,key);
    const auto storedValue=BoundaryAccess::Copy(*bound_->runtime,*bound_->types,desc.value,bound_->lifetime,value);
    if(!NeoCoreBackend::ValuePut(bound_->value,storedKey,storedValue)) throw std::runtime_error("could not store map entry");
}
void Scalar::Append(const Scalar& value) const
{
    if(kind_!=Kind::List && kind_!=Kind::Array && kind_!=Kind::Set) throw std::logic_error("value is not appendable");
    if(kind_==Kind::Set && value.kind()==Kind::Null) throw std::invalid_argument("set element cannot be null");
    const TypeId element=bound_->types->Get(bound_->type).element;
    if(!NeoCoreBackend::ValueAppend(bound_->value,BoundaryAccess::Copy(*bound_->runtime,*bound_->types,element,bound_->lifetime,value)))
        throw std::runtime_error("could not append collection element");
}
bool Scalar::Remove(const Scalar& key) const
{
    if(kind_!=Kind::Map && kind_!=Kind::Set) throw std::logic_error("value is not a map or set");
    const TypeDesc& desc=bound_->types->Get(bound_->type);
    return NeoCoreBackend::ValueRemove(bound_->value,BoundaryAccess::Copy(*bound_->runtime,*bound_->types,
        kind_==Kind::Map?desc.key:desc.element,bound_->lifetime,key));
}
void Scalar::Resize(std::size_t count) const
{
    if(kind_!=Kind::List && kind_!=Kind::Array) throw std::logic_error("value is not resizable");
    if(count>static_cast<std::size_t>(std::numeric_limits<int>::max())) throw std::out_of_range("collection size exceeds representable limit");
    const std::size_t previous=Count();
    if(count<=previous) { if(!NeoCoreBackend::ValueResize(bound_->value,count)) throw std::runtime_error("could not resize collection"); return; }
    const TypeId element=bound_->types->Get(bound_->type).element;
    const Scalar initial=DefaultBoundaryValue(*bound_->runtime,*bound_->types,element,bound_->lifetime);
    if(!NeoCoreBackend::ValueReserve(bound_->value,count)) throw std::runtime_error("could not reserve collection storage");
    for(std::size_t i=previous;i<count;++i) Append(initial);
}
void Scalar::Reserve(std::size_t count) const
{
    if(!bound_ || kind_==Kind::Struct || kind_==Kind::Function) throw std::logic_error("value is not a collection");
    if(count>static_cast<std::size_t>(std::numeric_limits<int>::max())) throw std::out_of_range("collection capacity exceeds representable limit");
    if(!NeoCoreBackend::ValueReserve(bound_->value,count)) throw std::runtime_error("could not reserve collection storage");
}
void Scalar::RemoveAt(std::size_t index) const
{
    if(kind_!=Kind::List || index>=Count()) throw std::out_of_range("list index is out of range");
    if(!NeoCoreBackend::ValueRemoveAt(bound_->value,index)) throw std::runtime_error("could not remove collection element");
}
void Scalar::Clear() const
{
    if(!bound_ || kind_==Kind::Struct || kind_==Kind::Function || !NeoCoreBackend::ValueClear(bound_->value))
        throw std::logic_error("value cannot be cleared");
}

#define NEOCORE_ARRAY_COPY(cppType, storageKind) \
void Scalar::ReadArray(cppType* output, std::size_t count, std::size_t offset) const \
{ \
    if(kind_!=Kind::Array || !NeoCoreBackend::ReadArrayBuffer(bound_->value,NeoCoreBackend::ArrayStorage::storageKind,offset,output,count)) \
        throw std::invalid_argument("array copy requires matching storage, a valid buffer and an in-range slice"); \
} \
void Scalar::WriteArray(const cppType* input, std::size_t count, std::size_t offset) const \
{ \
    if(kind_!=Kind::Array || !NeoCoreBackend::WriteArrayBuffer(bound_->value,NeoCoreBackend::ArrayStorage::storageKind,offset,input,count)) \
        throw std::invalid_argument("array copy requires matching storage, a valid buffer and an in-range slice"); \
}
NEOCORE_ARRAY_COPY(std::int64_t,Int64)
NEOCORE_ARRAY_COPY(double,Float64)
NEOCORE_ARRAY_COPY(std::int32_t,Int32)
NEOCORE_ARRAY_COPY(float,Float32)
#undef NEOCORE_ARRAY_COPY
bool Scalar::SameStorage(const Scalar& other) const
{
    return bound_ && other.bound_ && NeoCoreBackend::ValueSameStorage(bound_->value,other.bound_->value);
}
Scalar Scalar::Clone() const
{
    if(kind_!=Kind::Struct) return *this;
    return BoundaryAccess::Wrap(*bound_->runtime,*bound_->types,bound_->type,bound_->lifetime,
        BoundaryAccess::Copy(*bound_->runtime,*bound_->types,bound_->type,bound_->lifetime,*this));
}

Scalar BoundaryAccess::Capture(Instance& owner, const NeoScript::CallContext& context, std::size_t index, TypeId type)
{
    return Wrap(*owner.impl_->runtime,owner.impl_->checked.types,type,owner.impl_->module,
        NeoCoreBackend::CaptureArgument(context,index,owner.impl_->module)).Clone();
}
bool BoundaryAccess::Return(Instance& owner, NeoScript::CallContext& context, TypeId type,
    const Scalar& value, std::string& error)
{
    try
    {
        if(NeoCoreBackend::ReturnValue(context,Copy(*owner.impl_->runtime,owner.impl_->checked.types,type,owner.impl_->module,value))) return true;
        error="could not return a value to the active script instance";
        return false;
    }
    catch(const std::exception& failure) { error=failure.what(); return false; }
}

// 경로는 최상위 호출의 지역 배열 하나를 공유한다. 각 호출은 자기 접두사 길이만 보관한다.
static size_t AppendJsonField(char* path, size_t used, const std::string& field)
{
    const size_t capacity = NeoScript::MaxDiagnosticReason + 1;
    const size_t length = NeoScript::JsonInternal::AppendPathKey(path, capacity, used, field);
    return length < capacity ? length : std::string::npos;
}

static size_t AppendJsonIndex(char* path, size_t used, size_t index)
{
    const size_t capacity = NeoScript::MaxDiagnosticReason + 1;
    const size_t length = NeoScript::AppendDiagnostic(path, capacity, used, "[%zu]", index);
    return length < capacity ? length : std::string::npos;
}

template<class Exception = std::invalid_argument>
static Exception JsonErrorAt(const char* path, size_t length, NeoScript::StringView reason)
{
    if (length == std::string::npos) length = std::strlen(path);
    char message[NeoScript::DiagnosticCapacity];
    NeoScript::FormatJsonDiagnostic(message, path, length, reason.data(), reason.size());
    return Exception(message);
}

// 한 값에 한 표기만 허용해 "01"과 "1", "-0"과 "0"이 같은 키로 합쳐지지 않게 한다.
// 음수로 누적하면 INT64_MIN도 양수로 바꾸지 않고 검사할 수 있다.
static bool ParseCanonicalInt64(const std::string& text, std::int64_t& value)
{
    const bool negative = !text.empty() && text[0] == '-';
    std::size_t i = negative ? 1 : 0;
    if (i == text.size() || (text[i] == '0' && text.size() != 1)) return false;
    const std::int64_t limit = negative ? INT64_MIN : -INT64_MAX;
    std::int64_t result = 0;
    for (; i < text.size(); ++i)
    {
        const int digit = text[i] - '0';
        if (digit < 0 || digit > 9 || result < (limit + digit) / 10) return false;
        result = result * 10 - digit;
    }
    value = negative ? result : -result;
    return true;
}

// 현재 경로에 있는 컬렉션만 비교하므로 형제 필드가 같은 값을 공유해도 순환이 아니다.
struct JsonAncestor
{
    const NeoCoreBackend::ValuePtr& value;
    const JsonAncestor* parent;
};

// JSON 값을 선언 타입으로 바꾼다. 실패 메시지는 "$.field[2]: reason" 처럼 위치를 앞에 적는다.
// lenient 는 구조체 해독에서 빠진 필드를 기본값으로 채우고 남는 필드를 무시한다. 타입 불일치는 그대로 실패다.
static NeoCoreBackend::ValuePtr ConvertJsonValue(NeoScript::IRuntime& runtime, const TypeRegistry& types,
    TypeId type, const std::shared_ptr<NeoCoreBackend::ValueDomain>& lifetime, const NeoCoreBackend::ValuePtr& value, bool decoding, bool lenient,
    char* path, size_t pathLength, unsigned depth, const JsonAncestor* ancestors,
    const NeoScript::JsonDecodeIssue* issue)
{
    using namespace NeoCoreBackend;
    const auto fail=[&](NeoScript::StringView reason) { return JsonErrorAt(path,pathLength,reason); };
    if(issue && issue->reason) throw fail(issue->reason);
    if(depth>128) throw fail("value nesting exceeds 128 levels");
    ValueData data;
    if(!ReadValue(value,data)) throw fail("invalid JSON boundary value");
    if(data.kind==ValueKind::Null)
    {
        if(!types.AllowsNull(type))
            throw fail("null is not allowed for "+types.DiagnosticName(type));
        return value;
    }
    const TypeDesc& desc=types.Get(type);
    const JsonAncestor node = {value, ancestors};
    if (!decoding && (desc.kind == TypeKind::List || desc.kind == TypeKind::Map))
    {
        for (auto prior = ancestors; prior; prior = prior->parent)
            if (ValueSameStorage(value, prior->value)) throw fail("collection contains a cycle");
        ancestors = &node;
    }
    switch(desc.kind)
    {
    case TypeKind::Int: if(data.kind==ValueKind::Int) return value; break;
    case TypeKind::Float:
        if(data.kind==ValueKind::Int) { data.kind=ValueKind::Float; data.number=static_cast<double>(data.integer); }
        if(data.kind!=ValueKind::Float) break;
        if(!std::isfinite(data.number)) throw fail(NeoScript::JsonInternal::NonFiniteFloatReason(data.number));
        return MakeValue(runtime,data,lifetime);
    case TypeKind::Bool: if(data.kind==ValueKind::Bool) return value; break;
    case TypeKind::String: if(data.kind==ValueKind::String) return value; break;
    case TypeKind::Vector2:
    case TypeKind::Vector3:
    case TypeKind::Vector4:
    case TypeKind::Quaternion:
    {
        const std::size_t count=desc.kind==TypeKind::Vector2?2:desc.kind==TypeKind::Vector3?3:4;
        if(decoding)
        {
            if(data.kind!=ValueKind::List || ValueSize(value)!=count)
                throw fail("expected an array of "+std::to_string(count)+" numbers for "+types.DiagnosticName(type));
            ValueData vector;
            vector.kind=count==2?ValueKind::Vector2:count==3?ValueKind::Vector3:ValueKind::Vector4;
            for(std::size_t i=0;i<count;++i)
            {
                const auto* error = issue ? issue->Child(std::to_string(i)) : nullptr;
                if(error && error->reason) throw JsonErrorAt(path,AppendJsonIndex(path,pathLength,i),error->reason);
                ValueData component;
                if(!ReadValue(ValueAt(value,i),component) || (component.kind!=ValueKind::Int && component.kind!=ValueKind::Float))
                    throw JsonErrorAt(path,AppendJsonIndex(path,pathLength,i),"vector components must be numbers");
                const double number=component.kind==ValueKind::Int?static_cast<double>(component.integer):component.number;
                vector.vector[i]=NeoCoreBackend::NarrowFloat32(number);
                if(!std::isfinite(vector.vector[i])) throw JsonErrorAt(path,AppendJsonIndex(path,pathLength,i),"vector component exceeds finite float32 range");
            }
            return MakeValue(runtime,vector,lifetime);
        }
        const auto result=MakeCollection(runtime,ValueKind::List,ArrayStorage::Int64,lifetime);
        for(std::size_t i=0;i<count;++i)
        {
            if(!std::isfinite(data.vector[i]))
                throw JsonErrorAt(path,AppendJsonIndex(path,pathLength,i),NeoScript::JsonInternal::NonFiniteFloatReason(data.vector[i]));
            ValueData component; component.kind=ValueKind::Float; component.number=data.vector[i];
            if(!ValueAppend(result,MakeValue(runtime,component,lifetime))) throw fail("could not encode JSON vector");
        }
        return result;
    }
    case TypeKind::Array:
    case TypeKind::Array32:
    case TypeKind::List:
    case TypeKind::Set:
    {
        if(decoding && data.kind!=ValueKind::List) throw fail("expected an array for "+types.DiagnosticName(type));
        const auto result=decoding?NewCollection(runtime,types,type,lifetime):MakeCollection(runtime,ValueKind::List,ArrayStorage::Int64,lifetime);
        const std::size_t count=ValueSize(value);
        if(!ValueReserve(result,count)) throw fail("could not reserve JSON collection");
        for(std::size_t i=0;i<count;++i)
        {
            const size_t child=AppendJsonIndex(path,pathLength,i);
            const auto raw=ValueAt(value,i);
            const auto* error = issue ? issue->Child(std::to_string(i)) : nullptr;
            if(error && error->reason) throw JsonErrorAt(path,child,error->reason);
            ValueData item;
            if(desc.kind==TypeKind::Set && ReadValue(raw,item) && item.kind==ValueKind::Null)
                throw JsonErrorAt(path,child,"set element cannot be null");
            const auto element=ConvertJsonValue(runtime,types,desc.element,lifetime,raw,decoding,lenient,path,child,depth+1,ancestors,error);
            if(decoding && desc.kind==TypeKind::Array32)
            {
                ValueData number;
                if(!ReadValue(element,number)) throw JsonErrorAt(path,child,"invalid compact array element");
                if(desc.element==types.Int() && (number.integer<INT32_MIN || number.integer>INT32_MAX))
                    throw JsonErrorAt(path,child,"integer outside int32 range");
                if(desc.element==types.Float() && !std::isfinite(NeoCoreBackend::NarrowFloat32(number.number)))
                    throw JsonErrorAt(path,child,"compact array element exceeds finite float32 range");
            }
            if(!ValueAppend(result,element))
                throw JsonErrorAt<std::runtime_error>(path,child,"could not store JSON collection element");
        }
        return result;
    }
    case TypeKind::Map:
    {
        const bool enumKey = types.Get(desc.key).kind == TypeKind::Enum;
        if (!enumKey && desc.key != types.String()) throw fail("JSON objects require string or enum keys");
        if(data.kind!=ValueKind::Map) throw fail("expected an object for "+types.DiagnosticName(type));
        const auto result=decoding?NewCollection(runtime,types,type,lifetime):MakeCollection(runtime,ValueKind::Map,ArrayStorage::Int64,lifetime);
        std::vector<std::pair<ValuePtr,ValuePtr>> entries;
        if(!SnapshotMap(value,entries)) throw fail("could not enumerate JSON object");
        for(const auto& entry:entries)
        {
            // JSON 객체의 이름만 10진 문자열이어야 한다. VM의 열거형 키는 정수로 유지한다.
            ValuePtr convertedKey;
            const NeoScript::JsonDecodeIssue* error = nullptr;
            size_t child;
            if (enumKey && !decoding)
            {
                ValueData key;
                if (!ReadValue(entry.first, key) || key.kind != ValueKind::Int)
                    throw fail("enum map key must be an integer");
                key.kind = ValueKind::String;
                key.text = std::to_string(key.integer);
                child = AppendJsonField(path, pathLength, key.text);
                convertedKey = MakeValue(runtime, key, lifetime);
            }
            else
            {
                const auto* text = BorrowString(entry.first);
                if (!text) throw fail("JSON object keys must be non-null strings");
                child = AppendJsonField(path, pathLength, *text);
                if (issue) error = issue->Child(*text);
                if (enumKey)
                {
                    ValueData key;
                    key.kind = ValueKind::Int;
                    if (!ParseCanonicalInt64(*text, key.integer))
                        throw JsonErrorAt(path, child, "expected a canonical int64 key for " + types.DiagnosticName(desc.key));
                    convertedKey = MakeValue(runtime, key, lifetime);
                }
            }
            if(!ValuePut(result,enumKey ? convertedKey : entry.first,ConvertJsonValue(runtime,types,desc.value,lifetime,entry.second,decoding,lenient,path,child,depth+1,ancestors,error)))
                throw JsonErrorAt<std::runtime_error>(path,child,"could not store JSON object field");
        }
        return result;
    }
    case TypeKind::Struct:
    {
        if(decoding && data.kind!=ValueKind::Map) throw fail("expected an object for struct "+types.DiagnosticName(type));
        const auto result=decoding?NewCollection(runtime,types,type,lifetime):MakeCollection(runtime,ValueKind::Map,ArrayStorage::Int64,lifetime);
        for(std::size_t i=0;i<desc.fields.size();++i)
        {
            const StructField& declared=desc.fields[i];
            ValueData name; name.kind=ValueKind::String; name.text=declared.name;
            const auto key=MakeValue(runtime,name,lifetime);
            const size_t child=AppendJsonField(path,pathLength,declared.name);
            auto field=decoding?ValueFind(value,key):ValueAt(value,i);
            ValuePtr converted;
            if(!field)
            {
                // 엄격 모드는 빠진 필드를 이름으로 보고하고, 너그러운 모드는 선언 기본값(없으면 타입 기본값)으로 채운다.
                if(!decoding || !lenient) throw JsonErrorAt(path,child,"missing field");
                converted=BoundaryAccess::Copy(runtime,types,declared.type,lifetime,
                    declared.hasDefault?FieldDefaultScalar(types,declared):DefaultBoundaryValue(runtime,types,declared.type,lifetime));
            }
            else converted=ConvertJsonValue(runtime,types,declared.type,lifetime,field,decoding,lenient,path,child,depth+1,ancestors,
                issue ? issue->Child(declared.name) : nullptr);
            if(!(decoding?ValueSet(result,i,converted):ValuePut(result,key,converted))) throw JsonErrorAt<std::runtime_error>(path,child,"could not store JSON struct field");
        }
        if(issue && issue->unknownField)
            throw JsonErrorAt(path,AppendJsonField(path,pathLength,*issue->unknownField),"unknown field");
        return result;
    }
    case TypeKind::Enum: if (data.kind == ValueKind::Int) return value; break;
    default: throw fail("JSON does not support this declared type: "+types.DiagnosticName(type));
    }
    throw fail("expected "+types.DiagnosticName(type));
}

static NeoCoreBackend::ValuePtr ConvertJsonValue(NeoScript::IRuntime& runtime, const TypeRegistry& types,
    TypeId type, const std::shared_ptr<NeoCoreBackend::ValueDomain>& lifetime, const NeoCoreBackend::ValuePtr& value, bool decoding, bool lenient,
    const NeoScript::JsonDecodeIssue* issue = nullptr)
{
    char path[NeoScript::DiagnosticCapacity] = "$";
    return ConvertJsonValue(runtime, types, type, lifetime, value, decoding, lenient, path, 1, 0, nullptr, issue);
}

// JSON은 호출자의 타입 표와 할당 영역에서 변환한다. 기본 인스턴스로 우회하지 않는다.
static NeoCoreBackend::ValuePtr DecodeTypedJson(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance,
    const TypeRegistry& types, TypeId type, const std::shared_ptr<NeoCoreBackend::ValueDomain>& lifetime,
    const std::string& text, bool strictIntegers, bool lenient, std::string& error)
{
    if (!types.IsJsonType(type))
        throw std::invalid_argument("JSON does not support this declared type: " + types.DiagnosticName(type));
    std::vector<std::string> warnings;
    NeoScript::JsonIssuePtr issue;
    const NeoScript::JsonDecodeTarget target = {types, type, lenient, issue};
    const auto raw = NeoCoreBackend::DecodeJson(runtime, instance, text, strictIntegers, target, lifetime, error, warnings);
    if (!raw) return NeoCoreBackend::ValuePtr();
    return ConvertJsonValue(runtime, types, type, lifetime, raw, true, lenient, issue.get());
}

Scalar BoundaryAccess::ParseJson(Instance& owner, TypeId type, const std::string& text,
    bool strictIntegers, std::string& error)
{
    error.clear();
    try
    {
        const auto value = DecodeTypedJson(*owner.impl_->runtime, owner.impl_->instance,
            owner.impl_->checked.types, type, owner.impl_->module, text, strictIntegers, false, error);
        if (!value) return Scalar();
        return Wrap(*owner.impl_->runtime, owner.impl_->checked.types, type, owner.impl_->module, value);
    }
    catch (const std::exception& failure) { error = failure.what(); }
    return Scalar();
}

bool BoundaryAccess::EncodeJson(Instance& owner, const NeoScript::CallContext& context, std::size_t index,
    TypeId type, bool sortKeys, std::string& text, std::string& error)
{
    text.clear(); error.clear();
    try
    {
        const auto& types = owner.impl_->checked.types;
        if (!types.IsJsonType(type))
            throw std::invalid_argument("JSON does not support this declared type: " + types.DiagnosticName(type));
        const auto raw = NeoCoreBackend::CaptureArgument(context, index, owner.impl_->module);
        const auto normalized = ConvertJsonValue(*owner.impl_->runtime, types, type, owner.impl_->module, raw, false, false);
        std::vector<std::string> warnings;
        const bool success = NeoCoreBackend::EncodeJson(normalized, sortKeys, text, error, warnings);
        owner.impl_->jsonError = success ? std::string() : error;
        return success;
    }
    catch (const std::exception& failure) { error = failure.what(); owner.impl_->jsonError = error; return false; }
}

bool BoundaryAccess::DecodeJson(Instance& owner, NeoScript::CallContext& context, TypeId type,
    const std::string* text, bool lenient, int fallbackIndex, std::string& error)
{
    error.clear();
    // null 문자열에는 해독할 문서가 없다. 잘못된 텍스트와 같은 실패로 다루어 이유를 남기고 대체값을 돌려준다.
    if (!text) error = "$: text is null";
    else try
    {
        const auto normalized = DecodeTypedJson(*owner.impl_->runtime, owner.impl_->instance,
            owner.impl_->checked.types, type, owner.impl_->module, *text, true, lenient, error);
        if (normalized)
        {
            owner.impl_->jsonError.clear();
            if (NeoCoreBackend::ReturnValue(context, normalized)) return true;
            error = "could not return JSON value to the active script instance";
        }
    }
    catch (const std::exception& failure) { error = failure.what(); }
    // 실패를 값으로 받는 변형은 이유를 인스턴스에 남기고 호출자가 넘긴 대체값을 그대로 돌려준다. 부분 값은 만들지 않는다.
    owner.impl_->jsonError = error;
    if (fallbackIndex < 0) return false;
    try
    {
        if (NeoCoreBackend::ReturnValue(context, NeoCoreBackend::CaptureArgument(context, static_cast<std::size_t>(fallbackIndex), owner.impl_->module)))
        {
            error.clear();
            return true;
        }
        error = "could not return the JSON fallback value";
    }
    catch (const std::exception& failure) { error = failure.what(); }
    return false;
}

const std::string& BoundaryAccess::JsonError(Instance& owner)
{
    return owner.impl_->jsonError;
}
