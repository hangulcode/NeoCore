#pragma once
#include "NeoCoreGC.h"
#include "NeoCoreTypes.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "NeoCoreProfile.h"

namespace NeoCore { struct JitStats; struct StaticCompileResult; struct ModuleBundle; class TypeRegistry; enum class TypeKind : std::uint8_t; }

namespace NeoScript
{
class CallContext;
class StringView;
class IRuntime;
class Invocation;
struct ProgramHandle;
struct CollectionLayout;
struct InstanceHandle;
struct JsonDecodeTarget;
struct Error;
}

// 정적 검사와 호스트 스키마 연결을 통과한 NeoCore 호출만 쓰는 내부 브리지다.
// 기존 공개 인자 접근자의 동적 변환은 수행하지 않으므로 호출자가 정확한 타입을 보장한다.
namespace NeoCoreBackend
{
void SetDeferredDestruction(NeoScript::IRuntime& runtime, bool enabled);
NeoCore::FrameCollectionStats CollectForFrame(NeoScript::IRuntime& runtime, std::uint32_t availableMicros);
void CollectAtSafePoint(NeoScript::IRuntime& runtime) noexcept;
NeoCore::CollectionStats ReadCollectionStats(NeoScript::IRuntime& runtime);
bool PrepareJit(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program, std::string& error);
NeoCore::JitStats ReadJitStats(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program);
NeoCore::ObjectStats ReadObjectStats(NeoScript::IRuntime& runtime);
// 호스트가 보관하는 값은 프로그램 수명을 붙들며 VM 참조를 독립적으로 소유한다.
// 공개 정적 서명 검사는 이 내부 브리지에 들어오기 전에 끝나야 한다.
// 호스트와 JSON이 쓰는 타입만 저장한다. 타입 번호와 배치의 수명은 프로그램에 묶인다.
struct ValueDomain
{
    std::vector<std::shared_ptr<const NeoScript::CollectionLayout>> layouts;
    std::vector<std::uint8_t> cycleTypes;
    const NeoScript::CollectionLayout& Layout(const NeoCore::TypeRegistry& types, std::uint32_t type);
};
struct OwnedValue;
struct ValueAccess;
typedef std::shared_ptr<OwnedValue> ValuePtr;
enum class ValueKind { Null, Int, Float, Bool, String, Vector2, Vector3, Vector4, List, Map, Set, Array, Function, Object };
enum class ArrayStorage { Bool, Int64, Float64, Vector2, Vector3, Vector4, Quaternion, Int32, Float32 };
struct ValueData
{
    ValueKind kind = ValueKind::Null;
    std::int64_t integer = 0;
    double number = 0;
    std::string text;
    float vector[4] = {};
};
// 인스턴스가 스크립트를 실행하는 중이면 그 자리의 오류로 끝낸다. 실행 중이 아니면 아무 일도 하지 않는다.
void FailRunning(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, const std::string& message);
bool AppendNull(NeoScript::Invocation& invocation);
bool AppendValue(NeoScript::Invocation& invocation, const ValuePtr& value);
bool CanPassValue(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, const ValuePtr& value);
ValuePtr CaptureArgument(const NeoScript::CallContext& context, std::size_t index, const std::shared_ptr<void>& lifetime);
ValuePtr CaptureResult(const NeoScript::Invocation& invocation, const std::shared_ptr<void>& lifetime);
bool ReturnValue(NeoScript::CallContext& context, const ValuePtr& value);
ValuePtr MakeValue(NeoScript::IRuntime& runtime, const ValueData& data, const std::shared_ptr<void>& lifetime);
ValuePtr MakeArray(NeoScript::IRuntime& runtime, ArrayStorage storage, const std::shared_ptr<void>& lifetime);
ValuePtr MakeTypedCollection(NeoScript::IRuntime& runtime, ValueKind kind, const std::shared_ptr<ValueDomain>& domain,
    const NeoCore::TypeRegistry& types, std::uint32_t type);
bool ReadValue(const ValuePtr& value, ValueData& data);
std::size_t ValueSize(const ValuePtr& value);
ValuePtr ValueAt(const ValuePtr& value, std::size_t index);
ValuePtr ValueKeyAt(const ValuePtr& value, std::size_t index);
ValuePtr ValueFind(const ValuePtr& value, const ValuePtr& key);
bool SnapshotMap(const ValuePtr& value, std::vector<std::pair<ValuePtr, ValuePtr>>& entries);
bool ValueSet(const ValuePtr& value, std::size_t index, const ValuePtr& element);
bool ValuePut(const ValuePtr& value, const ValuePtr& key, const ValuePtr& element);
bool ValueAppend(const ValuePtr& value, const ValuePtr& element);
bool ValueResize(const ValuePtr& value, std::size_t count);
// 타입과 범위를 먼저 검사한다. Vector3 버퍼는 각 원소가 XYZ와 0으로 이루어진 네 칸이다.
bool ReadArrayBuffer(const ValuePtr& value, ArrayStorage storage, std::size_t offset, void* target, std::size_t count);
bool WriteArrayBuffer(const ValuePtr& value, ArrayStorage storage, std::size_t offset, const void* source, std::size_t count);
bool ValueReserve(const ValuePtr& value, std::size_t capacity);
bool ValueRemoveAt(const ValuePtr& value, std::size_t index);
bool ValueRemove(const ValuePtr& value, const ValuePtr& key);
bool ValueContains(const ValuePtr& value, const ValuePtr& key);
bool ValueClear(const ValuePtr& value);
ValuePtr CloneCollection(const ValuePtr& source);
bool ValueSameStorage(const ValuePtr& left, const ValuePtr& right);
NeoScript::Invocation CallFunction(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, const ValuePtr& value);
ValuePtr FindFunction(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program,
    const std::string& name, const std::shared_ptr<void>& lifetime);
ValuePtr ReadGlobal(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, const std::string& name, const std::shared_ptr<void>& lifetime);
bool WriteGlobal(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, const std::string& name, const ValuePtr& value);
bool EncodeJson(const ValuePtr& value, const NeoCore::TypeRegistry& types, NeoCore::TypeId type, bool sortKeys, std::string& text, std::string& error, std::vector<std::string>& warnings);
bool ReturnDecodedJson(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance,
    NeoScript::CallContext& context, NeoScript::StringView text, const NeoScript::JsonDecodeTarget& target, std::string& error);
ValuePtr DecodeJson(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance,
    NeoScript::StringView text, bool strictIntegers, const NeoScript::JsonDecodeTarget& target, const std::shared_ptr<void>& lifetime,
    std::string& error, std::vector<std::string>& warnings);
// 참조를 포함하지 않는 인자의 호출별 복사본이다. VM 슬롯은 함수 밖으로 내보내지 않는다.
struct HostValue
{
    std::int64_t integer;
    double number;
    bool boolean;
    bool null;
    float vector[4];
};
void ReadHostValues(const NeoScript::CallContext& context, const NeoCore::TypeKind* kinds, std::size_t count, HostValue* out);
std::int64_t ReadInt(const NeoScript::CallContext& context, std::size_t index);
double ReadFloat(const NeoScript::CallContext& context, std::size_t index);
bool ReadBool(const NeoScript::CallContext& context, std::size_t index);
// 재진입으로 원래 인자 슬롯이 달라져도 문자열이 살아 있도록 소유 복사본을 돌려준다.
std::string ReadString(const NeoScript::CallContext& context, std::size_t index);
// 벡터 인자는 재진입과 COW 수정에 영향받지 않는 성분 스냅샷으로 복사한다.
void ReadVector(const NeoScript::CallContext& context, std::size_t index, float out[4]);
bool IsNull(const NeoScript::CallContext& context, std::size_t index);
// 콜백 안의 중첩 호출이 거부되거나 실패해 이 호출도 끝나기로 정해졌으면 true다. 결과와 Out 값을 쓰기 전에 확인한다.
bool IsCallEnded(const NeoScript::CallContext& context);
// 인스턴스 생성 전에 디버그 정보의 파일 번호가 가리키는 소스 이름과 파일별 디버그 전역을 프로그램에 연결한다.
// 컴파일된 이름과 모듈의 원본 이름을 연결해 스냅샷을 만들기 전에 가려진 선언을 제외한다.
bool BindDebugSources(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program,
    const NeoCore::StaticCompileResult& checked, const NeoCore::ModuleBundle& bundle);
// 공개 서명과 구조체 목록의 필드 배치를 검사하고 전역 셀 사용 여부를 복원한다.
bool ValidateImageContracts(NeoScript::IRuntime& runtime, NeoScript::ProgramHandle program, NeoCore::StaticCompileResult& checked,
    std::string& error);
// NeoCore 인스턴스의 sleep을 실행 제한과 무관하게 협력적 대기로 설정한다.
class JobFactory;
bool ConfigureInstance(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, JobFactory* jobs,
    const std::atomic<bool>* jobStop = nullptr);
// 전역 코드처럼 Invocation이 없는 실행에서도 이미 저장된 오류 위치를 읽는다. 오류를 소비하지 않는다.
bool ReadLastCallError(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, NeoScript::Error& error);
bool ConfigureProfile(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance, bool enabled, bool reset);
NeoCore::ProfileSnapshot ReadProfile(NeoScript::IRuntime& runtime, NeoScript::InstanceHandle instance);
class ProfileHostScope {
public:
    ProfileHostScope(const NeoScript::CallContext& context, const std::string& name);
    ~ProfileHostScope();
    ProfileHostScope(const ProfileHostScope&) = delete;
    ProfileHostScope& operator=(const ProfileHostScope&) = delete;
private:
    void* worker_;
};
}
