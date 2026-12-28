#include "NeoCoreModules.h"
#include "NeoStringLimits.h"

#include "NeoCoreCompiler.h"
#include "NeoCoreKeywords.h"
#include "NeoCoreApi.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace NeoCore
{
namespace
{

// 토큰 글자는 모듈 소스(또는 define 치환 문자열) 안의 구간을 가리킨다. 소유하지 않으므로 토큰마다 문자열을
// 복사하지 않는다. 가리키는 문자열은 Unit이 살아 있는 동안 바뀌지 않는다.
struct Token
{
    const char* text = "";
    std::size_t size = 0;
    std::size_t begin = 0, end = 0;
    int line = 1, column = 1;
    bool identifier = false;
    bool expanded = false;

    bool Is(const char* word) const
    {
        // 대부분의 비교는 첫 글자에서 갈린다. 길이는 첫 글자가 같을 때만 잰다.
        if (!size) return word[0] == '\0';
        if (text[0] != word[0]) return false;
        const std::size_t length = std::strlen(word);
        return length == size && std::memcmp(text, word, length) == 0;
    }
    std::string Text() const { return std::string(text, size); }
};

// 하나의 큰 파일에서도 토큰 배열을 늘리며 이전 배열 전체를 복사하지 않는다.
class ModuleTokens
{
    enum : std::size_t { Block = 1024 };
    std::vector<std::vector<Token>> blocks_;
    std::size_t size_ = 0;

public:
    void push_back(const Token& value, std::size_t sourceBytes)
    {
        if (size_ % Block == 0)
        {
            blocks_.emplace_back();
            // 작은 파일의 첫 블록은 원본 바이트 수까지만 미리 잡는다. define으로 늘어난 토큰은 필요할 때 추가한다.
            blocks_.back().reserve(size_ ? Block : std::min<std::size_t>(Block, sourceBytes));
        }
        blocks_.back().push_back(value);
        ++size_;
    }
    std::size_t size() const { return size_; }
    bool empty() const { return !size_; }
    const Token& operator[](std::size_t i) const { return blocks_[i / Block][i % Block]; }
    const Token& back() const { return blocks_.back().back(); }
    void clear() { blocks_.clear(); size_ = 0; }
};

struct Diagnostic
{
    Error error;
};

static void Fail(const std::string& sourceName, const Token& token, const std::string& message)
{
    Diagnostic failure;
    failure.error.sourceName = sourceName;
    failure.error.line = token.line;
    failure.error.column = token.column;
    failure.error.message = message;
    throw failure;
}

static bool IdentifierStart(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool IdentifierPart(unsigned char c)
{
    return IdentifierStart(c) || (c >= '0' && c <= '9');
}

static bool ReservedImportName(const std::string& name)
{
    return IsReserved(name) || name == "set" || name == "fn";
}

// ASCII 는 바로 가리고, 그 밖의 바이트는 C 라이브러리의 판정을 그대로 따른다.
static bool SpaceCharacter(unsigned char c)
{
    return c < 0x80 ? (c == ' ' || (c >= '\t' && c <= '\r')) : std::isspace(c) != 0;
}

// 한 번의 컴파일에서만 빌리는 표와 실제 참조한 열거형 목록이다.
struct ModuleSymbols
{
    const StaticDefineTable* table = nullptr;
    std::vector<std::shared_ptr<const PreparedEnum>>* used = nullptr;
    std::unordered_set<NameRef, NameHash, NameEqual>* preserved = nullptr;

    void UseEnum(const std::shared_ptr<const PreparedEnum>& type, const std::string& sourceName, const Token& at)
    {
        const std::string& name = type->Name();
        const auto entry = preserved->insert(NameRef{name.data(), name.size()});
        if (entry.second) used->push_back(type);
        // 같은 열거형의 재참조는 항상 같은 이름 저장소를 가리킨다. 호스트 이름과의 충돌은 첫 사용에서 보고한다.
        else if (entry.first->data != name.data())
            Fail(sourceName, at, "predefined enum conflicts with a host or reserved name: " + name);
    }
};

static void Tokenize(const std::string& source, const std::string& name, ModuleTokens& tokens,
    ModuleSymbols* symbols, bool recoverStrings)
{
    std::size_t at = source.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
    int line = 1, column = 1;
    const std::size_t size = source.size();
    const auto advance = [&]()
    {
        if (source[at++] == '\n') { ++line; column = 1; }
        else ++column;
    };
    // 두 글자 표식은 글자를 직접 본다(문자열 비교 호출을 글자마다 하지 않는다).
    const auto pairAt = [&](char a, char b) { return at + 1 < size && source[at] == a && source[at + 1] == b; };
    while (at < size)
    {
        if (SpaceCharacter(static_cast<unsigned char>(source[at]))) { advance(); continue; }
        if (pairAt('/', '/'))
        {
            // 주석 안에는 줄바꿈이 없다. 끝을 찾은 뒤 열을 한 번에 옮긴다.
            const char* const newline = static_cast<const char*>(std::memchr(source.data() + at, '\n', size - at));
            const std::size_t end = newline ? static_cast<std::size_t>(newline - source.data()) : size;
            column += static_cast<int>(end - at);
            at = end;
            continue;
        }
        Token token;
        token.begin = at; token.line = line; token.column = column;
        if (pairAt('/', '*'))
        {
            advance(); advance();
            while (at < size && !pairAt('*', '/')) advance();
            if (at == size) Fail(name, token, "unterminated block comment");
            advance(); advance();
            continue;
        }
        const unsigned char first = static_cast<unsigned char>(source[at]);
        if (IdentifierStart(first))
        {
            token.identifier = true;
            // 식별자에는 줄바꿈이 없다.
            std::size_t end = at + 1;
            while (end < size && IdentifierPart(static_cast<unsigned char>(source[end]))) ++end;
            column += static_cast<int>(end - at);
            at = end;
        }
        else if (first == '\'' || first == '"')
        {
            const char quote = source[at];
            advance();
            bool closed = false;
            while (at < source.size())
            {
                const char next = source[at];
                if (next == '\n' || next == '\r') break;
                advance();
                if (next == quote) { closed = true; break; }
                if (next == '\\' && at < source.size())
                {
                    if (source[at] == '\n' || source[at] == '\r') break;
                    advance();
                }
            }
            // 원래 진단을 보존한 편집기 재시도에서만 줄 끝을 임시 문자열 경계로 사용한다.
            if (!closed && !recoverStrings)
                Fail(name, token, at == size ? "unterminated string literal" : "a string literal cannot contain a raw newline");
        }
        else if (std::isdigit(first) || (first == '.' && at + 1 < source.size() && std::isdigit(static_cast<unsigned char>(source[at + 1]))))
        {
            if (source.compare(at, 2, "0x") == 0 || source.compare(at, 2, "0X") == 0)
            {
                advance(); advance();
                while (at < source.size() && std::isxdigit(static_cast<unsigned char>(source[at]))) advance();
            }
            else
            {
                while (at < source.size() && std::isdigit(static_cast<unsigned char>(source[at]))) advance();
                if (at < source.size() && source[at] == '.' && source.compare(at, 2, "..") != 0)
                {
                    advance();
                    while (at < source.size() && std::isdigit(static_cast<unsigned char>(source[at]))) advance();
                }
                if (at < source.size() && (source[at] == 'e' || source[at] == 'E'))
                {
                    advance();
                    if (at < source.size() && (source[at] == '+' || source[at] == '-')) advance();
                    while (at < source.size() && std::isdigit(static_cast<unsigned char>(source[at]))) advance();
                }
            }
        }
        else
        {
            const bool pair = source.compare(at, 2, "..") == 0 || source.compare(at, 2, "->") == 0;
            advance();
            if (pair) advance();
        }
        token.end = at;
        token.text = source.data() + token.begin;
        token.size = token.end - token.begin;
        // 기존 토큰 순회에서 조회한다. 미사용 이름은 복사하거나 별도 표에 옮기지 않는다.
        if (token.identifier && symbols)
        {
            const auto* entry = symbols->table->Find(token.text, token.size);
            if (entry && !entry->enumeration)
            {
                // 등록 때 읽은 토큰 구간을 사용한다. 치환한 글자는 다시 치환하지 않는다.
                for (const auto& part : entry->parts)
                {
                    Token value = token;
                    value.text = entry->literal.data() + part.begin;
                    value.size = part.end - part.begin;
                    value.identifier = part.identifier;
                    value.expanded = true;
                    if (part.end != entry->literal.size()) value.end = token.begin;
                    if (value.identifier)
                    {
                        const auto* target = symbols->table->Find(value.text, value.size);
                        if (target && target->enumeration) symbols->UseEnum(target->enumeration, name, token);
                    }
                    tokens.push_back(value, size);
                }
                continue;
            }
            if (entry && (tokens.empty() || !tokens.back().Is("."))) symbols->UseEnum(entry->enumeration, name, token);
        }
        tokens.push_back(token, size);
    }
}

struct Import
{
    std::string name, alias;
    std::size_t first = 0, last = 0;
    std::size_t target = std::string::npos;
    bool builtin = false;
};

// 토큰을 내보낼 때의 처리. 식별자 대부분이 모듈 접두사를 받으므로 토큰마다 치환 문자열을 만들어 두지 않고
// 종류만 적는다. 다른 모듈의 멤버로 바뀌는 드문 토큰만 문자열(Unit::memberNames)을 가진다.
enum TokenAction : unsigned char { KeepToken, DropToken, PrefixToken, MemberToken };

struct Unit
{
    ModuleSource input;
    // 같은 모듈을 다시 읽었을 때 바이트가 같은지는 원본으로 비교한다.
    std::string normalizedSource;
    const std::string& Source() const { return normalizedSource.empty() ? input.source : normalizedSource; }
    ModuleTokens tokens;
    std::vector<std::size_t> lineStarts;
    std::vector<Import> imports;
    std::unique_ptr<Diagnostic> editorError;
    std::map<std::string, bool> symbols;
    std::set<std::size_t> fieldNames, strippedExports;
    // 공개·비공개 타입 이름의 토큰 번호를 진단과 편집기에서 재사용한다.
    std::vector<std::size_t> typeNames;
    // 공개 선언과 필드의 타입 시작과 이름 위치를 편집기에서만 보관한다.
    std::vector<std::pair<std::size_t, std::size_t>> publicDeclarations;
    std::map<std::size_t, std::vector<std::pair<std::size_t, std::size_t>>> publicFields;
    std::vector<unsigned char> actions;
    std::map<std::size_t, std::string> memberNames;
    std::string prefix, diagnosticName;
    // 줄 표에 넣는 이 모듈의 이름. 내보낼 때 한 번 만들고 줄마다 나눠 쓴다.
    ModuleSourceName lineName;
    // 줄 찾기의 시작 위치. 한 모듈의 내보내기는 앞에서 뒤로 가므로 직전 줄부터 찾는다.
    mutable std::size_t lineCursor = 0;
    bool visiting = false, emitted = false;
    // 내장 모듈을 가져오지 않은 채 그 모듈의 이름(모듈 이름, 가져올 때 선언되는 타입 이름)을 자기 이름으로 쓰는
    // 자리. 이름마다 처음 나온 토큰 번호 하나를 적는다. 이 파일에서 그 이름은 보통 식별자다.
    std::vector<std::size_t> ownNames;

    bool Owns(const Token& token) const
    {
        for (std::size_t index : ownNames)
            if (tokens[index].size == token.size && std::memcmp(tokens[index].text, token.text, token.size) == 0) return true;
        return false;
    }
};

static bool At(const ModuleTokens& tokens, std::size_t index, const char* value)
{
    return index < tokens.size() && tokens[index].Is(value);
}

// 같은 파일에 값 이름 coroutine이 있어도 타입 표기는 바꾸지 않는다. 값 비교 coroutine < n 과 구분한다.
static bool IsCoroutineType(const ModuleTokens& tokens, std::size_t i)
{
    return At(tokens, i, "coroutine") && At(tokens, i + 1, "<") && At(tokens, i + 2, "fn") && At(tokens, i + 3, "(");
}

// 내장 모듈의 이름은 그 모듈을 가져온 파일에서만 내장 이름이다. 가져오지 않은 파일에서는 사용자 이름으로 본다.
// 모듈 이름(math, jobs 등)은 뒤에 '.' 없이 나오는 자리(선언·인자·대입)가 하나라도 있어야 한다. 가져오기를 빠뜨린
// jobs.open(...) 은 모든 자리에 '.'이 따르므로 오류로 남는다. coroutine<...> 은 가져오지 않아도 쓰는 타입 표기라서
// 세지 않는다. 모듈이 선언하는 타입 이름(JobPool 등)은 가져오지 않으면 타입이 아니므로 어느 자리든 사용자 이름이다.
static void FindOwnNames(Unit& unit)
{
    std::size_t nextImport = 0;
    for (std::size_t i = 0; i < unit.tokens.size(); ++i)
    {
        if (nextImport < unit.imports.size() && unit.imports[nextImport].first == i)
        {
            i = unit.imports[nextImport++].last;
            continue;
        }
        const Token& token = unit.tokens[i];
        if (!token.identifier) continue;
        const char* const module = CoreApiNameModule(token.text, token.size);
        if (!module || unit.fieldNames.count(i) || (i && At(unit.tokens, i - 1, ".")) || unit.Owns(token)) continue;
        if (token.Is(module) && (At(unit.tokens, i + 1, ".") || IsCoroutineType(unit.tokens, i))) continue;
        bool imported = false;
        for (const Import& import : unit.imports)
            if (import.builtin && import.name == module) { imported = true; break; }
        if (!imported) unit.ownNames.push_back(i);
    }
}

// 타입의 모양만 건너뛰며 지원 여부는 합친 소스의 타입 검사에서 결정한다.
static bool SkipType(const ModuleTokens& tokens, std::size_t& index, unsigned depth = 0)
{
    if (depth > 128 || index >= tokens.size() || !tokens[index].identifier) return false;
    const bool function = tokens[index++].Is("fn");
    // 다른 모듈의 공개 구조체·열거형은 alias.Type 으로 쓴다. 제네릭 인자와 함수 타입 안에서도 같은 규칙이다.
    if (!function && At(tokens, index, ".") && index + 1 < tokens.size() && tokens[index + 1].identifier) index += 2;
    if (function)
    {
        if (!At(tokens, index++, "(")) return false;
        if (!At(tokens, index, ")"))
        {
            for (;;)
            {
                if (!SkipType(tokens, index, depth + 1)) return false;
                if (!At(tokens, index, ",")) break;
                ++index;
            }
        }
        if (!At(tokens, index++, ")") || !At(tokens, index++, "->") || !SkipType(tokens, index, depth + 1)) return false;
    }
    else if (At(tokens, index, "<"))
    {
        ++index;
        for (;;)
        {
            if (!SkipType(tokens, index, depth + 1)) return false;
            if (!At(tokens, index, ",")) break;
            ++index;
        }
        if (!At(tokens, index++, ">")) return false;
    }
    // 잘못 쓴 타입 뒤의 '?'도 넘겨서 파서가 선언 위치에 오류를 보고하게 한다.
    if (At(tokens, index, "?")) ++index;
    return true;
}

static bool FindDeclarationName(const ModuleTokens& tokens, std::size_t& name, bool hasModifier)
{
    // 한 문장짜리 else 본문의 호출·대입을 타입과 이름으로 읽지 않는다.
    if (At(tokens, name, "else") || At(tokens, name, "return")) return false;
    if (!SkipType(tokens, name) || name >= tokens.size() || !tokens[name].identifier) return false;
    // 수식어가 없으면 문장 첫머리의 'ready ? Pick('도 조건식이다.
    if (!hasModifier && tokens[name - 1].Is("?")) return false;
    return At(tokens, name + 1, "(") || At(tokens, name + 1, "=") || At(tokens, name + 1, ";");
}

static void TokenizeUnit(Unit& unit, ModuleSymbols& symbols)
{
    Tokenize(NormalizeScriptNewlines(unit.input.source, unit.normalizedSource), unit.input.sourceName, unit.tokens,
        symbols.table ? &symbols : nullptr, unit.editorError != nullptr);
}

static void Analyze(Unit& unit, bool collectPublic)
{
    const std::string& source = unit.Source();
    unit.lineStarts.push_back(source.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0);
    for (std::size_t i = 0; i < source.size(); ++i)
        if (source[i] == '\n') unit.lineStarts.push_back(i + 1);
    const ModuleTokens& tokens = unit.tokens;
    int braces = 0, parentheses = 0, brackets = 0;
    bool enumBody = false;
    std::unordered_set<NameRef, NameHash, NameEqual> aliases;
    // 여는 괄호 글자와 그 토큰 위치.
    std::vector<std::pair<char, std::size_t>> delimiters;
    for (std::size_t i = 0; i < tokens.size(); ++i)
    {
        if (!braces && !parentheses && !brackets)
        {
            bool resumed = false;
            if (unit.editorError)
            {
                // 선언만 복구할 때는 함수 본문의 소괄호·대괄호 오류가 다음 선언의 범위를 바꾸지 않게 한다.
                // 중괄호도 덜 닫혔다면 파일 범위에서만 허용하는 다음 public 또는 import에서 다시 시작한다.
                if (i && tokens[i].Is("{") && tokens[i - 1].Is(")"))
                {
                    int depth = 1;
                    while (++i < tokens.size())
                    {
                        if (tokens[i].Is("{")) ++depth;
                        else if (tokens[i].Is("}") && --depth == 0) break;
                        else if (tokens[i].Is("public") || tokens[i].Is("import")) break;
                    }
                    if (i == tokens.size()) break;
                    if (!depth) continue;
                    // 마지막 줄의 미완성 문자열에 닫는 중괄호까지 들어갔을 수 있다.
                    resumed = true;
                }
                if (tokens[i].Is("}") || tokens[i].Is(")") || tokens[i].Is("]")) continue;
            }
            const bool statementStart = resumed || !i || tokens[i - 1].Is(";") || tokens[i - 1].Is("}");
            if (tokens[i].Is("import"))
            {
                if (!statementStart)
                    Fail(unit.input.sourceName, tokens[i], "import is only allowed at file scope");
                Import import;
                import.first = i;
                if (i + 2 >= tokens.size() || !tokens[i + 1].identifier)
                    Fail(unit.input.sourceName, tokens[i], "expected a module name after import");
                import.name = tokens[i + 1].Text();
                std::size_t end = i + 2;
                if (At(tokens, end, "as"))
                {
                    if (end + 1 >= tokens.size() || !tokens[end + 1].identifier)
                        Fail(unit.input.sourceName, tokens[end], "expected a module alias");
                    import.alias = tokens[end + 1].Text();
                    end += 2;
                }
                else import.alias = import.name;
                if (!At(tokens, end, ";")) Fail(unit.input.sourceName, tokens[i], "expected ';' after import");
                import.last = end;
                import.builtin = IsCoreApiModule(import.name);
                if (ReservedImportName(import.name))
                    Fail(unit.input.sourceName, tokens[i + 1], "'" + import.name + "' is reserved and cannot be used as a module name");
                if (end != i + 2 && ReservedImportName(import.alias))
                    Fail(unit.input.sourceName, tokens[end - 1], "'" + import.alias + "' is reserved and cannot be used as a module alias");
                if (import.builtin && end != i + 2)
                    Fail(unit.input.sourceName, tokens[i], "built-in module aliases are not supported");
                const Token& alias = tokens[end - 1];
                if (!aliases.insert(NameRef{alias.text, alias.size}).second && !import.builtin)
                    Fail(unit.input.sourceName, tokens[i], "duplicate module alias: " + import.alias);
                unit.imports.push_back(std::move(import));
                i = end;
                continue;
            }
            std::size_t name = i;
            bool publicSymbol = false, exported = false, constant = false;
            std::vector<std::size_t> exports;
            while (name < tokens.size())
            {
                const Token& modifier = tokens[name];
                const bool isPublic = modifier.Is("public"), isExport = !isPublic && modifier.Is("export");
                if (!isPublic && !isExport && !modifier.Is("const")) break;
                bool& seen = isPublic ? publicSymbol : isExport ? exported : constant;
                if (seen) Fail(unit.input.sourceName, tokens[name], "duplicate declaration modifier");
                seen = true;
                if (isExport) exports.push_back(name);
                ++name;
            }
            const bool hasModifier = name != i;
            if (hasModifier && !statementStart)
                Fail(unit.input.sourceName, tokens[i], "public, export and const are only allowed at file scope");
            const std::size_t typeBegin = name;
            if (exported && constant) Fail(unit.input.sourceName, tokens[i], "export const is not supported");
            if (At(tokens, name, "enum") && name + 2 < tokens.size() && tokens[name + 1].identifier && At(tokens, name + 2, "{"))
            {
                // 이름을 바꾸기 전에 검사해야 다른 파일의 열거형도 같은 규칙을 따른다.
                const std::string enumName = tokens[name + 1].Text();
                if (IsCoreApiModule(enumName))
                    Fail(unit.input.sourceName, tokens[name + 1], "an enum cannot have the same name as a built-in module: " + enumName);
                unit.symbols[enumName] = publicSymbol;
                unit.typeNames.push_back(name + 1);
                enumBody = true;
                i = name;
            }
            else if (At(tokens, name, "struct") && name + 2 < tokens.size() && tokens[name + 1].identifier && At(tokens, name + 2, "{"))
            {
                unit.symbols[tokens[name + 1].Text()] = publicSymbol;
                unit.typeNames.push_back(name + 1);
                std::size_t field = name + 3;
                while (field < tokens.size() && !At(tokens, field, "}"))
                {
                    const auto start = field;
                    if (!SkipType(tokens, field) || field >= tokens.size() || !tokens[field].identifier) break;
                    if (collectPublic && publicSymbol) unit.publicFields[name + 1].emplace_back(start, field);
                    unit.fieldNames.insert(field++);
                    // 필드 기본값 식은 그대로 두고 건너뛴다. 식 안의 const 이름은 일반 식별자처럼 모듈 접두사를 받는다.
                    if (At(tokens, field, "="))
                    {
                        int nesting = 0;
                        while (field < tokens.size())
                        {
                            const Token& text = tokens[field];
                            if (text.Is("(") || text.Is("[") || text.Is("{")) ++nesting;
                            else if (text.Is(")") || text.Is("]") || text.Is("}")) --nesting;
                            else if (text.Is(";") && nesting == 0) break;
                            ++field;
                        }
                    }
                    if (!At(tokens, field++, ";")) break;
                }
                // 수식어 뒤의 struct 토큰을 다시 선언 시작으로 보지 않도록 건너뛴다. 가시성이 덮어써지지 않는다.
                i = name;
            }
            else if (statementStart && FindDeclarationName(tokens, name, hasModifier))
            {
                if (collectPublic && publicSymbol)
                    unit.publicDeclarations.emplace_back(typeBegin, name);
                unit.symbols[tokens[name].Text()] = publicSymbol;
                unit.strippedExports.insert(exports.begin(), exports.end());
                i = name;
            }
        }
        else if (enumBody && braces == 1 && !parentheses && !brackets)
        {
            // 항목 이름만 그대로 둔다. 초기값의 상수나 가져온 타입에는 모듈 이름 치환이 필요하다.
            if (tokens[i].Is("}")) enumBody = false;
            else if (tokens[i].identifier && (tokens[i - 1].Is("{") || tokens[i - 1].Is(",")))
                unit.fieldNames.insert(i);
        }
        // 괄호 글자는 모두 한 글자 토큰이다.
        const char delimiter = tokens[i].size == 1 ? tokens[i].text[0] : '\0';
        if (delimiter == '{' || delimiter == '(' || delimiter == '[')
            delimiters.push_back(std::make_pair(delimiter, i));
        else if (delimiter == '}' || delimiter == ')' || delimiter == ']')
        {
            const char expected = delimiter == '}' ? '{' : delimiter == ')' ? '(' : '[';
            if (delimiters.empty() || delimiters.back().first != expected)
                Fail(unit.input.sourceName, tokens[i], "unmatched delimiter in module source");
            delimiters.pop_back();
        }
        if (delimiter == '{') ++braces;
        else if (delimiter == '}') --braces;
        else if (delimiter == '(') ++parentheses;
        else if (delimiter == ')') --parentheses;
        else if (delimiter == '[') ++brackets;
        else if (delimiter == ']') --brackets;
    }
    if (!delimiters.empty())
        Fail(unit.input.sourceName, tokens[delimiters.back().second], "unclosed delimiter in module source");
}

static void ReadUnit(Unit& unit, ModuleSymbols& symbols, const ModuleEnumHints* hints)
{
    // 병합 전 원본에서 한 번만 검사해야 가져온 파일의 이름과 위치가 그대로 남는다.
    Token at;
    if (const char* error = ScriptEncodingError(unit.input.source, at.line, at.column))
        Fail(unit.input.sourceName, at, error);
    const bool collectPublic = hints && hints->sourceName != unit.input.sourceName;
    try
    {
        TokenizeUnit(unit, symbols);
        Analyze(unit, collectPublic);
        return;
    }
    catch (const Diagnostic& failure)
    {
        if (!hints) throw;
        // 실패한 순회의 필드와 토큰 번호를 섞지 않는다. 토큰이 원본 버퍼를 가리키므로
        // 소스를 최종 위치로 옮긴 뒤 다시 읽는다. 오류가 없는 모듈은 재시도하지 않는다.
        Unit retry;
        retry.editorError.reset(new Diagnostic(failure));
        retry.input = std::move(unit.input);
        retry.diagnosticName = std::move(unit.diagnosticName);
        unit = std::move(retry);
    }
    // 주석이나 선언 자체가 끝나지 않으면 거기까지 읽은 정보만 쓴다. 진단은 최초 오류 그대로다.
    try { TokenizeUnit(unit, symbols); }
    catch (const Diagnostic&) {}
    try { Analyze(unit, collectPublic); }
    catch (const Diagnostic&) {}
}

class Writer
{
public:
    explicit Writer(ModuleBundle& output) : output_(output) {}

    void Append(const char* text, std::size_t size, const Unit& unit, std::size_t originalOffset, bool fixed = false)
    {
        if (!size) return;
        // 원본 위치의 줄. 직전에 찾은 줄에서 이어 찾고, 뒤로 간 위치만 처음부터 다시 찾는다.
        const std::vector<std::size_t>& starts = unit.lineStarts;
        std::size_t cursor = unit.lineCursor;
        if (cursor >= starts.size() || starts[cursor] > originalOffset)
            cursor = static_cast<std::size_t>(std::upper_bound(starts.begin(), starts.end(), originalOffset) - starts.begin());
        else
        {
            while (cursor < starts.size() && starts[cursor] <= originalOffset) ++cursor;
        }
        // cursor는 originalOffset보다 뒤에서 시작하는 첫 줄의 번호(= 1부터 세는 줄 번호)다.
        std::size_t sourceLine = cursor;
        unit.lineCursor = cursor ? cursor - 1 : 0;
        if (!sourceLine) sourceLine = 1;
        int sourceColumn = static_cast<int>(originalOffset - starts[sourceLine - 1]) + 1;
        bool mapping = true;
        std::size_t position = 0;
        while (position < size)
        {
            if (newLine_)
            {
                output_.lines.push_back(ModuleSourceLine());
                ModuleSourceLine& line = output_.lines.back();
                line.sourceName = unit.lineName;
                line.line = static_cast<int>(sourceLine);
                line.firstColumn = output_.columns.size();
                newLine_ = false;
                column_ = 1;
                mapping = true;
            }
            if (mapping)
            {
                // 열 대응은 언제나 마지막 줄의 것이다. 줄 표의 공용 배열 끝에 붙인다.
                ModuleSourceColumn location;
                location.generatedColumn = column_;
                location.sourceColumn = sourceColumn;
                location.fixed = fixed;
                // 바로 앞 구간의 변환식으로 복원되는 열은 새 항목이 필요 없다. 첫 구간의 기본값은 원본 열이다.
                ModuleSourceLine& row = output_.lines.back();
                bool same = !fixed && column_ == sourceColumn;
                if (row.columnCount)
                {
                    same = fixed == previous_.fixed &&
                        sourceColumn == previous_.sourceColumn + (fixed ? 0 : column_ - previous_.generatedColumn);
                }
                if (!same)
                {
                    output_.AppendColumn(location);
                    previous_ = location;
                    ++row.columnCount;
                }
                mapping = false;
            }
            // 줄 끝까지를 한 번에 붙인다.
            const char* const newline = static_cast<const char*>(std::memchr(text + position, '\n', size - position));
            const std::size_t end = newline ? static_cast<std::size_t>(newline - text) + 1 : size;
            const int plain = static_cast<int>(end - position) - (newline ? 1 : 0);
            output_.source.append(text + position, end - position);
            column_ += plain;
            if (!fixed) sourceColumn += plain;
            if (newline)
            {
                newLine_ = true;
                if (!fixed) { ++sourceLine; sourceColumn = 1; }
            }
            position = end;
        }
    }
    void Append(const std::string& text, const Unit& unit, std::size_t originalOffset, bool fixed = false)
    { Append(text.data(), text.size(), unit, originalOffset, fixed); }

    void Newline(const Unit& unit, std::size_t offset)
    {
        if (!output_.source.empty() && output_.source.back() != '\n') Append("\n", 1, unit, offset, true);
    }

    void Finish(const Unit& unit)
    {
        if (!newLine_) return;
        ModuleSourceLine line;
        line.sourceName = unit.lineName;
        line.line = static_cast<int>(unit.lineStarts.size());
        ModuleSourceColumn column;
        column.sourceColumn = static_cast<int>(unit.input.source.size() - unit.lineStarts.back()) + 1;
        column.fixed = true;
        line.firstColumn = output_.columns.size();
        line.columnCount = 1;
        output_.AppendColumn(column);
        output_.lines.push_back(line);
    }

private:
    ModuleBundle& output_;
    ModuleSourceColumn previous_;
    bool newLine_ = true;
    int column_ = 1;
};

// 편집기의 이름 범위와 값의 타입을 분리한다. 모듈 번호는 로더가 돌려준 원본 파일별로
// 하나이므로 같은 파일을 가리키는 여러 별칭은 합치고, 이름만 같은 다른 파일은 구분한다.
class EditorHintCollector
{
    typedef std::vector<std::unique_ptr<Unit>> Units;
    const Units& units_;
    const std::string& prefix_;
    const std::map<std::string, unsigned>& counts_;
    ModuleEnumHints& hints;
    std::unordered_map<std::size_t, std::string> visible_;
    std::set<std::string> aliases_;
    typedef std::map<std::string, std::size_t> Index;
    std::unordered_map<std::size_t, Index> imports_, declarations_;
    std::vector<std::pair<std::size_t, std::size_t>> pending_;

    std::string Key(std::size_t module, const std::string& name) const
    {
        return prefix_ + std::to_string(module) + "." + name;
    }

    std::string Name(std::size_t module, const std::string& name)
    {
        const auto direct = visible_.find(module);
        if (direct != visible_.end()) return direct->second + name;

        // 간접 모듈에서는 공개 서명과 필드를 따라 실제로 도달한 타입만 등록한다.
        // 먼저 이름을 등록하므로 list<Node> 같은 자기 참조에서도 한 번만 대기열에 들어간다.
        const Unit& unit = *units_[module];
        const auto key = Key(module, name);
        if (hints.indirectNames.count(key)) return key;
        auto& names = declarations_[module];
        if (names.empty())
            for (auto index : unit.typeNames)
            {
                const auto type = unit.tokens[index].Text();
                if (unit.symbols.at(type)) names.emplace(type, index);
            }
        const auto found = names.find(name);
        if (found == names.end()) return "";
        const auto& label = unit.diagnosticName;
        const bool ambiguous = counts_.at(label) > 1 || aliases_.count(label);
        hints.indirectNames.emplace(key, (ambiguous ? unit.input.sourceName : label) + "." + name);
        if (unit.tokens[found->second - 1].Is("struct"))
            pending_.emplace_back(module, found->second);
        return key;
    }

    std::string Type(std::size_t module, std::size_t begin, std::size_t end)
    {
        const Unit& unit = *units_[module];
        std::string type;
        for (std::size_t i = begin; i < end; ++i)
        {
            const Token& part = unit.tokens[i];
            if (i + 2 < end && unit.tokens[i + 1].Is("."))
            {
                // 별칭은 선언을 읽고 있는 파일의 import에서만 찾는다.
                auto& imports = imports_[module];
                if (imports.empty())
                    for (const auto& local : unit.imports)
                        if (!local.builtin && local.target < units_.size()) imports.emplace(local.alias, local.target);
                const auto alias = imports.find(part.Text());
                if (alias == imports.end()) return "";
                const auto partName = Name(alias->second, unit.tokens[i + 2].Text());
                if (partName.empty()) return "";
                type += partName;
                i += 2;
            }
            else if (part.identifier && unit.symbols.count(part.Text()))
            {
                const auto partName = Name(module, part.Text());
                if (partName.empty()) return "";
                type += partName;
            }
            else
            {
                type.append(part.text, part.size);
                if (part.Is(",")) type += " ";
            }
        }
        return type;
    }

    bool Parameters(std::size_t module, std::size_t i, std::vector<std::string>& parameters)
    {
        const Unit& unit = *units_[module];
        const auto& tokens = unit.tokens;
        while (!At(tokens, i, ")"))
        {
            const auto first = i;
            if (!SkipType(tokens, i) || i >= tokens.size() || !tokens[i].identifier) return false;
            const auto type = Type(module, first, i);
            if (type.empty()) return false;
            parameters.push_back(type + " " + tokens[i++].Text());
            if (At(tokens, i, "="))
            {
                const auto start = ++i;
                int depth = 0;
                for (; i < tokens.size(); ++i)
                {
                    if (!depth && (tokens[i].Is(",") || tokens[i].Is(")"))) break;
                    if (tokens[i].Is("(") || tokens[i].Is("[") || tokens[i].Is("{")) ++depth;
                    if (tokens[i].Is(")") || tokens[i].Is("]") || tokens[i].Is("}")) --depth;
                }
                if (i == start || depth) return false;
                parameters.back() += " = " + unit.Source().substr(tokens[start].begin, tokens[i - 1].end - tokens[start].begin);
            }
            if (At(tokens, i, ",")) ++i;
            else if (!At(tokens, i, ")")) return false;
        }
        return true;
    }

    void Definition(const Unit& unit, const std::string& name, std::size_t offset)
    {
        if (hints.collectDefinitions) hints.definitions.emplace(name, std::make_pair(unit.lineName, offset));
    }

    void Fields(std::size_t module, std::size_t index, const std::string& owner, std::map<std::string, std::string>& fields)
    {
        const Unit& unit = *units_[module];
        const auto found = unit.publicFields.find(index);
        if (found == unit.publicFields.end()) return;
        for (const auto& field : found->second)
        {
            const auto type = Type(module, field.first, field.second);
            if (type.empty()) continue;
            const auto& token = unit.tokens[field.second];
            fields[token.Text()] = type;
            if (hints.collectDefinitions) Definition(unit, owner + "." + token.Text(), token.begin);
        }
    }

    void Direct(std::size_t module, const std::string& prefix, const std::string& moduleName)
    {
        const Unit& unit = *units_[module];
        for (const auto& d : unit.publicDeclarations)
        {
            const auto type = Type(module, d.first, d.second);
            if (type.empty()) continue;
            const auto name = prefix + unit.tokens[d.second].Text();
            if (!prefix.empty()) Definition(unit, name, unit.tokens[d.second].begin);
            if (!At(unit.tokens, d.second + 1, "(")) hints.globals[name] = type;
            else
            {
                hints.functionResults[name] = type;
                if (!prefix.empty() && hints.collectFunctionLocations)
                {
                    auto first = d.first;
                    while (first && (At(unit.tokens, first - 1, "public") || At(unit.tokens, first - 1, "export"))) --first;
                    hints.functionLocations.emplace(name, std::make_pair(moduleName, unit.tokens[first].begin));
                }
                std::vector<std::string> parameters;
                if (Parameters(module, d.second + 2, parameters))
                    hints.functionParameters[name] = std::move(parameters);
            }
        }
        for (std::size_t index : unit.typeNames)
        {
            const std::string name = unit.tokens[index].Text();
            if (!prefix.empty() && !unit.symbols.at(name)) continue;
            if (!prefix.empty()) Definition(unit, prefix + name, unit.tokens[index].begin);
            if (!prefix.empty() && prefix != visible_.at(module))
                hints.typeAliases.emplace(prefix + name, visible_.at(module) + name);
            if (unit.tokens[index - 1].Is("enum"))
            {
                auto& members = hints.members[prefix + name];
                for (std::size_t i = index + 2; i < unit.tokens.size() && !unit.tokens[i].Is("}"); ++i)
                {
                    if (!unit.fieldNames.count(i)) continue;
                    members.push_back(unit.tokens[i].Text());
                    if (hints.collectDefinitions && !prefix.empty())
                        Definition(unit, prefix + name + "." + members.back(), unit.tokens[i].begin);
                }
            }
            else if (!prefix.empty())
            {
                auto& fields = hints.structures[prefix + name];
                if (prefix == visible_.at(module)) Fields(module, index, prefix + name, fields);
            }
        }
    }

public:
    EditorHintCollector(const Units& units, const std::string& prefix,
        const std::map<std::string, unsigned>& counts, ModuleEnumHints& output)
        : units_(units), prefix_(prefix), counts_(counts), hints(output) {}

    void Collect(std::size_t owner)
    {
        const Unit& current = *units_[owner];
        visible_.emplace(owner, "");
        for (const Import& import : current.imports)
            if (!import.builtin && import.target < units_.size())
            {
                visible_.emplace(import.target, import.alias + ".");
                aliases_.insert(import.alias);
                Definition(*units_[import.target], import.alias, 0);
            }
        Direct(owner, "", "");
        for (const Import& import : current.imports)
            if (!import.builtin && import.target < units_.size())
                Direct(import.target, import.alias + ".", import.name);
        // 필드를 읽는 중 대기열이 커질 수 있다. 호출 스택을 늘리지 않고 다음 타입을 처리한다.
        for (std::size_t i = 0; i < pending_.size(); ++i)
        {
            const auto item = pending_[i];
            const auto key = Key(item.first, units_[item.first]->tokens[item.second].Text());
            Fields(item.first, item.second, key, hints.indirectStructures[key]);
        }
    }
};

class Bundler
{
public:
    Bundler(const ModuleLoader& loader, const std::vector<std::string>& externalNames,
        std::size_t diagnosticLimit, const std::string* privateEntrySource, const ModuleCacheKey& cacheKey)
        : loader_(loader), cacheKey_(cacheKey), diagnosticLimit_(std::max<std::size_t>(1, diagnosticLimit)),
          privateEntrySource_(privateEntrySource ? *privateEntrySource : std::string())
    {
        // 표의 열쇠가 저장소의 문자열을 가리키므로 이름을 모두 모은 뒤 등록한다.
        const auto& words = UnprefixedNames();
        preservedNames_.assign(words.begin(), words.end());
        preservedNames_.insert(preservedNames_.end(), externalNames.begin(), externalNames.end());
        for (const std::string& name : preservedNames_)
        {
            NameRef key; key.data = name.data(); key.size = name.size();
            preserved_.insert(key);
        }
    }

    void Build(const std::string& source, const std::string& sourceName, ModuleBundle& output,
        const std::vector<CompileDefine>* defines, ModuleEnumHints* enumHints, const StaticDefineTable* prepared,
        const ModuleSource* implementation, bool checkOnly)
    {
        std::unique_ptr<Unit> root(new Unit);
        root->input.source = source;
        root->input.sourceName = sourceName;
        if (defines && !defines->empty())
        {
            Token at;
            if (prepared) Fail(sourceName, at, "supply either symbols or defines, not both");
            std::string error;
            local_.reset(new StaticDefineTable);
            if (!local_->Prepare(*defines, error, at.line, at.column)) Fail(sourceName, at, error);
            prepared = local_.get();
        }
        symbols_.table = prepared && !prepared->Empty() ? prepared : nullptr;
        symbols_.used = &output.usedEnums;
        symbols_.preserved = &preserved_;
        ReadUnit(*root, symbols_, enumHints);
        identities_[sourceName] = 0;
        units_.push_back(std::move(root));
        // 앱은 0번 파일로 유지한다. 구현을 직접 편집할 때는 같은 파일을 다시 읽지 않는다.
        std::size_t startup = 0;
        if (implementation && !implementation->sourceName.empty() && implementation->sourceName != sourceName)
        {
            // 실행할 때만 진입 파일에서 구현으로 향하는 암시적 의존성이 있다.
            // 검사할 때는 구현이 0번 파일을 가져오면 그 자리에서 일반 모듈로 방문한다.
            units_[0]->visiting = !checkOnly;
            const std::string& path = implementation->sourceName;
            const std::string file = path.substr(path.find_last_of("/\\") + 1);
            startup = AddModule(*implementation, file.substr(0, file.rfind('.')), enumHints);
            Visit(startup, 1, enumHints);
        }
        if (!rootImported_) Visit(0, 0, enumHints);
        const std::size_t firstModule = rootImported_ ? 0 : 1;
        if (diagnostics_.empty() && !privateEntrySource_.empty() && !identities_.count(privateEntrySource_))
            Fail(sourceName, Token(), "entry private access source is not in the module bundle");
        const std::string prefix = "__ncmodule_" + std::string(prefixSuffix_, 'x');
        // 서로 다른 소스가 같은 모듈 이름을 쓰면 진단에서 원본 경로로 구분한다.
        for (std::size_t i = firstModule; i < units_.size(); ++i) ++moduleNameCounts_[units_[i]->diagnosticName];
        for (std::size_t i = 0; i < units_.size(); ++i) units_[i]->lineName = ModuleSourceName(units_[i]->input.sourceName);
        // 일부 import가 실패해도 현재 파일과 해결된 별칭의 선언은 편집기에 전달한다.
        if (enumHints)
        {
            const auto owner = identities_.find(enumHints->sourceName);
            if (owner != identities_.end())
            {
                const Unit& current = *units_[owner->second];
                EditorHintCollector(units_, prefix, moduleNameCounts_, *enumHints).Collect(owner->second);
                if (current.editorError) throw *current.editorError;
            }
        }
        if (!diagnostics_.empty())
        {
            Diagnostic failure;
            failure.error.message=diagnostics_.front().message; failure.error.sourceName=diagnostics_.front().sourceName;
            failure.error.line=diagnostics_.front().line; failure.error.column=diagnostics_.front().column;
            failure.error.diagnostics=diagnostics_; throw failure;
        }
        std::size_t total = 0;
        for (std::size_t i = 0; i < units_.size(); ++i) total += units_[i]->input.source.size();
        for (std::size_t i = firstModule; i < units_.size(); ++i) units_[i]->prefix = prefix + std::to_string(i) + "_";
        // 프로그램의 어느 파일이든 가져온 내장 모듈. 종류가 몇 안 되어 차례로 찾는다.
        std::vector<const std::string*> imported;
        for (std::size_t i = 0; i < units_.size(); ++i)
        {
            if (i < firstModule) FindOwnNames(*units_[i]);
            for (const Import& import : units_[i]->imports)
                if (import.builtin) imported.push_back(&import.name);
        }
        // 진입 파일의 이름은 접두사를 받지 않아 합친 소스에서 다른 모듈이 가져온 내장 모듈의 이름과 같은 글자가 된다.
        // 합친 뒤에는 다른 파일이 등록한 타입도 보이므로 진입 파일에서 직접 가져오지 않은 타입 이름을 여기서 막는다.
        const Unit& entry = *units_[0];
        for (std::size_t index : entry.ownNames)
        {
            const Token& token = entry.tokens[index];
            const char* const module = CoreApiNameModule(token.text, token.size);
            bool used = false;
            for (const std::string* name : imported) if (*name == module) { used = true; break; }
            if (!used) continue;
            if (token.Is(module))
                Fail(sourceName, token, token.Text() + " names a built-in module imported by another module; rename it in the entry file");
            for (std::size_t declared : entry.typeNames)
                if (entry.tokens[declared].size == token.size && std::memcmp(entry.tokens[declared].text, token.text, token.size) == 0)
                    Fail(sourceName, entry.tokens[declared], token.Text() + " names a type of the built-in module " + module +
                        " imported by another module; rename it in the entry file");
            Fail(sourceName, token, std::string(module) + " must be imported before use of " + token.Text() + " in the entry file");
        }
        bundle_ = &output;
        // 접두사가 붙어 원본보다 길어진다. 넉넉히 잡아 두고 모자라면 늘린다.
        output.source.reserve(total + (units_.size() > 1 ? total : 0) + 64);
        // 줄 표도 미리 잡는다. 모듈의 줄 수에 import 자리마다 끼우는 구분 줄을 더한 것이 상한에 가깝다.
        std::size_t lineCount = 16;
        for (std::size_t i = 0; i < units_.size(); ++i)
            lineCount += units_[i]->lineStarts.size() + units_[i]->imports.size() * 4 + 4;
        output.lines.reserve(lineCount);
        if (units_.size() > 1) output.columns.reserve(lineCount * 10);
        Writer writer(output);
        if (startup)
        {
            Emit(startup, writer);
            // 일반 import와 마찬가지로 두 파일에 걸친 문장을 막는다.
            writer.Append("{}\n", 3, *units_[startup], units_[startup]->Source().size(), true);
        }
        Emit(0, writer);
        writer.Finish(*units_[0]);
    }

private:
    const ModuleLoader& loader_;
    const ModuleCacheKey& cacheKey_;
    std::unordered_map<std::string, std::size_t> resolvedImports_;
    std::unique_ptr<StaticDefineTable> local_;
    ModuleSymbols symbols_;
    std::vector<std::unique_ptr<Unit>> units_;
    bool rootImported_ = false;
    std::map<std::string, std::size_t> identities_;
    std::vector<std::string> preservedNames_;
    std::unordered_set<NameRef, NameHash, NameEqual> preserved_;
    using DiagnosticKey = std::tuple<std::string, int, int, std::string>;
    std::set<DiagnosticKey> seenDiagnostics_;
    std::vector<CompileDiagnostic> diagnostics_;
    std::size_t diagnosticLimit_;
    std::string privateEntrySource_;

    bool Preserved(const std::string& name) const
    {
        NameRef key; key.data = name.data(); key.size = name.size();
        return preserved_.count(key) != 0 || (symbols_.table && symbols_.table->Find(key.data, key.size));
    }

    void RecordDiagnostic(const Diagnostic& failure)
    {
        if (diagnostics_.size() >= diagnosticLimit_) return;
        const Error& error = failure.error;
        if (!seenDiagnostics_.emplace(error.sourceName, error.line, error.column, error.message).second) return;

        CompileDiagnostic item;
        item.sourceName = error.sourceName;
        item.line = error.line;
        item.column = error.column;
        item.message = error.message;
        diagnostics_.push_back(std::move(item));
    }

    static void CheckModuleEnd(const Unit& unit)
    {
        if (!unit.editorError && !unit.tokens.empty() && !unit.tokens.back().Is(";") && !unit.tokens.back().Is("}"))
            Fail(unit.input.sourceName, unit.tokens.back(), "incomplete statement at end of module source");
    }

    // 명시적으로 가져온 모듈과 호스트 구현을 같은 파일 표에 등록한다.
    std::size_t AddModule(ModuleSource input, const std::string& name, const ModuleEnumHints* enumHints)
    {
        std::unique_ptr<Unit> loaded(new Unit);
        loaded->diagnosticName = name;
        loaded->input = std::move(input);
        ReadUnit(*loaded, symbols_, enumHints);
        CheckModuleEnd(*loaded);
        const std::size_t index = units_.size();
        identities_[loaded->input.sourceName] = index;
        units_.push_back(std::move(loaded));
        return index;
    }

    void Visit(std::size_t index, unsigned depth, const ModuleEnumHints* enumHints)
    {
        Unit& unit = *units_[index];
        // 오류가 있는 의존 모듈도 별칭과 연결해 공개 선언을 전달한다. 진단이 있으므로
        // 복구한 토큰은 병합·컴파일에 사용되지 않는다. 현재 문서의 오류는 힌트 수집 직후 보고한다.
        if (unit.editorError && unit.input.sourceName != enumHints->sourceName)
            RecordDiagnostic(*unit.editorError);
        if (depth > 128) Fail(unit.input.sourceName, Token(), "module import nesting exceeds compiler limit");
        unit.visiting = true;
        // 반복 중에 units_ 가 늘어도 Unit 자체는 옮겨지지 않는다(unique_ptr).
        for (Import& import : unit.imports)
        {
            if (diagnostics_.size() >= diagnosticLimit_) break;
            if (import.builtin) continue;
            try
            {
                const Token& token = unit.tokens[import.first];
                if (!loader_) Fail(unit.input.sourceName, token, "user module imports require a ModuleLoader");
                const std::string key = cacheKey_ ? cacheKey_(import.name, unit.input.sourceName) : std::string();
                if (!key.empty())
                {
                    const auto cached = resolvedImports_.find(key);
                    if (cached != resolvedImports_.end())
                    {
                        import.target = cached->second;
                        const Unit& target = *units_[import.target];
                        if (target.visiting) Fail(unit.input.sourceName, token, "cyclic module import: " + target.input.sourceName);
                        continue;
                    }
                }
                ModuleSource input;
                Error error;
                if (!loader_(import.name, unit.input.sourceName, input, error))
                {
                    if (error.message.empty()) error.message = "cannot load module: " + import.name;
                    if (error.sourceName.empty()) { error.sourceName = unit.input.sourceName; error.line = token.line; error.column = token.column; }
                    Diagnostic failure; failure.error = error; throw failure;
                }
                if (input.sourceName.empty()) input.sourceName = import.name + ".nc";
                const std::map<std::string, std::size_t>::const_iterator known = identities_.find(input.sourceName);
                if (known != identities_.end())
                {
                    import.target = known->second;
                    if (units_[import.target]->visiting) Fail(unit.input.sourceName, token, "cyclic module import: " + input.sourceName);
                    if (units_[import.target]->input.source != input.source)
                        Fail(unit.input.sourceName, token, "module loader returned inconsistent source: " + input.sourceName);
                    if (!key.empty()) resolvedImports_.emplace(key, import.target);
                    // 0번은 미리 읽어 둔 검사 대상이다. 첫 import에서만 하위 의존성을 따라간다.
                    // 방문 중인 파일을 다시 가져오는 실제 순환은 위의 visiting 검사에서 거부한다.
                    if (import.target == 0 && !rootImported_)
                    {
                        CheckModuleEnd(*units_[0]);
                        rootImported_ = true;
                        units_[0]->diagnosticName = import.name;
                        Visit(0, depth + 1, enumHints);
                    }
                    continue;
                }
                if (units_.size() >= MaxModuleSourceFiles)
                    Fail(unit.input.sourceName, token, "module count exceeds compiler limit (" +
                        std::to_string(MaxModuleSourceFiles) + " source files including the entry file)");
                import.target = AddModule(std::move(input), import.name, enumHints);
                if (!key.empty()) resolvedImports_.emplace(key, import.target);
                Visit(import.target, depth + 1, enumHints);
            }
            catch (const Diagnostic& failure)
            {
                import.target = std::string::npos;
                RecordDiagnostic(failure);
            }
        }
        // 1차 순회는 이름 충돌과 선언 정보만 남긴다. 모듈 본문은 실제 출력 순서로 한 번씩 다시 읽는다.
        static const char prefix[] = "__ncmodule_";
        for (std::size_t i = 0; i < unit.tokens.size(); ++i)
        {
            const Token& token = unit.tokens[i];
            if (!token.identifier || token.size < sizeof(prefix) - 1 || std::memcmp(token.text, prefix, sizeof(prefix) - 1)) continue;
            std::size_t n = sizeof(prefix) - 1;
            while (n < token.size && token.text[n] == 'x') ++n;
            prefixSuffix_ = std::max(prefixSuffix_, n - (sizeof(prefix) - 1) + 1);
        }
        // 편집기도 공개 선언과 타입이 없는 의존 파일에서는 힌트를 읽지 않는다.
        if (index && (!enumHints || (unit.input.sourceName != enumHints->sourceName &&
            unit.typeNames.empty() && unit.publicDeclarations.empty()))) unit.tokens.clear();
        unit.visiting = false;
    }

    void Rewrite(std::size_t index)
    {
        Unit& unit = *units_[index];
        // 비공개 이름 접근은 지정한 시험 파일 하나에만 허용한다.
        const bool entryAccess = !privateEntrySource_.empty() && unit.input.sourceName == privateEntrySource_;
        // 별칭 문자열은 import 목록이 소유한다. 같은 내장 모듈을 다시 가져와도 첫 위치를 보존한다.
        std::unordered_map<NameRef, const Import*, NameHash, NameEqual> aliases;
        if (!unit.imports.empty()) aliases.reserve(unit.imports.size());
        for (const Import& import : unit.imports)
        {
            if (!import.builtin && Preserved(import.alias))
                Fail(unit.input.sourceName, unit.tokens[import.last - 1], "module alias conflicts with a built-in or host name: " + import.alias);
            aliases.emplace(NameRef{import.alias.data(), import.alias.size()}, &import);
        }
        std::size_t nextImport = 0;
        for (std::size_t i = 0; i < unit.tokens.size(); ++i)
        {
            if (nextImport < unit.imports.size() && unit.imports[nextImport].first == i)
            {
                const Import& import = unit.imports[nextImport++];
                std::fill(unit.actions.begin() + i, unit.actions.begin() + import.last + 1,
                    import.builtin ? KeepToken : DropToken);
                i = import.last;
                continue;
            }
            const Token& token = unit.tokens[i];
            if (!token.identifier || unit.fieldNames.count(i) || (i && At(unit.tokens, i - 1, ".")) ||
                IsCoroutineType(unit.tokens, i)) { ResetAction(unit, i); continue; }
            const auto imported = aliases.empty() ? aliases.end() : aliases.find(NameRef{token.text, token.size});
            if (imported != aliases.end())
            {
                const Import& import = *imported->second;
                if (i < import.last) Fail(unit.input.sourceName, token, "module must be imported before use: " + token.Text());
                if (!At(unit.tokens, i + 1, ".") || i + 2 >= unit.tokens.size() || !unit.tokens[i + 2].identifier)
                    Fail(unit.input.sourceName, token, "a module alias cannot be hidden or used as a value: " + token.Text());
                if (import.builtin) { ResetAction(unit, i); continue; }
                const Unit& target = *units_[import.target];
                const Token& member = unit.tokens[i + 2];
                const std::string memberName = member.Text();
                const std::map<std::string, bool>::const_iterator symbol = target.symbols.find(memberName);
                if (symbol == target.symbols.end()) Fail(unit.input.sourceName, member, "module has no member: " + memberName);
                if (!symbol->second && !entryAccess) Fail(unit.input.sourceName, member, "module member is not public: " + memberName);
                unit.memberNames[i] = target.prefix + memberName;
                unit.actions[i] = MemberToken;
                unit.actions[i + 1] = DropToken;
                unit.actions[i + 2] = DropToken;
                i += 2;
                continue;
            }
            // 가져오지 않은 내장 모듈의 이름에 '.'이 따르면 가져오기를 빠뜨린 것이다. 이 파일이 그 이름을 자기 이름으로
            // 쓰면 그 값의 멤버 접근이다.
            if (At(unit.tokens, i + 1, "."))
            {
                const char* const module = CoreApiNameModule(token.text, token.size);
                if (module && token.Is(module) && !unit.Owns(token))
                    Fail(unit.input.sourceName, token, token.Text() + " must be imported before use");
            }
            // 나머지 식별자는 Build가 적어 둔 대로다: 보존 이름이 아니면 모듈 접두사를 받는다.
            if (!unit.prefix.empty() && unit.strippedExports.count(i)) unit.actions[i] = DropToken;
        }
    }

    // 접두사 판정(PrefixToken)은 Build가 글자만 보고 미리 적어 둔 것이다. 이름을 바꾸지 않는 자리(import 문,
    // 필드 이름, 멤버 이름, 내장 모듈 별칭)의 토큰은 원래 글자로 되돌린다. 지우기로 한 토큰은 그대로 둔다.
    static void ResetAction(Unit& unit, std::size_t index)
    {
        if (unit.actions[index] == PrefixToken) unit.actions[index] = KeepToken;
    }

    std::size_t prefixSuffix_ = 0;
    std::map<std::string, unsigned> moduleNameCounts_;
    ModuleBundle* bundle_ = nullptr;

    void PrepareUnit(std::size_t i)
    {
        Unit& unit = *units_[i];
        if (i && unit.tokens.empty()) TokenizeUnit(unit, symbols_);
        unit.actions.assign(unit.tokens.size(), KeepToken);
        if (!unit.prefix.empty())
        {
            FindOwnNames(unit);
            ModuleBundle& output = *bundle_;
            // 식별자가 접두사를 받는지는 글자만으로 정해진다. 모듈 안에서 같은 이름은 한 번만 판정하고, 원래 이름
            // 표(symbolNames)에도 한 번만 넣는다.
            std::unordered_map<NameRef, bool, NameHash, NameEqual> renamed;
            for (std::size_t index = 0; index < unit.tokens.size(); ++index)
            {
                const Token& token = unit.tokens[index];
                if (!token.identifier) continue;
                NameRef key; key.data = token.text; key.size = token.size;
                const auto known = renamed.find(key);
                bool rename;
                if (known != renamed.end()) rename = known->second;
                else
                {
                    const bool aliasTarget = token.expanded && symbols_.table &&
                        symbols_.table->Find(token.text, token.size);
                    rename = (!aliasTarget && preserved_.count(key) == 0) || unit.Owns(token);
                    renamed.insert(std::make_pair(key, rename));
                    // 사전 열거형과 겹쳐 선언의 철자를 보존해도 별칭을 통한 멤버 참조에는 접두사가 붙는다.
                    const std::string name = token.Text();
                    if (rename || unit.symbols.count(name))
                        output.symbolNames[unit.prefix + name] = name;
                }
                if (rename) unit.actions[index] = PrefixToken;
            }
            // coroutine 이라는 구조체 이름은 타입 표기와 겹쳐 어느 파일에서든 쓸 수 없다. 원래 철자로 두어 파서가 거부한다.
            for (std::size_t index : unit.typeNames)
                if (unit.tokens[index].Is("coroutine")) unit.actions[index] = KeepToken;
            const std::string& owner = moduleNameCounts_.at(unit.diagnosticName) > 1 ? unit.input.sourceName : unit.diagnosticName;
            for (std::size_t index : unit.typeNames)
            {
                const std::string name = unit.tokens[index].Text();
                output.symbolNames[unit.prefix + name] = owner + "." + name;
            }
        }
        Rewrite(i);
    }

    void Emit(std::size_t index, Writer& writer)
    {
        Unit& unit = *units_[index];
        if (unit.emitted) return;
        unit.emitted = true;
        PrepareUnit(index);
        // import 문의 첫 토큰 자리에 그 모듈을 넣는다. 토큰 순서대로 훑으므로 다음 import만 기억한다.
        std::size_t nextImport = 0;
        const std::string& source = unit.Source();
        std::size_t offset = source.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
        std::string renamed;
        for (std::size_t i = 0; i < unit.tokens.size(); ++i)
        {
            const Token& token = unit.tokens[i];
            writer.Append(source.data() + offset, token.begin - offset, unit, offset);
            if (nextImport < unit.imports.size() && unit.imports[nextImport].first == i)
            {
                const Import& import = unit.imports[nextImport++];
                if (!import.builtin)
                {
                    writer.Newline(unit, token.begin);
                    writer.Append("{}\n", 3, unit, token.begin, true);
                    Emit(import.target, writer);
                    writer.Newline(unit, token.begin);
                    writer.Append("{}\n", 3, unit, token.begin, true);
                }
            }
            switch (unit.actions[i])
            {
            case KeepToken:
                // 치환 전의 토큰 경계를 보존한다. 예를 들어 0xVALUE나 VALUE.25의 두 토큰이 숫자 하나로 붙으면 안 된다.
                if (token.expanded) writer.Append(" ", 1, unit, token.begin, true);
                writer.Append(token.text, token.size, unit, token.begin, token.expanded);
                if (token.expanded) writer.Append(" ", 1, unit, token.begin, true);
                break;
            case DropToken: break;
            case PrefixToken:
                renamed.assign(unit.prefix);
                renamed.append(token.text, token.size);
                writer.Append(renamed, unit, token.begin, true);
                break;
            default: writer.Append(unit.memberNames[i], unit, token.begin, true); break;
            }
            offset = token.end;
        }
        writer.Append(source.data() + offset, source.size() - offset, unit, offset);
        writer.Newline(unit, source.size());
        unit.tokens.clear();
        std::vector<unsigned char>().swap(unit.actions);
        unit.memberNames.clear();
    }
};

}

std::size_t AppendCallStack(char* buffer, std::size_t capacity, std::size_t used, const Error& error, std::size_t lineCost)
{
    if (used >= capacity || error.stackTrace.empty()) return used;
    static const char frameFormat[] = "\n  %s at %s:%u [IP(%d)]";
    // 줄을 적지 못한 구간의 프레임은 파일 이름 뒤에 '?' 를 적는다.
    static const char unknownLineFormat[] = "\n  %s at %s:? [IP(%d)]";
    static const char omittedFormat[] = "\n  ... %u frames omitted";
    static const char middleOmitted[] = "\n  ... middle frames omitted";
    static const char remainingOmitted[] = "\n  ... remaining frames omitted";
    const std::vector<RuntimeStackFrame>& frames = error.stackTrace;
    // 한 줄이 차지할 바이트. 줄마다 더 드는 바이트를 포함한다.
    const auto frameCost = [&](const RuntimeStackFrame& frame) -> std::size_t
    {
        const char* const source = frame.sourceName.empty() ? "<unknown>" : frame.sourceName.c_str();
        const int length = frame.line == DebugLineUnknown
            ? std::snprintf(nullptr, 0, unknownLineFormat, frame.functionName.c_str(), source, frame.instruction)
            : std::snprintf(nullptr, 0, frameFormat, frame.functionName.c_str(), source, static_cast<unsigned>(frame.line), frame.instruction);
        return length < 0 ? capacity : static_cast<std::size_t>(length) + lineCost;
    };
    const auto appendFrame = [&](std::size_t at, const RuntimeStackFrame& frame) -> std::size_t
    {
        const char* const source = frame.sourceName.empty() ? "<unknown>" : frame.sourceName.c_str();
        if (frame.line == DebugLineUnknown)
            return NeoScript::AppendDiagnostic(buffer, capacity, at, unknownLineFormat, frame.functionName.c_str(), source, frame.instruction);
        return NeoScript::AppendDiagnostic(buffer, capacity, at, frameFormat, frame.functionName.c_str(),
            source, static_cast<unsigned>(frame.line), frame.instruction);
    };

    std::size_t available = capacity - 1 - used;
    if (!error.stackTruncated)
    {
        std::size_t total = 0;
        for (const auto& frame : frames) {
            total += frameCost(frame);
            if (total > available) break;
        }
        if (total <= available) {
            for (const auto& frame : frames) used = appendFrame(used, frame);
            return used;
        }
    }

    // 한 줄만 들어가도 오류가 난 위치가 남도록 가장 안쪽 프레임을 먼저 쓴다.
    std::size_t shown = 0;
    const std::size_t firstCost = frameCost(frames.front());
    if (firstCost <= available) {
        used = appendFrame(used, frames.front());
        available -= firstCost;
        ++shown;
    }

    const auto markerCost = [&](std::size_t omitted, bool hasOuter) -> std::size_t {
        if (error.stackTruncated)
            return (hasOuter ? sizeof(middleOmitted) : sizeof(remainingOmitted)) - 1 + lineCost;
        return static_cast<std::size_t>(std::snprintf(nullptr, 0, omittedFormat, static_cast<unsigned>(omitted))) + lineCost;
    };
    // 스냅샷에서 이미 빠진 구간을 건너 프레임을 이어 붙이지 않는다.
    const std::size_t innerEnd = error.stackTruncated
        ? (std::min)(frames.size(), static_cast<std::size_t>(NeoScript::DiagnosticStackFramesPerEnd)) : frames.size() - 1;
    std::size_t outer = frames.size();
    if (innerEnd < outer && shown < outer) {
        const std::size_t lastCost = frameCost(frames.back());
        if (lastCost <= available && markerCost(outer - 1 - shown, true) <= available - lastCost) {
            --outer;
            available -= lastCost;
        }
    }
    const bool hasOuter = outer < frames.size();
    const bool showMarker = markerCost(outer - shown, hasOuter) <= available;
    for (; shown < innerEnd; ++shown)
    {
        const std::size_t next = frameCost(frames[shown]);
        if (next > available) break;
        // 추가한 뒤의 생략 수를 쓴다. 10개가 9개가 되면 줄 하나를 더 넣을 수 있다.
        if (showMarker && markerCost(outer - shown - 1, hasOuter) > available - next) break;
        used = appendFrame(used, frames[shown]);
        available -= next;
    }
    if (!showMarker) return used;
    while (hasOuter && outer > innerEnd) {
        const std::size_t next = frameCost(frames[outer - 1]);
        if (next > available || markerCost(outer - 1 - shown, true) > available - next) break;
        --outer;
        available -= next;
    }
    if (error.stackTruncated)
        used = NeoScript::AppendDiagnostic(buffer, capacity, used, "%s", hasOuter ? middleOmitted : remainingOmitted);
    else
        used = NeoScript::AppendDiagnostic(buffer, capacity, used, omittedFormat, static_cast<unsigned>(outer - shown));
    for (; outer < frames.size(); ++outer) used = appendFrame(used, frames[outer]);
    return used;
}

// 대부분의 열 번호는 작다. 변환이 바뀌는 위치만 가변 길이로 보관하고 큰 열에도 기존 범위를 허용한다.
void ModuleBundle::AppendColumn(const ModuleSourceColumn& column)
{
    const auto put = [&](std::uint32_t n) {
        while (n >= 128)
        {
            columns.push_back(static_cast<std::uint8_t>(n | 128));
            n >>= 7;
        }
        columns.push_back(static_cast<std::uint8_t>(n));
    };
    put(static_cast<std::uint32_t>(column.generatedColumn));
    put(static_cast<std::uint32_t>(column.sourceColumn) * 2 + column.fixed);
}

ModuleSourceColumn ModuleBundle::ReadColumn(std::size_t& offset) const
{
    const auto get = [&]() -> std::uint32_t {
        std::uint32_t value = 0;
        for (unsigned shift = 0; ; shift += 7)
        {
            const std::uint8_t byte = columns.at(offset++);
            value |= static_cast<std::uint32_t>(byte & 127) << shift;
            if (byte < 128) return value;
        }
    };
    ModuleSourceColumn result;
    result.generatedColumn = static_cast<int>(get());
    const std::uint32_t encoded = get();
    result.sourceColumn = static_cast<int>(encoded >> 1);
    result.fixed = (encoded & 1) != 0;
    return result;
}

void ModuleBundle::Translate(Error& error) const { Translate(error, true); }
void ModuleBundle::TranslateRuntime(Error& error) const { Translate(error, false); }

// 내부 이름을 먼저 자르면 모듈의 이름 대응표에서 원래 함수를 찾을 수 없다.
std::string ModuleBundle::FrameName(const std::string& backendName) const
{
    const auto found = symbolNames.find(backendName);
    const auto& name = found == symbolNames.end() ? backendName : found->second;
    const std::size_t limit = 4096;
    if (name.size() <= limit) return name;
    return name.substr(0, NeoScript::DiagnosticPrefix(name.data(), limit - 3)) + "...";
}

void ModuleBundle::Translate(Error& error, bool mergedLines) const
{
    for (auto& frame : error.stackTrace) {
        frame.functionName = FrameName(frame.functionName);
        if (mergedLines && frame.line > 0 && static_cast<std::size_t>(frame.line) <= lines.size()) {
            const ModuleSourceLine& origin = lines[frame.line - 1];
            frame.sourceName = origin.sourceName;
            frame.line = origin.line;
        }
    }
    const bool hasLocation = mergedLines && error.line > 0 && static_cast<std::size_t>(error.line) <= lines.size();
    const auto rawStack = error.message.rfind("\nScript Call Stack:");
    const auto header = rawStack == std::string::npos ? std::string::npos : error.message.rfind(" : IP(", rawStack);
    // 사용자 오류 본문에도 같은 문구가 있을 수 있다. VM이 마지막 스택 표제 바로 앞에 쓴 위치부터 변환한다.
    const bool hasRawHeader = header != std::string::npos && error.message.find('\n', header) == rawStack;
    if (!error.stackTrace.empty()) {
        char detail[NeoScript::DiagnosticCapacity];
        const auto marker = hasRawHeader ? error.message.find(", Line(", header) : std::string::npos;
        size_t used;
        if (hasLocation && marker < rawStack && error.message[rawStack - 1] == ')') {
            used = NeoScript::AppendDiagnostic(detail, sizeof(detail), 0, "%.*s%d)",
                static_cast<int>(marker + 7), error.message.c_str(), lines[error.line - 1].line);
        } else {
            const auto length = hasRawHeader ? rawStack : error.message.size();
            used = NeoScript::AppendDiagnostic(detail, sizeof(detail), 0, "%.*s",
                static_cast<int>(length), error.message.c_str());
        }
        used = NeoScript::AppendDiagnostic(detail, sizeof(detail), used, "%s", CallStackHeading);
        AppendCallStack(detail, sizeof(detail), used, error);
        error.message.assign(detail);
    }
    else if (hasLocation && hasRawHeader)
    {
        std::size_t begin = header;
        while (begin < error.message.size())
        {
            const std::size_t newline = error.message.find('\n', begin);
            const std::size_t end = newline == std::string::npos ? error.message.size() : newline;
            const std::size_t ip = error.message.rfind(" : IP(", end);
            const std::size_t marker = ip != std::string::npos && ip >= begin ? error.message.find(", Line(", ip) : std::string::npos;
            if (marker != std::string::npos && marker < end)
            {
                const std::size_t first = marker + 7;
                char* last = nullptr;
                const unsigned long sourceLine = std::strtoul(error.message.c_str() + first, &last, 10);
                if (last != error.message.c_str() + first && *last == ')' && sourceLine > 0 && sourceLine <= lines.size())
                {
                    const std::size_t count = static_cast<std::size_t>(last - (error.message.c_str() + first));
                    error.message.replace(first, count, std::to_string(lines[sourceLine - 1].line));
                }
            }
            const std::size_t next = error.message.find('\n', begin);
            if (next == std::string::npos) break;
            begin = next + 1;
        }
        if (error.message.size() >= NeoScript::DiagnosticCapacity) {
            error.message.resize(NeoScript::DiagnosticPrefix(error.message.data(), NeoScript::DiagnosticCapacity - sizeof("...")));
            error.message += "...";
        }
    }
    if (!hasLocation) return;
    const ModuleSourceLine& location = lines[static_cast<std::size_t>(error.line - 1)];
    error.sourceName = location.sourceName;
    error.line = location.line;
    const int generated = error.column;
    std::size_t offset = location.firstColumn;
    for (std::uint32_t i = 0; i < location.columnCount; ++i)
    {
        const ModuleSourceColumn mapping = ReadColumn(offset);
        if (generated < mapping.generatedColumn) continue;
        error.column = mapping.sourceColumn + (mapping.fixed ? 0 : generated - mapping.generatedColumn);
    }
}

bool BundleModules(const std::string& source, const std::string& sourceName,
    const ModuleLoader& loader, ModuleBundle& result, Error& error,
    const std::vector<std::string>& externalNames, const std::vector<CompileDefine>* defines, std::size_t diagnosticLimit,
    const std::string* privateEntrySource, const ModuleCacheKey& cacheKey, ModuleEnumHints* enumHints,
    const StaticDefineTable* symbols, const ModuleSource* implementation, bool checkOnly)
{
    if (enumHints) enumHints->Clear();
    result = ModuleBundle();
    error = Error();
    try
    {
        Bundler bundler(loader, externalNames, diagnosticLimit, privateEntrySource, cacheKey);
        bundler.Build(source, sourceName, result, defines, enumHints, symbols, implementation, checkOnly);
        return true;
    }
    catch (const Diagnostic& failure)
    {
        error = failure.error;
    }
    catch (const std::exception& exception)
    {
        error.sourceName = sourceName;
        error.message = std::string("module loader failed: ") + exception.what();
    }
    result = ModuleBundle();
    return false;
}

}
