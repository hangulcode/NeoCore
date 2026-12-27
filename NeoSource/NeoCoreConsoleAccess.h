#pragma once

#include "NeoCore.h"

namespace NeoCore
{
// DAP 콘솔은 줄바꿈과 NUL을 포함한 print 원문을 받는다. 공개 로그 처리기와 별개다.
// 실행 전에만 설치하고 모든 워커를 닫은 뒤 해제한다. 여러 워커가 동시에 호출할 수 있다.
using ConsoleWriter = void (*)(void* context, const char* bytes, std::size_t length);
void SetConsoleWriter(ConsoleWriter writer, void* context);

// 콘솔 구현 전용 진입점이다. 공개 CompileOptions와 일반 Runtime::Compile에는 예외를 노출하지 않는다.
struct ConsoleCompileAccess
{
    static std::unique_ptr<Program> Compile(const std::string& source, const HostBindings* bindings,
        Error& error, const std::string& sourceName, bool debug, const CompileOptions& options,
        const std::string& entrySourceName);
    // 경고는 오류와 분리해서 반환한다. privateEntrySource가 없으면 일반 가시성을 유지한다.
    static std::unique_ptr<Program> Check(const std::string& source, const HostBindings* bindings,
        Error& error, const std::string& sourceName, bool debug, const CompileOptions& options,
        const std::string* privateEntrySource, std::vector<CompileDiagnostic>& unusedWarnings, bool warnUnused = true);
};
}
