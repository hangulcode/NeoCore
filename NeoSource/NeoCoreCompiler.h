#pragma once

#include "NeoCoreTypes.h"
#include "NeoCoreIR.h"
#include "NeoCoreDiagnostics.h"
#include <string>
#include <functional>
#include <memory>
#include <cstring>
#include <unordered_map>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace NeoCore
{

class HostSchema;
struct ModuleBundle;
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
    // 스크립트에 공개한 값과 달리 VM 슬롯에는 공유 셀이 들어갈 수 있다.
    bool boxed = false;
};

struct StaticDeclaration
{
    std::string name;
    std::string type;
    std::vector<std::string> parameters;
    std::size_t offset = 0;
    bool function = false;
    std::size_t declarationStart = std::string::npos;
};

const char* ScriptEncodingError(const std::string& source, int& line, int& column);
// 단독 CR만 LF로 바꿔 토큰과 원본의 바이트 위치를 같게 유지한다. 필요할 때만 storage를 쓴다.
const std::string& NormalizeScriptNewlines(const std::string& source, std::string& storage);
void CollectStaticDeclarations(const std::string& source, std::vector<StaticDeclaration>& declarations);

// 한 요청의 자동 완성, 호버, 인자 안내가 같은 어휘 문맥과 변수 범위를 사용한다.
struct StaticEditorVariable
{
    std::string type;
    std::string methodOwner;
    std::uint32_t excludedApiFlags = 0;
};

struct ModuleEnumHints;
struct StaticEditorInputs
{
    // 같은 포인터가 가리키는 스키마나 모듈 정보를 갱신할 때 증가시킨다.
    std::uint64_t revision = 0;
    const HostSchema* host = nullptr;
    const ScriptHostCompileConfig* scriptHost = nullptr;
    const ModuleEnumHints* modules = nullptr;
    const std::map<std::string, std::vector<std::string>>* predefinedEnums = nullptr;
};

// 요청한 선언 바로 위의 한 줄만 읽는다. start는 분석 당시 원본의 바이트 위치다.
std::string EditorFunctionDescription(const std::string& source, std::size_t start);

// 후보 종류의 값은 LSP CompletionItemKind와 같다. 내장 설명은 정적 문자열이다.
struct StaticEditorItem
{
    enum Kind { Function = 3, Field = 5, Variable = 6, Module = 9, Property = 10,
        Enum = 13, Keyword = 14, EnumMember = 20, Struct = 22, Event = 23 };
    Kind kind = Function;
    std::string name, detail;
    std::vector<std::string> parameters;
    const char* description = nullptr;
    std::uint32_t hostBinding = 0;
    std::size_t declarationStart = std::string::npos;
    std::string moduleName; // 빈 값이면 현재 문서, 아니면 별칭을 풀어낸 import 이름
};

struct StaticEditorContext
{
    std::vector<StaticDeclaration> declarations;
    std::map<std::string, StaticEditorVariable> variables;
    // 멤버 이름 직전까지의 토큰 수로 호출, 색인, 필드 접근의 수신자를 구분한다.
    std::map<std::size_t, StaticEditorVariable> receivers;
    // 이벤트 이름은 따옴표 안의 소스 철자를 그대로 교체한다.
    std::string identifier, prefix;
    bool eventName = false;
    std::vector<std::string> words;
    std::vector<StaticEditorItem> candidates;
    std::string hover;
    StaticEditorItem signature;
    int activeParameter = 0;
};
bool AnalyzeStaticEditor(const std::string& source, std::size_t cursor, const std::set<std::string>& predefinedTypes,
    bool signatureHelp, StaticEditorContext& context,
    const std::map<std::string, std::string>& importedResults = {}, const StaticEditorInputs& inputs = {});

// 위치는 원본 UTF-8 바이트 단위의 반열린 구간이다. 빈 파일 이름은 요청한 문서다.
struct StaticEditorLocation
{
    std::string sourceName;
    std::size_t begin = 0, end = 0;
};

// 종류 값은 LSP SymbolKind와 같다. 이름은 nameBegin에서 시작하고 begin과 end는 선언 전체를 감싼다.
struct StaticEditorSymbol
{
    enum Kind { Field = 8, Enum = 10, Function = 12, Variable = 13, Constant = 14, EnumMember = 22, Struct = 23 };
    Kind kind = Variable;
    std::string name;
    std::size_t begin = 0, nameBegin = 0, end = 0;
    std::vector<StaticEditorSymbol> children;
};

struct StaticEditorStats
{
    std::size_t fullParses = 0, treeReuses = 0, prefixReuses = 0;
};

