#pragma once

#include "NeoCoreApi.h"

namespace NeoCore
{

typedef std::uint32_t HostBindingId;
static const HostBindingId InvalidHostBinding = 0;

enum class HostBindingKind : std::uint8_t
{
    Method,
    Getter,
    Setter
};

struct HostBinding
{
    HostBindingId id = InvalidHostBinding;
    TypeId ownerType = InvalidType;
    std::string name;
    HostBindingKind kind = HostBindingKind::Method;
    TypeId returnType = InvalidType;
    std::vector<TypeId> parameters;
    // 매개변수 이름과 방향. 비어 있으면 이름이 없고 모두 In 이다. 내장 API 의 선언과 같은 서명 모델이다.
    std::vector<std::string> parameterNames;
    std::vector<ApiParameterMode> parameterModes;
    // 마지막 N개 입력 매개변수의 상수 기본값 식. 실행 콜백에는 전체 인자가 전달된다.
    std::vector<std::string> parameterDefaults;
    // 정수 ABI를 쓰는 사전 열거형 입력. 목록이 비었거나 해당 칸이 비었으면 일반 인자다.
    std::vector<std::string> parameterEnums;
    // 비어 있지 않으면 이 이름의 이벤트 등록에만 사용하는 메서드다.
    std::string eventName;
};

struct HostProperty
{
    std::string name;
    TypeId type = InvalidType;
    HostBindingId getter = InvalidHostBinding;
    HostBindingId setter = InvalidHostBinding;
};

struct HostGlobal
{
    std::string name;
    TypeId type = InvalidType;
};

// 스키마에는 컴파일 계약만 저장한다. 실행 중 객체 주소와 콜백은 별도로 연결한다.
class HostSchema
{
public:
    TypeRegistry& Types() { return types_; }
    const TypeRegistry& Types() const { return types_; }

    TypeId AddObject(const std::string& name, TypeId base = InvalidType);
    bool Prepare(std::string& error);
    bool IsPrepared() const { return index_ != nullptr; }
    TypeId AddStruct(const std::string& name);
    bool DefineStruct(TypeId type, const std::vector<StructField>& fields);
    HostBindingId AddMethod(TypeId owner, const std::string& name, TypeId result,
        const std::vector<TypeId>& parameters);
    // 매개변수 이름과 방향을 함께 등록한다. 두 목록은 비우거나 parameters 와 길이가 같아야 한다.
    // Out 매개변수는 호출 뒤 스크립트 변수에 값을 되돌려 쓴다(HostCall::Out*). 쓰지 않으면 변수는 그대로다.
    HostBindingId AddMethod(TypeId owner, const std::string& name, TypeId result,
        const std::vector<TypeId>& parameters, const std::vector<std::string>& parameterNames,
        const std::vector<ApiParameterMode>& parameterModes = std::vector<ApiParameterMode>());
    // 마지막 N개 In 인자의 기본값을 검증·등록한다. 실패하면 기존 기본값을 유지한다. 빈 목록은 해제한다.
    bool SetMethodDefaults(HostBindingId method, const std::vector<std::string>& defaults);
    bool SetMethodEnumParameter(HostBindingId method, std::size_t index, const std::string& name);
    bool HasMethodEnumParameter(const std::string& name) const;
    HostBindingId AddEvent(TypeId owner, const std::string& eventName, TypeId callbackType,
        const std::string& registrationMethod = "AddEvent");
    bool AddProperty(TypeId owner, const std::string& name, TypeId type,
        bool readable = true, bool writable = true);
    bool AddGlobal(const std::string& name, TypeId nativeOrNullable);

    const HostBinding* FindMethod(TypeId owner, const std::string& name) const;
    const HostBinding* FindEvent(TypeId owner, const std::string& registrationMethod,
        const std::string& eventName) const;
    const HostProperty* FindProperty(TypeId owner, const std::string& name) const;
    const HostGlobal* FindGlobal(const std::string& name) const;
    const HostBinding* FindBinding(HostBindingId id) const;

    // 바인딩 번호는 1부터 시작하며 Bindings()[id - 1]에 대응한다.
    const std::vector<HostBinding>& Bindings() const { return bindings_; }
    const std::vector<HostGlobal>& Globals() const { return globals_; }
    const std::string& LastError() const { return lastError_; }
    // 등록 중에도 호출할 수 있으므로 아직 필드를 정의하지 않은 구조체는 허용한다.
    bool Validate(std::string& error) const;

private:
    friend struct HostSchemaDocument;
    bool CheckStructDefinitions(std::string& error) const;
    bool ValidateDeclarations(std::string& error) const;
    // 등록 중에는 각 타입의 직접 선언만 색인한다. 스키마를 복사한 뒤 새 멤버를
    // 추가할 때는 그 타입의 표만 분리한다. 모든 참조는 번호나 첨자로 보관한다.
    struct Lookup
    {
        std::unordered_map<std::string, HostBindingId> methods, events;
        std::unordered_map<std::string, std::pair<std::size_t, std::size_t>> properties;
    };
    struct Object
    {
        TypeId type = InvalidType;
        std::string name;
        std::vector<HostProperty> properties;
        std::vector<HostBindingId> methodIds;
        std::shared_ptr<Lookup> declared = std::make_shared<Lookup>();
        Lookup& Edit()
        {
            if (declared.use_count() != 1) declared = std::make_shared<Lookup>(*declared);
            return *declared;
        }
    };
    typedef std::unordered_map<TypeId, std::shared_ptr<const Lookup>> MemberIndex;
    bool BuildMemberIndex(MemberIndex& index, std::string& error) const;
    std::shared_ptr<const MemberIndex> index_;
    std::unordered_map<TypeId, std::size_t> objectIndices_;
    std::unordered_map<std::string, std::size_t> globalIndices_;
    const Lookup* Members(TypeId owner) const;
    void AppendMethod(const HostBinding& binding);
    TypeRegistry types_;
    std::vector<Object> objects_;
    std::vector<HostBinding> bindings_;
    // 이전 형식의 열거형 입력이 있는 메서드만 기록한다. 바인딩 배열이 옮겨져도 번호는 유지된다.
    std::vector<HostBindingId> enumParameterMethods_;
    std::vector<HostGlobal> globals_;
    mutable std::string lastError_;

    const Object* FindObject(TypeId type) const;
    Object* FindObject(TypeId type);
    bool IsNameAllowed(const std::string& name) const;
    bool IsSupportedType(TypeId type, bool allowVoid) const;
    bool CheckMember(TypeId owner, const std::string& name);
    bool CheckBindingCapacity(std::size_t additional);
    bool Fail(const std::string& message) const;
};

}
