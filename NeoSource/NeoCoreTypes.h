#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace NeoCore
{

// 컴파일러와 디버거가 같은 이스케이프 규칙으로 문자열 리터럴을 만든다.
std::string QuotedLiteral(const std::string& text);

typedef std::uint32_t TypeId;
static const TypeId InvalidType = 0;
static const std::size_t InvalidFieldIndex = static_cast<std::size_t>(-1);

static const char ArrayElementTypeError[] = "array elements must be non-null int, float, bool, enum, or vector types";
static const char Array32ElementTypeError[] = "array32 elements must be non-null int or float types";
static const char MapKeyTypeError[] = "map keys must be int, enum or string";
static const char SetElementTypeError[] = "set elements must be int, enum or string";
static const char MapValueTypeError[] = "map values must have a value type";

// 숫자 스칼라는 int64와 float64뿐이다. 32비트 저장은 Array32와 벡터의 속성이다.
enum class TypeKind : std::uint8_t
{
    Invalid,
    Void,
    Int,
    Float,
    Bool,
    String,
    Null,
    Vector2,
    Vector3,
    Vector4,
    Quaternion,
    Array,
    Array32,
    List,
    Map,
    Set,
    Function,
    Struct,
    Native,
    BuiltinObject,
    Coroutine,
    Enum
};

struct StructField
{
    std::string name;
    TypeId type = InvalidType;
    // 선언된 기본값. hasDefault 가 false 면 타입 종류의 기본값(0, 0.0, false, 영벡터, 단위 쿼터니언, null)을 쓴다.
    // 컴파일러의 default 헬퍼와 호스트 경계의 기본값 생성이 같은 데이터를 읽으므로 평가된 값만 보관한다.
    bool hasDefault = false;
    std::int64_t defaultInteger = 0;   // int, enum, bool(0/1)
    double defaultNumber = 0.0;        // float
    std::string defaultText;           // string
    float defaultVector[4];            // 벡터·쿼터니언 성분. 쿼터니언은 w,x,y,z 순서다.
    StructField() { defaultVector[0] = defaultVector[1] = defaultVector[2] = defaultVector[3] = 0.0f; }
    StructField(const std::string& fieldName, TypeId fieldType) : name(fieldName), type(fieldType)
    { defaultVector[0] = defaultVector[1] = defaultVector[2] = defaultVector[3] = 0.0f; }
};

// 열거형은 이름별로 독립된 타입을 가진다. 등록되지 않은 정숫값도 저장할 수 있다.
struct EnumMember
{
    std::string name;
    std::int64_t value;
    EnumMember(const std::string& memberName, std::int64_t memberValue) : name(memberName), value(memberValue) {}
};

// 사전 열거형의 검증과 이름 색인 생성은 한 번만 한다. 쓰는 프로그램만 해당 형식을 공유한다.
class PreparedEnum
{
public:
    static std::shared_ptr<const PreparedEnum> Create(const std::string& name,
        const std::vector<EnumMember>& members, std::string& error);
    const std::string& Name() const { return name_; }
    const std::vector<EnumMember>& Members() const { return members_; }
    const EnumMember* Find(const std::string& name) const;
    bool Matches(const PreparedEnum& other) const;
private:
    PreparedEnum() = default;
    std::string name_;
    std::vector<EnumMember> members_;
    std::unordered_map<std::string, std::size_t> index_;
};

struct TypeDesc
{
    TypeKind kind = TypeKind::Invalid;
    TypeId element = InvalidType;
    TypeId key = InvalidType;
    TypeId value = InvalidType;
    TypeId returnType = InvalidType;
    std::vector<TypeId> parameters;
    std::string name;
    std::vector<StructField> fields;
    bool fieldsDefined = false;
    std::vector<EnumMember> enumMembers;
    std::shared_ptr<const PreparedEnum> preparedEnum;
    // 네이티브 타입만 element에 직계 부모 번호를 보관한다. 조상 비트는 프로그램끼리 공유한다.
    TypeId nativeRoot = InvalidType;
    std::shared_ptr<const std::vector<std::uint64_t>> nativeAncestors;
    const std::vector<EnumMember>& EnumMembers() const
    { return preparedEnum ? preparedEnum->Members() : enumMembers; }
};

// 타입 번호는 이 레지스트리의 수명 동안 유지된다. 서로 다른 레지스트리나 파일 형식 사이의 ID는 아니다.
class TypeRegistry
{
public:
    TypeRegistry();
    std::size_t TypeCount() const { return types_.size() + (prefix_ ? prefix_->size() : 0); }

    TypeId Void() const { return static_cast<TypeId>(TypeKind::Void); }
    TypeId Int() const { return static_cast<TypeId>(TypeKind::Int); }
    TypeId Float() const { return static_cast<TypeId>(TypeKind::Float); }
    TypeId Bool() const { return static_cast<TypeId>(TypeKind::Bool); }
    TypeId String() const { return static_cast<TypeId>(TypeKind::String); }
    TypeId Null() const { return static_cast<TypeId>(TypeKind::Null); }
    TypeId Vector2() const { return static_cast<TypeId>(TypeKind::Vector2); }
    TypeId Vector3() const { return static_cast<TypeId>(TypeKind::Vector3); }
    TypeId Vector4() const { return static_cast<TypeId>(TypeKind::Vector4); }
    TypeId Quaternion() const { return static_cast<TypeId>(TypeKind::Quaternion); }

    TypeId LookupBuiltin(const std::string& name) const;
    TypeId LookupNamed(const std::string& qualifiedName) const;
    // 편집기에서 같은 파일을 다른 별칭으로 가져와도 타입 번호는 하나만 쓴다.
    void AddEditorAlias(const std::string& name, TypeId id)
    {
        if (id == InvalidType || !nameIndex_.emplace(name, id).second) return;
        names_.emplace(name, id);
    }
    const std::map<std::string, TypeId>& NamedTypes() const { return names_; }
    const TypeDesc& Get(TypeId id) const
    {
        if (prefix_)
        {
            if (id < prefix_->size()) return (*prefix_)[id];
            id -= static_cast<TypeId>(prefix_->size());
            if (id >= types_.size()) return prefix_->front();
        }
        return id < types_.size() ? types_[id] : types_.front();
    }
    std::string DisplayName(TypeId id) const;
    // 타입 식별에 쓰는 이름과 모듈 원본을 보여 주는 이름을 분리한다.
    std::string DiagnosticName(TypeId id) const;
    const std::string& DiagnosticIdentifier(const std::string& name) const;
    void SetDiagnosticNames(const std::map<std::string, std::string>& names) { diagnosticNames_ = names; }

    bool IsNumeric(TypeId id) const;
    // 슬롯 표현만 공유한다. 산술과 암시적 변환의 허용 여부는 IsNumeric과 CanAssign이 정한다.
    bool IsIntegerStorage(TypeId id) const { return id == Int() || Get(id).kind == TypeKind::Enum; }
    // 맵의 키와 집합의 원소는 같은 비교·해시 규칙을 쓴다.
    bool IsCollectionKey(TypeId id) const { return IsIntegerStorage(id) || id == String(); }
    // JSON 경계에서 표현 가능한 타입인지 중첩 필드와 원소까지 검사한다.
    bool IsJsonType(TypeId id) const;
    // null 을 담을 수 있는 타입: 문자열, 컬렉션, 함수값, 코루틴, 호스트·내장 객체. 숫자·bool·벡터·구조체는 담을 수 없다.
    bool AllowsNull(TypeId id) const;
    bool IsStorable(TypeId id) const
    {
        const TypeKind kind = Get(id).kind;
        return kind != TypeKind::Invalid && kind != TypeKind::Void && kind != TypeKind::Null;
    }
    bool CanAssign(TypeId target, TypeId source) const;
    TypeId CommonNumericType(TypeId left, TypeId right) const;

    // 호환용. null 을 담을 수 있는 타입은 그 타입 자체를, 아니면 InvalidType 을 돌려준다.
    TypeId NullableOf(TypeId element);
    TypeId ArrayOf(TypeId element, std::string* error = nullptr);
    TypeId Array32Of(TypeId element, std::string* error = nullptr);
    TypeId ListOf(TypeId element);
    TypeId MapOf(TypeId key, TypeId value, std::string* error = nullptr);
    TypeId SetOf(TypeId element, std::string* error = nullptr);
    TypeId FunctionOf(TypeId returnType, const std::vector<TypeId>& parameters);
    TypeId CoroutineOf(TypeId function);

    // 구조체·호스트 객체의 이름을 먼저 등록한다. 구조체의 필드는 한 번만 확정한다.
    TypeId DeclareStruct(const std::string& qualifiedName);
    bool HasEnums() const { return hasEnums_; }
    TypeId DeclareEnum(const std::string& qualifiedName);
    TypeId ImportEnum(const std::shared_ptr<const PreparedEnum>& definition);
    bool DefineEnumMembers(TypeId id, const std::vector<EnumMember>& members, std::string* error = nullptr);
    const EnumMember* FindEnumMember(TypeId id, const std::string& name) const;
    const EnumMember* FindEnumMember(TypeId id, std::int64_t value) const;
    TypeId DeclareNative(const std::string& qualifiedName, TypeId base = InvalidType);
    TypeId NativeBase(TypeId type) const;
    bool IsNativeSubtype(TypeId actual, TypeId expected) const;
    TypeId DeclareBuiltinObject(const std::string& qualifiedName);
    bool DeclareJobTypes();
    bool DefineStructFields(TypeId structure, const std::vector<StructField>& fields, std::string* error = nullptr);
    // 성공한 정의의 필드 주소·순서는 레지스트리 수명 동안 유지된다. 실패한 조회는 인덱스도 무효화한다.
    const StructField* FindStructField(TypeId structure, const std::string& name, std::size_t* index = nullptr) const;
    // 정의가 끝난 구조체 필드에 선언된 기본값을 붙인다. 이름과 타입은 바뀌지 않는다.
    bool SetStructFieldDefault(TypeId structure, std::size_t index, const StructField& value, std::string* error = nullptr);

private:
    struct Key
    {
        TypeKind kind;
        std::vector<TypeId> arguments;
        std::string name;
        bool operator<(const Key& other) const;
    };

    friend class HostSchema;
    // 호스트에서 이미 완성한 타입은 공유하고, 스크립트가 추가하는 타입만 따로 소유한다.
    std::shared_ptr<const std::deque<TypeDesc>> prefix_;
    std::deque<TypeDesc> types_;
    void ShareTypes();
    TypeDesc& MutableType(TypeId id);
    bool hasEnums_ = false;
    std::map<Key, TypeId> interned_;
    std::map<std::string, TypeId> names_;
    // names_ 와 같은 내용의 조회용 표. 이름 조회가 식별자마다 일어나므로 해시로 찾는다.
    std::unordered_map<std::string, TypeId> nameIndex_;
    std::map<std::string, std::string> diagnosticNames_;

    std::string FormatName(TypeId id, bool diagnostic) const;
    TypeId Intern(TypeKind kind, const std::vector<TypeId>& arguments, const std::string& name);
    TypeId Unary(TypeKind kind, TypeId element);
    TypeId DeclareNominal(TypeKind kind, const std::string& qualifiedName);
    bool ContainsStructValue(TypeId value, TypeId structure) const;
};

}