// 문서 하나를 한 프로젝트에서만 사용한다. 위치는 원본 UTF-8 바이트, 변경 구간은 [begin, end)다.
class StaticEditorDocument
{
public:
    StaticEditorDocument();
    ~StaticEditorDocument();
    void Open(std::string source, std::int64_t version);
    bool Change(std::size_t begin, std::size_t end, const std::string& replacement, std::int64_t version,
        bool* memberEdit = nullptr);
    bool Analyze(std::size_t cursor, bool signatureHelp, StaticEditorContext& context,
        const StaticEditorInputs& inputs = {});
    bool Definition(std::size_t cursor, StaticEditorLocation& result, const StaticEditorInputs& inputs = {});
    // 반환한 목록은 문서나 분석 환경이 바뀌기 전까지만 유효하다.
    const std::vector<StaticEditorSymbol>& DocumentSymbols(const StaticEditorInputs& inputs = {});
    void Invalidate();
    const std::string& Text() const;
    std::int64_t Version() const;
    StaticEditorStats Stats() const;
private:
    struct State;
    std::unique_ptr<State> state_;
};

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
// 이름 표의 열쇠. 가리키는 글자는 표보다 오래 사는 문자열(모듈 소스, 보존 이름 저장소)에 있다.
struct NameRef
{
    const char* data;
    std::size_t size;
};
struct NameHash
{
    std::size_t operator()(const NameRef& name) const
    {
        std::size_t hash = static_cast<std::size_t>(1469598103934665603ull);
        for (std::size_t i = 0; i < name.size; ++i)
            hash = (hash ^ static_cast<unsigned char>(name.data[i])) * static_cast<std::size_t>(1099511628211ull);
        return hash;
    }
};
struct NameEqual
{
    bool operator()(const NameRef& a, const NameRef& b) const { return a.size == b.size && std::memcmp(a.data, b.data, a.size) == 0; }
};

struct CompileEnum;
class StaticDefineTable
{
public:
    struct Symbol
    {
        // 부호가 있는 수는 괄호까지 여러 토큰이다. 저장 문자열 안의 구간만 기록한다.
        struct Part { std::size_t begin, end; bool identifier; };
        std::string literal;
        std::vector<Part> parts;
        std::shared_ptr<const PreparedEnum> enumeration;
    };
    StaticDefineTable() = default;
    StaticDefineTable(const StaticDefineTable&) = delete;
    StaticDefineTable& operator=(const StaticDefineTable&) = delete;
    bool Prepare(const std::vector<CompileDefine>& defines, std::string& error, int& line, int& column,
        const std::vector<CompileEnum>* enums = nullptr);
    bool Expand(const std::string& source, std::vector<StaticDefineReplacement>& replacements,
        std::string& error, int& line, int& column) const;
    const Symbol* Find(const char* text, std::size_t size) const;
    bool Empty() const { return entries_.empty(); }

private:
    StaticDefineTable& operator=(StaticDefineTable&&) = default;
    // 색인 키는 names_의 저장소를 빌린다. 등록 전에 전체 크기를 확보한다.
    std::vector<std::string> names_;
    std::unordered_map<NameRef, Symbol, NameHash, NameEqual> entries_;
    bool firstCharacters_[256] = {};
    std::size_t shortest_ = static_cast<std::size_t>(-1), longest_ = 0;
};
bool ExpandStaticDefines(const std::string& source, const std::vector<CompileDefine>& defines,
    std::vector<StaticDefineReplacement>& replacements, std::string& error, int& line, int& column);
// BundleModules에서 원본마다 검사한 입력은 병합 후 다시 검사하지 않는다.
bool CompileBundledSource(const ModuleBundle& bundle, StaticCompileResult& result, const HostSchema* hostSchema,
    std::size_t diagnosticLimit, const ScriptHostCompileConfig* scriptHost,
    const std::function<bool(int)>& implementationSource, std::vector<CompileDiagnostic>* unusedWarnings = nullptr,
    bool streamBodies = false, bool includeDebugInfo = true);
bool CompileStaticSource(const std::string& source, StaticCompileResult& result, const HostSchema* hostSchema = nullptr,
    const std::vector<CompileDefine>* defines = nullptr, std::size_t diagnosticLimit = 100,
    const ScriptHostCompileConfig* scriptHost = nullptr,
    const std::function<bool(int)>& implementationSource = std::function<bool(int)>(),
    const std::map<std::string, std::string>* diagnosticNames = nullptr,
    std::vector<CompileDiagnostic>* unusedWarnings = nullptr,
    const std::vector<std::shared_ptr<const PreparedEnum>>* usedEnums = nullptr, bool streamBodies = false,
    bool includeDebugInfo = true);

}
