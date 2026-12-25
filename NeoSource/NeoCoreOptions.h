#pragma once

#include "NeoHttp.h"
#include "NeoCoreTypes.h"
#include <memory>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace NeoCore
{
struct Error;
struct ScriptHostCompileConfig;
struct ModuleSource
{
    std::string source;
    std::string sourceName;
};
typedef std::function<bool(const std::string&, const std::string&, ModuleSource&, Error&)> ModuleLoader;
typedef std::function<std::string(const std::string& name, const std::string& importer)> ModuleCacheKey;

typedef NeoScript::HttpRequest HttpRequest;
typedef NeoScript::HttpResponse HttpResponse;
typedef NeoScript::IHttpTransport IHttpTransport;

enum class CompileDefineKind { Identifier, Int, Float, String, Bool, Null };
struct CompileDefine
{
    std::string name;
    CompileDefineKind kind = CompileDefineKind::Int;
    std::string text;
    CompileDefine() = default;
    CompileDefine(const std::string& defineName, CompileDefineKind defineKind, const std::string& literal)
        : name(defineName), kind(defineKind), text(literal) {}
};

struct CompileEnum
{
    std::string name;
    std::vector<EnumMember> members;
};

class StaticDefineTable;
using PredefinedSymbols = std::shared_ptr<const StaticDefineTable>;
// 검증이 끝난 불변 표를 여러 컴파일에 공유한다. 입력 목록은 호출 뒤 버려도 된다.
PredefinedSymbols PrepareSymbols(const std::vector<CompileDefine>& defines,
    const std::vector<CompileEnum>& enums, std::string& error);

// Post는 다른 스레드에 작업을 제출한다. 제출한 스레드에서 실행하거나 완료를 기다리지 않는다.
class IJobExecutor
{
public:
    virtual ~IJobExecutor() {}
    virtual unsigned Concurrency() const = 0;
    virtual void Post(std::function<void()> task) = 0;
};

struct CompileOptions
{
    ModuleLoader moduleLoader;
    std::shared_ptr<IJobExecutor> jobExecutor;
    std::shared_ptr<IHttpTransport> httpTransport;
    bool emitAsm = false;
    std::vector<CompileDefine> defines;
    std::size_t diagnosticLimit = 100;
    std::shared_ptr<const ScriptHostCompileConfig> scriptHost;
    // 한 번의 컴파일에서 같은 키는 같은 모듈을 뜻한다. 빈 키는 매번 로더로 확인한다.
    ModuleCacheKey moduleCacheKey;
    // 대량 컴파일용. 일회성 defines와 동시에 지정할 수 없다.
    PredefinedSymbols symbols;
};

// Run은 전역 코드에, Call은 요청한 함수에 적용한다. 생성·Reset의 전역 변수 초기화는 분할하지 않는다.
// 두 제한 중 먼저 도달한 쪽에서 Suspended를 반환한다. 네이티브 코드 실행 중에는 중단하지 않는다.
struct ExecutionLimits
{
    // -1은 무제한, 0은 첫 시간 검사에서 양보한다. Resume마다 같은 시간 제한으로 다시 측정한다.
    std::int32_t timeoutMs = -1;
    // 0은 호스트 명령 수 제한 없음. Resume은 이전 값을 이어받지 않고 새 예산을 받는다.
    std::uint32_t instructionBudget = 0;
};
}
