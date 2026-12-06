#pragma once

#include "NeoCoreTypes.h"
#include "NeoCoreIR.h"
#include "NeoCoreDiagnostics.h"
#include <string>
#include <functional>
#include <map>
#include <utility>
#include <vector>

namespace NeoCore
{

std::string QuotedLiteral(const std::string& text);

class HostSchema;
struct ScriptHostCompileConfig;

struct StaticFunctionSignature
{
    std::string name;
    TypeId returnType = InvalidType;
    std::vector<TypeId> parameterTypes;
    bool exported = false;
};

struct StaticDebugSymbol
{
    std::string backendName;
    std::string name;
    TypeId type = InvalidType;
    bool boxed = false;
};

struct StaticGlobalSignature
{
    std::string name;
    TypeId type = InvalidType;
    bool exported = false;
};

struct StaticDeclaration
{
    std::string name;
    std::string type;
    std::vector<std::string> parameters;
    std::size_t offset = 0;
    bool function = false;
};

// 단독 CR만 LF로 바꿔 토큰과 원본의 바이트 위치를 같게 유지한다. 필요할 때만 storage를 쓴다.
const std::string& NormalizeScriptNewlines(const std::string& source, std::string& storage);
// 시그니처 도움말은 입력 중인 식의 완성된 토큰까지 읽는다. 리터럴 본문은 복사하지 않는다.
void CollectEditorTokens(const std::string& source, std::vector<std::string>& words);
// 바이트 위치가 문자열이나 주석 안에 있으면 식별자처럼 보여도 false다.
bool IsStaticIdentifierAt(const std::string& source, std::size_t offset);
// 커서가 속한 구문 범위에서 사용할 수 있는 변수의 선언 타입을 찾는다.
std::string FindStaticVariableType(const std::string& source, std::size_t cursor, const std::string& name);
void CollectStaticDeclarations(const std::string& source, std::vector<StaticDeclaration>& declarations);

struct StaticCompileResult
{
    bool success = false;
    std::string loweredSource;
    // 타입 전용 내부 호출은 이 접두사를 허용한 백엔드 컴파일에서만 명령으로 바뀐다.
    std::string backendIntrinsicPrefix;
    // 숫자 식은 문자열 대신 타입·심볼·원본 위치를 가진 IR로 백엔드에 전달한다.
    TypedIR typedIR;
    // 호스트 멤버는 컴파일 때 바인딩 번호로 확정하고 비공개 호출 객체로 내린다.
    std::string hostPrefix;
    // 생성 코드의 원본 행 매핑이다. 0행은 사용자 호출 위치를 따라가야 하는 공통 도우미를 뜻한다.
    std::vector<std::pair<int, int>> hostWriteSourceLines;
    std::string errorMessage;
    int errorLine = 0;
    int errorColumn = 0;
    std::vector<CompileDiagnostic> diagnostics;
    bool diagnosticsTruncated = false;
    TypeRegistry types;
    std::vector<StaticFunctionSignature> functions;
    std::vector<StaticDebugSymbol> debugSymbols;
    std::vector<StaticGlobalSignature> globals;
};

// 타입 검사한 숫자 식은 IR로, 아직 이관하지 않은 문장과 식은 줄 수를 보존한 골격으로 내린다.
// IR은 원본 위치를 보존한다. 기존 경로의 변환 식 때문에 백엔드 열 위치는 달라질 수 있다.
struct CompileDefine;
struct StaticDefineReplacement
{
    std::size_t begin = 0, end = 0;
    std::string text;
};
// 컴파일 한 번에서 공유하는 호스트 define 표. 치환 위치와 오류 좌표는 소스별로 만든다.
class StaticDefineTable
{
public:
    bool Prepare(const std::vector<CompileDefine>& defines, std::string& error, int& line, int& column);
    bool Expand(const std::string& source, std::vector<StaticDefineReplacement>& replacements,
        std::string& error, int& line, int& column) const;
    // 식별자 글자가 define 이름이면 치환할 리터럴을, 아니면 nullptr 를 돌려준다. 이미 토큰을 가진 호출자가 쓴다.
    const std::string* Find(const char* text, std::size_t size) const;
    bool Empty() const { return literals_.empty(); }

private:
    std::map<std::string, std::string> literals_;
    bool firstCharacters_[256] = {};
    std::size_t shortest_ = static_cast<std::size_t>(-1), longest_ = 0;
};
bool ExpandStaticDefines(const std::string& source, const std::vector<CompileDefine>& defines,
    std::vector<StaticDefineReplacement>& replacements, std::string& error, int& line, int& column);
bool CompileStaticSource(const std::string& source, StaticCompileResult& result, const HostSchema* hostSchema = nullptr,
    const std::vector<CompileDefine>* defines = nullptr, std::size_t diagnosticLimit = 100,
    const ScriptHostCompileConfig* scriptHost = nullptr,
    const std::function<bool(int)>& implementationSource = std::function<bool(int)>(),
    const std::map<std::string, std::string>* diagnosticNames = nullptr,
    std::vector<CompileDiagnostic>* unusedWarnings = nullptr);

}
