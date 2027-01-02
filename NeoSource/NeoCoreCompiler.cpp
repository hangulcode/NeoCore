#include "NeoProcessStorage.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreKeywords.h"
#include "NeoCoreEditor.h"
#include "NeoCoreModules.h"

#include "NeoCoreHostSchema.h"
#include "NeoCoreScriptHost.h"
#include "NeoCoreApi.h"
#include "NeoCoreOptions.h"
#include "NeoNumberFormat.h"
#include "NeoUtf8.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <deque>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <sstream>
#include <locale>

namespace NeoCore
{
const char* ScriptEncodingError(const std::string& source, int& line, int& column)
{
    const std::size_t invalid = NeoScript::ValidUTF8Prefix(source, true);
    if (invalid == source.size()) return nullptr;

    // 실패한 파일만 다시 훑는다. 열은 다른 프런트엔드 진단처럼 BOM을 제외한 1부터의 바이트 위치다.
    std::size_t start = source.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
    line = 1;
    for (std::size_t i = start; i < invalid; ++i)
    {
        if (source[i] != '\n' && source[i] != '\r') continue;
        if (source[i] == '\r' && i + 1 < invalid && source[i + 1] == '\n') ++i;
        ++line;
        start = i + 1;
    }
    column = static_cast<int>(invalid - start + 1);
    if (source[invalid] == '\0') return "NUL character is not allowed in source";
    return "invalid UTF-8 in source. Save the file as UTF-8 with or without a BOM.";
}

const std::string& NormalizeScriptNewlines(const std::string& source, std::string& storage)
{
    storage.clear();
    for (std::size_t i = source.find('\r'); i != std::string::npos; i = source.find('\r', i + 1))
    {
        if (i + 1 < source.size() && source[i + 1] == '\n') continue;
        if (storage.empty()) storage = source;
        storage[i] = '\n';
    }
    return storage.empty() ? source : storage;
}

namespace
{

enum class TokenKind { End, Identifier, Integer, Float, String, Symbol, Invalid, OpenString };

// 토큰 글자. 문자열 표(TokenTexts)나 그보다 오래 사는 문자열을 가리키고 소유하지 않는다. 같은 글자의 토큰은 한
// 문자열을 나눠 쓰므로 토큰과 그것을 담는 AST 노드를 복사해도 문자열을 새로 만들지 않는다. const std::string&처럼
// 읽는다.
class InternedText
{
public:
    InternedText() : value_(&Empty()) {}
    // 가리키는 문자열은 이 값을 쓰는 동안 살아 있어야 한다. 임시 문자열은 받지 않는다.
    static InternedText Borrow(const std::string& value) { InternedText text; text.value_ = &value; return text; }
    static InternedText Borrow(std::string&&) = delete;
    operator const std::string&() const { return *value_; }
    const std::string& str() const { return *value_; }
    std::size_t size() const { return value_->size(); }
    bool empty() const { return value_->empty(); }
    char operator[](std::size_t index) const { return (*value_)[index]; }
    const char* c_str() const { return value_->c_str(); }
    std::size_t find_first_of(const char* characters) const { return value_->find_first_of(characters); }
    std::string substr(std::size_t position, std::size_t count = std::string::npos) const { return value_->substr(position, count); }

private:
    const std::string* value_;
    static const std::string& Empty() { return NeoCoreInternal::ProcessConstant<std::string>(); }
};
inline bool operator==(const InternedText& a, const char* b) { return a.str() == b; }
inline bool operator!=(const InternedText& a, const char* b) { return a.str() != b; }
inline bool operator==(const InternedText& a, const std::string& b) { return a.str() == b; }
inline bool operator!=(const InternedText& a, const std::string& b) { return a.str() != b; }
inline bool operator!=(const std::string& a, const InternedText& b) { return a != b.str(); }
inline bool operator==(const InternedText& a, const InternedText& b) { return a.str() == b.str(); }
inline std::string operator+(const char* a, const InternedText& b) { return a + b.str(); }
inline std::string operator+(const std::string& a, const InternedText& b) { return a + b.str(); }
inline std::string operator+(const InternedText& a, const char* b) { return a.str() + b; }

// 토큰 글자 표. 같은 글자는 한 번만 저장한다. 저장한 문자열의 주소는 표가 사는 동안 바뀌지 않는다(deque).
// 표가 사라지면 그 글자를 가리키던 토큰도 쓸 수 없으므로, 토큰과 AST보다 오래 사는 자리에 둔다.
class TokenTexts
{
public:
    InternedText Intern(const char* data, std::size_t size)
    {
        Key key; key.data = data; key.size = size;
        const auto found = index_.find(key);
        if (found != index_.end()) return InternedText::Borrow(*found->second);
        strings_.push_back(std::string(data, size));
        const std::string& stored = strings_.back();
        Key own; own.data = stored.data(); own.size = stored.size();
        index_.insert(std::make_pair(own, &stored));
        return InternedText::Borrow(stored);
    }

private:
    using Key = NameRef;
    std::deque<std::string> strings_;
    std::unordered_map<Key, const std::string*, NameHash, NameEqual> index_;
};

struct Token
{
    TokenKind kind = TokenKind::End;
    InternedText text;
    std::size_t begin = 0, end = 0;
    int line = 1, column = 1;
};

struct Diagnostic
{
    Token token;
    std::string message;
    Diagnostic(const Token& at, const std::string& why) : token(at), message(why) {}
};

static void Fail(const Token& token, const std::string& message)
{
    throw Diagnostic(token, message);
}

struct DiagnosticLimit {};
struct DependentDiagnostic {};
struct Recovery
{
    StaticCompileResult& result;
    std::size_t limit;
    Recovery(StaticCompileResult& output, std::size_t maximum) : result(output), limit((std::max)(std::size_t(1), maximum)) {}
    void Add(const Diagnostic& error)
    {
        CompileDiagnostic value; value.message = error.message; value.line = error.token.line; value.column = error.token.column;
        Add(value);
    }
    void Add(const CompileDiagnostic& value)
    {
        for (const auto& previous : result.diagnostics)
            if (previous.line == value.line && previous.column == value.column && previous.message == value.message) return;
        result.diagnostics.push_back(value);
        if (result.diagnostics.size() >= limit) { result.diagnosticsTruncated = true; throw DiagnosticLimit(); }
    }
};

static bool IdentifierStart(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool IdentifierPart(unsigned char c)
{
    return IdentifierStart(c) || (c >= '0' && c <= '9');
}

static unsigned ReadUnicodeEscape(const Token& token, std::size_t& position)
{
    if (position + 4 > token.text.size() - 1) Fail(token, "incomplete Unicode escape in string literal");
    unsigned value = 0;
    for (int i = 0; i < 4; ++i)
    {
        const char c = token.text[position++];
        unsigned digit = 0;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else Fail(token, "invalid Unicode escape in string literal");
        value = value * 16 + digit;
    }
    return value;
}

// system.jsonDecode 계열: 모두 <T> 대상 타입을 받는다.
static bool IsJsonDecodeName(const std::string& name)
{
    return name == "jsonDecode" || name == "jsonDecodeOr" || name == "jsonDecodeLenient" || name == "jsonDecodeLenientOr";
}

static std::string DecodeStringLiteral(const Token& token)
{
    std::string name;
    // 백엔드 문자열 규칙대로 해석해야 바인딩 선택과 호스트가 받는 이름이 일치한다.
    for (std::size_t position = 1; position < token.text.size() - 1;)
    {
        const char c = token.text[position++];
        if (c != '\\') { name += c; continue; }
        const char escaped = token.text[position++];
        if (escaped == '"' || escaped == '\'' || escaped == '\\') name += escaped;
        else if (escaped == 'n') name += '\n';
        else if (escaped == 'r') name += '\r';
        else if (escaped == 't') name += '\t';
        else if (escaped == 'u')
        {
            unsigned value = ReadUnicodeEscape(token, position);
            if (value >= 0xd800 && value <= 0xdbff)
            {
                if (position + 2 > token.text.size() - 1 || token.text[position] != '\\' || token.text[position + 1] != 'u')
                    Fail(token, "missing low surrogate in string literal");
                position += 2;
                const unsigned low = ReadUnicodeEscape(token, position);
                if (low < 0xdc00 || low > 0xdfff) Fail(token, "invalid low surrogate in string literal");
                value = 0x10000 + (value - 0xd800) * 0x400 + low - 0xdc00;
            }
            else if (value == 0)
                Fail(token, "NUL escape in string literal");
            else if (value >= 0xdc00 && value <= 0xdfff)
                Fail(token, "unpaired low surrogate in string literal");
            if (value < 0x80) name += static_cast<char>(value);
            else
            {
                if (value < 0x800) name += static_cast<char>(0xc0 | (value >> 6));
                else
                {
                    if (value < 0x10000) name += static_cast<char>(0xe0 | (value >> 12));
                    else
                    {
                        name += static_cast<char>(0xf0 | (value >> 18));
                        name += static_cast<char>(0x80 | ((value >> 12) & 0x3f));
                    }
                    name += static_cast<char>(0x80 | ((value >> 6) & 0x3f));
                }
                name += static_cast<char>(0x80 | (value & 0x3f));
            }
        }
        else { name += '\\'; name += escaped; }
    }
    return name;
}

class Lexer
{
public:
    typedef std::vector<std::pair<std::size_t, std::size_t>> CommentRanges;
    Lexer(const std::string& source, TokenTexts& texts, CommentRanges* comments = nullptr)
        : source_(source), texts_(texts), comments_(comments) {}

    void ResumeAfter(const Token& token)
    {
        started_ = true;
        offset_ = token.end;
        line_ = token.line;
        column_ = token.column + static_cast<int>(token.end - token.begin);
    }
    std::vector<Token> Read()
    {
        std::vector<Token> tokens;
        // 토큰 수를 소스 크기로 어림해 미리 잡는다. 늘리면서 옮기는 일과 그동안의 두 벌 메모리를 줄인다.
        tokens.reserve(source_.size() / 7 + 16);
        for (;;)
        {
            Token token;
            const bool more = Next(token, true);
            tokens.push_back(token);
            if (!more) return tokens;
        }
    }

    // 편집기만 실패한 토큰 한 개를 대체한다. 일반 컴파일은 Next의 원래 진단을 받는다.
    // 문자열과 숫자는 이미 오류 위치까지 읽었다. 줄바꿈이나 다음 구분자는 다음 호출에 남겨 둔다.
    bool NextEditor(Token& token)
    {
        try { return Next(token, true); }
        catch (const Diagnostic& failure)
        {
            token = failure.token;
            if (token.kind == TokenKind::End)
            {
                // 닫히지 않은 블록 주석은 파일 끝까지 주석이다.
                comments_->emplace_back(token.begin + 2, offset_ + 1);
                token.begin = token.end = offset_;
                return false;
            }
            if (token.begin == offset_)
            {
                // 알 수 없는 문자는 아직 소비하지 않았다. UTF-8 연속 바이트까지 한 번에 넘긴다.
                Advance();
                while (offset_ < source_.size() && (source_[offset_] & 0xc0) == 0x80) Advance();
            }
            token.end = offset_;
            token.kind = token.kind == TokenKind::String ? TokenKind::OpenString : TokenKind::Invalid;
            return true;
        }
    }

    // 다음 토큰을 읽는다. 소스 끝이면 End 토큰을 채우고 false를 돌려준다. intern이 false면 글자를 표에 넣지 않고
    // 위치와 종류만 채운다(글자는 소스의 [begin, end) 구간이다).
    bool Next(Token& token, bool intern)
    {
        if (!started_)
        {
            started_ = true;
            if (source_.size() >= 3 && source_.compare(0, 3, "\xef\xbb\xbf") == 0)
                offset_ = 3;
        }
        {
            SkipTrivia();
            token = Token();
            token.begin = offset_;
            token.line = line_;
            token.column = column_;
            if (offset_ == source_.size())
            {
                token.end = offset_;
                return false;
            }
            const unsigned char c = static_cast<unsigned char>(source_[offset_]);
            if (IdentifierStart(c))
            {
                token.kind = TokenKind::Identifier;
                // 식별자에는 줄바꿈이 없으므로 끝을 찾은 뒤 열을 한 번에 옮긴다.
                std::size_t end = offset_ + 1;
                while (end < source_.size() && IdentifierPart(source_[end])) ++end;
                column_ += static_cast<int>(end - offset_);
                offset_ = end;
            }
            else if (std::isdigit(c) || (c == '.' && offset_ + 1 < source_.size() && std::isdigit(static_cast<unsigned char>(source_[offset_ + 1]))))
            {
                token.kind = TokenKind::Integer;
                if (c == '0' && offset_ + 1 < source_.size() && (source_[offset_ + 1] == 'x' || source_[offset_ + 1] == 'X'))
                {
                    Advance(); Advance();
                    const std::size_t firstDigit = offset_;
                    while (offset_ < source_.size() && std::isxdigit(static_cast<unsigned char>(source_[offset_]))) Advance();
                    if (offset_ == firstDigit) Fail(token, "expected hexadecimal digits");
                }
                else
                {
                    while (offset_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[offset_]))) Advance();
                    if (offset_ < source_.size() && source_[offset_] == '.' && !(offset_ + 1 < source_.size() && source_[offset_ + 1] == '.'))
                    {
                        token.kind = TokenKind::Float;
                        Advance();
                        while (offset_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[offset_]))) Advance();
                    }
                    if (offset_ < source_.size() && (source_[offset_] == 'e' || source_[offset_] == 'E'))
                    {
                        token.kind = TokenKind::Float;
                        Advance();
                        if (offset_ < source_.size() && (source_[offset_] == '+' || source_[offset_] == '-')) Advance();
                        const std::size_t firstDigit = offset_;
                        while (offset_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[offset_]))) Advance();
                        if (offset_ == firstDigit) Fail(token, "expected exponent digits");
                    }
                }
            }
            else if (c == '"' || c == '\'')
            {
                token.kind = TokenKind::String;
                const char quote = source_[offset_];
                Advance();
                bool closed = false;
                while (offset_ < source_.size())
                {
                    const char current = source_[offset_];
                    if (current == '\r' || current == '\n') Fail(token, "a string literal cannot contain a raw newline");
                    Advance();
                    if (current == quote) { closed = true; break; }
                    if (current == '\\' && offset_ < source_.size())
                    {
                        if (source_[offset_] == '\r' || source_[offset_] == '\n') Fail(token, "a string literal cannot contain a raw newline");
                        Advance();
                    }
                }
                if (!closed) Fail(token, "unterminated string literal");
            }
            else
            {
                token.kind = TokenKind::Symbol;
                // 가장 긴 연산자부터 맞춘다: <<= >>= / ++ -- == != <= >= && || << >> += -= *= /= %= &= |= ^= .. -> / 한 글자.
                // 소스 끝을 넘는 자리는 어느 연산자에도 없는 0으로 본다.
                const char second = offset_ + 1 < source_.size() ? source_[offset_ + 1] : '\0';
                const char third = offset_ + 2 < source_.size() ? source_[offset_ + 2] : '\0';
                std::size_t length = 0;
                if ((c == '<' || c == '>') && second == static_cast<char>(c) && third == '=') length = 3;
                else if (second == '=' && (c == '=' || c == '!' || c == '<' || c == '>' || c == '+' || c == '-' || c == '*' ||
                    c == '/' || c == '%' || c == '&' || c == '|' || c == '^')) length = 2;
                else if (second == static_cast<char>(c) && (c == '+' || c == '-' || c == '&' || c == '|' || c == '<' || c == '>' || c == '.')) length = 2;
                else if (c == '-' && second == '>') length = 2;
                if (!length)
                {
                    if (c == 0 || std::strchr("+-*/%~!&|^=<>?:;,.(){}[]", static_cast<char>(c)) == nullptr)
                        Fail(token, "unexpected character in source");
                    length = 1;
                }
                // 연산자 글자에는 줄바꿈이 없다.
                offset_ += length;
                column_ += static_cast<int>(length);
            }
            token.end = offset_;
            if (intern) token.text = texts_.Intern(source_.data() + token.begin, token.end - token.begin);
            return true;
        }
    }

private:
    const std::string& source_;
    TokenTexts& texts_;
    std::size_t offset_ = 0;
    int line_ = 1, column_ = 1;
    bool started_ = false;
    CommentRanges* comments_;

    void Advance()
    {
        if (source_[offset_++] == '\n') { ++line_; column_ = 1; }
        else ++column_;
    }

    // ASCII 공백은 바로 가린다. 그 밖의 바이트는 예전처럼 C 라이브러리의 판정을 따른다.
    static bool IsSpace(unsigned char c)
    {
        return c < 0x80 ? (c == ' ' || (c >= '\t' && c <= '\r')) : std::isspace(c) != 0;
    }

    void SkipTrivia()
    {
        for (;;)
        {
            while (offset_ < source_.size() && IsSpace(static_cast<unsigned char>(source_[offset_]))) Advance();
            if (offset_ + 1 >= source_.size() || source_[offset_] != '/') return;
            if (source_[offset_ + 1] == '/')
            {
                // 줄 끝까지 줄바꿈이 없으므로 한 번에 건너뛴다.
                const char* const begin = source_.data() + offset_;
                const char* const newline = static_cast<const char*>(std::memchr(begin, '\n', source_.size() - offset_));
                const std::size_t count = newline ? static_cast<std::size_t>(newline - begin) : source_.size() - offset_;
                if (comments_) comments_->emplace_back(offset_ + 2, offset_ + count + 1);
                offset_ += count;
                column_ += static_cast<int>(count);
            }
            else if (source_[offset_ + 1] == '*')
            {
                Token start;
                start.begin = offset_; start.line = line_; start.column = column_;
                Advance(); Advance();
                while (offset_ < source_.size() && !(source_[offset_] == '*' && offset_ + 1 < source_.size() && source_[offset_ + 1] == '/')) Advance();
                if (offset_ == source_.size()) Fail(start, "unterminated block comment");
                Advance(); Advance();
                if (comments_) comments_->emplace_back(start.begin + 2, offset_);
            }
            else return;
        }
    }
};

static std::string DefineLiteral(const CompileDefine& define)
{
    Token at;
    if (const char* error = ScriptEncodingError(define.text, at.line, at.column)) Fail(at, error);
    TokenTexts texts;
    const std::vector<Token> names = Lexer(define.name, texts).Read();
    if (names.size() != 2 || names[0].kind != TokenKind::Identifier || names[0].text != define.name)
        Fail(at, "compile define name must be one identifier");
    if (UnprefixedNames().count(define.name))
        Fail(at, "compile define cannot replace a reserved name: " + define.name);
    std::vector<Token> tokens = Lexer(define.text, texts).Read();
    tokens.pop_back();
    // 정수 글자로 준 float 값에 붙일 소수부. 숫자는 마지막 토큰이므로 결과 끝에 붙인다.
    std::string suffix;
    const bool signedNumber = tokens.size() == 2 && (tokens[0].text == "+" || tokens[0].text == "-");
    const std::size_t number = signedNumber ? 1 : 0;
    bool valid = false;
    switch (define.kind)
    {
    case CompileDefineKind::Identifier:
        valid = tokens.size() == 1 && tokens[0].kind == TokenKind::Identifier &&
            tokens[0].text != "true" && tokens[0].text != "false" && tokens[0].text != "null";
        break;
    case CompileDefineKind::Int:
        valid = (tokens.size() == 1 || signedNumber) && tokens[number].kind == TokenKind::Integer;
        if (valid)
        {
            const std::string& text = tokens[number].text;
            const bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
            const unsigned base = hex ? 16u : 10u;
            const std::uint64_t maximum = hex ? (std::numeric_limits<std::uint64_t>::max)()
                : static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + (signedNumber && tokens[0].text == "-" ? 1u : 0u);
            std::uint64_t magnitude = 0;
            for (std::size_t i = hex ? 2 : 0; i < text.size(); ++i)
            {
                const char c = text[i];
                const unsigned digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - 'A' + 10;
                if (magnitude > (maximum - digit) / base) Fail(at, "compile define integer is outside the 64-bit range: " + define.name);
                magnitude = magnitude * base + digit;
            }
        }
        break;
    case CompileDefineKind::Float:
        valid = (tokens.size() == 1 || signedNumber) &&
            (tokens[number].kind == TokenKind::Integer || tokens[number].kind == TokenKind::Float);
        if (valid)
        {
            const std::string& text = tokens[number].text;
            double value = 0;
            const auto status = NeoScript::ParseFloatTextStrict(text.c_str(), text.size(), value);
            if (status == NeoScript::NumberTextStatus::OutOfRange)
                Fail(at, "compile define float is outside the binary64 range: " + define.name);
            valid = status == NeoScript::NumberTextStatus::Ok;
            if (valid && text.find_first_of(".eE") == std::string::npos) suffix = ".0";
        }
        break;
    case CompileDefineKind::String:
        valid = tokens.size() == 1 && tokens[0].kind == TokenKind::String;
        if (valid)
        {
            const std::string& text = tokens[0].text;
            for (std::size_t i = 1; i + 1 < text.size(); ++i)
            {
                if (text[i] != '\\') continue;
                if (++i + 1 >= text.size()) { valid = false; break; }
                if (text[i] == '0') { valid = false; break; }
                if (text[i] != 'u') continue;
                unsigned first = 0;
                const auto hex4 = [&](std::size_t start, unsigned& value) -> bool
                {
                    if (start + 4 >= text.size()) return false;
                    value = 0;
                    for (std::size_t j = start; j < start + 4; ++j)
                    {
                        const unsigned char c = static_cast<unsigned char>(text[j]);
                        if (!std::isxdigit(c)) return false;
                        value = value * 16 + (c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
                    }
                    return true;
                };
                if (!hex4(i + 1, first) || first == 0 || (first >= 0xdc00 && first <= 0xdfff)) { valid = false; break; }
                i += 4;
                if (first >= 0xd800 && first <= 0xdbff)
                {
                    unsigned second = 0;
                    if (text.compare(i + 1, 2, "\\u") != 0 || !hex4(i + 3, second) || second < 0xdc00 || second > 0xdfff)
                    { valid = false; break; }
                    i += 6;
                }
            }
        }
        break;
    case CompileDefineKind::Bool:
        valid = tokens.size() == 1 && (tokens[0].text == "true" || tokens[0].text == "false");
        break;
    case CompileDefineKind::Null:
        valid = tokens.size() == 1 && tokens[0].text == "null";
        break;
    default: break;
    }
    if (!valid) Fail(at, "invalid literal for compile define: " + define.name);
    std::string result;
    for (const Token& token : tokens) result += token.text;
    result += suffix;
    return signedNumber ? "(" + result + ")" : result;
}

static void ApplyDefineTokens(std::vector<Token>& tokens, const std::vector<StaticDefineReplacement>& replacements, TokenTexts& texts)
{
    if (replacements.empty()) return;
    std::vector<Token> expanded;
    std::size_t replacement = 0;
    for (const Token& original : tokens)
    {
        if (replacement == replacements.size() || replacements[replacement].begin != original.begin)
        { expanded.push_back(original); continue; }
        std::vector<Token> values = Lexer(replacements[replacement++].text, texts).Read();
        values.pop_back();
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            values[i].begin = original.begin;
            values[i].end = i + 1 == values.size() ? original.end : original.begin;
            values[i].line = original.line; values[i].column = original.column;
            expanded.push_back(values[i]);
        }
    }
    tokens.swap(expanded);
}

struct Symbol;
struct Statement;
struct ConstantValue
{
    enum Kind { Int, Float, Bool, String, Vector, Null };
    Kind kind = Null;
    std::int64_t integer = 0;
    double number = 0;
    bool boolean = false;
    std::string text;
    TypeId vectorType = InvalidType;
    float vector[4] = {};
    double Number() const { return kind == Int ? static_cast<double>(integer) : number; }
    static std::int64_t FromBits(std::uint64_t bits)
    {
        std::int64_t value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }
};
static const std::uint32_t NoApi = static_cast<std::uint32_t>(-1);

// 구문 트리 노드(식·문장)를 한 번의 컴파일 동안 큰 덩어리에서 나눠 준다. 노드마다 힙을 할당·해제하지 않는다.
// 덩어리의 메모리는 이 객체가 사라질 때 한꺼번에 놓으므로, 그 전에 덩어리에서 만든 노드가 모두 소멸해야 한다.
class NodeArena
{
public:
    NodeArena() {}
    void* Allocate(std::size_t size)
    {
        size = (size + Alignment - 1) & ~static_cast<std::size_t>(Alignment - 1);
        if (size > left_)
        {
            const std::size_t bytes = size > BlockSize ? size : static_cast<std::size_t>(BlockSize);
            std::unique_ptr<char[]> block(new char[bytes]);
            blocks_.push_back(std::move(block));
            next_ = blocks_.back().get();
            left_ = bytes;
        }
        void* const result = next_;
        next_ += size;
        left_ -= size;
        return result;
    }
    // 중첩 블록을 처리하는 동안 바깥 문장은 살아 있다. 그 뒤에 할당한 구간만 되돌린다.
    struct Mark { std::size_t blocks, left; char* next; };
    Mark Save() const { return Mark{blocks_.size(), left_, next_}; }
    void Rewind(const Mark& mark)
    {
        if (!mark.blocks && !blocks_.empty())
        {
            blocks_.resize(1);
            next_ = blocks_.front().get();
            left_ = BlockSize;
        }
        else
        {
            blocks_.resize(mark.blocks);
            next_ = mark.next;
            left_ = mark.left;
        }
    }
    // 노드 앞의 머리 크기. 노드의 정렬(최대 8바이트)과 덩어리 안의 정렬을 함께 지킨다.
    enum : std::size_t { Alignment = 16 };

private:
    enum : std::size_t { BlockSize = 256 * 1024 };
    std::vector<std::unique_ptr<char[]>> blocks_;
    char* next_ = nullptr;
    std::size_t left_ = 0;
    NodeArena(const NodeArena&) = delete;
    NodeArena& operator=(const NodeArena&) = delete;
};

// 노드 머리에 출처를 적는다(0: 힙, 1: 덩어리). 힙 노드와 덩어리 노드가 한 트리에 섞여도 delete 가 바르게 처리한다.
inline void* AllocateNode(std::size_t size, NodeArena* arena)
{
    const std::size_t header = NodeArena::Alignment;
    char* const base = static_cast<char*>(arena ? arena->Allocate(size + header) : ::operator new(size + header));
    *reinterpret_cast<std::size_t*>(base) = arena ? 1 : 0;
    return base + header;
}
inline void ReleaseNode(void* pointer)
{
    if (!pointer) return;
    char* const base = static_cast<char*>(pointer) - NodeArena::Alignment;
    if (*reinterpret_cast<const std::size_t*>(base) == 0) ::operator delete(base);
}

// 재귀 깊이의 한계. Debug 빌드가 기본 스택(1 MiB)에서 한계에 닿은 소스를 진단으로 끝내도록 맞춘 값이다.
// 값을 올리려면 한계에 닿는 소스를 Debug 빌드의 기본 스택에서 컴파일해 여유를 다시 확인한다.
enum : int
{
    // 파서의 재귀 단위. 괄호·호출 인자·색인·리터럴·중괄호 문장 한 단계가 두 단위다. 함수 본문의 문장 하나가
    // 쓰는 단위를 더해, 그 안의 식이 64단계까지 중첩되도록 잡는다.
    MaxParseDepth = 2 * 64 + 8,
    // 연쇄(이항 연산의 왼쪽 피연산자, 후위 호출·멤버·색인)를 포함한 식 트리의 높이. 람다는 본문 높이를 더한다.
    MaxExpressionHeight = 256,
    // else if 가 이어지는 가지 수.
    MaxElseIfChain = 256,
    // 문장과 그 안의 식을 합친 트리 높이.
    MaxStatementHeight = 384,
    // 식을 IR 과 백엔드 텍스트로 내리는 재귀의 예산. BuildValueIR 과 RenderExpr 은 서로를 부르므로(벡터 연산,
    // 생성자 호출 등) 한 예산을 나눠 쓴다. RenderExpr 은 종류별 함수까지 프레임이 둘이라 두 단위로 센다.
    // 백엔드가 받는 깊이(128)보다 깊은 식만 여기에 닿는다.
    MaxLowerDepth = 2 * 128
};

enum class ExprKind { Literal, Name, Unary, Binary, Assignment, Call, Member, Index, List, Map, Lambda, Conditional, DefaultArgument };
// 드물게 쓰는 식 정보: 람다의 본문·캡처·매개변수와 호스트·타입 지정 쓰기의 헬퍼 이름. 대부분의 식 노드에는 없으므로
// 필요한 노드만 따로 가진다. 생성자·소멸자는 Statement 정의 뒤에 둔다(본문 소유).
struct ExprExtra
{
    std::size_t editorDot = std::string::npos;
    std::unique_ptr<Statement> lambda;
    struct Capture { Symbol* symbol; bool writable; };
    std::vector<Capture> captures;
    Capture* FindCapture(Symbol* symbol)
    {
        for (Capture& capture : captures)
            if (capture.symbol == symbol) return &capture;
        return nullptr;
    }
    std::vector<Symbol*> lambdaParameters;
    std::string hostWriteHelper;
    std::string typedWriteIntrinsic;
    bool typedWriteFloat = false;
    std::string extraArgument;
    ExprExtra();
    ~ExprExtra();
};
struct Expr
{
    ExprKind kind;
    int treeDepth = 1;
    Token token;
    std::size_t begin = 0, end = 0;
    // 연산자·이름 글자. 토큰 글자 표를 나눠 쓴다.
    InternedText op;
    std::vector<std::unique_ptr<Expr>> children;
    TypeId type = InvalidType;
    TypeId constructorType = InvalidType;
    TypeId jsonType = InvalidType;
    HostBindingId hostBinding = InvalidHostBinding;
    // 서명으로 검사한 내장 API 호출이면 등록부의 번호다.
    std::uint32_t api = NoApi;
    // 상수 문맥의 루트만 평가값을 소유한다. 이름 참조는 Symbol을 통해 이 값을 재사용한다.
    std::unique_ptr<ConstantValue> evaluatedConstant;
    Symbol* symbol = nullptr;
    std::size_t fieldIndex = 0;
    std::string callName;
    std::size_t functionIndex = static_cast<std::size_t>(-1);
    const HostProperty* hostProperty = nullptr;
    std::int64_t integerValue = 0;
    double floatValue = 0;
    bool constant = false;
    bool constantInitializer = false;
    bool vectorConstructor = false;
    bool enumCast = false;
    bool scriptHostRegistration = false;
    bool branchCondition = false;
    bool cellStorage = false, widen = false, constantWiden = false, clone = false, box = false;
    bool freshRecord = false; // 첫 대입에 그대로 넘길 수 있는 독립된 구조체 저장소다.
    bool receiverArgument = false;
    bool collectionCopyCall = false;
    bool indirectCall = false;
    bool vectorComponent = false;
    bool writeTarget = false;
    // 대입 대상(복합 대입 포함)인 색인 식은 읽기 검사 헬퍼로 감싸지 않는다.
    bool assignmentTarget = false;
    // outArgument: 호출 인자 앞에 out 표식이 있다(구문). outTarget: 서명의 Out 매개변수로 받아들여진 변수다.
    // outCall: Out 인자가 있는 API 호출이다. 호출 뒤 대입이 필요하므로 IR 노드로 내린다.
    bool outArgument = false, outTarget = false, outCall = false;
    // 값 타입이 null 을 담을 수 없는 맵 읽기. 없는 키는 런타임 오류다.
    bool checkedMapRead = false;
    // 문장 위치의 대입·증감. 결과가 소비되지 않으므로 IR 에 그대로 전달한다.
    bool discardResult = false;
    Expr(ExprKind k, const Token& at) : kind(k), token(at), begin(at.begin), end(at.end), op(at.text) {}
    static void* operator new(std::size_t size) { return AllocateNode(size, nullptr); }
    static void* operator new(std::size_t size, NodeArena* arena) { return AllocateNode(size, arena); }
    static void operator delete(void* pointer) { ReleaseNode(pointer); }
    static void operator delete(void* pointer, NodeArena*) { ReleaseNode(pointer); }
    // 드문 정보를 읽는다. 없는 노드는 빈 값을 본다(만들지 않는다).
    const ExprExtra& Rare() const { return rare_ ? *rare_ : EmptyRare(); }
    // 드문 정보를 쓴다. 처음 쓸 때 만든다.
    ExprExtra& MutableRare() { if (!rare_) rare_.reset(new ExprExtra()); return *rare_; }

private:
    std::unique_ptr<ExprExtra> rare_;
    static const ExprExtra& EmptyRare() { return NeoCoreInternal::ProcessConstant<ExprExtra>(); }
};

// 편집기에서도 리터럴의 타입을 구분한다. 명시적인 null은 아직 타입을 모르는 식과 다르다.
TypeId LiteralType(const TypeRegistry& types, const Expr& expression)
{
    if (expression.token.kind == TokenKind::Integer) return types.Int();
    if (expression.token.kind == TokenKind::Float) return types.Float();
    if (expression.token.kind == TokenKind::String) return types.String();
    if (expression.token.kind == TokenKind::Invalid || expression.token.kind == TokenKind::OpenString) return InvalidType;
    return expression.op == "null" ? types.Null() : types.Bool();
}

// 컴파일러와 편집기가 삼항식의 두 결과에 같은 규칙을 적용한다.
// 실제 변환과 오류 보고는 컴파일러에서만 한다. 조건이 상수여도 양쪽 타입을 모두 본다.
TypeId ConditionalType(const TypeRegistry& types, TypeId yes, TypeId no)
{
    if (yes == no) return yes == types.Void() ? InvalidType : yes;
    if (yes == types.Null() && types.AllowsNull(no)) return no;
    if (no == types.Null() && types.AllowsNull(yes)) return yes;
    if (types.IsNativeSubtype(yes, no)) return no;
    if (types.IsNativeSubtype(no, yes)) return yes;
    return types.CommonNumericType(yes, no);
}

bool IsCollectionKind(TypeKind kind)
{
    return kind == TypeKind::Array || kind == TypeKind::Array32 || kind == TypeKind::List ||
        kind == TypeKind::Map || kind == TypeKind::Set;
}

// 컴파일과 편집기 모두 원소 타입으로 지원하지 않는 API를 거른다.
std::uint32_t ExcludedApiFlags(const TypeRegistry& types, const TypeDesc& receiver)
{
    const TypeKind element = types.Get(receiver.kind == TypeKind::Map ? receiver.value : receiver.element).kind;
    if (element == TypeKind::Struct) return ApiNoStructElement;
    return IsCollectionKind(element) ? ApiNoCollectionElement : ApiNone;
}

struct TypeSyntax
{
    Token first;
    std::size_t end = 0;
    TypeId type = InvalidType;
};

struct Expr;
struct Parameter
{
    TypeSyntax type;
    Token name;
    // 구조체 필드 또는 함수 매개변수의 선언 기본값 식. 없으면 비어 있다.
    std::shared_ptr<Expr> initializer;
    // 본문 검사를 마친 스크립트 함수의 구조체 매개변수에만 설정한다.
    bool readOnlyStruct = false;
};

enum class StatementKind { Empty, Block, Declaration, Function, Expression, If, While, For, Return, Break, Continue, Import, Struct, Foreach, Yield, Switch, Case, Enum };
struct Statement
{
    StatementKind kind;
    int deferredDepth = 0;
    Token token;
    Token name;
    TypeSyntax declared;
    std::size_t end = 0;
    bool isPublic = false, isExported = false, isConst = false;
    // switch 의 default 절이다. case 절은 expressions 에 상수 레이블을 둔다.
    bool isDefault = false;
    bool invalid = false;
    // 건너뛴 본문(deferredDepth)을 끝까지 검사했다.
    bool bodyChecked = false;
    bool bodyHasSyntaxError = false;
    // 자식 문장과 식을 합친 트리 높이. 파서가 정하고 한계를 검사한다.
    int height = 1;
    std::vector<Parameter> parameters;
    std::vector<std::unique_ptr<Expr>> expressions;
    std::vector<std::unique_ptr<Statement>> children;
    Statement(StatementKind k, const Token& at) : kind(k), token(at) {}
    static void* operator new(std::size_t size) { return AllocateNode(size, nullptr); }
    static void* operator new(std::size_t size, NodeArena* arena) { return AllocateNode(size, arena); }
    static void operator delete(void* pointer) { ReleaseNode(pointer); }
    static void operator delete(void* pointer, NodeArena*) { ReleaseNode(pointer); }
};
inline ExprExtra::ExprExtra() {}
inline ExprExtra::~ExprExtra() {}

// 람다와 이름 있는 함수를 값으로 사용할 때 같은 서명을 만든다.
// 매개변수 이름과 기본값은 함수 타입에 포함되지 않는다.
TypeId FunctionValueType(TypeRegistry& types, const Statement& function)
{
    std::vector<TypeId> parameters;
    parameters.reserve(function.parameters.size());
    for (const Parameter& parameter : function.parameters) parameters.push_back(parameter.type.type);
    return types.FunctionOf(function.declared.type, parameters);
}

// 선언과 본문 위치를 먼저 수집한다. 본문은 문장별로 파싱과 타입 검사를 진행한다.
struct SourcePass
{
    const std::string& source;
    TokenTexts& texts;
    struct Body
    {
        Token close;
        bool vector2, wide, closure, indexedRow;
    };
    enum class Phase { Layout, Diagnostics, Emit };
    Phase phase = Phase::Emit;
    bool skippedBodies = false;
    bool defaults = false;
    std::size_t lastVector2 = 0, lastWide = 0, lastClosure = 0, lastRow = 0;
    // 문장별 방출 전에 지역 행의 마지막 사용까지 확인한다. 키는 선언 이름의 원본 위치다.
    std::unordered_map<std::size_t, std::vector<std::size_t>> rowFields;
    bool Emitting() const { return phase == Phase::Emit; }
    std::unordered_set<std::size_t> boxed;
    std::map<std::size_t, ConstantValue> initializers;
    std::map<HostBindingId, std::string> implementations;
    std::function<void(const Statement&, const Statement*)> observe;

    bool CheckWrites() const { return lastVector2 || (lastClosure && lastWide) || lastRow; }
    std::unordered_map<std::size_t, Body> blocks;

    // 두 슬롯 벡터는 같은 함수 안의 람다가 지역 변수를 캡처할 때만 셀이 필요하다.
    // Vector2는 지역 선언 외에 앞서 선언된 전역을 쓰는 함수도 조사한다.
    bool NeedsBody(const Statement& function, const TypeRegistry& types) const
    {
        if (!CheckWrites()) return false;
        const auto found = blocks.find(function.children[0]->token.begin);
        if (found == blocks.end()) return true;
        const Body& body = found->second;
        if (body.vector2 || (body.wide && body.closure) || body.indexedRow) return true;
        for (const auto& parameter : function.parameters)
        {
            const TypeId type = parameter.type.type;
            if (type == types.Vector2() || (body.closure &&
                (type == types.Vector3() || type == types.Vector4() || type == types.Quaternion()))) return true;
        }
        return false;
    }

    SourcePass(const std::string& s, TokenTexts& t) : source(s), texts(t) {}

    // 선언 선등록에는 파일 범위의 타입 이름과 jobs만 필요하다. 본문은 위치로 찾는다.
    std::vector<Token> Scan(bool checkRows)
    {
        Lexer lexer(source, texts);
        std::vector<Token> names;
        std::vector<std::size_t> opens;
        Token token;
        bool nextName = false, nextVector2Name = false;
        std::unordered_set<NameRef, NameHash, NameEqual> globalVector2Names, records;
        NameRef lastWord = {}, previousWord = {};
        bool rowDeclaration = false;
        int parentheses = 0;
        while (lexer.Next(token, false))
        {
            const char* word = source.data() + token.begin;
            const std::size_t n = token.end - token.begin;
            if (token.kind == TokenKind::Identifier && n > MaxEncodedBytes)
                Fail(token, "identifier exceeds 32767 UTF-8 bytes");
            if (token.kind == TokenKind::String && n > MaxEncodedBytes + 2)
            {
                token.text = texts.Intern(word, n);
                if (DecodeStringLiteral(token).size() > MaxEncodedBytes)
                    Fail(token, "string literal exceeds 32767 UTF-8 bytes");
            }
            if (opens.empty())
            {
                const bool keyword = token.kind == TokenKind::Identifier &&
                    ((n == 6 && (!std::memcmp(word, "struct", 6) || !std::memcmp(word, "import", 6))) ||
                     (n == 4 && !std::memcmp(word, "enum", 4)));
                if (nextName || keyword)
                {
                    token.text = texts.Intern(word, n);
                    if (checkRows && nextName && names.back().text == "struct")
                        records.insert(NameRef{word, n});
                    names.push_back(token);
                }
                nextName = keyword;
            }
            if (opens.empty() && n == 1)
            {
                if (*word == '(') ++parentheses;
                if (*word == ')') --parentheses;
                if (*word == '=' && parentheses > 0) defaults = true;
            }
            // 마지막 위치를 여는 괄호와 비교하면 중첩 블록의 사용도 바깥 함수에 반영된다.
            // 전역 이름은 원문을 빌린다. 반환형과 같은 이름이 걸려도 검사만 한 번 더 한다.
            if (nextVector2Name)
            {
                if (token.kind == TokenKind::Identifier) globalVector2Names.insert(NameRef{word, n});
                nextVector2Name = false;
            }
            if (token.kind == TokenKind::Identifier)
            {
                if (n == 2 && word[0] == 'f' && word[1] == 'n') lastClosure = token.end;
                else if (n == 7 && !std::memcmp(word, "Vector", 6) && word[6] == '2')
                {
                    lastVector2 = token.end;
                    nextVector2Name = opens.empty() && parentheses == 0;
                }
                else if ((n == 7 && (word[6] == '3' || word[6] == '4') && !std::memcmp(word, "Vector", 6)) ||
                    (n == 10 && !std::memcmp(word, "Quaternion", 10))) lastWide = token.end;
                else if (!globalVector2Names.empty() && !opens.empty() && globalVector2Names.count(NameRef{word, n}))
                    lastVector2 = token.end;
            }
            // T 이름 = ... [ 형태에만 사전 검사를 추가한다. 실제 타입과 쓰기는 본문에서 확인한다.
            if (!records.empty() && !opens.empty())
            {
                if (n == 1 && *word == '=' && lastWord.size && previousWord.size && records.count(previousWord))
                    rowDeclaration = true;
                if (rowDeclaration && n == 1)
                {
                    if (*word == '[') lastRow = token.end;
                    if (*word == ';' || *word == '{' || *word == '}' || *word == '[') rowDeclaration = false;
                }
                previousWord = lastWord;
                lastWord = token.kind == TokenKind::Identifier ? NameRef{word, n} : NameRef{};
            }
            if (n == 1 && *word == '{') opens.push_back(token.begin);
            if (n == 1 && *word == '}' && !opens.empty())
            {
                const std::size_t open = opens.back();
                opens.pop_back();
                blocks.emplace(open, Body{token, lastVector2 > open, lastWide > open, lastClosure > open, lastRow > open});
            }
        }
        names.push_back(token);
        return names;
    }
};

// 원본을 빌려 필요한 토큰까지만 읽는다. 타입 인자 끝의 >> 분할은 이 버퍼에만 적용한다.
struct TokenWindow
{
    Lexer lexer;
    // 토큰을 하나씩 할당하지 않는다. 앞을 더 읽어도 이미 빌려 준 토큰의 주소는 바뀌지 않는다.
    enum : std::size_t { Page = 64 };
    std::vector<std::unique_ptr<Token[]>> pages;
    std::size_t size = 0;
    explicit TokenWindow(SourcePass& pass) : lexer(pass.source, pass.texts) {}
    Token& Item(std::size_t index) { return pages[index / Page][index % Page]; }
    Token& At(std::size_t index)
    {
        while (size <= index)
        {
            if (size && Item(size - 1).kind == TokenKind::End) return Item(size - 1);
            if (size / Page == pages.size()) pages.push_back(std::unique_ptr<Token[]>(new Token[Page]));
            lexer.Next(Item(size++), true);
        }
        return Item(index);
    }
    void ResumeAfter(std::size_t index)
    {
        size = index + 1;
        lexer.ResumeAfter(Item(index));
    }
    void SkipBody(std::size_t position, const Token& close)
    {
        // 바깥 문장이 끝난 위치는 여는 괄호가 아닌 닫는 괄호 뒤다. 미리 읽은 토큰도 함께 버린다.
        Item(position - 1) = close;
        ResumeAfter(position - 1);
    }
    void Consume(std::size_t count)
    {
        assert(count <= size);
        size -= count;
        for (std::size_t i = 0; i < size; ++i) Item(i) = Item(count + i);
    }
};

// 선언 목록과 편집기 문장 경계가 같은 규칙으로 제네릭과 함수 반환 타입의 끝을 찾는다.
// 토큰을 소비하거나 타입표에 새 이름을 등록하지 않는다.
template<class KnownType>
static bool ScanEditorType(const std::vector<Token>& tokens, std::size_t& last, KnownType known)
{
    for (;;)
    {
        // 다른 모듈의 열거형·구조체를 쓰는 서명도 별칭을 포함한 원본 타입 이름으로 보여 준다.
        if (last + 2 < tokens.size() && tokens[last + 1].text == "." && tokens[last + 2].kind == TokenKind::Identifier &&
            known(tokens[last].text, true))
        {
            last += 3;
            break;
        }
        if (last >= tokens.size() || !known(tokens[last].text, false)) return false;
        const bool function = tokens[last++].text == "fn";
        if (last >= tokens.size() || (tokens[last].text != "<" && !(function && tokens[last].text == "("))) break;
        int angles = 0, parentheses = 0;
        do
        {
            const std::string& word = tokens[last++].text;
            if (word == "<") ++angles;
            else if (word == ">") --angles;
            else if (word == ">>") angles -= 2;
            else if (word == "(") ++parentheses;
            else if (word == ")") --parentheses;
        } while (last < tokens.size() && (angles > 0 || parentheses > 0));
        if (angles != 0 || parentheses != 0) return false;
        if (!function) break;
        if (last + 1 >= tokens.size() || tokens[last].text != "->") return false;
        ++last; // 함수의 반환 타입도 같은 규칙으로 읽는다.
    }
    return true;
}

class Parser
{
public:
    enum class Mode { Compile, Editor, SyntaxOnly };

    // 토큰 배열을 넘겨받는다. 파서가 `>>`를 둘로 나누며 배열을 고치므로 자기 것이어야 하고, 호출한 쪽은 파싱 뒤에
    // 배열을 쓰지 않으므로 복사하지 않고 옮긴다.
    // arena 가 있으면 노드를 거기서 받는다. 노드는 arena 보다 먼저 소멸해야 한다.
    Parser(std::vector<Token> tokens, TypeRegistry& types, Recovery* recovery = nullptr, NodeArena* arena = nullptr,
        Mode mode = Mode::Compile, std::map<std::size_t, TypeId>* editorConstructors = nullptr,
        const std::set<std::string>* editorAliases = nullptr)
        : tokens_(std::move(tokens)), types_(types), recovery_(recovery), arena_(arena), mode_(mode),
          editorConstructors_(editorConstructors), editorAliases_(editorAliases) {}

    TypeId ReadEditorType(bool parameter)
    {
        const TypeId type = ParseType().type;
        if (parameter)
        {
            // 가져온 공개 함수의 매개변수에는 타입 뒤에 이름과 선택적인 기본값이 붙는다.
            Name();
            if (At("=")) return type;
        }
        return Peek().kind == TokenKind::End ? type : InvalidType;
    }

    std::unique_ptr<Expr> ReadDefault()
    {
        std::unique_ptr<Expr> value = ParseExpression();
        if (Peek().kind != TokenKind::End) Fail(Peek(), "expected one constant default expression");
        return value;
    }

    std::vector<std::unique_ptr<Statement>> Read(SourcePass* pass = nullptr)
    {
        // 이름을 먼저 등록하여 뒤에서 정의된 구조체·열거형도 필드·함수 서명에서 찾는다.
        int braces = 0;
        std::set<std::string> declarations;
        bool jobTypesDeclared = false;
        for (std::size_t i = 0; i + 1 < tokens_.size(); ++i)
        {
            // jobs를 가져올 때 등록해 기존 스키마와 이미지의 타입 번호를 보존한다.
            if (!braces && !jobTypesDeclared && tokens_[i].text == "import" && tokens_[i + 1].text == "jobs")
            {
                if (!types_.DeclareJobTypes()) Fail(tokens_[i + 1], "jobs requires the built-in types JobPool and JobResult");
                jobTypesDeclared = true;
            }
            if (braces == 0 && (tokens_[i].text == "struct" || tokens_[i].text == "enum"))
            {
                const Token& name = tokens_[i + 1];
                try
                {
                    const bool isEnum = tokens_[i].text == "enum";
                    CheckDeclarationName(name, isEnum ? NameRole::Enum : NameRole::Structure);
                    if (!declarations.insert(name.text).second ||
                        (isEnum ? types_.DeclareEnum(name.text) : types_.DeclareStruct(name.text)) == InvalidType)
                        Fail(name, isEnum ? "duplicate or invalid enum name" : "duplicate or invalid structure name");
                }
                catch (const Diagnostic& error) { ReportParseError(error); }
            }
            // Scan은 파일 범위 이름만 남긴다. 이름 대신 나온 여는 중괄호에는 이 목록에 짝이 없다.
            if (!pass)
            {
                // 짝 없는 닫는 중괄호 뒤도 파일 범위로 보아 다음 타입 이름을 등록한다.
                if (tokens_[i].text == "{") ++braces;
                else if (tokens_[i].text == "}" && braces > 0) --braces;
            }
        }
        std::vector<std::unique_ptr<Statement>> program;
        if (pass)
        {
            pass_ = pass;
            window_.reset(new TokenWindow(*pass));
            std::vector<Token>().swap(tokens_);
        }
        while (Peek().kind != TokenKind::End)
        {
            if (mode_ == Mode::SyntaxOnly)
            {
                const auto mark = arena_->Save();
                auto node = ReadStatement(true);
                if (node->kind == StatementKind::Function && node->children[0]->deferredDepth)
                    CheckBodySyntax(*node->children[0], *pass, types_, recovery_, *arena_);
                node.reset();
                arena_->Rewind(mark);
            }
            else program.push_back(ReadStatement(true));
            if (window_) Consume();
        }
        return program;
    }

    static void CheckBodySyntax(const Statement& body, SourcePass& pass, TypeRegistry& types,
        Recovery* recovery, NodeArena& arena)
    {
        Parser parser({}, types, recovery, &arena);
        parser.StartBody(pass, body.token, body.deferredDepth, false);
        std::size_t end = 0;
        for (;;)
        {
            const auto mark = arena.Save();
            if (!parser.NextStatement(end)) break;
            arena.Rewind(mark);
        }
    }

    static void UpdateHeight(Statement& statement)
    {
        // else if 연쇄는 파서처럼 반복해서 처리한다.
        std::vector<Statement*> chain;
        Statement* node = &statement;
        for (;;)
        {
            if (node->deferredDepth) break;
            const bool more = node->kind == StatementKind::If && node->children.size() == 2 &&
                node->children.back()->kind == StatementKind::If;
            for (std::size_t i = 0; i < node->children.size() - (more ? 1 : 0); ++i)
                if (!node->children[i]->children.empty()) UpdateHeight(*node->children[i]);
            if (!more) { MeasureStatement(*node); break; }
            chain.push_back(node);
            node = node->children.back().get();
        }
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) MeasureStatement(**it);
    }

    void StartBody(SourcePass& pass, const Token& open, int depth, bool deferBlocks = true)
    {
        depth_ = depth;
        bodyPass_ = deferBlocks ? &pass : nullptr;
        window_.reset(new TokenWindow(pass));
        window_->lexer.ResumeAfter(open);
    }

    std::unique_ptr<Statement> NextStatement(std::size_t& end)
    {
        if (At("}")) return {};
        if (Peek().kind == TokenKind::End) Fail(Peek(), "expected '}'");
        auto statement = ReadStatement(false);
        end = window_->Item(position_ - 1).end;
        Consume();
        return statement;
    }

private:
    SourcePass* pass_ = nullptr;
    SourcePass* bodyPass_ = nullptr;
    // 람다 캡처와 foreach의 행 대여 판단은 해당 문장의 자식들을 함께 검사한다.
    struct WholeStatement
    {
        SourcePass*& active;
        SourcePass* saved;
        explicit WholeStatement(SourcePass*& p) : active(p), saved(p) { active = nullptr; }
        ~WholeStatement() { active = saved; }
    };
    std::unique_ptr<TokenWindow> window_;
    void Consume()
    {
        window_->Consume(position_);
        position_ = 0;
    }
    std::vector<Token> tokens_;
    TypeRegistry& types_;
    std::size_t position_ = 0;
    int depth_ = 0;
    std::size_t recoveredStatements_ = 0;
    Recovery* recovery_;
    NodeArena* arena_;
    Mode mode_;
    std::map<std::size_t, TypeId>* editorConstructors_;
    const std::set<std::string>* editorAliases_;

    bool EditorEnd() const { return mode_ == Mode::Editor && Peek().kind == TokenKind::End; }

    void ReportParseError(const Diagnostic& error) const
    {
        // 편집기 조회는 오류가 많은 문서에서도 커서 위치까지 읽는다. 진단 보고와 개수 제한은 컴파일할 때 적용한다.
        if (mode_ == Mode::Editor) return;
        if (!recovery_) throw;
        recovery_->Add(error);
    }

    // 람다 본문을 옮기거나 지역 이름을 바꾸기 전에 원본 문자열 위치에서 검사한다.
    // 따옴표는 이미 닫혔으므로 오류가 있어도 문장을 유지해 뒤의 진단을 계속한다.
    void CheckUnicodeEscapes(const Token& token) const
    {
        if (token.text.str().find("\\u") == std::string::npos) return;
        try { DecodeStringLiteral(token); }
        catch (const Diagnostic& error) { ReportParseError(error); }
    }

    // 실패한 문장은 균형이 맞는 문장 끝 또는 블록 끝까지 버린다. 중간 AST는 실행에 사용하지 않는다.
    std::unique_ptr<Statement> ReadStatement(bool topLevel)
    {
        const std::size_t first = position_;
        const int depth = depth_;
        try
        {
            std::unique_ptr<Statement> statement = ParseStatement(topLevel);
            MeasureStatement(*statement);
            return statement;
        }
        catch (const Diagnostic& error)
        {
            if (!bodyPass_ || window_->Item(first).text != "switch")
                return SkipFailedStatement(error, first, depth, topLevel);
        }
        // 뒤 절의 오류로 앞 절의 지연 블록까지 사라졌으므로 원문에서 이 switch를 다시 읽는다.
        // MSVC에서는 catch를 벗어나야 첫 파싱에 쓴 스택을 재사용할 수 있다.
        WholeStatement whole(bodyPass_);
        depth_ = depth;
        position_ = first;
        window_->ResumeAfter(first);
        return ReadStatement(topLevel);
    }

    // catch 절 안에서만 호출한다. 복구하지 않는 모드에서는 잡은 진단을 다시 던진다.
    std::unique_ptr<Statement> SkipFailedStatement(const Diagnostic& error, std::size_t first, int depth, bool topLevel)
    {
        ReportParseError(error); depth_ = depth;
        int braces = 0, parentheses = 0, brackets = 0;
        // if 문은 이어진 else 가지까지가 한 문장이다. 가지 하나에서 끊으면 남은 else 가 문장마다 오류를 낸다.
        const auto token = [&](std::size_t index) -> const Token& {
            return window_ ? window_->At(index) : tokens_[std::min(index, tokens_.size() - 1)];
        };
        const bool conditional = token(first).text == "if";
        std::size_t next = first;
        for (; token(next).kind != TokenKind::End; ++next)
        {
            const std::string& text = token(next).text;
            if (text == "{") ++braces;
            else if (text == "}")
            {
                if (braces == 0) break;
                if (--braces == 0 && parentheses == 0 && brackets == 0)
                {
                    if (conditional && token(next + 1).text == "else") continue;
                    ++next; if (token(next).text == ";") ++next; break;
                }
            }
            else if (text == "(") ++parentheses;
            else if (text == ")") { if (parentheses > 0) --parentheses; }
            else if (text == "[") ++brackets;
            else if (text == "]") { if (brackets > 0) --brackets; }
            else if (text == ";" && braces == 0 && parentheses == 0 && brackets == 0)
            {
                if (conditional && token(next + 1).text == "else") continue;
                ++next; break;
            }
        }
        position_ = next;
        if (topLevel && position_ == first && Peek().kind != TokenKind::End) ++position_;
        std::unique_ptr<Statement> empty(new (arena_) Statement(StatementKind::Empty, token(first)));
        empty->invalid = true;
        ++recoveredStatements_;
        // 본문이 미완성인 단일 문장도 마지막 삽입 위치를 감싸야 반복 변수가 보인다.
        empty->end = Peek().begin + (EditorEnd() || (mode_ == Mode::Editor && At("}")) ? 1 : 0);
        return empty;
    }

    // 본문을 미리 읽으면 검사기가 시작되기 전에 이미 깨진 문장이 빈 문장으로 바뀌어 있다.
    void ReadFunctionBody(Statement& function)
    {
        const std::size_t before = recoveredStatements_;
        function.children.push_back(ReadStatement(false));
        function.bodyHasSyntaxError = recoveredStatements_ != before;
    }

    // 자식이 정해진 뒤에 부른다. 연쇄의 안쪽 문장부터 불러야 한다.
    static void MeasureStatement(Statement& statement)
    {
        for (const auto& child : statement.children) statement.height = std::max(statement.height, child->height + 1);
        for (const auto& expression : statement.expressions) statement.height = std::max(statement.height, expression->treeDepth + 1);
        for (const Parameter& parameter : statement.parameters)
            if (parameter.initializer) statement.height = std::max(statement.height, parameter.initializer->treeDepth + 1);
        if (statement.height > MaxStatementHeight) Fail(statement.token, "source nesting exceeds compiler limit");
    }

    struct Depth
    {
        int& value;
        // 실패하면 값을 올리지 않는다. 생성자가 던지면 소멸자가 돌지 않기 때문이다.
        Depth(int& v, const Token& at) : value(v)
        {
            if (value >= MaxParseDepth) Fail(at, "source nesting exceeds compiler limit");
            ++value;
        }
        ~Depth() { --value; }
    };

    const Token& Peek(std::size_t ahead = 0) const
    {
        return window_ ? window_->At(position_ + ahead) : tokens_[std::min(position_ + ahead, tokens_.size() - 1)];
    }
    bool At(const char* text) const { return Peek().text == text; }
    Token Take() { Token token = Peek(); ++position_; return token; }
    bool Accept(const char* text) { if (!At(text)) return false; ++position_; return true; }
    Token Expect(const char* text)
    {
        if (!At(text)) Fail(Peek(), std::string("expected '") + text + "'");
        return Take();
    }

    // 편집 중인 식 다음 줄에서 선언을 찾는다. fn과 set은 멤버 이름으로도 쓸 수 있고
    // 람다와 생성자는 인자로도 올 수 있으므로 타입 뒤에 선언할 이름까지 있는지 본다.
    bool EditorDeclarationAhead() const
    {
        if (Peek(1).kind == TokenKind::Identifier) return Peek(1).text != "is" && Peek(1).text != "as";
        if (!((At("fn") && Peek(1).text == "(") || (Peek(1).text == "<" &&
            (At("array") || At("array32") || At("set") || At("coroutine"))) || Peek(1).text == ".")) return false;
        std::size_t name = position_;
        if (!ScanEditorType(tokens_, name, [](const std::string&, bool) { return true; })) return false;
        return name < tokens_.size() && tokens_[name].kind == TokenKind::Identifier && !IsReserved(tokens_[name].text);
    }

    // 한 줄 함수에서 따옴표를 닫지 않으면 그 줄의 닫는 중괄호도 문자열 안에 남는다.
    // 다음 줄에서 파일 범위 선언이 명확할 때만 함수 본문을 끝낸다. 일반 호출은 본문에 둔다.
    bool EditorDeclarationAfterString() const
    {
        if (mode_ != Mode::Editor || !position_ || tokens_[position_ - 1].kind != TokenKind::OpenString) return false;
        if (At("public") || At("export") || At("import")) return true;
        if (Peek().kind != TokenKind::Identifier || At("return")) return false;
        std::size_t name = position_;
        return ScanEditorType(tokens_, name, [](const std::string&, bool) { return true; }) &&
            name + 1 < tokens_.size() && tokens_[name].kind == TokenKind::Identifier && tokens_[name + 1].text == "(";
    }

    // 편집 중인 식과 문장이 닫히지 않아도 바깥 블록과 람다의 범위를 보존한다.
    bool EditorBoundary() const
    {
        if (mode_ != Mode::Editor) return false;
        // 삼항식의 콜론 앞에서 덜 쓴 호출도 여기서 끝낸다. 콜론은 삼항식이 읽는다.
        if (EditorEnd() || At("}") || At(";") || At(":")) return true;
        // 자동으로 닫힌 호출에서 쉼표 뒤의 인자를 입력하는 동안에도 호출 대상을 유지한다.
        if (At(")") && position_ && tokens_[position_ - 1].text == ",") return true;
        // 멤버를 입력하는 줄과 다음 문장의 시작을 구분한다.
        if (!position_) return false;
        if (Peek().kind != TokenKind::Identifier && !At("{") && !At("++") && !At("--")) return false;
        const Token& last = tokens_[position_ - 1];
        if (last.line >= Peek().line) return false;
        if (last.kind == TokenKind::OpenString || last.kind == TokenKind::Invalid) return true;
        // Name()이 거부할 예약어를 다음 줄에서 멤버 이름으로 읽으면 앞의 수신자까지 사라진다.
        if (last.text == ".")
            return Peek().kind != TokenKind::Identifier || IsReserved(Peek().text) || EditorDeclarationAhead();
        if (last.text == "(" || last.text == "," || last.text == ":")
        {
            // 맵 리터럴은 첫 항목의 콜론보다 먼저 문장이 끝나지 않는다. 모호하면 인자로 계속 읽는다.
            if (At("{"))
            {
                for (std::size_t i = position_ + 1; i < tokens_.size(); ++i)
                {
                    const auto& word = tokens_[i].text;
                    if (word == ";") return true;
                    if (word == ":" || word == "{" || word == "}") break;
                }
                return false;
            }
            // 인자나 삼항식의 거짓 가지를 다음 줄에 이어 쓸 수 있다. 새 선언은 다음 문장에 남긴다.
            if (Peek().kind != TokenKind::Identifier || At("out")) return false;
            if (EditorDeclarationAhead()) return true;
            return IsReserved(Peek().text) && !At("true") && !At("false") && !At("null") &&
                !At("int") && !At("float") && !At("string") && !At("array") && !At("array32");
        }
        // 세미콜론을 입력하기 전에도 완성된 호출·색인과 다음 문장을 함께 버리지 않는다.
        if ((last.text == ")" || last.text == "]") && Peek().kind == TokenKind::Identifier) return true;
        return position_ >= 2 && tokens_[position_ - 2].text == ".";
    }
    std::size_t ClosingEnd(const char* text)
    {
        // 편집 중 세미콜론이나 닫는 괄호가 없어도 바깥 블록의 닫는 중괄호를 소비하지 않는다.
        if (EditorBoundary() && !At(text)) return Peek().begin + 1;
        return Expect(text).end;
    }

    // 편집 중 콜론이나 거짓 가지가 없어도 참 가지의 멤버와 인자 안내를 보존한다.
    // 중첩된 식도 바깥 호출이나 색인의 구분자를 소비하지 않고 여기서 끝낸다.
    bool ReadConditionalElseStart()
    {
        if (mode_ != Mode::Editor) { Expect(":"); return true; }
        return Accept(":") && !EditorBoundary() && !At(")") && !At("]") && !At(",");
    }

    // 편집 중에는 제어문의 본문이 아직 없어도 지금까지 읽은 조건식과 범위식을 보존한다.
    // 닫는 괄호나 범위식이 빠지면 명시적인 블록만 본문으로 읽는다.
    // 다음 문장을 본문으로 읽으면 그 문장의 선언이 바깥 범위에서 사라진다.
    bool ReadControlBodyStart(Statement& statement, bool complete = true)
    {
        if (mode_ != Mode::Editor) { Expect(")"); return true; }
        const bool closed = Accept(")");
        if (At("{")) return true;
        if (closed && complete && statement.kind != StatementKind::Switch) return true;
        statement.end = Peek().begin + 1;
        return false;
    }

    Token TypeClose()
    {
        if (At(">>"))
        {
            static const NeoCoreInternal::ProcessStorage<std::string> closing(">");
            Token first = Peek();
            first.text = InternedText::Borrow(closing.Get()); --first.end;
            Token& second = window_ ? window_->At(position_) : tokens_[position_];
            second.text = InternedText::Borrow(closing.Get()); ++second.begin; ++second.column;
            return first;
        }
        return Expect(">");
    }

    Token Name()
    {
        if (Peek().kind != TokenKind::Identifier) Fail(Peek(), "expected an identifier");
        if (IsReserved(Peek().text)) Fail(Peek(), "'" + Peek().text + "' is reserved and cannot be used as an identifier");
        return Take();
    }

    enum class NameRole { Variable, Function, Structure, Enum };

    static void CheckDeclarationName(const Token& name, NameRole role)
    {
        const bool typeName = role == NameRole::Structure || role == NameRole::Enum;
        if (name.kind != TokenKind::Identifier)
            Fail(name, role == NameRole::Enum ? "expected an enum name" :
                role == NameRole::Structure ? "expected a struct name" : "expected an identifier");

        // 단독 이름은 함수·타입 문법과 충돌할 수 있다. 점 뒤의 멤버 이름은 이 검사를 거치지 않는다.
        const char* reason = "";
        if (name.text == "fn") reason = "; 'fn' introduces a function type or lambda";
        else if (name.text == "set") reason = "; 'set' introduces a set type or constructor";
        else if (typeName && name.text == "coroutine") reason = "; 'coroutine' introduces a coroutine type";
        else if (role == NameRole::Enum && IsCoreApiModule(name.text))
            Fail(name, "an enum cannot have the same name as a built-in module: " + name.text);
        else if (!IsReserved(name.text)) return;

        const char* kind = role == NameRole::Enum ? "an enum" : role == NameRole::Structure ? "a struct" :
            role == NameRole::Function ? "a function" : "a variable";
        Fail(name, "'" + name.text + "' is reserved and cannot be used as " + kind + " name" + reason);
    }

    Token DeclarationName(NameRole role = NameRole::Variable)
    {
        CheckDeclarationName(Peek(), role);
        return Take();
    }

    TypeId FindType(const std::string& name) const
    {
        // 내장 타입도 같은 이름표에 있다. 한 번만 찾는다.
        return types_.LookupNamed(name);
    }

    // 편집기 조회 전용. 타입표에 없는 이름으로 시작하는 `Type name` 또는 `alias.Type name` 을 선언으로 읽는다.
    bool UnknownTypeDeclarationAhead() const
    {
        if (mode_ != Mode::Editor || Peek().kind != TokenKind::Identifier || IsReserved(Peek().text)) return false;
        if (Peek(1).text != ".") return Peek(1).kind == TokenKind::Identifier && !IsReserved(Peek(1).text);
        if (Peek(2).kind != TokenKind::Identifier || IsReserved(Peek(2).text) ||
            Peek(3).kind != TokenKind::Identifier || IsReserved(Peek(3).text)) return false;
        // this. 또는 this.Pos 뒤에 오는 다음 줄을 선언에 합치지 않는다.
        // 실제로 가져온 모듈의 alias.Type name은 점 뒤나 변수 이름 앞에서 줄을 나눌 수 있다.
        return Peek(1).line == Peek(3).line || (editorAliases_ && editorAliases_->count(Peek().text));
    }

    TypeSyntax ParseType()
    {
        Depth guard(depth_, Peek());
        TypeSyntax result;
        // out 은 타입 이름이 될 수 없다. 타입 자리에서 뒤에 이름이 이어지면 Out 매개변수를 선언하려는 것이다.
        if (At("out") && Peek(1).kind == TokenKind::Identifier)
            Fail(Peek(), "out parameters belong to registered API signatures only; user-defined functions, function types and lambdas cannot declare them");
        result.first = Take();
        result.end = result.first.end;
        result.type = FindType(result.first.text);
        if (result.first.text == "fn")
        {
            Expect("(");
            std::vector<TypeId> parameters;
            if (!At(")")) do
            {
                if (parameters.size() >= MaxFunctionTypeParameters) Fail(Peek(), "function type exceeds " + std::to_string(MaxFunctionTypeParameters) + " parameters");
                parameters.push_back(ParseType().type);
            } while (Accept(","));
            Expect(")"); Expect("->");
            const TypeSyntax returnType = ParseType();
            result.type = types_.FunctionOf(returnType.type, parameters);
            result.end = returnType.end;
        }
        if (result.first.text == "list" || result.first.text == "map" || result.first.text == "array" || result.first.text == "array32" || result.first.text == "set" || result.first.text == "coroutine")
        {
            Expect("<");
            const TypeSyntax first = ParseType();
            if (result.first.text == "coroutine")
            {
                result.type = types_.CoroutineOf(first.type);
                if (result.type == InvalidType) Fail(first.first, "a coroutine requires a complete function signature returning void");
            }
            else if (result.first.text == "array32")
            {
                result.type = types_.Array32Of(first.type);
                if (result.type == InvalidType) Fail(first.first, Array32ElementTypeError);
            }
            else if (result.first.text == "array")
            {
                result.type = types_.ArrayOf(first.type);
                if (result.type == InvalidType) Fail(first.first, ArrayElementTypeError);
            }
            else if (result.first.text == "list")
            {
                if (!types_.IsStorable(first.type))
                    Fail(first.first, "list elements must have a value type");
                result.type = types_.ListOf(first.type);
            }
            else if (result.first.text == "set")
            {
                result.type = types_.SetOf(first.type);
                if (result.type == InvalidType) Fail(first.first, SetElementTypeError);
            }
            else
            {
                if (!types_.IsCollectionKey(first.type)) Fail(first.first, MapKeyTypeError);
                Expect(",");
                const TypeSyntax value = ParseType();
                result.type = types_.MapOf(first.type, value.type);
                if (result.type == InvalidType) Fail(value.first, MapValueTypeError);
            }
            result.end = TypeClose().end;
        }
        if (result.type == InvalidType && mode_ == Mode::Editor && result.first.kind == TokenKind::Identifier && !IsReserved(result.first.text))
        {
            // 편집기 조회에는 호스트 타입과 다른 모듈의 구조체가 등록돼 있지 않다. 모르는 이름을 자리 표시 타입으로 받아
            // 그 타입을 쓰는 선언과 함수 본문을 계속 읽는다. alias.Type 은 한 이름으로 합친다.
            std::string name = result.first.text;
            if (At(".") && Peek(1).kind == TokenKind::Identifier)
            {
                Take();
                const Token member = Take();
                name += "." + member.text;
                result.end = member.end;
            }
            result.type = types_.LookupNamed(name);
            if (result.type == InvalidType) result.type = types_.DeclareStruct(name);
        }
        if (result.type == InvalidType)
            Fail(result.first, "unknown type '" + types_.DiagnosticIdentifier(result.first.text) + "'");
        const TypeKind kind = types_.Get(result.type).kind;
        if (kind != TypeKind::Void && !types_.IsStorable(result.type))
            Fail(result.first, "type '" + result.first.text + "' is not supported by this compiler stage");
        // null 가능성은 타입이 정한다: 문자열·컬렉션·함수값·호스트 객체는 항상 null 을 담을 수 있고
        // 숫자·bool·벡터·구조체는 담을 수 없다. 별도 표기는 받지 않는다.
        if (At("?"))
            Fail(Peek(), types_.AllowsNull(result.type)
                ? "nullability is implied by the type; remove '?'"
                : "'" + types_.DiagnosticName(result.type) + "' can never be null; remove '?'");
        if (At("&"))
            Fail(Peek(), "reference types are not supported; pass and return values instead");
        return result;
    }

    // 구조체 선언. public 은 모듈 결합기가 가시성에 쓰고, 루트 파일에서는 효과가 없다.
    std::unique_ptr<Statement> ParseStruct(const Token& at, bool topLevel, bool isPublic)
    {
        if (!topLevel) Fail(at, "structures are only allowed at file scope");
        std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Struct, at));
        s->isPublic = isPublic;
        s->name = DeclarationName(NameRole::Structure);
        s->declared.type = types_.LookupNamed(s->name.text);
        Expect("{");
        std::vector<StructField> fields;
        while (!At("}"))
        {
            Parameter field;
            field.type = ParseType();
            field.name = Name();
            if (fields.size() >= MaxStructFields) Fail(field.name, "struct exceeds " + std::to_string(MaxStructFields) + " fields");
            // 기본값은 상수식이어야 한다. 검사 단계에서 const 이름을 풀어 평가하고 타입 표에 값으로 보관한다.
            if (Accept("=")) field.initializer = std::shared_ptr<Expr>(ParseExpression().release());
            Expect(";");
            fields.push_back(StructField(field.name.text, field.type.type));
            s->parameters.push_back(field);
        }
        Take(); s->end = Expect(";").end;
        std::string error;
        if (!types_.DefineStructFields(s->declared.type, fields, &error)) Fail(s->name, error);
        return s;
    }

    std::unique_ptr<Statement> ParseEnum(const Token& at, bool topLevel, bool isPublic)
    {
        if (!topLevel) Fail(at, "enums are only allowed at file scope");
        std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Enum, at));
        s->isPublic = isPublic;
        s->name = DeclarationName(NameRole::Enum);
        s->declared.type = types_.LookupNamed(s->name.text);
        Expect("{");
        while (!At("}"))
        {
            Parameter member;
            member.name = Name();
            if (Accept("=")) member.initializer.reset(ParseExpression().release());
            s->parameters.push_back(member);
            if (!Accept(",")) break;
        }
        Expect("}");
        s->end = Expect(";").end;
        return s;
    }

    std::unique_ptr<Statement> ParseSwitch(const Token& at)
    {
        // 레거시 switch 와 같은 문법이다. 절 본문은 다음 case/default/'}' 까지이며 fallthrough 는 없다.
        std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Switch, at));
        Expect("("); s->expressions.push_back(ParseExpression());
        if (!ReadControlBodyStart(*s)) return s;
        Expect("{");
        while (!At("}") && !EditorEnd())
        {
            const Token label = Peek();
            if (label.kind == TokenKind::End) Fail(label, "expected '}'");
            std::unique_ptr<Statement> clause(new (arena_) Statement(StatementKind::Case, label));
            if (Accept("case"))
            {
                do clause->expressions.push_back(ParseExpression()); while (Accept(","));
            }
            else if (Accept("default")) clause->isDefault = true;
            else Fail(label, "expected 'case' or 'default' in switch");
            clause->end = Expect(":").end;
            while (!At("case") && !At("default") && !At("}") && !EditorEnd())
            {
                if (Peek().kind == TokenKind::End) Fail(Peek(), "expected '}'");
                clause->children.push_back(ReadStatement(false));
                clause->end = clause->children.back()->end;
            }
            if (EditorEnd()) clause->end = Peek().begin + 1;
            MeasureStatement(*clause);
            s->children.push_back(std::move(clause));
        }
        s->end = EditorEnd() ? Peek().begin + 1 : Take().end;
        return s;
    }

    std::unique_ptr<Statement> ParseStatement(bool topLevel)
    {
        Depth guard(depth_, Peek());
        const Token at = Peek();
        if (Accept(";")) { std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Empty, at)); s->end = at.end; return s; }
        if (Accept("{"))
        {
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Block, at));
            if (bodyPass_)
            {
                const auto found = bodyPass_->blocks.find(at.begin);
                if (found != bodyPass_->blocks.end())
                {
                    s->deferredDepth = depth_;
                    s->end = found->second.close.end;
                    window_->SkipBody(position_, found->second.close);
                    return s;
                }
            }
            while (!At("}"))
            {
                if (Peek().kind == TokenKind::End)
                {
                    // 편집 중인 열린 블록은 파일 끝의 삽입 위치까지 범위에 포함한다.
                    if (mode_ == Mode::Editor) { s->end = Peek().begin + 1; return s; }
                    Fail(Peek(), "expected '}'");
                }
                if (EditorDeclarationAfterString()) { s->end = Peek().begin; return s; }
                s->children.push_back(ReadStatement(false));
            }
            s->end = Take().end;
            return s;
        }
        if (At("var") || At("fun")) Fail(at, "NeoCore requires explicit types; 'var' and 'fun' declarations are not supported");
        if (At("int32") || At("float32") || At("any")) Fail(at, "this name is not a user-declarable type");
        if (Accept("struct")) return ParseStruct(at, topLevel, false);
        if (Accept("enum")) return ParseEnum(at, topLevel, false);
        if (At("class")) Fail(at, "this statement is not supported by this compiler stage");
        if (At("case") || At("default")) Fail(at, "'case' and 'default' are only allowed inside a switch");
        if (Accept("switch")) return ParseSwitch(at);
        if (Accept("import"))
        {
            if (!topLevel) Fail(at, "import is only allowed at file scope");
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Import, at));
            s->name = Name();
            if (!IsCoreApiModule(s->name.text)) Fail(s->name, "user modules are not supported by this compiler stage");
            Expect(";");
            return s;
        }
        if (Accept("if"))
        {
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::If, at));
            Expect("("); s->expressions.push_back(ParseExpression());
            if (!ReadControlBodyStart(*s)) return s;
            s->children.push_back(ReadStatement(false));
            // else if 연쇄는 재귀 없이 읽는다. 트리 모양은 그대로(else 가지에 다음 if)이고 파서 깊이를 쓰지 않는다.
            std::vector<Statement*> chain(1, s.get());
            while (Accept("else"))
            {
                Statement& tail = *chain.back();
                if (!At("if")) { tail.children.push_back(ReadStatement(false)); break; }
                // 이어지는 if 의 머리에서 난 오류는 그 가지만 버린다. 한 문장으로 읽을 때와 같은 복구다.
                const std::size_t first = position_;
                const int depth = depth_;
                try
                {
                    if (chain.size() > MaxElseIfChain) Fail(Peek(), "else-if chain exceeds compiler limit");
                    std::unique_ptr<Statement> next(new (arena_) Statement(StatementKind::If, Take()));
                    Expect("("); next->expressions.push_back(ParseExpression());
                    if (!ReadControlBodyStart(*next))
                    {
                        MeasureStatement(*next);
                        tail.children.push_back(std::move(next));
                        break;
                    }
                    next->children.push_back(ReadStatement(false));
                    chain.push_back(next.get());
                    tail.children.push_back(std::move(next));
                }
                catch (const Diagnostic& error)
                {
                    tail.children.push_back(SkipFailedStatement(error, first, depth, false));
                    break;
                }
            }
            // 끝 위치와 높이는 안쪽 가지부터 정한다. 가장 바깥 문장의 높이는 ReadStatement 가 잰다.
            for (std::size_t i = chain.size(); i-- > 0;)
            {
                chain[i]->end = chain[i]->children.back()->end;
                if (i != 0) MeasureStatement(*chain[i]);
            }
            return s;
        }
        if (Accept("while"))
        {
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::While, at));
            Expect("("); s->expressions.push_back(ParseExpression());
            if (!ReadControlBodyStart(*s)) return s;
            s->children.push_back(ReadStatement(false));
            s->end = s->children.back()->end;
            return s;
        }
        if (Accept("for"))
        {
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::For, at));
            Expect("("); s->declared = ParseType(); s->name = DeclarationName(); Expect("in");
            bool complete = true;
            if (mode_ == Mode::Editor)
            {
                // 덜 쓴 멤버 접근 뒤의 선언을 반복문 본문으로 읽지 않는다.
                for (int bound = 0; bound < 2; ++bound)
                {
                    if (bound && !Accept(",")) break;
                    if (At(",") || At(")") || EditorBoundary()) continue;
                    s->expressions.push_back(ParseExpression());
                    if (s->expressions.back()->op == ".") complete = false;
                }
                complete = complete && s->expressions.size() == 2;
            }
            else
            {
                s->expressions.push_back(ParseExpression());
                Expect(",");
                s->expressions.push_back(ParseExpression());
                if (At(",")) Fail(Peek(), "for accepts only start and end bounds and always increments by 1");
            }
            if (!ReadControlBodyStart(*s, complete)) return s;
            s->children.push_back(ReadStatement(false));
            s->end = s->children.back()->end;
            return s;
        }
        if (Accept("return"))
        {
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Return, at));
            if (!At(";")) s->expressions.push_back(ParseExpression());
            s->end = ClosingEnd(";");
            return s;
        }
        if (Accept("foreach"))
        {
            WholeStatement whole(bodyPass_);
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Foreach, at));
            Expect("(");
            do { Parameter p; p.type = ParseType(); p.name = DeclarationName(); s->parameters.push_back(p); } while (Accept(","));
            if (s->parameters.size() > 2) Fail(at, "foreach accepts one value or a key and value");
            Expect("in"); s->expressions.push_back(ParseExpression());
            if (!ReadControlBodyStart(*s)) return s;
            s->children.push_back(ReadStatement(false));
            s->end = s->children.back()->end;
            return s;
        }
        if (Accept("yield"))
        {
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Yield, at));
            s->end = Expect(";").end;
            return s;
        }
        if (At("break") || At("continue"))
        {
            const StatementKind kind = At("break") ? StatementKind::Break : StatementKind::Continue;
            Take();
            std::unique_ptr<Statement> s(new (arena_) Statement(kind, at));
            s->end = Expect(";").end;
            return s;
        }
        // 편집 중에는 모듈 별칭이 붙은 열거형도 원래 이름으로 남아 있다.
        const std::size_t close = mode_ == Mode::Editor && Peek(3).text == "." ? 5 : 3;
        const bool arrayConstructor = (At("array") || At("array32") || At("set")) && Peek(1).text == "<" &&
            Peek(close).text == ">" && Peek(close + 1).text == "(";
        if (At("public") || At("export") || At("const") || At("fn") || At("list") || At("map") || (At("coroutine") && Peek(1).text == "<") || ((At("array") || At("array32") || At("set")) && !arrayConstructor) || (FindType(Peek().text) != InvalidType && (Peek(1).kind == TokenKind::Identifier || Peek(1).text == "?" || Peek(1).text == "&"))
            || UnknownTypeDeclarationAhead())
        {
            std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Declaration, at));
            while (At("public") || At("export") || At("const"))
            {
                const Token modifier = Take();
                if (!topLevel) Fail(modifier, "public, export and const are only allowed at file scope");
                bool& flag = modifier.text == "public" ? s->isPublic : modifier.text == "export" ? s->isExported : s->isConst;
                if (flag) Fail(modifier, "duplicate declaration modifier");
                flag = true;
            }
            if (At("enum"))
            {
                if (s->isExported || s->isConst) Fail(Peek(), "an enum declaration only accepts the public modifier");
                Take();
                return ParseEnum(at, topLevel, s->isPublic);
            }
            if (At("struct"))
            {
                // 구조체 타입은 모듈에 공개할 수 있지만 호스트 export 대상이나 상수는 아니다.
                if (s->isExported) Fail(Peek(), "a structure cannot be exported; export the functions or variables that use it");
                if (s->isConst) Fail(Peek(), "a structure cannot be const");
                Take();
                return ParseStruct(at, topLevel, s->isPublic);
            }
            if (At("var") || At("fun") || At("int32") || At("float32") || At("any"))
                Fail(Peek(), "declarations require a supported explicit type");
            s->declared = ParseType();
            s->name = DeclarationName(Peek(1).text == "(" ? NameRole::Function : NameRole::Variable);
            if (Accept("("))
            {
                if (!topLevel) Fail(s->name, "named functions are only allowed at file scope");
                if (s->isConst) Fail(at, "a function cannot be const");
                s->kind = StatementKind::Function;
                if (!At(")"))
                {
                    do
                    {
                        Parameter parameter;
                        parameter.type = ParseType();
                        parameter.name = DeclarationName();
                        if (s->parameters.size() >= MaxCallArguments) Fail(parameter.name, "function exceeds " + std::to_string(MaxCallArguments) + " parameters");
                        if (Accept("=")) parameter.initializer = std::shared_ptr<Expr>(ParseExpression().release());
                        else if (!s->parameters.empty() && s->parameters.back().initializer)
                            Fail(parameter.name, "required parameters cannot follow default parameters");
                        s->parameters.push_back(parameter);
                    } while (Accept(","));
                }
                Expect(")");
                if (!At("{")) Fail(Peek(), "a function definition requires a body");
                if (pass_ && pass_->blocks.count(Peek().begin))
                {
                    const Token open = Take();
                    const SourcePass::Body& body = pass_->blocks.at(open.begin);
                    std::unique_ptr<Statement> block(new (arena_) Statement(StatementKind::Block, open));
                    block->end = body.close.end;
                    block->deferredDepth = depth_ + 1;
                    s->children.push_back(std::move(block));
                    window_->SkipBody(position_, body.close);
                    return s;
                }
                ReadFunctionBody(*s);
            }
            else
            {
                if (Accept("=")) s->expressions.push_back(ParseExpression());
                s->end = ClosingEnd(";");
            }
            return s;
        }
        std::unique_ptr<Statement> s(new (arena_) Statement(StatementKind::Expression, at));
        s->expressions.push_back(ParseExpression());
        s->end = ClosingEnd(";");
        return s;
    }

    static int Precedence(const std::string& op)
    {
        if (op == "=" || op == "+=" || op == "-=" || op == "*=" || op == "/=" || op == "%=" || op == "&=" || op == "|=" || op == "^=" || op == "<<=" || op == ">>=") return 1;
        if (op == "||") return 3;
        if (op == "&&") return 4;
        if (op == "|") return 5;
        if (op == "^") return 6;
        if (op == "&") return 7;
        if (op == "==" || op == "!=") return 8;
        if (op == "<" || op == "<=" || op == ">" || op == ">=" || op == "is" || op == "as") return 9;
        if (op == "<<" || op == ">>") return 10;
        if (op == "..") return 11;
        if (op == "+" || op == "-") return 12;
        if (op == "*" || op == "/" || op == "%") return 13;
        return 0;
    }

    static void CheckTreeDepth(Expr& expression)
    {
        for (const auto& child : expression.children)
            expression.treeDepth = std::max(expression.treeDepth, child->treeDepth + 1);
        // 중첩은 파서 깊이가 먼저 막는다. 이 높이에 닿는 것은 긴 연쇄다.
        if (expression.treeDepth > MaxExpressionHeight) Fail(expression.token, "expression chain exceeds compiler limit");
    }

    std::unique_ptr<Expr> ParseExpression(int minimum = 1)
    {
        Depth guard(depth_, Peek());
        std::unique_ptr<Expr> left = ParseUnary();
        for (;;)
        {
            // 삼항식은 논리 OR보다 약하고 대입보다 강하다. 거짓 가지는 오른쪽으로 결합한다.
            if (At("?") && minimum <= 2)
            {
                std::unique_ptr<Expr> node(new (arena_) Expr(ExprKind::Conditional, Take()));
                node->begin = left->begin;
                // 자식 수가 정해진 노드는 한 번에 잡는다. 늘리면서 옮기고 해제하는 일을 노드마다 하지 않는다.
                node->children.reserve(3);
                node->children.push_back(std::move(left));
                node->children.push_back(ParseExpression());
                if (ReadConditionalElseStart()) node->children.push_back(ParseExpression(2));
                node->end = node->children.back()->end;
                CheckTreeDepth(*node);
                left = std::move(node);
                continue;
            }
            const int precedence = Precedence(Peek().text);
            if (precedence < minimum) return left;
            const Token op = Take();
            if (op.text == "as" || op.text == "is")
            {
                const Token type = Take();
                const TypeId id = FindType(type.text);
                if (types_.Get(id).kind != TypeKind::Native) Fail(type, "expected a native object type");
                std::unique_ptr<Expr> cast(new (arena_) Expr(ExprKind::Unary, op));
                cast->constructorType = id;
                cast->begin = left->begin;
                cast->end = type.end;
                cast->children.push_back(std::move(left));
                CheckTreeDepth(*cast);
                left = std::move(cast);
                continue;
            }
            std::unique_ptr<Expr> node(new (arena_) Expr(precedence == 1 ? ExprKind::Assignment : ExprKind::Binary, op));
            node->begin = left->begin;
            node->children.reserve(2);
            node->children.push_back(std::move(left));
            node->children.push_back(ParseExpression(precedence + (precedence == 1 ? 0 : 1)));
            node->end = node->children[1]->end;
            CheckTreeDepth(*node);
            left = std::move(node);
        }
    }

    std::unique_ptr<Expr> ParseUnary()
    {
        Depth guard(depth_, Peek());
        if (At("+") || At("-") || At("!") || At("~") || At("++") || At("--"))
        {
            const Token op = Take();
            std::unique_ptr<Expr> node(new (arena_) Expr(ExprKind::Unary, op));
            node->children.push_back(ParseUnary());
            node->end = node->children[0]->end;
            CheckTreeDepth(*node);
            return node;
        }
        std::unique_ptr<Expr> result;
        const Token token = Peek();
        if (Accept("("))
        {
            result = ParseExpression();
            result->begin = token.begin;
            result->end = ClosingEnd(")");
        }
        else if (Accept("["))
        {
            result.reset(new (arena_) Expr(ExprKind::List, token));
            if (!At("]")) do { result->children.push_back(ParseExpression()); } while (Accept(","));
            result->end = ClosingEnd("]");
            CheckTreeDepth(*result);
        }
        else if (Accept("{"))
        {
            result.reset(new (arena_) Expr(ExprKind::Map, token));
            if (!At("}")) do {
                result->children.push_back(ParseExpression()); Expect(":");
                result->children.push_back(ParseExpression());
            } while (Accept(","));
            result->end = ClosingEnd("}");
            CheckTreeDepth(*result);
        }
        else if (Accept("fn"))
        {
            result.reset(new (arena_) Expr(ExprKind::Lambda, token));
            result->MutableRare().lambda.reset(new (arena_) Statement(StatementKind::Function, token));
            Statement& function = *result->Rare().lambda;
            Expect("(");
            if (!At(")")) do
            {
                Parameter p; p.type = ParseType(); p.name = DeclarationName();
                if (function.parameters.size() >= MaxCallArguments) Fail(p.name, "function exceeds " + std::to_string(MaxCallArguments) + " parameters");
                function.parameters.push_back(p);
            } while (Accept(","));
            Expect(")"); Expect("->"); function.declared = ParseType();
            if (!At("{")) Fail(Peek(), "an anonymous function requires a body");
            WholeStatement whole(bodyPass_);
            ReadFunctionBody(function);
            result->end = function.children.back()->end;
            function.end = result->end;
            // 본문 안의 식도 이 람다를 지나 재귀하므로 높이를 이어서 센다.
            MeasureStatement(function);
            result->treeDepth = function.height + 1;
            CheckTreeDepth(*result);
        }
        else if (token.kind == TokenKind::Integer || token.kind == TokenKind::Float || token.kind == TokenKind::String ||
            token.kind == TokenKind::Invalid || token.kind == TokenKind::OpenString || At("true") || At("false") || At("null"))
        {
            if (token.kind == TokenKind::String) CheckUnicodeEscapes(token);
            Take(); result.reset(new (arena_) Expr(ExprKind::Literal, token));
        }
        else if (At("array") || At("array32") || At("set"))
        {
            const std::size_t constructor = position_;
            const TypeSyntax type = ParseType();
            if (!At("(")) Fail(token, "a collection constructor requires arguments in parentheses");
            // 인자나 뒷문장이 아직 미완성이어도 검사된 생성자 타입은 문서에서 재사용한다.
            if (editorConstructors_) (*editorConstructors_)[constructor] = type.type;
            result.reset(new (arena_) Expr(ExprKind::Name, token));
            result->constructorType = type.type;
            result->end = type.end;
        }
        else if (token.kind == TokenKind::Identifier)
        {
            if (token.text == "is" || token.text == "as" || token.text == "out")
                Fail(token, "'" + token.text + "' is reserved and cannot be used as a value");
            Take(); result.reset(new (arena_) Expr(ExprKind::Name, token));
        }
        else Fail(token, "expected an expression");
        for (;;)
        {
            if (At("<") && result->kind == ExprKind::Member && IsJsonDecodeName(result->op) &&
                result->children[0]->kind == ExprKind::Name && result->children[0]->op == "system")
            {
                if (result->jsonType != InvalidType) Fail(Peek(), result->op + " accepts only one target type");
                Take();
                result->jsonType = ParseType().type;
                result->end = TypeClose().end;
                if (!At("(")) Fail(Peek(), "jsonDecode<T> requires arguments in parentheses");
            }
            else if (At("["))
            {
                const Token index = Take();
                std::unique_ptr<Expr> access(new (arena_) Expr(ExprKind::Index, index));
                access->begin = result->begin;
                access->children.reserve(2);
                access->children.push_back(std::move(result));
                access->children.push_back(ParseExpression());
                access->end = ClosingEnd("]");
                CheckTreeDepth(*access);
                result = std::move(access);
            }
            else if (Accept("."))
            {
                const std::size_t dot = position_ - 1;
                const bool incomplete = mode_ == Mode::Editor && (Peek().kind != TokenKind::Identifier || EditorBoundary());
                const Token member = incomplete ? tokens_[dot] : Name();
                std::unique_ptr<Expr> access(new (arena_) Expr(ExprKind::Member, member));
                if (mode_ == Mode::Editor) access->MutableRare().editorDot = dot;
                if (incomplete) access->end = Peek().begin + 1;
                access->begin = result->begin;
                access->children.push_back(std::move(result));
                CheckTreeDepth(*access);
                result = std::move(access);
            }
            else if (Accept("("))
            {
                std::unique_ptr<Expr> call(new (arena_) Expr(ExprKind::Call, result->token));
                call->begin = result->begin;
                // 호출 대상과 인자 세 개까지는 한 번에 담는다.
                call->children.reserve(4);
                call->children.push_back(std::move(result));
                if (!At(")") && !EditorBoundary())
                {
                    do
                    {
                        if (call->children.size() > MaxCallArguments)
                            Fail(Peek(), "call exceeds " + std::to_string(MaxCallArguments) + " arguments");
                        const bool output = Accept("out");
                        if (output && Peek().kind != TokenKind::Identifier)
                            Fail(Peek(), "expected a variable after 'out'");
                        call->children.push_back(ParseExpression());
                        call->children.back()->outArgument = output;
                    } while (Accept(",") && !EditorBoundary());
                }
                call->end = ClosingEnd(")");
                CheckTreeDepth(*call);
                result = std::move(call);
            }
            else if (At("++") || At("--"))
            {
                if (EditorBoundary()) return result;
                const Token op = Take();
                std::unique_ptr<Expr> unary(new (arena_) Expr(ExprKind::Unary, op));
                static const NeoCoreInternal::ProcessStorage<std::string> postIncrement("post++"), postDecrement("post--");
                unary->op = InternedText::Borrow(op.text == "++" ? postIncrement.Get() : postDecrement.Get());
                unary->begin = result->begin;
                unary->end = op.end;
                unary->children.push_back(std::move(result));
                CheckTreeDepth(*unary);
                result = std::move(unary);
            }
            else return result;
        }
    }
};

struct Edit
{
    std::size_t begin, end;
    std::string text;
    // 폭이 없는 위치 표시는 실제 치환과 같은 순서로 정렬한다.
    int line = 0, column = 0;
    explicit Edit(const Token& token) : begin(token.begin), end(token.begin), line(token.line), column(token.column) {}
    Edit(std::size_t first, std::size_t last, const std::string& value) : begin(first), end(last), text(value) {}
};

// 구조체 이름의 사용마다 하나를 더하고, 직접 읽는 값 필드마다 뺀다.
// 행 전체가 필요하거나 필드가 많으면 한 번만 복사하는 기존 경로로 남긴다.
struct RowReads
{
    // 큰 레코드 전체를 지역 슬롯으로 펼쳐 스택 사용량을 키우지 않는다.
    enum : std::size_t { MaxSavedFields = 16 };
    std::size_t unmatched = 0;
    std::vector<std::size_t> fields;
    std::size_t firstSlot = 0;

    void Read(std::size_t field)
    {
        if (std::find(fields.begin(), fields.end(), field) == fields.end())
        {
            if (fields.size() == MaxSavedFields) return;
            fields.push_back(field);
        }
        assert(unmatched);
        --unmatched;
    }
};

struct Symbol
{
    TypeId type;
    bool constant;
    const ConstantValue* constantValue = nullptr;
    bool boxed = false, parameter = false, foreachVariable = false, invalid = false;
    bool forVariable = false;
    bool captured = false, vectorWrite = false;
    bool hostGlobal = false;
    bool fileGlobal = false;
    std::size_t lastWriteEnd = 0;
    std::unique_ptr<RowReads> row;
    std::size_t hostGlobalIndex = 0;
    Token name;
    std::size_t storageId = 0;
    std::string backendName;
    Statement* declaration = nullptr;
    std::size_t functionBody = 0;
    std::string defaultValue;
    int functionDepth = 0;
    bool CanSplitRow() const
    {
        return row && !row->unmatched && !row->fields.empty() && !lastWriteEnd && !captured && !boxed;
    }
    std::string BoxedInputName() const { return backendName + (foreachVariable ? "_input" : "$input"); }
    Symbol(TypeId t, bool c, const Token& n) : type(t), constant(c), name(n) {}
};

ConstantValue EvaluateApiDefault(const TypeRegistry& types, TypeId type, const std::string& text);

// 이름으로 보이는 심볼의 표. 스코프마다 트리를 두고 안쪽부터 훑는 대신, 이름마다 지금 보이는 심볼 하나를 두고
// 스코프가 끝날 때 가려졌던 심볼로 되돌린다. 조회는 중첩 깊이와 무관하게 해시 한 번이다.
class ScopeTable
{
public:
    void Push() { marks_.push_back(undo_.size()); }
    void Pop()
    {
        const std::size_t mark = marks_.back();
        while (undo_.size() > mark)
        {
            *undo_.back().slot = undo_.back().previous;
            undo_.pop_back();
        }
        marks_.pop_back();
    }
    void Resize(std::size_t depth)
    {
        while (marks_.size() > depth) Pop();
        while (marks_.size() < depth) Push();
    }
    std::size_t size() const { return marks_.size(); }
    Symbol* Find(const std::string& name) const
    {
        const auto found = visible_.find(name);
        return found == visible_.end() ? nullptr : found->second.symbol;
    }
    bool DeclaredInCurrent(const std::string& name) const
    {
        const auto found = visible_.find(name);
        return found != visible_.end() && found->second.symbol && found->second.depth == marks_.size();
    }
    // 같은 스코프에 이미 있으면 처음 것을 둔다(std::map::insert 와 같다).
    void Insert(const std::string& name, Symbol* symbol)
    {
        Slot& slot = visible_[name];
        if (slot.symbol && slot.depth == marks_.size()) return;
        Undo undo; undo.slot = &slot; undo.previous = slot;
        undo_.push_back(undo);
        slot.symbol = symbol;
        slot.depth = marks_.size();
    }

private:
    struct Slot { Symbol* symbol = nullptr; std::size_t depth = 0; };
    struct Undo { Slot* slot; Slot previous; };
    // 원소 주소는 재해시해도 바뀌지 않는다. 끝난 스코프의 이름도 지우지 않고 빈 칸으로 남겨 다시 쓴다.
    std::unordered_map<std::string, Slot> visible_;
    std::vector<Undo> undo_;
    std::vector<std::size_t> marks_;
};

// 백엔드는 먼저 모든 서명과 저장 위치를 등록한 다음 본문 표시에 있는 식을 요청한다.
// 슬롯 번호와 상대 입력 번호만 넘기고, 사용하지 않는 문자열·컨테이너는 만들지 않는다.
// 이 자료는 컴파일 중에만 사용한다. 파일이나 외부 입력에서 읽는 바이트코드가 아니다.
class StatementStream final : public IRStatementSource
{
    typedef std::vector<unsigned char> Bytes;
    struct Group
    {
        std::size_t first, count;
        Bytes data;
    };
    std::vector<Group> groups_;
    std::map<std::size_t, std::size_t> helpers_;
    mutable std::size_t first_ = 0;
    mutable std::vector<IRNode> window_;

    static void Put(Bytes& data, std::size_t value)
    {
        while (value >= 128)
        {
            data.push_back(static_cast<unsigned char>(value | 128));
            value >>= 7;
        }
        data.push_back(static_cast<unsigned char>(value));
    }
    static std::size_t Get(const unsigned char*& p)
    {
        std::size_t n = 0;
        for (unsigned shift = 0; ; shift += 7)
        {
            unsigned char b = *p++;
            n |= static_cast<std::size_t>(b & 127) << shift;
            if (b < 128) return n;
        }
    }
    static void WriteText(Bytes& data, const std::string& value)
    {
        Put(data, value.size());
        data.insert(data.end(), value.begin(), value.end());
    }
    static void ReadText(const unsigned char*& p, std::string& value)
    {
        const std::size_t size = Get(p);
        value.assign(reinterpret_cast<const char*>(p), size);
        p += size;
    }
    static void WriteStorage(Bytes& data, const IRStorageTarget& target)
    {
        Put(data, static_cast<unsigned>(target.kind));
        Put(data, target.symbolId);
        Put(data, target.fields.size());
        for (std::size_t field : target.fields) Put(data, field);
    }
    static void ReadStorage(const unsigned char*& p, IRStorageTarget& target, const std::vector<IRStorageSymbol>& symbols)
    {
        target.kind = static_cast<IRStorageKind>(Get(p));
        target.symbolId = Get(p);
        if (target.symbolId) target.backendName = symbols.at(target.symbolId - 1).backendName;
        target.fields.resize(Get(p));
        for (auto& field : target.fields) field = Get(p);
    }
    enum Flags
    {
        HasSymbol = 1, HasTarget = 2, HasFunction = 4, HasText = 8, HasLegacy = 16, HasOutputs = 32,
        HasName = 64, Discard = 128, LegacyCall = 256, LegacyMap = 512, LegacyReadOnly = 1024
    };
    static void Write(Bytes& data, const IRNode& n, std::size_t id, std::size_t& previous)
    {
        Put(data, static_cast<unsigned>(n.op));
        Put(data, static_cast<unsigned>(n.type) + 8 * n.inputs.size());
        Put(data, n.typeId);
        // 부호 있는 차이 대신 부호와 크기를 분리해 큰 소스의 위치를 보존한다.
        const std::size_t at = n.source.begin;
        Put(data, at >= previous ? 2 * (at - previous) : 2 * (previous - at) + 1);
        previous = at;
        Put(data, n.source.end - at);
        Put(data, n.source.line);
        Put(data, n.source.column);
        for (std::size_t child : n.inputs) Put(data, id - child);
        const unsigned flags = (n.symbolId ? HasSymbol : 0) | (n.storage.kind != IRStorageKind::Invalid ? HasTarget : 0)
            | (n.functionIndex != std::size_t(-1) ? HasFunction : 0) | (!n.text.empty() ? HasText : 0)
            | (!n.legacySource.empty() ? HasLegacy : 0) | (!n.outputs.empty() ? HasOutputs : 0)
            | (!n.symbolId && !n.backendName.empty() ? HasName : 0) | (n.discardResult ? Discard : 0)
            | (n.legacyCall ? LegacyCall : 0) | (n.legacyMap ? LegacyMap : 0)
            | (n.legacyReadOnly ? LegacyReadOnly : 0);
        Put(data, flags);
        if (flags & HasSymbol) Put(data, n.symbolId);
        if (flags & HasTarget) WriteStorage(data, n.storage);
        if (flags & HasFunction) Put(data, n.functionIndex);
        if (flags & HasText) WriteText(data, n.text);
        if (flags & HasLegacy) WriteText(data, n.legacySource);
        if (flags & HasName) WriteText(data, n.backendName);
        if (flags & HasOutputs)
        {
            Put(data, n.outputs.size());
            for (const auto& out : n.outputs)
            {
                Put(data, out.parameter);
                Put(data, out.typeId);
                WriteStorage(data, out.storage);
                WriteText(data, out.cloneHelper);
            }
        }
        if (n.op == IROp::BoolLiteral) Put(data, n.boolean);
        if (n.op == IROp::IntLiteral || n.op == IROp::FloatLiteral)
        {
            const void* value = n.op == IROp::IntLiteral ? static_cast<const void*>(&n.integer) : &n.number;
            const auto* bytes = static_cast<const unsigned char*>(value);
            data.insert(data.end(), bytes, bytes + 8);
        }
    }
    void Expand(const Group& group, const std::vector<IRStorageSymbol>& symbols) const
    {
        const unsigned char* p = group.data.data();
        first_ = group.first;
        // 같은 창을 검증과 명령 생성에 반복 사용한다. 입력 배열과 이름 버퍼는 용량만 재사용한다.
        window_.resize(group.count);
        std::size_t previous = 0, id = first_;
        for (IRNode& n : window_)
        {
            n.symbolId = 0;
            n.functionIndex = std::size_t(-1);
            n.text.clear();
            n.legacySource.clear();
            n.backendName.clear();
            n.storage.kind = IRStorageKind::Invalid;
            n.storage.symbolId = 0;
            n.storage.fields.clear();
            n.storage.backendName.clear();
            n.outputs.clear();
            n.integer = 0;
            n.number = 0;
            n.boolean = false;
            n.op = static_cast<IROp>(Get(p));
            const std::size_t shape = Get(p);
            n.type = static_cast<IRValueType>(shape & 7);
            n.typeId = static_cast<TypeId>(Get(p));
            const std::size_t offset = Get(p);
            previous = n.source.begin = offset & 1 ? previous - (offset >> 1) : previous + (offset >> 1);
            n.source.end = previous + Get(p);
            n.source.line = static_cast<int>(Get(p));
            n.source.column = static_cast<int>(Get(p));
            n.inputs.resize(shape >> 3);
            for (auto& child : n.inputs) child = id - Get(p);
            const std::size_t flags = Get(p);
            n.discardResult = (flags & Discard) != 0;
            n.legacyCall = (flags & LegacyCall) != 0;
            n.legacyMap = (flags & LegacyMap) != 0;
            n.legacyReadOnly = (flags & LegacyReadOnly) != 0;
            if (flags & HasSymbol)
            {
                n.symbolId = Get(p);
                n.backendName = symbols.at(n.symbolId - 1).backendName;
            }
            if (flags & HasTarget) ReadStorage(p, n.storage, symbols);
            if (flags & HasFunction) n.functionIndex = Get(p);
            if (flags & HasText) ReadText(p, n.text);
            if (flags & HasLegacy) ReadText(p, n.legacySource);
            if (flags & HasName) ReadText(p, n.backendName);
            if (flags & HasOutputs)
            {
                n.outputs.resize(Get(p));
                for (auto& out : n.outputs)
                {
                    out.parameter = static_cast<std::uint32_t>(Get(p));
                    out.typeId = static_cast<TypeId>(Get(p));
                    ReadStorage(p, out.storage, symbols);
                    ReadText(p, out.cloneHelper);
                }
            }
            if (n.op == IROp::BoolLiteral) n.boolean = Get(p) != 0;
            if (n.op == IROp::IntLiteral) { std::memcpy(&n.integer, p, 8); p += 8; }
            if (n.op == IROp::FloatLiteral) { std::memcpy(&n.number, p, 8); p += 8; }
            if (!helpers_.empty() && n.op == IROp::ScriptCall)
            {
                const auto found = helpers_.find(id);
                if (found != helpers_.end()) n.functionIndex = found->second;
            }
            ++id;
        }
        assert(p == group.data.data() + group.data.size());
    }
public:
    void Finish() override
    {
        std::vector<Group>().swap(groups_);
        std::vector<IRNode>().swap(window_);
        helpers_.clear();
    }
    void FixHelper(std::size_t index, std::size_t function) { helpers_[index] = function; }
    void Flush(TypedIR& ir, bool finish = false)
    {
        // 식 중간에서 자르지 않는다. 이전 식의 노드를 이후 식에서 참조하지 않는다.
        if (ir.nodes.empty() || (!finish && ir.nodes.size() < 256)) return;
        groups_.emplace_back();
        Group& group = groups_.back();
        group.first = ir.firstNode;
        group.count = ir.nodes.size();
        group.data.reserve(16 * group.count);
        std::size_t previous = 0;
        for (const IRNode& node : ir.nodes) Write(group.data, node, ir.firstNode++, previous);
        ir.nodes.clear();
    }
    const IRNode& Read(std::size_t index, const std::vector<IRStorageSymbol>& symbols) const override
    {
        if (index - first_ >= window_.size())
        {
            const auto after = std::upper_bound(groups_.begin(), groups_.end(), index,
                [](std::size_t value, const Group& group) { return value < group.first; });
            assert(after != groups_.begin());
            Expand(*(after - 1), symbols);
        }
        return window_[index - first_];
    }
};

class Checker
{
public:
    Checker(const std::string& source, StaticCompileResult& result, const HostSchema* hostSchema, Recovery* recovery = nullptr,
        const ScriptHostCompileConfig* scriptHost = nullptr, const std::function<bool(int)>& implementationSource = std::function<bool(int)>())
        : source_(source), result_(result), types_(result.types), hostSchema_(hostSchema), recovery_(recovery),
          scriptHost_(scriptHost), implementationSource_(implementationSource)
    {
        scopes_.Push();
        result_.backendIntrinsicPrefix = internalPrefix_ + "op_";
        result_.typedIR.prefix = internalPrefix_ + "ir_";
        result_.typedIR.returnPrefix = internalPrefix_ + "return_";
        if (hostSchema_) result_.hostPrefix = internalPrefix_ + "host_";
    }

    ConstantValue CheckDefault(Expr& value, TypeId type)
    {
        // 진단 회복으로 다음 선언을 검사할 때 기본 인자 문맥이 남지 않게 예외 경로에서도 복원한다.
        struct FlagScope {
            bool& flag; bool saved;
            explicit FlagScope(bool& value) : flag(value), saved(value) { flag = true; }
            ~FlagScope() { flag = saved; }
        } constant(checkingConstant_), argument(checkingDefaultArgument_);
        Contextualize(value, type);
        CheckExpr(value);
        Convert(value, type);
        ResolveConstant(value);
        return *value.evaluatedConstant;
    }

    void Check(std::vector<std::unique_ptr<Statement>>& program, const std::vector<StaticDefineReplacement>& replacements,
        SourcePass* pass, bool includeDebugInfo)
    {
        pass_ = pass;
        includeDebugInfo_ = includeDebugInfo;
        if (pass_ && pass_->Emitting())
        {
            stream_ = std::make_shared<StatementStream>();
            result_.typedIR.stream = stream_;
            result_.loweredSource.reserve(source_.size() / 2);
        }
        if (hostSchema_)
        {
            // 호스트가 선언한 구조체도 같은 생성·복사·기본값 헬퍼를 사용한다.
            for (const auto& named : hostSchema_->Types().NamedTypes())
                if (types_.Get(named.second).kind == TypeKind::Struct) structures_.push_back(named.second);
            for (std::size_t i = 0; i < hostSchema_->Globals().size(); ++i)
            {
                const HostGlobal& global = hostSchema_->Globals()[i];
                Token name;
                name.text = InternedText::Borrow(global.name);
                symbols_.push_back(Symbol(global.type, false, name));
                Symbol& symbol = symbols_.back();
                symbol.backendName = global.name;
                symbol.hostGlobal = true;
                symbol.hostGlobalIndex = i;
                scopes_.Insert(global.name, &symbol);
            }
        }
        const TypeId jobPool = types_.LookupNamed("JobPool");
        if (types_.Get(jobPool).kind == TypeKind::BuiltinObject)
            structures_.push_back(types_.LookupNamed("JobResult"));
        for (const auto& node : program)
        {
            if (node->invalid) continue;
            if (node->kind == StatementKind::Function && result_.typedIR.functions.size() >= MaxScriptFunctions)
                Fail(node->name, "program exceeds " + std::to_string(MaxScriptFunctions) + " functions");
            try
            {
                if (node->kind == StatementKind::Enum)
                {
                    if (hostSchema_ && hostSchema_->FindGlobal(node->name.text)) Fail(node->name, "an enum cannot hide a host global");
                    // 같은 이름의 사전 열거형을 스크립트의 비공개 타입으로 등록하기 전에 충돌을 알린다.
                    if (types_.Get(node->declared.type).preparedEnum)
                        Fail(node->name, "enum '" + node->name.text + "' conflicts with a predefined enum");
                    if (!node->isPublic) privateEnums_.insert(node->declared.type);
                }
                if (node->kind == StatementKind::Struct)
                {
                    if (hostSchema_ && hostSchema_->FindGlobal(node->name.text)) Fail(node->name, "a structure cannot hide a host global");
                    structures_.push_back(node->declared.type);
                }
                if (node->kind != StatementKind::Function) continue;
                if (functions_.count(node->name.text)) Fail(node->name, "duplicate function '" + types_.DiagnosticIdentifier(node->name.text) + "'");
                if (hostSchema_ && hostSchema_->FindGlobal(node->name.text)) Fail(node->name, "a function cannot hide a host global");
                if (types_.LookupNamed(node->name.text) != InvalidType) Fail(node->name, "a function cannot have the same name as a declared type");
                StaticFunctionSignature signature;
                signature.name = node->name.text;
                signature.returnType = node->declared.type;
                signature.exported = node->isExported;
                for (const Parameter& parameter : node->parameters)
                {
                    if (!types_.IsStorable(parameter.type.type)) Fail(parameter.type.first, "a parameter cannot have this type");
                    signature.parameterTypes.push_back(parameter.type.type);
                }
                functionDeclarations_[signature.name] = node.get();
                functions_[signature.name] = signature;
                result_.functions.push_back(signature);
                {
                    IRFunction function;
                    function.backendName = signature.name;
                    function.returnType = signature.returnType;
                    function.parameterTypes = signature.parameterTypes;
                    irFunctions_[signature.name] = result_.typedIR.functions.size();
                    result_.typedIR.functions.push_back(std::move(function));
                }
            }
            catch (const Diagnostic& error) { if (!recovery_) throw; node->invalid = true; recovery_->Add(error); }
        }
        for (const auto& node : program)
        {
            bindingDeclaration_ = node->kind == StatementKind::Expression && node->expressions.size() == 1 ? node->expressions[0].get() : nullptr;
            const std::size_t firstRoot = roots_.size(), firstReturn = returns_.size();
            const std::size_t locals = symbols_.size(), lambdas = lambdas_.size();
            if (!node->invalid) RecoverStatement(*node);
            else CheckSkippedSyntax(*node);
            if (pass_ && (!pass_->Emitting() || !result_.diagnostics.empty()))
            {
                roots_.clear();
                returns_.clear();
                edits_.clear();
            }
            else if (pass_)
            {
                FinishStorage();
                EmitChecked(firstRoot, firstReturn);
            }
            if (pass_ && node->kind == StatementKind::Function &&
                (!pass_->Emitting() || !result_.diagnostics.empty() || lambdas == lambdas_.size()))
            {
                // 선언 조사에서는 셀 위치만, 코드 생성에서는 IR 저장 번호와 디버그 이름만 남긴다.
                retired_ += symbols_.size() - locals;
                while (symbols_.size() > locals)
                {
                    Symbol& symbol = symbols_.back();
                    if (pass_->phase == SourcePass::Phase::Layout)
                    {
                        if (symbol.boxed) pass_->boxed.insert(symbol.name.begin);
                        if (!symbol.foreachVariable && symbol.CanSplitRow())
                            pass_->rowFields.emplace(symbol.name.begin, std::move(symbol.row->fields));
                    }
                    symbols_.pop_back();
                }
                stored_ = locals;
            }
        }
        bindingDeclaration_ = nullptr;
        if (!result_.diagnostics.empty()) return;
        if (pass_ && !pass_->Emitting())
        {
            if (pass_->phase == SourcePass::Phase::Diagnostics) return;
            pass_->implementations = scriptImplementations_;
            for (const auto& symbol : symbols_)
                if (symbol.boxed) pass_->boxed.insert(symbol.name.begin);
            return;
        }
        // 전체 트리 검사에서만 뒤에 선언된 함수의 기본값을 호출에 채운다.
        for (const auto& pending : defaultCalls_)
        {
            Expr& call = *pending.first;
            const Statement& function = *pending.second;
            while (call.children.size() - 1 < function.parameters.size())
            {
                const Parameter& parameter = function.parameters[call.children.size() - 1];
                AppendDefault(call, parameter.type.type, *parameter.initializer->evaluatedConstant);
            }
        }
        CheckScriptImplementations(program);
        for (const auto& use : hostUses_)
        {
            const auto implementation = scriptImplementations_.find(use.binding);
            if (implementation == scriptImplementations_.end()) continue;
            currentFunction_ = &use.caller;
            RecordScriptCall(use.token, implementation->second);
        }
        currentFunction_ = &noFunction_;
        CheckGlobalInitializationCalls();
        FinishStorage();
        // 주석·문자열의 길이 대신 검사한 식 수로 예약한다. 변환 등에서 더 생기는 노드는 벡터가 수용한다.
        if (!stream_) result_.typedIR.nodes.reserve(checkedExpressionCount_);
        for (const StaticDefineReplacement& replacement : replacements)
            edits_.push_back(Edit(replacement.begin, replacement.end, replacement.text));
        EmitChecked(0, 0);
        if (stream_) stream_->Flush(result_.typedIR, true);
        result_.loweredSource += ApplyEdits(written_, source_.size(), result_.loweredSource.size());
        // 이미 내보낸 구간의 람다 본문 변경만 도우미 생성까지 남긴다.
        for (auto& edit : lambdaEdits_) edits_.push_back(std::move(edit));
        const std::string helpers = Helpers();
        assert(pendingCollectionCalls_.empty());
        // 생성 도우미도 함수 번호를 쓰고, 람다는 팩토리 외에 본문 번호가 하나 더 필요하다.
        const std::size_t total = result_.typedIR.functions.size() + lambdas_.size() + (hasGlobalPreparation_ ? 1 : 0);
        if (result_.globals.size() + result_.typedIR.nativeGlobals.size() > MaxGlobalSlots)
            Fail(program.empty() ? Token() : program.back()->token,
                "program exceeds " + std::to_string(MaxGlobalSlots) + " global variable slots including native globals");
        if (total > MaxScriptFunctions)
        {
            const std::size_t generated = total - result_.functions.size();
            const std::string message = "program exceeds " + std::to_string(MaxScriptFunctions) + " functions including generated helpers";
            if (generated < MaxScriptFunctions)
                Fail(functionDeclarations_.at(result_.functions[MaxScriptFunctions - generated].name)->name, message);
            if (!lambdas_.empty()) Fail(lambdas_.back()->token, message);
            for (auto it = program.rbegin(); it != program.rend(); ++it)
                if ((*it)->kind == StatementKind::Struct) Fail((*it)->name, message);
            Fail(program.empty() ? Token() : program.back()->token, message);
        }
        if (includeDebugInfo_)
        {
            int generatedLine = 1 + static_cast<int>(std::count(result_.loweredSource.begin(), result_.loweredSource.end(), '\n'));
            generatedLine += static_cast<int>(scriptImplementations_.size());
            for (const HostWrite& write : hostWrites_)
                result_.hostWriteSourceLines.push_back(std::make_pair(++generatedLine, write.line));
            // 사용자 위치가 없는 공통 도우미는 0행으로 표시한다. 람다 본문과 호스트 쓰기의 원본 매핑은 보존한다.
            std::set<int> mappedLines;
            for (const auto& mapping : result_.hostWriteSourceLines) mappedLines.insert(mapping.first);
            generatedLine = 1 + static_cast<int>(std::count(result_.loweredSource.begin(), result_.loweredSource.end(), '\n'));
            const int helperLines = static_cast<int>(std::count(helpers.begin(), helpers.end(), '\n'));
            for (int line = 1; line <= helperLines; ++line)
                if (!mappedLines.count(generatedLine + line))
                    result_.hostWriteSourceLines.push_back(std::make_pair(generatedLine + line, 0));
        }
        result_.loweredSource += helpers;
        result_.typedIR.types = types_;
    }

private:
    SourcePass* pass_ = nullptr;
    bool includeDebugInfo_ = false;
    std::shared_ptr<StatementStream> stream_;
    std::size_t written_ = 0, stored_ = 0, retired_ = 0;
    std::size_t savedLambdas_ = 0;
    std::vector<Edit> lambdaEdits_;

    void WriteThrough(std::size_t end)
    {
        result_.loweredSource += ApplyEdits(written_, end, result_.loweredSource.size());
        written_ = end;
        if (savedLambdas_ != lambdas_.size())
        {
            for (auto& edit : edits_)
                for (std::size_t i = savedLambdas_; i < lambdas_.size(); ++i)
                {
                    const auto& body = *lambdas_[i]->Rare().lambda->children[0];
                    if (edit.begin < body.token.begin || edit.end > body.end) continue;
                    lambdaEdits_.push_back(std::move(edit));
                    break;
                }
            savedLambdas_ = lambdas_.size();
        }
        edits_.clear();
    }

    NodeArena statementArena_;
    std::vector<std::unique_ptr<Statement>> lambdaStatements_;

    bool FollowsExpressionKeyword(std::size_t begin) const
    {
        std::size_t first = begin;
        while (first && IdentifierPart(source_[first - 1])) --first;
        const std::size_t length = begin - first;
        return (length == 2 && source_.compare(first, length, "in") == 0) ||
            (length == 4 && (source_.compare(first, length, "else") == 0 ||
                             source_.compare(first, length, "case") == 0)) ||
            (length == 6 && source_.compare(first, length, "return") == 0);
    }

    void EmitChecked(std::size_t firstRoot, std::size_t firstReturn)
    {
        for (std::size_t i = firstRoot; i < roots_.size(); ++i)
        {
            Expr* expression = roots_[i];
            std::string text = RenderExpr(*expression);
            // 괄호나 연산자가 사라져도 return(x)가 returnx로 합쳐지면 안 된다.
            // 백엔드가 쓰는 $로 시작하는 이름도 키워드와 구분한다.
            if (!text.empty() && (IdentifierPart(text.front()) || text.front() == '$') &&
                FollowsExpressionKeyword(expression->begin))
                text.insert(text.begin(), ' ');
            edits_.push_back(Edit(expression->begin, expression->end, text));
            if (stream_) stream_->Flush(result_.typedIR);
        }
        for (std::size_t i = firstReturn; i < returns_.size(); ++i)
        {
            const auto& entry = returns_[i];
            const Statement& statement = *entry.first;
            IRReturn result;
            result.functionIndex = entry.second;
            result.source.begin = statement.token.begin;
            result.source.end = statement.end;
            result.source.line = statement.token.line;
            result.source.column = statement.token.column;
            if (!statement.expressions.empty())
                result.valueIndex = ConvertIR(BuildValueIR(*statement.expressions[0]),
                    result_.typedIR.functions[entry.second].returnType, result.source);
            const std::string marker = "return " + result_.typedIR.returnPrefix
                + std::to_string(result_.typedIR.returns.size()) + "();"
                + Lines(statement.token.begin, statement.end);
            result_.typedIR.returns.push_back(std::move(result));
            edits_.push_back(Edit(statement.token.begin, statement.end, marker));
            if (stream_) stream_->Flush(result_.typedIR);
        }
        roots_.resize(firstRoot);
        returns_.resize(firstReturn);
    }

    // 중복 선언이나 조건식 오류로 들어가지 못한 본문에서도 독립된 문법 오류는 보고한다.
    // 전체 트리 검사에서는 파서가 이미 모든 본문을 읽었으므로 건너뛴 본문이 없다.
    void CheckSkippedSyntax(const Statement& statement)
    {
        if (!pass_) return;
        std::vector<const Statement*> pending(1, &statement);
        while (!pending.empty())
        {
            const Statement& node = *pending.back();
            pending.pop_back();
            if (node.deferredDepth && !node.bodyChecked)
                Parser::CheckBodySyntax(node, *pass_, types_, recovery_, statementArena_);
            for (auto it = node.children.rbegin(); it != node.children.rend(); ++it) pending.push_back(it->get());
        }
    }

    // 서명 수집 때 건너뛴 본문을 다시 연다. 매 문장은 기존 문법·타입·제어 흐름 검사를 그대로 거친다.
    int CheckBody(Statement& body)
    {
        edits_.emplace_back(body.token);
        scopes_.Push();
        int flow = FallsThrough;
        Parser parser({}, types_, recovery_, &statementArena_);
        parser.StartBody(*pass_, body.token, body.deferredDepth);
        std::size_t end = 0;
        for (;;)
        {
            const NodeArena::Mark mark = statementArena_.Save();
            auto statement = parser.NextStatement(end);
            if (!statement) break;
            const std::size_t held = lambdaStatements_.size();
            const std::size_t firstRoot = roots_.size(), firstReturn = returns_.size();
            const std::size_t lambdaCount = lambdas_.size();
            const int next = RecoverStatement(*statement);
            if (!statement->children.empty()) Parser::UpdateHeight(*statement);
            body.height = std::max(body.height, statement->height + 1);
            if (body.height > MaxStatementHeight) Fail(body.token, "source nesting exceeds compiler limit");
            if (flow & FallsThrough) flow = (flow & ~FallsThrough) | next;
            if (!pass_->Emitting() || !result_.diagnostics.empty())
            {
                roots_.clear();
                returns_.clear();
                edits_.clear();
                lambdas_.clear();
            }
            else
            {
                if (pass_->observe) pass_->observe(*statement, functionDeclarations_.at(*currentFunction_));
                if (scriptHost_) CollectHostCalls(*statement, implementationCalls_[*currentFunction_]);
                FinishStorage();
                EmitChecked(firstRoot, firstReturn);
                // 식 트리는 매번 놓고 작은 소스 치환 목록만 모아 정렬한다.
                if (body.deferredDepth == 2 && edits_.size() >= 128) WriteThrough(end);
                if (lambdaCount != lambdas_.size())
                {
                    lambdaStatements_.push_back(std::move(statement));
                    continue;
                }
            }
            statement.reset();
            if (held == lambdaStatements_.size()) statementArena_.Rewind(mark);
        }
        scopes_.Pop();
        body.bodyChecked = true;
        return flow;
    }

    std::map<std::string, Statement*> functionDeclarations_;
    std::vector<std::pair<Expr*, Statement*>> defaultCalls_;
    std::map<std::pair<TypeId, std::string>, ConstantValue> apiDefaults_;

    // 삼항식의 두 가지 모두 상수식 문법을 따라야 한다. 여기서는 값을 계산하지 않는다.
    void CheckConstantForm(const Expr& value) const
    {
        std::size_t firstChild = 0;
        switch (value.kind)
        {
        case ExprKind::Literal:
            return;
        case ExprKind::Name:
            if (!value.symbol || !value.symbol->constantValue)
                Fail(value.token, checkingDefaultArgument_ ? "default arguments cannot reference non-constant variables or parameters"
                    : "constant expression cannot reference non-constant variable '" + types_.DiagnosticIdentifier(value.token.text) + "'");
            return;
        case ExprKind::Unary:
        case ExprKind::Binary:
            if (!types_.IsNumeric(value.type) || (value.kind == ExprKind::Unary &&
                value.op != "+" && value.op != "-" && value.op != "~"))
                Fail(value.token, "initializer must be a constant expression");
            break;
        case ExprKind::Call:
            if (!value.vectorConstructor && !value.enumCast)
                Fail(value.token, checkingDefaultArgument_ ? "default arguments cannot call functions; only vector constructors and enum casts are allowed"
                    : "constant expression cannot call this function; only vector constructors and enum casts are allowed");
            firstChild = 1; // 생성자 이름 다음부터 성분을 검사한다.
            break;
        case ExprKind::Conditional:
            break;
        default:
            Fail(value.token, "initializer must be a constant expression");
        }
        for (std::size_t i = firstChild; i < value.children.size(); ++i)
            CheckConstantForm(*value.children[i]);
    }

    void AppendDefault(Expr& call, TypeId type, const ConstantValue& value)
    {
        std::unique_ptr<Expr> argument(new Expr(ExprKind::DefaultArgument, call.token));
        // 닫는 괄호 앞의 길이 0 위치에 넣어 다중 행 호출의 원본 행 매핑을 늘리지 않는다.
        const std::size_t position = call.end - 1;
        argument->begin = argument->end = position;
        argument->token.line += static_cast<int>(std::count(source_.begin() + call.token.begin, source_.begin() + position, '\n'));
        argument->token.begin = argument->token.end = position;
        const std::size_t newline = position ? source_.rfind('\n', position - 1) : std::string::npos;
        argument->token.column = static_cast<int>(position - (newline == std::string::npos ? 0 : newline + 1) + 1);
        argument->type = value.kind == ConstantValue::Null ? types_.Null() : type;
        argument->constant = true;
        argument->evaluatedConstant.reset(new ConstantValue(value));
        call.children.push_back(std::move(argument));
    }

    enum Flow { FallsThrough = 1, Returns = 2, Breaks = 4, Continues = 8 };
    const std::string& source_;
    StaticCompileResult& result_;
    TypeRegistry& types_;
    const HostSchema* hostSchema_;
    Recovery* recovery_;
    const ScriptHostCompileConfig* scriptHost_;
    std::function<bool(int)> implementationSource_;
    std::map<HostBindingId, std::string> scriptImplementations_;
    const Expr* bindingDeclaration_ = nullptr;
    struct HostUse { Token token; HostBindingId binding; std::string caller; };
    std::vector<HostUse> hostUses_;
    void RecordHostUse(const Token& token, HostBindingId binding)
    {
        if (scriptHost_ && binding) hostUses_.push_back(HostUse{token,binding,*currentFunction_});
    }
    // 이름으로 찾기만 하는 표는 해시로 둔다. 차례로 도는 곳(초기화 순서 전파)은 결과가 순서와 무관하다.
    std::unordered_map<std::string, StaticFunctionSignature> functions_;
    std::unordered_map<std::string, std::size_t> irFunctions_;
    std::vector<std::pair<const Statement*, std::size_t>> returns_;
    // 지금 검사하는 함수의 이름. 가리키는 문자열(토큰 글자·람다 식·호스트 사용 기록)은 검사 동안 살아 있다.
    const std::string noFunction_;
    const std::string* currentFunction_ = &noFunction_;
    std::unordered_map<std::string, std::size_t> requiredGlobalEnd_;
    // 현재 함수의 requiredGlobalEnd_ 칸. 전역을 읽을 때마다 함수 이름으로 다시 찾지 않는다.
    const std::string* requiredOwner_ = nullptr;
    std::size_t* requiredSlot_ = nullptr;
    std::unordered_map<std::string, std::vector<std::string>> functionCallers_;
    std::vector<std::pair<Token, std::string>> globalCalls_;
    ScopeTable scopes_;
    std::deque<Symbol> symbols_;
    std::size_t checkedExpressionCount_ = 0;
    // 연쇄 검사 상태: 이미 검사해 한 번 건너뛸 자식과, 검사 중인 연쇄의 노드 목록.
    Expr* checkedOperand_ = nullptr;
    mutable int lowerDepth_ = 0;
    std::vector<Expr*> chainNodes_;
    std::vector<Expr*> roots_;
    std::vector<TypeId> structures_;
    std::set<TypeId> privateEnums_, enumTextHelpers_;
    std::set<std::string> imports_;
    std::vector<Edit> edits_;
    TypeId returnType_ = InvalidType;
    int loopDepth_ = 0;
    // break 는 switch 도 탈출하지만 continue 는 바깥 반복문에만 해당한다.
    int switchDepth_ = 0;
    bool checkingConstant_ = false;
    bool checkingDefaultArgument_ = false;
    const char* ConstantContext() const { return checkingDefaultArgument_ ? "default arguments" : "const initializers"; }
    const std::string internalPrefix_ = InternalSymbolPrefix();
    // 구조체 컬렉션 복사 호출은 원래 메서드 위치의 IR로 만들고 도우미 정의 시 함수 번호를 채운다.
    mutable std::unordered_map<std::string, std::vector<std::size_t>> pendingCollectionCalls_;
    std::set<TypeId> resizeHelpers_;
    std::set<TypeId> structMapValues_, structListResizes_, structListConcats_;
    int functionDepth_ = 0;
    std::vector<Expr*> activeLambdas_;
    std::vector<Expr*> lambdas_;
    mutable std::map<TypeId, bool> defaultable_;
    struct HostWrite
    {
        std::string name;
        const HostProperty* property;
        TypeId fieldType;
        std::vector<std::size_t> fields;
        std::string operation;
        TypeId valueType;
        int line;
        int component = -1;
        bool discardResult = false;
    };
    std::vector<HostWrite> hostWrites_;
    void RecordScriptCall(const Token& call, const std::string& callee)
    {
        if (currentFunction_->empty()) globalCalls_.push_back(std::make_pair(call, callee));
        else functionCallers_[callee].push_back(*currentFunction_);
    }

    void CheckGlobalInitializationCalls()
    {
        // 전역 코드가 호출한 함수에서도 아직 선언을 마치지 않은 전역 변수의 읽기와 쓰기를 막는다.
        // 재귀를 포함한 호출 그래프에 필요한 초기화 완료 위치를 역방향으로 전파한다.
        std::deque<std::string> pending;
        for (const auto& function : requiredGlobalEnd_) pending.push_back(function.first);
        for (const auto& function : functions_) pending.push_back(function.first);
        while (!pending.empty())
        {
            const std::string callee = pending.front();
            pending.pop_front();
            const std::size_t required = requiredGlobalEnd_[callee];
            const auto callers = functionCallers_.find(callee);
            if (callers == functionCallers_.end()) continue;
            for (const std::string& caller : callers->second)
            {
                std::size_t& previous = requiredGlobalEnd_[caller];
                if (previous >= required) continue;
                previous = required;
                pending.push_back(caller);
            }
        }
        for (const auto& call : globalCalls_)
            if (call.first.begin < requiredGlobalEnd_[call.second])
                Fail(call.first, "function '" + types_.DiagnosticIdentifier(call.second) + "' can access a global before its initializer completes");
    }

    // 구현 함수의 동기 호출 규칙은 문장 AST를 놓은 뒤에도 검사해야 한다.
    // 함수별로 직접 호출 간선과 동기 실행을 깨는 첫 위치만 보관한다.
    struct HostCalls
    {
        std::vector<std::string> functions;
        std::vector<HostBindingId> bindings;
        Token invalid;
        const char* forbidden = nullptr; // 문자열 리터럴 또는 프로세스 수명의 API 등록표에 있는 이름
    };
    std::map<std::string, HostCalls> implementationCalls_;

    void CollectHostCalls(const Expr& value, HostCalls& calls) const
    {
        if (value.kind == ExprKind::Lambda || calls.forbidden) return;
        if (value.kind == ExprKind::Call)
        {
            if (value.indirectCall) calls.forbidden = "indirect calls";
            else if (value.callName == "sleep") calls.forbidden = "sleep";
            else if (value.api != NoApi)
            {
                const auto& api = CoreApi()[value.api];
                if (api.Is(ApiNoSynchronousReentry)) calls.forbidden = api.key.c_str();
            }
            if (calls.forbidden)
            {
                calls.invalid = value.token;
                return;
            }
            if (functions_.count(value.callName)) calls.functions.push_back(value.callName);
            if (value.hostBinding) calls.bindings.push_back(value.hostBinding);
        }
        if (value.hostProperty)
        {
            if (!value.writeTarget) calls.bindings.push_back(value.hostProperty->getter);
            if (value.writeTarget || value.assignmentTarget) calls.bindings.push_back(value.hostProperty->setter);
        }
        for (const auto& child : value.children) CollectHostCalls(*child, calls);
    }

    void CollectHostCalls(const Statement& value, HostCalls& calls) const
    {
        if (calls.forbidden) return;
        if (value.kind == StatementKind::Yield)
        {
            calls.invalid = value.token;
            calls.forbidden = "yield";
            return;
        }
        for (const auto& expression : value.expressions) CollectHostCalls(*expression, calls);
        for (const auto& child : value.children) CollectHostCalls(*child, calls);
    }

    void CheckScriptImplementations(const std::vector<std::unique_ptr<Statement>>& program)
    {
        if (!scriptHost_ || scriptImplementations_.empty()) return;
        for (const auto& node : program)
            if (node->kind == StatementKind::Function) CollectHostCalls(*node, implementationCalls_[node->name.text]);
        std::set<std::string> visited;
        for (const auto& implementation : scriptImplementations_)
        {
            std::vector<std::string> pending(1, implementation.second);
            while (!pending.empty())
            {
                const std::string name = pending.back(); pending.pop_back();
                if (!visited.insert(name).second) continue;
                const HostCalls& calls = implementationCalls_.at(name);
                if (calls.forbidden)
                    Fail(calls.invalid, std::string("host implementation functions must be synchronous and cannot use ") + calls.forbidden);
                pending.insert(pending.end(), calls.functions.begin(), calls.functions.end());
                for (HostBindingId binding : calls.bindings)
                {
                    const auto target = scriptImplementations_.find(binding);
                    if (target != scriptImplementations_.end()) pending.push_back(target->second);
                }
            }
        }
    }

    bool IsEnum(TypeId type) const { return types_.Get(type).kind == TypeKind::Enum; }

    // 컬렉션·함수 타입을 거쳐서도 외부 모듈에 비공개 열거형을 노출할 수 없다.
    void CheckPublicType(const TypeSyntax& syntax) const
    {
        std::vector<TypeId> pending(1, syntax.type);
        std::set<TypeId> visited;
        while (!pending.empty())
        {
            const TypeId id = pending.back();
            pending.pop_back();
            if (!visited.insert(id).second) continue;
            if (privateEnums_.count(id))
                Fail(syntax.first, "public declaration exposes private enum '" + types_.DiagnosticName(id) + "'");
            const TypeDesc& type = types_.Get(id);
            if (type.element) pending.push_back(type.element);
            if (type.key) pending.push_back(type.key);
            if (type.value) pending.push_back(type.value);
            if (type.returnType) pending.push_back(type.returnType);
            pending.insert(pending.end(), type.parameters.begin(), type.parameters.end());
            for (const auto& field : type.fields) pending.push_back(field.type);
        }
    }

    bool IsStruct(TypeId type) const { return types_.Get(type).kind == TypeKind::Struct; }
    bool IsScalarValue(TypeId type) const
    {
        return types_.IsIntegerStorage(type) || type == types_.Float() || type == types_.Bool() || type == types_.String() || type == types_.Null();
    }
    bool IsVector(TypeId type) const
    {
        const TypeKind kind = types_.Get(type).kind;
        return kind == TypeKind::Vector2 || kind == TypeKind::Vector3 || kind == TypeKind::Vector4 || kind == TypeKind::Quaternion;
    }
    bool IsVectorValue(TypeId type) const { return IsVector(type); }
    bool IsArithmeticVector(TypeId type) const { return IsVector(type) && type != types_.Quaternion(); }
    int VectorSize(TypeId type) const { return type == types_.Vector2() ? 2 : type == types_.Vector3() ? 3 : 4; }
    std::string VectorConstructor(TypeId type, int line = 1) const
    {
        if (type == types_.Quaternion()) return Intrinsic("qmake", line);
        return Intrinsic("v" + std::to_string(VectorSize(type)) + "make", line);
    }
    std::string ArrayStorage(TypeId type) const
    {
        const TypeDesc& storage = types_.Get(type);
        if (storage.kind == TypeKind::Array32) return storage.element == types_.Int() ? "i32" : "f32";
        if (storage.kind == TypeKind::Array)
        {
            type = storage.element;
            if (type == types_.Quaternion()) return "q";
        }
        if (types_.IsIntegerStorage(type)) return "i64";
        if (type == types_.Float()) return "f64";
        if (type == types_.Bool()) return "b";
        return "v" + std::to_string(VectorSize(type));
    }
    bool IsNative(TypeId type) const { return types_.Get(type).kind == TypeKind::Native; }
    bool IsNativeValue(TypeId type) const { return IsNative(type); }
    bool IsArray(TypeId type) const { return types_.Get(type).kind == TypeKind::Array || types_.Get(type).kind == TypeKind::Array32; }
    bool IsCollection(TypeId type) const { return IsCollectionKind(types_.Get(type).kind); }
    std::string Helper(const char* operation, TypeId type) const { return internalPrefix_ + operation + "_" + std::to_string(type); }
    // 실제로 사용하는 멤버만 프로그램의 전역 슬롯과 호출 서명에 넣는다.
    mutable std::unordered_map<std::string, std::size_t> hostCalls_;
    std::string UseHost(const std::string& suffix) const
    {
        const std::string name = result_.hostPrefix + suffix;
        if (hostCalls_.emplace(name, static_cast<std::size_t>(-1)).second)
            result_.typedIR.nativeGlobals.push_back(name);
        return name;
    }
    std::size_t HostSignature(const std::string& suffix, TypeId result, TypeId owner,
        const std::vector<TypeId>* args = nullptr) const
    {
        const std::string name = UseHost(suffix);
        auto& index = hostCalls_.at(name);
        if (index == static_cast<std::size_t>(-1))
        {
            IRFunction call;
            call.backendName = name;
            call.returnType = result;
            if (owner != InvalidType) call.parameterTypes.push_back(owner);
            if (args) call.parameterTypes.insert(call.parameterTypes.end(), args->begin(), args->end());
            index = result_.typedIR.nativeCalls.size();
            result_.typedIR.nativeCalls.push_back(std::move(call));
        }
        return index;
    }
    std::size_t HostGlobalSignature(const Symbol& global) const
    {
        return HostSignature("g" + std::to_string(global.hostGlobalIndex), global.type, InvalidType);
    }
    std::size_t HostMemberSignature(const HostBinding& binding) const
    {
        return HostSignature("b" + std::to_string(binding.id), binding.returnType, binding.ownerType, &binding.parameters);
    }
    bool Implemented(HostBindingId binding) const
    {
        return (pass_ && pass_->Emitting() ? pass_->implementations : scriptImplementations_).count(binding) != 0;
    }
    std::string HostCall(HostBindingId binding) const
    {
        return Implemented(binding) ? internalPrefix_ + "mock_" + std::to_string(binding)
            : UseHost("b" + std::to_string(binding)) + ".call";
    }

    // 값으로 복사되는 필드만 거슬러 올라간다. 인덱스나 다른 네이티브 속성을 만나면
    // 그곳이 실제 저장 대상이다. 예를 들어 stats.items[0]은 stats 자체를 다시 쓰지 않는다.
    static const Expr& WriteRoot(const Expr& target)
    {
        const Expr* root = &target;
        while (root->kind == ExprKind::Member && !root->hostProperty)
            root = root->children[0].get();
        return *root;
    }

    void HostWriteHelper(Expr& expression, Expr& target, const std::string& operation, TypeId valueType)
    {
        Expr& property = target.vectorComponent ? *target.children[0] : target;
        const Expr& root = hostSchema_ ? WriteRoot(property) : property;
        const bool vectorCompound = IsArithmeticVector(target.type) && operation != "=";
        const bool indexed = property.kind == ExprKind::Index;
        const bool arrayElement = indexed && IsArray(property.children[0]->type);
        const bool listElement = indexed && types_.Get(property.children[0]->type).kind == TypeKind::List
            && (target.vectorComponent || (types_.IsNumeric(target.type) && operation != "="));
        if (!root.hostProperty && !target.vectorComponent && !vectorCompound && !arrayElement && !listElement) return;
        if (!root.hostProperty && !indexed)
        {
            // 두 슬롯 벡터는 이름으로 직접 쓸 수 있다. 캡처가 있으면 기존 셀의 공유 규칙을 유지한다.
            Symbol* symbol = Writable(property);
            if (property.kind == ExprKind::Name)
            {
                symbol->vectorWrite = true;
                symbol->boxed = symbol->boxed || symbol->captured || VectorSize(property.type) == 2;
                property.cellStorage = true;
            }
        }
        if (!root.hostProperty)
        {
            int mode = 0;
            if (operation == "+=" || operation == "++") mode = 1;
            else if (operation == "-=" || operation == "--") mode = 2;
            else if (operation == "*=") mode = 3;
            else if (operation == "/=") mode = 4;
            else if (operation == "post++") mode = 5;
            else if (operation == "post--") mode = 6;
            else if (operation == "%=") mode = 7;
            else if (operation == "&=") mode = 8;
            else if (operation == "|=") mode = 9;
            else if (operation == "^=") mode = 10;
            else if (operation == "<<=") mode = 11;
            else if (operation == ">>=") mode = 12;
            std::string name;
            if (target.vectorComponent || vectorCompound)
            {
                // 맵은 키 타입에 맞는 검사형 읽기를 사용한다. 원소가 없으면 쓰기 전에 실패한다.
                const char* write = arrayElement ? "write" :
                    listElement || property.kind == ExprKind::Member ? "fieldwrite" : "varwrite";
                if (target.vectorComponent && indexed && types_.Get(property.children[0]->type).kind == TypeKind::Map)
                    write = types_.IsIntegerStorage(types_.Get(property.children[0]->type).key) ? "miwrite" : "mswrite";
                name = (arrayElement ? "a" + ArrayStorage(property.children[0]->type)
                    : "v" + std::to_string(VectorSize(property.type))) + write
                    + (target.vectorComponent && expression.discardResult ? "_D_C" : "_C")
                    + std::to_string(target.vectorComponent ? target.fieldIndex : 4) + "_M" + std::to_string(mode);
                expression.MutableRare().typedWriteFloat = target.vectorComponent || mode == 3 || mode == 4;
            }
            else
            {
                name = std::string(listElement ? "c" : "a") + ArrayStorage(arrayElement ? target.children[0]->type : target.type)
                    + (mode == 0 ? "set" : "write_M" + std::to_string(mode));
                expression.MutableRare().typedWriteFloat = target.type == types_.Float();
            }
            expression.MutableRare().typedWriteIntrinsic = Intrinsic(name, expression.token.line);
            return;
        }
        RecordHostUse(expression.token, root.hostProperty->setter);
        HostWrite write;
        write.name = internalPrefix_ + "hostwrite_" + std::to_string(hostWrites_.size());
        write.property = root.hostProperty;
        write.fieldType = property.type;
        // 벡터 성분은 마지막에 별도로 처리한다. 구조체 경로에는 선언 순서의 필드 번호만 남긴다.
        for (const Expr* field = &property; field != &root; field = field->children[0].get())
        {
            if (write.fields.size() >= MaxBackendDepth) Fail(target.token, "field access exceeds 128 levels");
            write.fields.push_back(field->fieldIndex);
        }
        write.operation = operation;
        write.valueType = valueType;
        write.line = expression.token.line;
        if (target.vectorComponent) write.component = static_cast<int>(target.fieldIndex);
        write.discardResult = expression.discardResult;
        expression.MutableRare().hostWriteHelper = write.name;
        hostWrites_.push_back(std::move(write));
    }

    std::string WriteReceiverArguments(const Expr& target) const
    {
        const Expr& property = target.vectorComponent ? *target.children[0] : target;
        if (!property.hostProperty && property.kind == ExprKind::Member)
            return RenderExpr(*property.children[0]) + "," + std::to_string(property.fieldIndex);
        if (property.kind != ExprKind::Index || !IsCollection(property.children[0]->type))
            return RenderExpr(property);
        // 컬렉션 저장소와 인덱스는 우변 뒤에 한 번씩 확정한다. 원소 포인터는 호출 밖으로 보관하지 않는다.
        const Expr& element = target.vectorComponent ? *target.children[0] : target;
        const Expr& owner = *element.children[0];
        const Expr& key = *element.children[1];
        return Lines(element.begin, owner.begin) + RenderExpr(owner) + Lines(owner.end, key.begin) + ","
            + RenderExpr(key) + Lines(key.end, element.end);
    }

    bool Defaultable(TypeId type) const
    {
        if (types_.IsIntegerStorage(type) || type == types_.Float() || type == types_.Bool() || IsVector(type) || types_.AllowsNull(type)) return true;
        if (!IsStruct(type)) return false;
        // 반복 필드가 같은 구조체를 가리켜도 기본값 가능 여부를 타입마다 한 번만 계산한다.
        std::vector<TypeId> pending(1, type);
        while (!pending.empty())
        {
            const TypeId current = pending.back();
            if (defaultable_.count(current)) { pending.pop_back(); continue; }
            const TypeDesc& description = types_.Get(current);
            bool complete = true;
            bool value = description.fieldsDefined;
            for (const StructField& field : description.fields)
            {
                if (IsStruct(field.type))
                {
                    const auto found = defaultable_.find(field.type);
                    if (found == defaultable_.end()) { pending.push_back(field.type); complete = false; break; }
                    value = value && found->second;
                }
                else value = value && (types_.IsIntegerStorage(field.type) || field.type == types_.Float() || field.type == types_.Bool() || IsVector(field.type) || types_.AllowsNull(field.type));
            }
            if (complete) { defaultable_[current] = value; pending.pop_back(); }
        }
        return defaultable_[type];
    }

    // 선언 기본값을 백엔드 리터럴 텍스트로 낸다. 호스트 경계의 FieldDefaultScalar 와 같은 값이어야 한다.
    static std::string FloatLiteral(double value)
    {
        std::ostringstream number;
        number.imbue(std::locale::classic());
        number.precision(std::numeric_limits<double>::max_digits10);
        number << value;
        std::string text = number.str();
        if (text.find_first_of(".eE") == std::string::npos) text += ".0";
        return text;
    }
    std::string FieldDefaultValue(const StructField& field) const
    {
        if (!field.hasDefault) return DefaultValue(field.type);
        const TypeKind kind = types_.Get(field.type).kind;
        if (types_.IsIntegerStorage(field.type)) return std::to_string(field.defaultInteger);
        if (kind == TypeKind::Float) return FloatLiteral(field.defaultNumber);
        if (kind == TypeKind::Bool) return field.defaultInteger ? "true" : "false";
        if (kind == TypeKind::String) return QuotedLiteral(field.defaultText);
        std::string result = VectorConstructor(field.type) + "(";
        for (int i = 0; i < VectorSize(field.type); ++i)
        {
            if (i) result += ",";
            result += FloatLiteral(field.defaultVector[i]);
        }
        return result + ")";
    }

    std::string DefaultValue(TypeId type) const
    {
        if (types_.IsIntegerStorage(type)) return "0";
        if (type == types_.Float()) return "0.0";
        if (type == types_.Bool()) return "false";
        if (types_.AllowsNull(type)) return "null";
        if (IsVector(type))
        {
            std::string result = VectorConstructor(type) + "(";
            for (int i = 0; i < VectorSize(type); ++i)
            {
                if (i) result += ",";
                result += type == types_.Quaternion() && i == 0 ? "1.0" : "0.0";
            }
            return result + ")";
        }
        if (IsStruct(type)) return Helper("default", type) + "()";
        return "";
    }

    Symbol* Lookup(const std::string& name) const { return scopes_.Find(name); }







    TypeId NativeReceiverType(const Expr& expression) const
    {
        if (IsNative(expression.type)) return expression.type;
        Fail(expression.token, "member access requires a host object value");
        return InvalidType;
    }

    Symbol& Define(const Token& name, TypeId type, bool constant, bool parameter = false)
    {
        if (hostSchema_ && hostSchema_->FindGlobal(name.text)) Fail(name, "a variable cannot hide a host global");
        if (functions_.count(name.text)) Fail(name, "a variable cannot hide a function");
        if (imports_.count(name.text)) Fail(name, "a variable cannot hide an imported module");
        if (types_.LookupNamed(name.text) != InvalidType) Fail(name, "a variable cannot have the same name as a declared type");
        if (scopes_.DeclaredInCurrent(name.text)) Fail(name, "duplicate variable '" + types_.DiagnosticIdentifier(name.text) + "'");
        symbols_.push_back(Symbol(type, constant, name));
        Symbol& symbol = symbols_.back();
        symbol.fileGlobal = scopes_.size() == 1 && !parameter;
        if (pass_ && !pass_->boxed.empty()) symbol.boxed = pass_->boxed.count(name.begin) != 0;
        symbol.backendName = scopes_.size() == 1 ? name.text : internalPrefix_ + std::to_string(retired_ + symbols_.size());
        symbol.parameter = parameter;
        symbol.functionDepth = functionDepth_;
        scopes_.Insert(name.text, &symbol);
        return symbol;
    }

    bool hasGlobalPreparation_ = false;

    // 일반 변수의 식은 const 선언과 달리 계산할 수 없어도 오류가 아니다. 예컨대 1/0은
    // 원래 문장에 도달한 시점에 실패해야 하므로 상수 평가에 실패하면 실행 코드에 남긴다.
    bool FoldGlobal(Expr& value) const
    {
        if (!value.constant && !value.vectorConstructor) return false;
        try
        {
            ResolveConstant(value);
            return true;
        }
        catch (const Diagnostic&) { return false; }
    }

    // 원본과 색인은 한 번만 계산하고, 이후 호출이나 별칭 쓰기 전에 필요한 값만 고정한다.
    std::string SaveRowFields(Symbol& symbol)
    {
        auto& slots = result_.typedIR.storageSymbols;
        symbol.row->firstSlot = slots.size() + 1;
        std::string code;
        for (std::size_t field : symbol.row->fields)
        {
            IRStorageSymbol slot;
            slot.backendName = symbol.backendName + "_f" + std::to_string(field);
            slot.type = types_.Get(symbol.type).fields[field].type;
            slot.boxed = slot.parameter = false;
            slots.push_back(slot);
            code += "var " + slot.backendName + "=" + symbol.backendName + "[" + std::to_string(field) + "];";
        }
        return code;
    }

    std::size_t SavedRowSlot(const Expr& member) const
    {
        if (member.kind != ExprKind::Member) return 0;
        const Symbol* symbol = member.children[0]->symbol;
        if (!symbol || !symbol->row || !symbol->row->firstSlot) return 0;
        const auto& fields = symbol->row->fields;
        const auto found = std::find(fields.begin(), fields.end(), member.fieldIndex);
        assert(found != fields.end());
        return symbol->row->firstSlot + (found - fields.begin());
    }

    // 벡터 성분 쓰기의 내부 저장 셀과 기본 초기값만 준비한다. 구조체 필드는 직접 저장한다.
    void FinishStorage()
    {
        while (stored_ < symbols_.size())
        {
            Symbol& symbol = symbols_[stored_++];
            const bool boxedInput = symbol.boxed && (symbol.parameter || symbol.foreachVariable);
            if (!symbol.constant)
            {
                symbol.storageId = result_.typedIR.storageSymbols.size() + 1;
                IRStorageSymbol storage;
                storage.backendName = symbol.backendName;
                storage.type = symbol.boxed ? types_.ListOf(symbol.type) : symbol.type;
                storage.boxed = false;
                storage.parameter = symbol.parameter && !symbol.boxed;
                result_.typedIR.storageSymbols.push_back(storage);
                if (boxedInput)
                {
                    storage.backendName = symbol.BoxedInputName();
                    storage.type = symbol.type;
                    storage.parameter = symbol.parameter;
                    result_.typedIR.storageSymbols.push_back(storage);
                }
            }
            if (includeDebugInfo_)
            {
                StaticDebugSymbol debug;
                debug.backendName = symbol.backendName;
                debug.name = symbol.name.text;
                debug.type = symbol.type;
                debug.boxed = symbol.boxed;
                result_.debugSymbols.push_back(debug);
            }
            if (symbol.fileGlobal && symbol.declaration && !symbol.constant)
            {
                if (result_.globals.size() + result_.typedIR.nativeGlobals.size() >= MaxGlobalSlots)
                    Fail(symbol.name, "program exceeds " + std::to_string(MaxGlobalSlots) + " global variable slots");
                result_.typedIR.globalDeclarationLines.emplace_back(symbol.storageId, symbol.name.line);
                StaticGlobalSignature global;
                global.name = symbol.backendName;
                global.type = symbol.type;
                global.exported = symbol.declaration->isExported;
                global.boxed = symbol.boxed;
                result_.globals.push_back(global);

                // 로드 직후 VM 슬롯은 0/false/null이다. 동적 선언 중 이 비트 패턴을
                // 쓸 수 없는 타입만 별도 기본값을 만들고 원래 위치에서 식을 한 번 대입한다.
                // 일반 대입문은 상수라도 이동하지 않는다. 모듈·전역의 실행 순서도 그대로다.
                const bool dynamic = !symbol.declaration->expressions.empty() &&
                    !FoldGlobal(*symbol.declaration->expressions.front());
                if (dynamic && (symbol.boxed || IsStruct(symbol.type) || symbol.type == types_.Quaternion()))
                    symbol.defaultValue = DefaultValue(symbol.type);
                if (!dynamic || !symbol.defaultValue.empty())
                {
                    result_.typedIR.storageSymbols[symbol.storageId - 1].prepareGlobal = true;
                    hasGlobalPreparation_ = true;
                }
            }
            if (symbol.backendName != symbol.name.text) edits_.push_back(Edit(symbol.name.begin, symbol.name.end,
                boxedInput ? symbol.BoxedInputName() : symbol.backendName));
            if (symbol.parameter)
            {
                // 인자 슬롯은 벡터 저장형으로 고정하고 성분 쓰기용 셀은 별도 지역 슬롯에 둔다.
                if (symbol.boxed) edits_.push_back(Edit(symbol.functionBody, symbol.functionBody, "var " + symbol.backendName + "="
                    + Intrinsic("cellnew", symbol.name.line) + "(" + symbol.backendName + "$input)" + ";"));
                continue;
            }
            if (!symbol.declaration) continue;
            Statement& declaration = *symbol.declaration;
            if (symbol.CanSplitRow())
            {
                Expr& value = *declaration.expressions.front();
                value.clone = false;
                std::string fields = SaveRowFields(symbol);
                fields.pop_back(); // 원래 선언을 끝내는 세미콜론은 남아 있다.
                edits_.push_back(Edit(value.end, value.end, ";" + fields));
            }
            if (!symbol.defaultValue.empty())
            {
                const std::string value = symbol.boxed ? Intrinsic("cellnew", symbol.name.line) + "(" + symbol.defaultValue + ")" : symbol.defaultValue;
                const bool assignAtRun = !declaration.expressions.empty();
                edits_.push_back(Edit(symbol.name.end, symbol.name.end, "=" + value +
                    (assignAtRun ? ";" + symbol.backendName : "")));
                if (assignAtRun && symbol.boxed) declaration.expressions.front()->box = true;
            }
            else if (symbol.boxed)
            {
                Expr& value = *declaration.expressions[0];
                value.box = true;
            }
        }
    }

    void ReplaceType(const TypeSyntax& type, const std::string& spelling)
    {
        std::string text = spelling;
        for (std::size_t i = type.first.begin; i < type.end; ++i)
            if (source_[i] == '\n') text += '\n';
        // list<int>a처럼 타입과 이름이 붙어 있어도 백엔드 키워드와 이름은 별도 토큰이다.
        if (!text.empty() && text.back() != '\n' && type.end < source_.size() && IdentifierStart(source_[type.end]))
            text += ' ';
        edits_.push_back(Edit(type.first.begin, type.end, text));
    }

    void ReplaceModifiers(const Statement& statement)
    {
        if (statement.token.begin == statement.declared.first.begin) return;
        std::string prefix;
        if (statement.isExported) prefix += "export ";
        if (statement.isPublic) prefix += "public ";
        if (statement.isConst) prefix += "const ";
        for (std::size_t i = statement.token.begin; i < statement.declared.first.begin; ++i)
            if (source_[i] == '\n') prefix += '\n';
        edits_.push_back(Edit(statement.token.begin, statement.declared.first.begin, prefix));
    }

    void Convert(Expr& source, TypeId target)
    {
        if (!types_.CanAssign(target, source.type))
            Fail(source.token, "cannot convert '" + types_.DiagnosticName(source.type) + "' to '" + types_.DiagnosticName(target) + "'");
        if (source.type == types_.Int() && target == types_.Float())
        {
            source.widen = true;
            source.constantWiden = checkingConstant_;
        }
        // 기존 값을 넘길 때만 복사한다. 독립된 구조체 결과는 첫 목적지로 그대로 넘긴다.
        if (IsStruct(target) && !source.freshRecord) source.clone = true;
    }

    void Contextualize(Expr& expression, TypeId expected)
    {
        if (expression.kind == ExprKind::Conditional)
        {
            Contextualize(*expression.children[1], expected);
            Contextualize(*expression.children[2], expected);
        }
        if ((expression.kind == ExprKind::List && types_.Get(expected).kind == TypeKind::List)
            || (expression.kind == ExprKind::Map && types_.Get(expected).kind == TypeKind::Map)) expression.type = expected;
    }

    void Require(Expr& expression, TypeId type, const char* context)
    {
        if (expression.type != type) Fail(expression.token, std::string(context) + " requires '" + types_.DiagnosticName(type) + "'");
    }

    Symbol* Writable(Expr& expression)
    {
        if (expression.kind == ExprKind::Index) return nullptr;
        if (expression.hostProperty)
        {
            if (!expression.hostProperty->setter) Fail(expression.token, "host property is read-only");
            // 필드 쓰기와 증감도 호스트 구현의 호출 관계에 setter를 포함한다.
            expression.assignmentTarget = true;
            return nullptr;
        }
        if (expression.kind == ExprKind::Member) return Writable(*expression.children[0]);
        if (expression.kind != ExprKind::Name) Fail(expression.token, "assignment requires a named variable or its field");
        Symbol* symbol = expression.symbol;
        if (!symbol) Fail(expression.token, "assignment requires a variable");
        if (symbol->hostGlobal) Fail(expression.token, "host global handles cannot be rebound");
        if (symbol->constant) Fail(expression.token, "cannot modify a const value");
        if (symbol->forVariable) Fail(expression.token, "for loop variable '" + types_.DiagnosticIdentifier(symbol->name.text) + "' is read-only");
        // 필드 쓰기, 증감, out도 이 이름으로 모인다. 같은 이름을 가린 변수는 별도 심볼이다.
        symbol->lastWriteEnd = (std::max)(symbol->lastWriteEnd, expression.token.end);
        if (!activeLambdas_.empty() && !symbol->fileGlobal && symbol->functionDepth < functionDepth_)
        {
            // 중첩 람다는 별도 스냅샷을 쓴다. 지금 검사하는 람다에서 쓸 수 있는 캡처만 표시한다.
            if (ExprExtra::Capture* capture = activeLambdas_.back()->MutableRare().FindCapture(symbol))
                capture->writable = true;
        }
        return symbol;
    }

    static bool IsOrderedComparison(const std::string& op)
    {
        return op == "<" || op == "<=" || op == ">" || op == ">=";
    }

    void RejectBinaryOperator(const Token& token, const std::string& op, TypeId left, TypeId right, const char* hint = "")
    {
        Fail(token, "operator '" + op + "' is not supported for '"
            + types_.DiagnosticName(left) + "' and '" + types_.DiagnosticName(right) + "'" + hint);
    }

    TypeId BinaryType(const Token& token, const std::string& op, TypeId left, TypeId right)
    {
        // 컬렉션은 null과의 비교만 허용하며 나머지 연산은 양쪽 타입을 원래 순서로 표시한다.
        const bool equality = op == "==" || op == "!=";
        const bool nullComparison = equality && (left == types_.Null() || right == types_.Null());
        if (!nullComparison && (IsCollection(left) || IsCollection(right)))
            RejectBinaryOperator(token, op, left, right);
        if (op == "..")
        {
            const TypeId other = left == types_.String() ? right : left;
            if ((left == types_.String() || right == types_.String()) &&
                (other == types_.String() || types_.IsNumeric(other) || other == types_.Bool() || IsEnum(other)))
                return types_.String();
            Fail(token, "string concatenation requires at least one string operand and only string, int, float, bool or enum operands");
        }
        if (IsStruct(left) || IsStruct(right)) Fail(token, "structure operators and equality are not supported by this compiler stage");
        if (nullComparison)
        {
            // null 비교는 null 을 담을 수 있는 타입에만 의미가 있다. 값 타입과의 비교는 항상 거짓이라 거부한다.
            const TypeId other = left == types_.Null() ? right : left;
            if (other == types_.Null() || types_.AllowsNull(other)) return types_.Bool();
            Fail(token, "'" + types_.DiagnosticName(other) + "' can never be null; remove the null comparison");
        }
        if (IsVectorValue(left) || IsVectorValue(right))
        {
            if (IsArithmeticVector(left) && left == right && (op == "+" || op == "-")) return left;
            if (IsArithmeticVector(left) && types_.IsNumeric(right) && (op == "*" || op == "/")) return left;
            if (types_.IsNumeric(left) && IsArithmeticVector(right) && op == "*") return right;
            if (equality || IsOrderedComparison(op))
                RejectBinaryOperator(token, op, left, right, ". Compare individual components instead.");
            Fail(token, "vector arithmetic requires matching Vector2/3/4 dimensions or multiplication/division by a numeric scalar; Quaternion arithmetic is not supported");
        }
        const TypeId numeric = types_.CommonNumericType(left, right);
        if (op == "+" || op == "-" || op == "*" || op == "/")
        {
            if (numeric != InvalidType) return numeric;
            Fail(token, "arithmetic requires non-null numeric operands");
        }
        if (op == "%" || op == "&" || op == "|" || op == "^" || op == "<<" || op == ">>")
        {
            if (left == types_.Int() && right == types_.Int()) return types_.Int();
            Fail(token, "this operator requires int operands");
        }
        if (op == "&&" || op == "||")
        {
            if (left == types_.Bool() && right == types_.Bool()) return types_.Bool();
            Fail(token, "logical operators require bool operands");
        }
        if (IsOrderedComparison(op))
        {
            if (numeric != InvalidType || (left == types_.String() && right == types_.String())) return types_.Bool();
            Fail(token, "ordered comparison requires compatible non-null operands");
        }
        if (equality)
        {
            if (left != types_.Void() && right != types_.Void() && (left == right || numeric != InvalidType ||
                types_.IsNativeSubtype(left, right) || types_.IsNativeSubtype(right, left)))
                return types_.Bool();
            Fail(token, "equality operands have incompatible types");
        }
        Fail(token, "unsupported operator");
        return InvalidType;
    }

    // 내장 API 와 호스트 API 가 함께 쓰는 서명 보기. 타입 변수는 수신자 타입으로 채운다. 검사가 성공하는 길에서는
    // 서명을 복사하지 않고, 이름과 표시 문자열은 진단을 낼 때만 만든다.
    struct CallSignature
    {
        const ApiDeclaration* declaration = nullptr;
        TypeId receiver = InvalidType;
        const HostBinding* binding = nullptr;
    };
    std::size_t SignatureCount(const CallSignature& signature) const
    { return signature.binding ? signature.binding->parameters.size() : signature.declaration->parameters.size(); }
    std::size_t SignatureMinimum(const CallSignature& signature) const
    { return signature.binding ? signature.binding->parameters.size() - signature.binding->parameterDefaults.size() : signature.declaration->minimum; }
    TypeId SignatureParameter(const CallSignature& signature, std::size_t index)
    {
        return signature.binding ? signature.binding->parameters[index]
            : ResolveApiType(types_, signature.declaration->parameters[index].type, signature.receiver);
    }
    TypeId SignatureResult(const CallSignature& signature)
    {
        return signature.binding ? signature.binding->returnType
            : ResolveApiType(types_, signature.declaration->result, signature.receiver);
    }
    std::string SignatureName(const CallSignature& signature) const
    {
        if (!signature.binding) return signature.declaration->key;
        return types_.DiagnosticName(signature.binding->ownerType) + "." + signature.binding->name;
    }
    std::string SignatureParameterName(const CallSignature& signature, std::size_t index) const
    {
        const std::string name = signature.binding
            ? (index < signature.binding->parameterNames.size() ? signature.binding->parameterNames[index] : std::string())
            : signature.declaration->parameters[index].name;
        return "argument " + std::to_string(index + 1) + (name.empty() ? std::string() : " '" + name + "'");
    }

    ApiParameterMode SignatureMode(const CallSignature& signature, std::size_t index) const
    {
        if (!signature.binding) return signature.declaration->parameters[index].mode;
        return index < signature.binding->parameterModes.size() ? signature.binding->parameterModes[index] : ApiParameterMode::In;
    }

    void CompleteApiArguments(Expr& call, const CallSignature& signature)
    {
        for (std::size_t i = call.children.size() - 1; i < SignatureCount(signature); ++i)
        {
            const std::string& text = signature.binding ? signature.binding->parameterDefaults[i - SignatureMinimum(signature)]
                : signature.declaration->parameters[i].defaultExpression;
            if (text.empty()) break;
            const TypeId type = SignatureParameter(signature, i);
            const auto key = std::make_pair(type, text);
            auto found = apiDefaults_.find(key);
            if (found == apiDefaults_.end())
            {
                try { found = apiDefaults_.insert(std::make_pair(key, EvaluateApiDefault(types_, type, text))).first; }
                catch (const Diagnostic& error) { Fail(call.token, "invalid API default: " + error.message); }
            }
            AppendDefault(call, type, found->second);
        }
    }

    // Out 인자는 이미 선언된 쓸 수 있는 변수여야 하고 타입이 매개변수와 정확히 같아야 한다. 참조를 넘기지 않으므로
    // 필드·원소·호스트 프로퍼티는 대상이 될 수 없다. 호출 뒤 값이 변수에 대입된다.
    void CheckOutArgument(Expr& argument, TypeId parameter, const std::string& context)
    {
        if (!argument.outArgument) Fail(argument.token, context + " is an out parameter; write 'out' before the variable");
        argument.outArgument = false;
        CheckExpr(argument);
        if (argument.kind != ExprKind::Name || !argument.symbol)
            Fail(argument.token, context + " requires a variable after 'out', not a field, element or expression");
        Writable(argument);
        if (argument.type != parameter)
            Fail(argument.token, context + " requires an out variable of type '" + types_.DiagnosticName(parameter)
                + "', not '" + types_.DiagnosticName(argument.type) + "'");
        argument.outTarget = true;
    }

    // 호출 인자를 서명으로 검사한다. 인자는 아직 검사 전이며, 매개변수 타입을 문맥으로 준 뒤 검사하고 변환한다.
    void CheckSignatureArguments(Expr& expression, const CallSignature& signature, const Token& at)
    {
        const std::size_t count = expression.children.size() - 1;
        const std::size_t maximum = SignatureCount(signature), minimum = SignatureMinimum(signature);
        if (count < minimum || count > maximum)
            Fail(at, "'" + SignatureName(signature) + "' requires " + (minimum == maximum ? std::to_string(maximum)
                : std::to_string(minimum) + " to " + std::to_string(maximum)) + (maximum == 1 ? " argument" : " arguments")
                + ", not " + std::to_string(count));
        for (std::size_t i = 0; i < count; ++i)
        {
            Expr& argument = *expression.children[i + 1];
            const TypeId parameter = SignatureParameter(signature, i);
            if (SignatureMode(signature, i) == ApiParameterMode::Out)
            {
                CheckOutArgument(argument, parameter, "'" + SignatureName(signature) + "' " + SignatureParameterName(signature, i));
                expression.outCall = true;
                continue;
            }
            if (argument.outArgument)
                Fail(argument.token, "'" + SignatureName(signature) + "' " + SignatureParameterName(signature, i) + " is not an out parameter");
            Contextualize(argument, parameter);
            CheckExpr(argument);
            if (argument.type == types_.Void()) Fail(argument.token, "a void call cannot be used as an argument");
            // 호스트에는 int 슬롯만 전달한다. 소스에서는 등록한 사전 열거형만 허용한다.
            if (signature.binding && !signature.binding->parameterEnums.empty())
            {
                const std::string& expected = signature.binding->parameterEnums[i];
                if (!expected.empty())
                {
                    const auto& actual = types_.Get(argument.type).preparedEnum;
                    if (!actual || actual->Name() != expected)
                        Fail(argument.token, "'" + SignatureName(signature) + "' " + SignatureParameterName(signature, i)
                            + " requires predefined enum '" + expected + "', not '" + types_.DiagnosticName(argument.type) + "'");
                    continue;
                }
            }
            if (!types_.CanAssign(parameter, argument.type))
                Fail(argument.token, "'" + SignatureName(signature) + "' " + SignatureParameterName(signature, i) + " requires '"
                    + types_.DiagnosticName(parameter) + "', not '" + types_.DiagnosticName(argument.type) + "'");
            Convert(argument, parameter);
        }
        CompleteApiArguments(expression, signature);
    }

    // 백엔드에 넘기는 내장 API 호출 표기. 번호는 이번 컴파일의 등록부 색인이고 백엔드가 연결 이름으로 바꾼다.
    std::string ApiMethodText(const ApiDeclaration& declaration) const { return ".__api" + std::to_string(declaration.index); }
    std::string ApiMethodText(const char* owner, const char* name) const { return ApiMethodText(*FindCoreApi(owner, name)); }
    std::string ApiFunctionText(const ApiDeclaration& declaration) const
    { return internalPrefix_ + "api_" + std::to_string(declaration.index); }

    // Bind는 선언 시 대상 ID와 콜백 서명을 확정한다. 런타임 이벤트나 네이티브 호출은 만들지 않는다.
    void CheckHostImplementation(Expr& expression, const Expr& member, const Expr& receiver)
    {
        if (&expression != bindingDeclaration_ || !receiver.symbol || !receiver.symbol->hostGlobal ||
            receiver.symbol->name.text != scriptHost_->apiGlobal)
            Fail(member.token, "host implementation bindings must be standalone Headless.Bind declarations at file scope");
        if (expression.children.size() != 3) Fail(member.token, "Headless.Bind requires a member path and a callback");
        const Expr& name = *expression.children[1];
        if (name.kind != ExprKind::Literal || name.token.kind != TokenKind::String)
            Fail(name.token, "host implementation member path must be a string literal");
        const std::string path = DecodeStringLiteral(name.token);
        const HostBindingId target = scriptHost_->Resolve(*hostSchema_, path);
        const TypeId callbackType = scriptHost_->CallbackType(target);
        if (callbackType == InvalidType) Fail(name.token, "unknown host implementation member: " + path);

        HostBinding declaration;
        declaration.ownerType = scriptHost_->apiType;
        declaration.name = "Bind";
        declaration.returnType = types_.Void();
        declaration.parameters = {types_.String(), callbackType};
        declaration.parameterNames = {"eventName", "callback"};
        CallSignature signature;
        signature.binding = &declaration;
        CheckSignatureArguments(expression, signature, member.token);
        const Expr& callback = *expression.children[2];
        if (callback.kind != ExprKind::Name || callback.symbol || callback.callName.empty())
            Fail(callback.token, "a host implementation must be a named function");
        if (!scriptImplementations_.emplace(target, callback.callName).second)
            Fail(member.token, "host implementation is already defined: " + path);
        expression.scriptHostRegistration = true;
        expression.type = types_.Void();
    }

    // 스크립트 함수와 람다는 return에서 이미 값 복사를 보장한다. 호스트와 내장 호출에는 적용하지 않는다.
    void SetScriptCallResult(Expr& call, TypeId result)
    {
        call.type = result;
        call.freshRecord = IsStruct(result);
    }

    void CheckMethod(Expr& expression)
    {
        Expr& member = *expression.children[0];
        Expr& receiver = *member.children[0];
        CheckExpr(receiver);
        const std::size_t count = expression.children.size() - 1;
        expression.receiverArgument = true;
        const TypeDesc& type = types_.Get(receiver.type);
        if (type.kind == TypeKind::Map && member.op == "get")
            Fail(member.token, "map.get was removed; use try_get(key, out value) for optional reads or map[key] for an existing key");
        if (type.kind == TypeKind::Struct)
        {
            const StructField* field = types_.FindStructField(receiver.type, member.op, &member.fieldIndex);
            if (field && types_.Get(field->type).kind == TypeKind::Function)
            {
                const TypeDesc& signature = types_.Get(field->type);
                if (count != signature.parameters.size()) Fail(member.token, "function field argument count does not match its declaration");
                member.type = field->type;
                for (std::size_t i = 1; i < expression.children.size(); ++i)
                {
                    Contextualize(*expression.children[i], signature.parameters[i - 1]);
                    CheckExpr(*expression.children[i]);
                    Convert(*expression.children[i], signature.parameters[i - 1]);
                }
                expression.receiverArgument = false;
                expression.indirectCall = true;
                SetScriptCallResult(expression, signature.returnType);
                return;
            }
        }
        if (IsNativeValue(receiver.type))
        {
            const TypeId ownerType = NativeReceiverType(receiver);
            if (scriptHost_ && ownerType == scriptHost_->apiType)
            {
                if (!implementationSource_ || !implementationSource_(member.token.line))
                    Fail(member.token, "console host implementation API is only available in the implementation module");
                if (member.op == "Bind") return CheckHostImplementation(expression, member, receiver);
            }
            const HostBinding* binding = hostSchema_ ? hostSchema_->FindMethod(ownerType, member.op) : nullptr;
            if (!binding) Fail(member.token, "unknown host method '" + member.op + "'");
            if (!binding->eventName.empty())
            {
                // 이벤트는 이름마다 콜백 서명이 다르다. 이름 리터럴로 서명을 먼저 고른 뒤 인자를 검사한다.
                if (count != binding->parameters.size())
                    Fail(member.token, "'" + types_.DiagnosticName(ownerType) + "." + member.op + "' requires an event name and a callback");
                const Expr& name = *expression.children[1];
                if (name.kind != ExprKind::Literal || name.token.kind != TokenKind::String)
                    Fail(name.token, "host event name must be a string literal so its callback signature is known at compile time");
                const std::string eventName = DecodeStringLiteral(name.token);
                binding = hostSchema_->FindEvent(ownerType, member.op, eventName);
                if (!binding) Fail(name.token, "unknown host event '" + eventName + "' for '" + member.op + "'");
            }
            CallSignature signature;
            signature.binding = binding;
            CheckSignatureArguments(expression, signature, member.token);
            if (!binding->eventName.empty())
            {
                // 함수값은 null 을 담을 수 있지만 이벤트 등록에 null 리터럴을 넘기는 것은 의미가 없다.
                const Expr& callback = *expression.children[count];
                if (callback.kind == ExprKind::Literal && callback.op == "null") Fail(callback.token, "a host event callback cannot be null");
            }
            RecordHostUse(expression.token, binding->id);
            expression.hostBinding = binding->id;
            expression.callName = HostCall(binding->id);
            expression.type = binding->returnType;
            return;
        }
        // 문자열·컬렉션·내장 객체의 메서드는 등록부의 서명으로만 검사한다.
        const std::string owner = CoreApiOwner(types_, receiver.type);
        const ApiDeclaration* declaration = owner.empty() ? nullptr : FindCoreApi(owner, member.op);
        if (!declaration) Fail(member.token, "unknown or unsupported typed method '" + member.op + "'");
        CallSignature signature;
        signature.declaration = declaration;
        signature.receiver = receiver.type;
        CheckSignatureArguments(expression, signature, member.token);
        const bool list = type.kind == TypeKind::List;
        const bool map = type.kind == TypeKind::Map;
        const TypeId element = map ? type.value : type.element;
        const auto excluded = declaration->flags & ExcludedApiFlags(types_, type);
        if (excluded & ApiNoCollectionElement)
            Fail(member.token, "collection equality is not supported by list search");
        if (excluded & ApiNoStructElement)
            Fail(member.token, member.op == "sort" ? "cannot sort struct values directly; sort a list of indices or map keys instead"
                : "struct equality is not supported by collection search");
        expression.type = SignatureResult(signature);
        // 목록에서 분리된 구조체는 반환 슬롯이 넘겨받는다. 색인으로 읽은 원소와는 다르다.
        if (list && IsStruct(element) && (member.op == "pop" || member.op == "remove" || member.op == "remove_swap"))
            expression.freshRecord = true;
        // 구조체 원소는 값으로 복사해야 하므로 원소마다 복제하는 스크립트 헬퍼로 내린다.
        if (list && member.op == "resize" && (count == 1 || IsStruct(element)))
        {
            if (count == 1)
            {
                if (!Defaultable(type.element)) Fail(member.token, "this element type requires an explicit resize fill value");
                expression.MutableRare().extraArgument = DefaultValue(type.element);
            }
            expression.callName = internalPrefix_ + "resize";
            if (IsStruct(type.element))
            {
                structListResizes_.insert(type.element);
                expression.callName += "_" + std::to_string(type.element);
            }
            else
            {
                resizeHelpers_.insert(receiver.type);
                expression.callName += "_typed_" + std::to_string(receiver.type);
            }
            return;
        }
        if (list && member.op == "concat" && IsStruct(element))
        {
            expression.collectionCopyCall = true;
            structListConcats_.insert(element);
            expression.callName = internalPrefix_ + "concat_" + std::to_string(element);
            return;
        }
        if (map && member.op == "values" && IsStruct(type.value))
        {
            expression.collectionCopyCall = true;
            structMapValues_.insert(receiver.type);
            expression.callName = internalPrefix_ + "mapvalues_" + std::to_string(receiver.type);
            return;
        }
        expression.receiverArgument = false;
        expression.api = declaration->index;
        expression.callName = ApiMethodText(*declaration);
    }

    // 출력할 때만 열거형 이름을 찾는다. 변환 대상 식은 한 번만 평가하며 선언되지 않은 값은 정수로 표시한다.
    std::string EnumTextHelper(TypeId type)
    {
        enumTextHelpers_.insert(type);
        return Helper("enumtext", type);
    }

    void FormatEnum(std::unique_ptr<Expr>& value)
    {
        if (!IsEnum(value->type)) return;
        Token token = value->token;
        token.begin = token.end = value->begin;
        token.line = BeginLine(*value);
        std::unique_ptr<Expr> call(new Expr(ExprKind::Call, token));
        call->type = types_.String();
        call->callName = EnumTextHelper(value->type);
        call->end = value->end;
        call->children.emplace_back(new Expr(ExprKind::Name, token));
        call->children.push_back(std::move(value));
        value = std::move(call);
    }

    void CheckCall(Expr& expression)
    {
        Expr& callee = *expression.children[0];
        if ((callee.kind == ExprKind::Name && Lookup(callee.op)) ||
            (callee.kind != ExprKind::Name && callee.kind != ExprKind::Member))
        {
            CheckExpr(callee);
            const TypeDesc& signature = types_.Get(callee.type);
            if (signature.kind != TypeKind::Function) Fail(callee.token, "this value is not callable without a non-null function signature");
            if (expression.children.size() - 1 != signature.parameters.size()) Fail(callee.token, "function argument count does not match its declaration");
            for (std::size_t i = 1; i < expression.children.size(); ++i)
            {
                Contextualize(*expression.children[i], signature.parameters[i - 1]);
                CheckExpr(*expression.children[i]);
                Convert(*expression.children[i], signature.parameters[i - 1]);
            }
            expression.indirectCall = true;
            SetScriptCallResult(expression, signature.returnType);
            return;
        }
        // 같은 이름의 변수가 보이면 내장 모듈이 아니라 그 값의 메서드 호출이다(jobs 는 흔한 변수 이름이다).
        if (callee.kind == ExprKind::Member && !(callee.children[0]->kind == ExprKind::Name
            && IsCoreApiModule(callee.children[0]->op) && !Lookup(callee.children[0]->op)))
        {
            CheckMethod(expression);
            return;
        }
        CheckNamedCall(expression, callee);
    }

    // 모든 인자를 검사한 뒤 호출한다. 뒤 인자가 원본을 바꾸면 앞 인자는 평가 시점에 복사해야 한다.
    static bool CanBorrowStructArgument(const Expr& argument)
    {
        const Symbol* symbol = argument.symbol;
        return argument.kind == ExprKind::Name && symbol && symbol->functionDepth > 0 &&
            !symbol->fileGlobal && !symbol->hostGlobal && !symbol->foreachVariable &&
            !symbol->captured && !symbol->boxed && symbol->lastWriteEnd <= argument.begin;
    }

    // 메서드 인자를 재귀 검사할 때 이름으로 찾는 호출의 지역 변수까지 쌓지 않는다.
    void CheckNamedCall(Expr& expression, Expr& callee)
    {
        std::string name;
        if (callee.kind == ExprKind::Name) name = callee.op;
        else if (callee.kind == ExprKind::Member && callee.children[0]->kind == ExprKind::Name)
            name = callee.children[0]->op + "." + callee.op;
        else Fail(callee.token, "indirect calls are not supported by this compiler stage");
        expression.callName = name;
        if (Lookup(name)) Fail(callee.token, "this value is not callable");
        // 내장 모듈의 함수는 등록부의 서명으로 검사한다. 서명만으로 정해지지 않는 선언(Custom)은 아래의 전용 규칙을 쓴다.
        const ApiDeclaration* moduleApi = nullptr;
        if (callee.kind == ExprKind::Member)
        {
            const int index = FindCoreApiIndex(name);
            if (index >= 0) moduleApi = &CoreApi()[static_cast<std::size_t>(index)];
            if (moduleApi && !moduleApi->Is(ApiCustom))
            {
                if (!imports_.count(moduleApi->owner)) Fail(callee.token, moduleApi->owner + " must be imported before use");
                CallSignature signature;
                signature.declaration = moduleApi;
                CheckSignatureArguments(expression, signature, callee.token);
                expression.type = SignatureResult(signature);
                expression.api = moduleApi->index;
                expression.callName = ApiFunctionText(*moduleApi);
                return;
            }
        }
        if (moduleApi && moduleApi->Is(ApiCustom) && expression.children.size() - 1 >= moduleApi->minimum)
        {
            CallSignature signature; signature.declaration = moduleApi;
            CompleteApiArguments(expression, signature);
        }
        const auto function = functions_.find(name);
        const TypeId namedType = types_.LookupNamed(name);
        for (std::size_t i = 1; i < expression.children.size(); ++i)
        {
            if (function != functions_.end() && i <= function->second.parameterTypes.size())
                Contextualize(*expression.children[i], function->second.parameterTypes[i - 1]);
            if (callee.constructorType != InvalidType && types_.Get(callee.constructorType).kind == TypeKind::Set && i == 1)
                Contextualize(*expression.children[i], types_.ListOf(types_.Get(callee.constructorType).element));
            if (IsStruct(namedType) && i <= types_.Get(namedType).fields.size())
                Contextualize(*expression.children[i], types_.Get(namedType).fields[i - 1].type);
            // jsonDecodeOr<T>(text, fallback): 대체값 리터럴은 대상 타입 T 의 문맥에서 검사한다.
            if (i == 2 && callee.kind == ExprKind::Member && callee.jsonType != InvalidType && IsJsonDecodeName(callee.op))
                Contextualize(*expression.children[i], callee.jsonType);
            if (name == "coroutine.resume" && i >= 2 && types_.Get(expression.children[1]->type).kind == TypeKind::Coroutine)
            {
                const TypeDesc& signature = types_.Get(types_.Get(expression.children[1]->type).element);
                if (i - 2 < signature.parameters.size()) Contextualize(*expression.children[i], signature.parameters[i - 2]);
            }
            CheckExpr(*expression.children[i]);
            if (expression.children[i]->type == types_.Void()) Fail(expression.children[i]->token, "a void call cannot be used as an argument");
        }
        const std::size_t count = expression.children.size() - 1;
        if (name == "coroutine.create" || name == "coroutine.resume" || name == "coroutine.status" || name == "coroutine.close")
        {
            if (!imports_.count("coroutine")) Fail(callee.token, "coroutine must be imported before use");
            expression.api = moduleApi->index;
            expression.callName = ApiFunctionText(*moduleApi);
            if (name == "coroutine.create")
            {
                if (count != 1) Fail(callee.token, "coroutine.create requires one function");
                expression.type = types_.CoroutineOf(expression.children[1]->type);
                if (expression.type == InvalidType) Fail(callee.token, "coroutine.create requires a function returning void");
                return;
            }
            if (!count || types_.Get(expression.children[1]->type).kind != TypeKind::Coroutine)
                Fail(callee.token, "a non-null typed coroutine is required");
            const TypeDesc& signature = types_.Get(types_.Get(expression.children[1]->type).element);
            if (name == "coroutine.resume")
            {
                if (count - 1 != signature.parameters.size()) Fail(callee.token, "coroutine.resume arguments must match the entry signature");
                for (std::size_t i = 0; i < signature.parameters.size(); ++i) Convert(*expression.children[i + 2], signature.parameters[i]);
                expression.type = types_.Void();
            }
            else
            {
                if (count != 1) Fail(callee.token, "this coroutine operation requires one handle");
                expression.type = name == "coroutine.status" ? types_.String() : types_.Void();
            }
            return;
        }
        if (callee.constructorType != InvalidType)
        {
            if (types_.Get(callee.constructorType).kind == TypeKind::Set)
            {
                if (count > 1) Fail(callee.token, "set constructor requires no arguments or one list");
                if (count) Require(*expression.children[1], types_.ListOf(types_.Get(callee.constructorType).element), "set initializer");
                else
                {
                    // 빈 집합도 원소 선언을 가진 목록으로 내린다. 문자열 "[]"는 원소 정보를 잃는다.
                    std::unique_ptr<Expr> empty(new Expr(ExprKind::List, callee.token));
                    empty->type = types_.ListOf(types_.Get(callee.constructorType).element);
                    expression.children.push_back(std::move(empty));
                }
                expression.api = FindCoreApi("system", "set")->index;
                expression.callName = ApiFunctionText(*FindCoreApi("system", "set"));
                expression.type = callee.constructorType;
                if (!imports_.count("system")) Fail(callee.token, "system must be imported before constructing a set");
                return;
            }
            if (count > 2) Fail(callee.token, "array constructor requires a size and optional fill value, or no arguments");
            const TypeId element = types_.Get(callee.constructorType).element;
            if (count) Require(*expression.children[1], types_.Int(), "array size");
            if (count == 2) Convert(*expression.children[2], element);
            else expression.MutableRare().extraArgument = (count ? "" : "0,") + DefaultValue(element);
            expression.callName = Intrinsic("a" + ArrayStorage(callee.constructorType) + "new", callee.token.line);
            expression.type = callee.constructorType;
            return;
        }
        const TypeId structure = namedType;
        if (IsNative(structure)) Fail(callee.token, "host objects must be obtained from registered bindings, not constructed by scripts");
        if (IsVector(structure))
        {
            const std::size_t components = static_cast<std::size_t>(VectorSize(structure));
            if (count != 0 && count != components)
                Fail(callee.token, "vector constructor requires no arguments or exactly its component count");
            for (std::size_t i = 1; i < expression.children.size(); ++i) Convert(*expression.children[i], types_.Float());
            expression.callName = VectorConstructor(structure, callee.token.line);
            expression.vectorConstructor = true;
            if (count == 0)
            {
                for (std::size_t i = 0; i < components; ++i)
                {
                    if (i) expression.MutableRare().extraArgument += ",";
                    expression.MutableRare().extraArgument += structure == types_.Quaternion() && i == 0 ? "1.0" : "0.0";
                }
            }
            expression.type = structure;
            return;
        }
        if (IsStruct(structure))
        {
            const TypeDesc& description = types_.Get(structure);
            if (count == 0)
            {
                if (!Defaultable(structure)) Fail(callee.token, "this structure requires a full positional initializer");
                expression.callName = Helper("default", structure);
            }
            else
            {
                if (count != description.fields.size()) Fail(callee.token, "structure constructor argument count does not match its fields");
                for (std::size_t i = 0; i < count; ++i) Convert(*expression.children[i + 1], description.fields[i].type);
                expression.callName = Helper("make", structure);
            }
            expression.freshRecord = true;
            expression.type = structure;
            return;
        }
        if (function != functions_.end())
        {
            Statement* declaration = functionDeclarations_.at(name);
            std::size_t minimum = declaration->parameters.size();
            while (minimum && declaration->parameters[minimum - 1].initializer) --minimum;
            if (count < minimum || count > declaration->parameters.size())
                Fail(callee.token, "function argument count does not match its declaration");
            if (count < declaration->parameters.size())
            {
                // 전체 트리 경로만 뒤의 선언까지 호출을 보류한다. 문장별 생성은 앞 단계의 상수를 쓴다.
                if (!pass_) defaultCalls_.push_back(std::make_pair(&expression, declaration));
                else if (pass_->Emitting())
                {
                    for (std::size_t i = count; i < declaration->parameters.size(); ++i)
                    {
                        const Parameter& parameter = declaration->parameters[i];
                        const auto value = pass_->initializers.find(parameter.name.begin);
                        if (value == pass_->initializers.end()) Fail(parameter.name, "missing default argument initializer");
                        AppendDefault(expression, parameter.type.type, value->second);
                    }
                }
            }
            for (std::size_t i = 0; i < count; ++i)
            {
                Expr& argument = *expression.children[i + 1];
                const Parameter& parameter = declaration->parameters[i];
                Convert(argument, parameter.type.type);
                if (parameter.readOnlyStruct && CanBorrowStructArgument(argument))
                    argument.clone = false;
            }
            RecordScriptCall(callee.token, name);
            expression.functionIndex = irFunctions_.at(name);
            SetScriptCallResult(expression, function->second.returnType);
            return;
        }
        if (name == "sleep")
        {
            if (count != 1) Fail(callee.token, "sleep requires exactly one argument");
            Require(*expression.children[1], types_.Int(), "sleep duration");
            expression.type = types_.Void();
            return;
        }
        if (name == "print")
        {
            if (count < 1 || count > 2) Fail(callee.token, "print requires one or two arguments");
            for (std::size_t i = 1; i < expression.children.size(); ++i)
            {
                if (!IsScalarValue(expression.children[i]->type)) Fail(expression.children[i]->token, "print supports scalar values only");
                FormatEnum(expression.children[i]);
            }
            expression.type = types_.Void();
            return;
        }
        if (IsEnum(namedType) || (namedType == types_.Int() && count == 1 && IsEnum(expression.children[1]->type)))
        {
            if (count != 1) Fail(callee.token, "enum conversion requires exactly one int argument");
            Expr& input = *expression.children[1];
            if (IsEnum(namedType)) Require(input, types_.Int(), "enum conversion");
            // 정수와 열거형은 64비트를 그대로 공유한다. 명시적 변환에서 미등록 값도 보존한다.
            expression.type = namedType;
            expression.enumCast = true;
            expression.constant = input.constant;
            return;
        }
        if (types_.IsNumeric(namedType) || namedType == types_.String())
        {
            if (count != 1) Fail(callee.token, "conversion requires exactly one argument");
            const TypeId argument = expression.children[1]->type;
            if (namedType == types_.String())
            {
                if (!IsScalarValue(argument)) Fail(callee.token, "string conversion supports scalar values only");
                if (IsEnum(argument)) expression.callName = EnumTextHelper(argument);
            }
            else if (!types_.IsNumeric(argument) && argument != types_.Bool() && argument != types_.String())
                Fail(callee.token, "numeric conversion requires a non-null number, bool or string");
            expression.type = namedType;
            return;
        }
        if (name == "system.jsonError")
        {
            if (!imports_.count("system")) Fail(callee.token, "system must be imported before use");
            if (checkingConstant_) Fail(callee.token, "JSON conversion is not a constant initializer");
            if (count != 0) Fail(callee.token, "jsonError takes no arguments");
            expression.type = types_.String();
            expression.callName = internalPrefix_ + "json_error.call";
            const std::string global = internalPrefix_ + "json_error";
            if (std::find(result_.typedIR.nativeGlobals.begin(), result_.typedIR.nativeGlobals.end(), global) == result_.typedIR.nativeGlobals.end())
                result_.typedIR.nativeGlobals.push_back(global);
            return;
        }
        if (name == "system.jsonEncode" || name == "system.jsonEncodeOrNull" || (callee.kind == ExprKind::Member && callee.children[0]->kind == ExprKind::Name
            && callee.children[0]->op == "system" && IsJsonDecodeName(callee.op)))
        {
            if (!imports_.count("system")) Fail(callee.token, "system must be imported before use");
            if (checkingConstant_) Fail(callee.token, "JSON conversion is not a constant initializer");
            const bool encode = name == "system.jsonEncode" || name == "system.jsonEncodeOrNull";
            if (encode)
            {
                if (count < 1 || count > 2) Fail(callee.token, callee.op + " requires a value and optional bool sortKeys");
                expression.jsonType = expression.children[1]->type;
                if (count == 2) Require(*expression.children[2], types_.Bool(), "JSON sortKeys");
                else expression.MutableRare().extraArgument = "false";
                if (name == "system.jsonEncodeOrNull")
                    expression.MutableRare().extraArgument += expression.Rare().extraArgument.empty() ? "true" : ",true";
                expression.type = types_.String();
                expression.callName = internalPrefix_ + "json_encode.call";
            }
            else
            {
                // jsonDecode / jsonDecodeLenient 는 실패 시 런타임 오류, *Or 변형은 대체값을 돌려주고 jsonError 에 이유를 남긴다.
                const bool lenient = callee.op == "jsonDecodeLenient" || callee.op == "jsonDecodeLenientOr";
                const bool fallback = callee.op == "jsonDecodeOr" || callee.op == "jsonDecodeLenientOr";
                if (callee.jsonType == InvalidType) Fail(callee.token, callee.op + " requires an explicit target type: system." + callee.op + "<T>(...)");
                if (count != (fallback ? 2u : 1u))
                    Fail(callee.token, callee.op + (fallback ? "<T> requires a string argument and a fallback value" : "<T> requires one string argument"));
                Require(*expression.children[1], types_.String(), "JSON text");
                if (fallback) Convert(*expression.children[2], callee.jsonType);
                expression.jsonType = callee.jsonType;
                expression.type = callee.jsonType;
                // 대체값 없는 해독은 새로 만든 값만 반환하고 실패하면 실행을 중단한다.
                expression.freshRecord = !fallback && IsStruct(expression.type);
                expression.callName = internalPrefix_ + "json_decode.call";
                expression.MutableRare().extraArgument = std::to_string((lenient ? 1 : 0) | (fallback ? 2 : 0));
            }
            if (!types_.IsJsonType(expression.jsonType))
                Fail(callee.token, "JSON does not support type '" + types_.DiagnosticName(expression.jsonType) + "'");
            const std::string global = internalPrefix_ + (encode ? "json_encode" : "json_decode");
            if (std::find(result_.typedIR.nativeGlobals.begin(), result_.typedIR.nativeGlobals.end(), global) == result_.typedIR.nativeGlobals.end())
                result_.typedIR.nativeGlobals.push_back(global);
            return;
        }
        if (name == "system.set")
        {
            if (!imports_.count("system")) Fail(callee.token, "system must be imported before use");
            if (count != 1 || types_.Get(expression.children[1]->type).kind != TypeKind::List)
                Fail(callee.token, "system.set requires one typed list");
            const TypeId element = types_.Get(expression.children[1]->type).element;
            expression.type = types_.SetOf(element);
            if (expression.type == InvalidType) Fail(callee.token, SetElementTypeError);
            expression.api = moduleApi->index;
            expression.callName = ApiFunctionText(*moduleApi);
            return;
        }
        if (name == "toint" || name == "tofloat" || name == "tostring")
            Fail(callee.token, "'" + name + "' has been removed; use '" + name.substr(2) + "' instead");
        Fail(callee.token, "unknown or untyped function '" + types_.DiagnosticIdentifier(name) + "'");
    }

    static void CheckFloat(Expr& expression)
    {
        const std::string& text = expression.token.text;
        const auto status = NeoScript::ParseFloatTextStrict(text.c_str(), text.size(), expression.floatValue);
        if (status == NeoScript::NumberTextStatus::OutOfRange)
            Fail(expression.token, "floating-point literal is outside the binary64 range");
        if (status != NeoScript::NumberTextStatus::Ok)
            Fail(expression.token, "invalid floating-point literal");
    }

    void CheckInteger(Expr& expression, bool allowMinMagnitude)
    {
        const std::string& text = expression.token.text;
        const bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
        const std::uint64_t maximum = hex ? (std::numeric_limits<std::uint64_t>::max)()
            : static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + (allowMinMagnitude ? 1u : 0u);
        const unsigned base = hex ? 16u : 10u;
        std::uint64_t magnitude = 0;
        for (std::size_t i = hex ? 2 : 0; i < text.size(); ++i)
        {
            const char c = text[i];
            const unsigned digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - 'A' + 10;
            if (magnitude > (maximum - digit) / base) Fail(expression.token, "integer literal is outside the 64-bit range");
            magnitude = magnitude * base + digit;
        }
        // 16진수와 INT_MIN의 양의 크기는 기존 언어의 64비트 비트 패턴을 유지한다.
        std::memcpy(&expression.integerValue, &magnitude, sizeof(magnitude));
    }

    static bool IsChainKind(ExprKind kind)
    {
        return kind == ExprKind::Binary || kind == ExprKind::Member || kind == ExprKind::Index || kind == ExprKind::Call;
    }

    // 연쇄 노드가 가장 먼저 검사하는 왼쪽 피연산자나 수신자. 그 자식도 연쇄 노드일 때만 돌려준다.
    // CheckNode 의 각 분기가 이 자식을 다른 일보다 먼저 CheckExpr 로 넘긴다는 것에 기대므로 함께 고친다.
    static Expr* ChainOperand(Expr& expression)
    {
        if (!IsChainKind(expression.kind)) return nullptr;
        Expr* inner = expression.children[0].get();
        // 메서드 호출은 호출 대상(Member)이 아니라 그 수신자를 검사한다.
        if (expression.kind == ExprKind::Call && inner->kind == ExprKind::Member) inner = inner->children[0].get();
        return IsChainKind(inner->kind) ? inner : nullptr;
    }

    // 긴 연쇄(a && b && ..., t.f().g() ..., l[0][1] ...)는 가장 안쪽 노드부터 차례로 검사한다.
    // 검사 순서와 결과는 재귀와 같고, 연쇄 길이만큼 스택을 쓰지 않는다.
    void CheckExpr(Expr& expression, bool allowMinMagnitude = false)
    {
        if (&expression == checkedOperand_) { checkedOperand_ = nullptr; return; }
        Expr* const inner = ChainOperand(expression);
        if (!inner || !ChainOperand(*inner)) { CheckNode(expression, allowMinMagnitude); return; }
        const std::size_t base = chainNodes_.size();
        for (Expr* node = &expression; node; node = ChainOperand(*node)) chainNodes_.push_back(node);
        const std::size_t count = chainNodes_.size() - base;
        // 마지막 노드의 첫 자식은 연쇄 노드가 아니다. 그 아래는 평소처럼 검사한다.
        CheckNode(*chainNodes_[base + count - 1], false);
        for (std::size_t i = count - 1; i-- > 0;)
        {
            // 부모가 이 자식을 검사하려 할 때 한 번 건너뛴다. 자식은 모아 둔 것을 쓴다. 검사하면서 종류가 바뀌는
            // 노드(리터럴이 되는 열거형 멤버)는 ChainOperand 로 다시 찾을 수 없고, 두 번 검사하면 타입이 틀어진다.
            checkedOperand_ = chainNodes_[base + i + 1];
            CheckNode(*chainNodes_[base + i], i == 0 && allowMinMagnitude);
            assert(checkedOperand_ == nullptr);
            checkedOperand_ = nullptr;
        }
        chainNodes_.resize(base);
    }

    void CheckName(Expr& expression)
    {
        Symbol* symbol = Lookup(expression.op);
        if (!symbol)
        {
            const auto function = functions_.find(expression.op);
            if (function == functions_.end())
                Fail(expression.token, "unknown variable '" + types_.DiagnosticIdentifier(expression.op) + "'");
            expression.type = types_.FunctionOf(function->second.returnType, function->second.parameterTypes);
            expression.callName = expression.op;
            RecordScriptCall(expression.token, expression.op);
            return;
        }
        if (symbol->invalid) throw DependentDiagnostic();
        if (scriptHost_ && symbol->hostGlobal && symbol->name.text == scriptHost_->apiGlobal &&
            (!implementationSource_ || !implementationSource_(expression.token.line)))
            Fail(expression.token, "console host implementation API is only available in the implementation module");
        expression.type = symbol->type;
        expression.constant = symbol->constant;
        expression.symbol = symbol;
        if (symbol->row && !symbol->row->firstSlot) ++symbol->row->unmatched;
        if (!symbol->fileGlobal && !symbol->hostGlobal)
            for (std::size_t i = 0; i < activeLambdas_.size(); ++i)
            {
                Expr* lambda = activeLambdas_[i];
                if (symbol->functionDepth < static_cast<int>(lambda->fieldIndex) &&
                    !lambda->MutableRare().FindCapture(symbol))
                {
                    if (lambda->Rare().captures.size() >= MaxLambdaCaptures)
                        Fail(expression.token, "lambda exceeds " + std::to_string(MaxLambdaCaptures) + " captures");
                    // 성분 쓰기 뒤에 람다가 선언되어도 같은 저장 방식을 쓴다.
                    symbol->captured = true;
                    if (symbol->vectorWrite) symbol->boxed = true;
                    lambda->MutableRare().captures.push_back(ExprExtra::Capture{symbol, false});
                }
            }
        if (symbol->fileGlobal && !currentFunction_->empty())
        {
            if (requiredOwner_ != currentFunction_)
            {
                requiredSlot_ = &requiredGlobalEnd_[*currentFunction_];
                requiredOwner_ = currentFunction_;
            }
            *requiredSlot_ = std::max(*requiredSlot_, symbol->declaration->end);
        }
    }

    void CheckUnary(Expr& expression)
    {
        Expr& value = *expression.children[0];
        CheckExpr(value, expression.op == "-" && value.kind == ExprKind::Literal && value.begin == value.token.begin);
        if (expression.op == "as" || expression.op == "is")
        {
            const TypeId dest = expression.constructorType;
            if (!hostSchema_ || (!types_.IsNativeSubtype(value.type, dest) &&
                !types_.IsNativeSubtype(dest, value.type) && value.type != types_.Null()))
                Fail(expression.token, "unrelated host object types");
            expression.type = expression.op == "is" ? types_.Bool() : dest;
            return;
        }
        if (checkingConstant_ && expression.op == "!") Fail(expression.token, std::string("logical operators in ") + ConstantContext() + " are not supported by this compiler stage");
        if (expression.op == "!") { Require(value, types_.Bool(), "logical negation"); expression.type = types_.Bool(); }
        else if (expression.op == "~") { Require(value, types_.Int(), "bitwise negation"); expression.type = types_.Int(); }
        else
        {
            const bool vectorSign = IsArithmeticVector(value.type) && (expression.op == "+" || expression.op == "-");
            if (!types_.IsNumeric(value.type) && !vectorSign) Fail(expression.token, "unary arithmetic requires a non-null number or a Vector2/3/4 sign operator");
            expression.type = value.type;
            if (expression.op == "++" || expression.op == "--" || expression.op == "post++" || expression.op == "post--")
            {
                if (value.kind == ExprKind::Index && types_.Get(value.children[0]->type).kind == TypeKind::Map)
                    Fail(expression.token, "operator '" + expression.token.text +
                        "' is not supported on a map element. Read with map[key] and assign the result");
                Writable(value);
                HostWriteHelper(expression, value, expression.op, value.type);
            }
        }
        expression.constant = value.constant && expression.op != "++" && expression.op != "--" && expression.op != "post++" && expression.op != "post--";
    }

    static bool NeedsCollectionContext(const Expr& operand, bool comparison)
    {
        if (operand.kind == ExprKind::Conditional)
            return NeedsCollectionContext(*operand.children[1], comparison)
                || NeedsCollectionContext(*operand.children[2], comparison);
        return operand.kind == ExprKind::List || (comparison && operand.kind == ExprKind::Map);
    }

    void CheckBinary(Expr& expression)
    {
        Expr& left = *expression.children[0];
        Expr& right = *expression.children[1];
        // 금지된 연산의 진단에 한해 반대편의 타입으로 리스트와 맵 리터럴을 검사한다.
        const bool comparison = expression.op == "==" || expression.op == "!=";
        const bool useContext = comparison || expression.op == "+";
        const bool rightNeedsContext = useContext && NeedsCollectionContext(right, comparison);
        if (useContext && !rightNeedsContext && NeedsCollectionContext(left, comparison))
        {
            CheckExpr(right);
            Contextualize(left, right.type);
            CheckExpr(left);
        }
        else
        {
            CheckExpr(left);
            if (rightNeedsContext) Contextualize(right, left.type);
            CheckExpr(right);
        }
        expression.type = BinaryType(expression.token, expression.op, left.type, right.type);
        if (expression.op == "..")
        {
            FormatEnum(expression.children[0]);
            FormatEnum(expression.children[1]);
        }
        if (expression.op == "*" && types_.IsNumeric(expression.children[0]->type) && IsArithmeticVector(expression.children[1]->type))
        {
            Convert(*expression.children[0], types_.Float());
            expression.callName = Intrinsic("v" + std::to_string(VectorSize(expression.type)) + "rmul", expression.token.line);
        }
        else if (IsArithmeticVector(expression.type))
        {
            if (types_.IsNumeric(expression.children[1]->type)) Convert(*expression.children[1], types_.Float());
            const char* operation = expression.op == "+" ? "add" : expression.op == "-" ? "sub" : expression.op == "*" ? "mul" : "div";
            expression.callName = Intrinsic("v" + std::to_string(VectorSize(expression.type)) + operation, expression.token.line);
        }
        if (checkingConstant_ && (expression.type == types_.Bool() || expression.type == types_.String()))
            Fail(expression.token, std::string("comparison, logical and concatenation operators in ") + ConstantContext() + " are not supported by this compiler stage");
        expression.constant = expression.children[0]->constant && expression.children[1]->constant;
    }

    void CheckAssignment(Expr& expression)
    {
        Expr& target = *expression.children[0];
        Expr& source = *expression.children[1];
        target.writeTarget = expression.op == "=";
        target.assignmentTarget = true;
        CheckExpr(target); Writable(target);
        // 맵 원소의 읽기-수정-쓰기는 없는 키의 의미가 정해져 있지 않아 명시적으로 거부한다.
        if (expression.op != "=" && target.kind == ExprKind::Index && types_.Get(target.children[0]->type).kind == TypeKind::Map)
            Fail(expression.token, "compound assignment on a map element is not supported; read with map[key] and assign the result");
        TypeId writeType = target.type;
        if (expression.op == "=" && target.kind == ExprKind::Index && types_.Get(target.children[0]->type).kind == TypeKind::Map)
            writeType = types_.Get(target.children[0]->type).value;
        Contextualize(source, writeType);
        CheckExpr(source);
        if (expression.op == "=")
        {
            Convert(source, writeType);
        }
        else
        {
            if (IsCollection(target.type) || IsCollection(source.type))
                RejectBinaryOperator(expression.token, expression.op, target.type, source.type);
            const TypeId computed = BinaryType(expression.token, expression.op.substr(0, expression.op.size() - 1), target.type, source.type);
            if (!types_.CanAssign(target.type, computed)) Fail(expression.token, "compound assignment would narrow its result");
        }
        expression.type = writeType;
        HostWriteHelper(expression, target, expression.op, source.type);
    }

    void CheckMember(Expr& expression)
    {
        Expr& owner = *expression.children[0];
        if (types_.HasEnums() && owner.kind == ExprKind::Name)
        {
            const TypeId enumeration = types_.LookupNamed(owner.op);
            if (IsEnum(enumeration))
            {
                const EnumMember* member = types_.FindEnumMember(enumeration, expression.op.str());
                if (!member) Fail(expression.token, "unknown enum member '" + types_.DiagnosticName(enumeration) + "." + expression.op + "'");
                // 이름은 여기서 해석하고 이후 단계에는 타입이 붙은 정수 리터럴만 넘긴다.
                expression.kind = ExprKind::Literal;
                expression.token.kind = TokenKind::Integer;
                expression.integerValue = member->value;
                expression.type = enumeration;
                expression.constant = true;
                expression.children.clear();
                return;
            }
        }
        CheckExpr(owner);
        if (IsNativeValue(owner.type))
        {
            const TypeId ownerType = NativeReceiverType(owner);
            const HostProperty* property = hostSchema_ ? hostSchema_->FindProperty(ownerType, expression.op) : nullptr;
            if (!property) Fail(expression.token, "unknown host property '" + expression.op + "'");
            if (!expression.writeTarget && !property->getter) Fail(expression.token, "host property is write-only");
            if (!expression.writeTarget) RecordHostUse(expression.token, property->getter);
            expression.hostProperty = property;
            expression.type = property->type;
            return;
        }
        if (IsVector(owner.type))
        {
            const std::string components = owner.type == types_.Quaternion() ? "wxyz" : "xyzw";
            const std::size_t component = expression.op.size() == 1 ? components.find(expression.op[0]) : std::string::npos;
            if (component >= static_cast<std::size_t>(VectorSize(owner.type))) Fail(expression.token, "unknown vector component '" + expression.op + "'");
            expression.vectorComponent = true;
            expression.fieldIndex = component;
            expression.type = types_.Float();
            return;
        }
        if (!IsStruct(owner.type)) Fail(expression.token, "field access requires a non-null structure");
        const StructField* field = types_.FindStructField(owner.type, expression.op, &expression.fieldIndex);
        if (!field) Fail(expression.token, "unknown structure field '" + expression.op + "'");
        expression.type = field->type;
        if (owner.symbol && owner.symbol->row && !owner.symbol->row->firstSlot &&
            (IsScalarValue(field->type) || IsVector(field->type)))
            owner.symbol->row->Read(expression.fieldIndex);
    }

    void CheckIndex(Expr& expression)
    {
        Expr& owner = *expression.children[0];
        Expr& key = *expression.children[1];
        CheckExpr(owner); CheckExpr(key);
        const TypeDesc& type = types_.Get(owner.type);
        if (type.kind == TypeKind::List || type.kind == TypeKind::Array || type.kind == TypeKind::Array32)
        {
            Require(key, types_.Int(), IsArray(owner.type) ? "array index" : "list index");
            expression.type = type.element;
        }
        else if (type.kind == TypeKind::Map)
        {
            Require(key, type.key, "map key");
            expression.type = type.value;
            // 값의 종류와 무관하게 없는 키는 오류다. 존재하는 키의 null 값은 그대로 반환한다.
            expression.checkedMapRead = !expression.writeTarget && !expression.assignmentTarget;
        }
        else Fail(expression.token, "indexing requires a typed array, list, or map");
    }

    void CheckList(Expr& expression)
    {
        if (types_.Get(expression.type).kind != TypeKind::List) Fail(expression.token, "a list literal requires an explicit list type context");
        const TypeId element = types_.Get(expression.type).element;
        for (const auto& value : expression.children) { Contextualize(*value, element); CheckExpr(*value); Convert(*value, element); }
    }

    void CheckMap(Expr& expression)
    {
        if (types_.Get(expression.type).kind != TypeKind::Map) Fail(expression.token, "a map literal requires an explicit map type context");
        const TypeDesc& type = types_.Get(expression.type);
        for (std::size_t i = 0; i < expression.children.size(); i += 2)
        {
            CheckExpr(*expression.children[i]); Require(*expression.children[i], type.key, "map key");
            Contextualize(*expression.children[i + 1], type.value);
            CheckExpr(*expression.children[i + 1]); Convert(*expression.children[i + 1], type.value);
        }
    }

    bool ShouldReportMissingReturn(const Statement& function, int flow, std::size_t errorsBeforeBody) const
    {
        // 본문 오류를 복구하며 남은 경로만으로는 반환 누락을 판단할 수 없다.
        return !function.bodyHasSyntaxError && result_.diagnostics.size() == errorsBeforeBody &&
            returnType_ != types_.Void() && (flow & FallsThrough);
    }

    void CheckLambda(Expr& expression)
    {
        if (checkingConstant_) Fail(expression.token, "a function value is not a constant initializer");
        Statement& function = *expression.Rare().lambda;
        expression.type = FunctionValueType(types_, function);
        if (expression.type == InvalidType) Fail(expression.token, "invalid anonymous function signature");
        expression.callName = internalPrefix_ + "lambda_" + std::to_string(lambdas_.size());
        lambdas_.push_back(&expression);
        RecordScriptCall(expression.token, expression.callName);
        const TypeId savedReturn = returnType_;
        const std::string* const savedFunction = currentFunction_;
        const int savedLoop = loopDepth_;
        const int savedSwitch = switchDepth_;
        currentFunction_ = &expression.callName;
        returnType_ = function.declared.type;
        loopDepth_ = 0;
        switchDepth_ = 0;
        // 클로저는 생성 시점의 값을 복사해 잡으므로 람다 안에서 대입하지 않는 변수의 증명은 유지된다.
        ++functionDepth_;
        expression.fieldIndex = static_cast<std::size_t>(functionDepth_);
        activeLambdas_.push_back(&expression);
        scopes_.Push();
        for (const Parameter& parameter : function.parameters)
        {
            Symbol& symbol = Define(parameter.name, parameter.type.type, false, true);
            symbol.functionBody = function.children[0]->token.end;
            expression.MutableRare().lambdaParameters.push_back(&symbol);
        }
        const std::size_t errorsBeforeBody = result_.diagnostics.size();
        const int flow = CheckStatement(*function.children[0]);
        if (ShouldReportMissingReturn(function, flow, errorsBeforeBody))
            Fail(expression.token, "not all anonymous function paths return a value");
        scopes_.Pop();
        activeLambdas_.pop_back();
        --functionDepth_;
        returnType_ = savedReturn;
        currentFunction_ = savedFunction;
        loopDepth_ = savedLoop;
        switchDepth_ = savedSwitch;
    }

    void CheckConditional(Expr& expression)
    {
        Expr& condition = *expression.children[0];
        Expr& yes = *expression.children[1];
        Expr& no = *expression.children[2];
        CheckExpr(condition);
        Require(condition, types_.Bool(), "conditional expression condition");
        CheckExpr(yes); CheckExpr(no);
        const TypeId common = ConditionalType(types_, yes.type, no.type);
        if (common == InvalidType)
            Fail(expression.token, "conditional branches require compatible value types, got '"
                + types_.DiagnosticName(yes.type) + "' and '" + types_.DiagnosticName(no.type) + "'");
        expression.type = common;
        // 구조체 복사는 삼항식의 소비 위치에서 한 번 적용한다. 가지에는 숫자 승격만 붙인다.
        if (common == types_.Float()) { Convert(yes, common); Convert(no, common); }
        expression.constant = condition.constant && yes.constant && no.constant;
    }

    void CheckNode(Expr& expression, bool allowMinMagnitude)
    {
        ++checkedExpressionCount_;
        // 표식을 받아들이는 것은 서명에 Out 매개변수가 있는 API 호출뿐이다(CheckOutArgument). 여기까지 남았다면
        // 사용자 함수·함수값·생성자 호출이거나 Out 이 아닌 자리다.
        if (expression.outArgument)
            Fail(expression.token, "out is only allowed for an API parameter declared out; user-defined functions and other calls cannot take out arguments");
        if (expression.kind == ExprKind::DefaultArgument) return;
        expression.constantInitializer = checkingConstant_;
        // 종류별 본문은 따로 둔 함수가 검사한다. 한 함수에 모으면 진단 문자열의 임시 객체가 모두 이 프레임에 잡혀,
        // 최적화하지 않는 빌드에서 중첩 한 단계가 쓰는 스택이 그만큼 커진다.
        switch (expression.kind)
        {
        case ExprKind::Literal:
            if (expression.token.kind == TokenKind::Integer) CheckInteger(expression, allowMinMagnitude);
            else if (expression.token.kind == TokenKind::Float) CheckFloat(expression);
            expression.type = LiteralType(types_, expression);
            expression.constant = true;
            return;
        case ExprKind::Name: CheckName(expression); return;
        case ExprKind::Unary: CheckUnary(expression); return;
        case ExprKind::Binary: CheckBinary(expression); return;
        case ExprKind::Assignment: CheckAssignment(expression); return;
        case ExprKind::Call: CheckCall(expression); return;
        case ExprKind::Member: CheckMember(expression); return;
        case ExprKind::Index: CheckIndex(expression); return;
        case ExprKind::List: CheckList(expression); return;
        case ExprKind::Map: CheckMap(expression); return;
        case ExprKind::Lambda: CheckLambda(expression); return;
        case ExprKind::Conditional: CheckConditional(expression); return;
        case ExprKind::DefaultArgument:
            return;
        }
    }

    // const·case·필드·인자 기본값은 같은 식 트리를 평가하고, const 이름은 선언 때 확정한 값을 재사용한다.
    bool EvaluateConstant(const Expr& expression, ConstantValue& out, int depth = 0) const
    {
        if (depth > 256) Fail(expression.token, "constant expression nesting exceeds compiler limit");
        switch (expression.kind)
        {
        case ExprKind::Literal:
            if (expression.token.kind == TokenKind::Integer) { out.kind = ConstantValue::Int; out.integer = expression.integerValue; }
            else if (expression.token.kind == TokenKind::Float) { out.kind = ConstantValue::Float; out.number = expression.floatValue; }
            else if (expression.token.kind == TokenKind::String) { out.kind = ConstantValue::String; out.text = DecodeStringLiteral(expression.token); }
            else if (expression.op == "true" || expression.op == "false") { out.kind = ConstantValue::Bool; out.boolean = expression.op == "true"; }
            else if (expression.op == "null") out.kind = ConstantValue::Null;
            else return false;
            break;
        case ExprKind::Name:
            out = *expression.symbol->constantValue;
            break;
        case ExprKind::Unary:
        {
            if (!EvaluateConstant(*expression.children[0], out, depth + 1)) return false;
            if (out.kind == ConstantValue::Float)
            {
                if (expression.op == "-") out.number = -out.number;
                else if (expression.op != "+") return false;
            }
            else if (out.kind == ConstantValue::Int)
            {
                if (expression.op == "-") out.integer = ConstantValue::FromBits(0u - static_cast<std::uint64_t>(out.integer));
                else if (expression.op == "~") out.integer = ~out.integer;
                else if (expression.op != "+") return false;
            }
            else return false;
            break;
        }
        case ExprKind::Binary:
        {
            ConstantValue left, right;
            if (!EvaluateConstant(*expression.children[0], left, depth + 1) || !EvaluateConstant(*expression.children[1], right, depth + 1)) return false;
            if ((left.kind != ConstantValue::Int && left.kind != ConstantValue::Float) ||
                (right.kind != ConstantValue::Int && right.kind != ConstantValue::Float)) return false;
            const std::string& op = expression.op;
            if (left.kind == ConstantValue::Float || right.kind == ConstantValue::Float)
            {
                const double a = left.Number(), b = right.Number();
                out.kind = ConstantValue::Float;
                if (op == "+") out.number = a + b;
                else if (op == "-") out.number = a - b;
                else if (op == "*") out.number = a * b;
                else if (op == "/")
                {
                    if (b == 0) Fail(expression.token, "division by zero in constant expression");
                    out.number = a / b;
                }
                else return false;
            }
            else
            {
                const std::int64_t a = left.integer, b = right.integer;
                out.kind = ConstantValue::Int;
                if (op == "+") out.integer = ConstantValue::FromBits(static_cast<std::uint64_t>(a) + static_cast<std::uint64_t>(b));
                else if (op == "-") out.integer = ConstantValue::FromBits(static_cast<std::uint64_t>(a) - static_cast<std::uint64_t>(b));
                else if (op == "*") out.integer = ConstantValue::FromBits(static_cast<std::uint64_t>(a) * static_cast<std::uint64_t>(b));
                else if (op == "/" || op == "%")
                {
                    if (b == 0) Fail(expression.token, "division by zero in constant expression");
                    if (a == (std::numeric_limits<std::int64_t>::min)() && b == -1)
                        Fail(expression.token, "integer division overflow in constant expression");
                    out.integer = op == "/" ? a / b : a % b;
                }
                else if (op == "&") out.integer = a & b;
                else if (op == "|") out.integer = a | b;
                else if (op == "^") out.integer = a ^ b;
                else if (op == "<<" || op == ">>")
                {
                    if (b < 0 || b >= 64) Fail(expression.token, "constant shift count must be in [0, 63]");
                    std::uint64_t bits = static_cast<std::uint64_t>(a);
                    if (op == "<<") bits <<= b;
                    else
                    {
                        bits >>= b;
                        if (a < 0 && b != 0) bits |= (~std::uint64_t(0)) << (64 - b);
                    }
                    std::memcpy(&out.integer, &bits, sizeof(bits));
                }
                else return false;
            }
            break;
        }
        case ExprKind::Conditional:
        {
            ConstantValue condition;
            if (!EvaluateConstant(*expression.children[0], condition, depth + 1) || condition.kind != ConstantValue::Bool)
                return false;
            if (!EvaluateConstant(*expression.children[condition.boolean ? 1 : 2], out, depth + 1)) return false;
            break;
        }
        case ExprKind::Call:
        {
            if (expression.enumCast)
            {
                if (!EvaluateConstant(*expression.children[1], out, depth + 1) || out.kind != ConstantValue::Int) return false;
                break;
            }
            const std::size_t count = expression.children.size() - 1;
            out.kind = ConstantValue::Vector; out.vectorType = expression.type;
            for (int i = 0; i < 4; ++i) out.vector[i] = 0.0f;
            if (count == 0) { if (expression.type == types_.Quaternion()) out.vector[0] = 1.0f; return true; }
            for (std::size_t i = 0; i < count; ++i)
            {
                ConstantValue component;
                if (!EvaluateConstant(*expression.children[i + 1], component, depth + 1) ||
                    (component.kind != ConstantValue::Int && component.kind != ConstantValue::Float)) return false;
                // 상수는 유한한 float32 결과만 저장한다. FLT_MAX 바로 위의 반올림 구간도 보존한다.
                const double number = component.Number();
                const float maximum = (std::numeric_limits<float>::max)();
                const double overflow = 3.40282356779733661637539395458142568448e38;
                if (number >= overflow || number <= -overflow)
                    Fail(expression.token, "non-finite constant vector component cannot be represented");
                out.vector[i] = number > maximum ? maximum : number < -maximum ? -maximum : static_cast<float>(number);
            }
            break;
        }
        default:
            return false;
        }
        // 이름 참조와 부분식에 붙은 int→float 승격까지 반영해 다음 문맥에서도 같은 값을 쓴다.
        if (expression.widen && out.kind == ConstantValue::Int)
        {
            out.number = static_cast<double>(out.integer);
            out.kind = ConstantValue::Float;
        }
        if (out.kind == ConstantValue::Float && !std::isfinite(out.number))
            Fail(expression.token, "non-finite constant result cannot be represented");
        return true;
    }

    void ResolveConstant(Expr& expression) const
    {
        CheckConstantForm(expression);
        std::unique_ptr<ConstantValue> value(new ConstantValue());
        if (!EvaluateConstant(expression, *value))
            Fail(expression.token, "initializer must be a constant expression");
        expression.evaluatedConstant = std::move(value);
    }

    std::string ConstantLiteral(const ConstantValue& value) const
    {
        switch (value.kind)
        {
        case ConstantValue::Int: return std::to_string(value.integer);
        case ConstantValue::Float: return FloatLiteral(value.number);
        case ConstantValue::Bool: return value.boolean ? "true" : "false";
        case ConstantValue::String: return QuotedLiteral(value.text);
        case ConstantValue::Vector:
        {
            std::string text = VectorConstructor(value.vectorType) + "(";
            for (int i = 0; i < VectorSize(value.vectorType); ++i)
            {
                if (i) text += ",";
                text += FloatLiteral(value.vector[i]);
            }
            return text + ")";
        }
        case ConstantValue::Null: return "null";
        }
        return "";
    }

    // 평가된 기본값을 타입 표의 필드로 옮긴다. 필드 타입과 맞지 않으면 실패한다.
    void ApplyFieldDefault(const Token& at, TypeId structure, std::size_t index, const StructField& declared, const ConstantValue& value)
    {
        StructField field(declared.name, declared.type);
        field.hasDefault = true;
        const TypeKind kind = types_.Get(declared.type).kind;
        bool valid = false;
        if (types_.IsIntegerStorage(declared.type) && value.kind == ConstantValue::Int) { field.defaultInteger = value.integer; valid = true; }
        else if (kind == TypeKind::Float && (value.kind == ConstantValue::Int || value.kind == ConstantValue::Float)) { field.defaultNumber = value.Number(); valid = true; }
        else if (kind == TypeKind::Bool && value.kind == ConstantValue::Bool) { field.defaultInteger = value.boolean ? 1 : 0; valid = true; }
        else if (kind == TypeKind::String && value.kind == ConstantValue::String) { field.defaultText = value.text; valid = true; }
        else if (IsVector(declared.type) && value.kind == ConstantValue::Vector && value.vectorType == declared.type)
        {
            for (int i = 0; i < 4; ++i) field.defaultVector[i] = value.vector[i];
            valid = true;
        }
        if (!valid) Fail(at, "field default does not match the field type '" + types_.DiagnosticName(declared.type) + "'");
        std::string error;
        if (!types_.SetStructFieldDefault(structure, index, field, &error)) Fail(at, error);
    }

    // 레거시 switch 와 같은 테이블 디스패치다. 선택식은 int/string 만 허용하고 bool 은 if 로 쓰게 한다.
    // 레이블은 선택식과 같은 타입의 컴파일 상수이며 타입이 다르면 컴파일 오류다.
    // fallthrough 없음, break 는 switch 만 탈출하고 continue 는 바깥 반복문으로 전달된다.
    int CheckSwitch(Statement& statement)
    {
        Expr& selector = *statement.expressions[0];
        CheckExpr(selector);
        const TypeId key = selector.type;
        if (key == types_.Float()) Fail(selector.token, "float is not allowed as a switch value because exact comparison is unreliable; use int or string");
        if (!types_.IsIntegerStorage(key) && key != types_.String())
            Fail(selector.token, "switch requires an int, enum or string value, not '" + types_.DiagnosticName(key) + "'");
        bool hasDefault = false;
        std::vector<ConstantValue> seen;
        int flow = 0;
        ++switchDepth_;
        for (const auto& child : statement.children)
        {
            Statement& clause = *child;
            if (clause.isDefault)
            {
                if (hasDefault) Fail(clause.token, "'default' appears more than once in switch");
                hasDefault = true;
            }
            const bool savedConstant = checkingConstant_;
            checkingConstant_ = true;
            for (const auto& label : clause.expressions)
            {
                CheckExpr(*label);
                if (!label->constant) Fail(label->token, "case value must be a compile-time constant");
                ResolveConstant(*label);
                const ConstantValue& value = *label->evaluatedConstant;
                if (value.kind == ConstantValue::Null)
                {
                    // 삼항식의 연산자(?) 대신 괄호를 포함한 라벨의 첫 토큰을 가리킨다.
                    Token at;
                    at.begin = at.end = label->begin;
                    at.line = clause.token.line;
                    at.column = clause.token.column;
                    for (std::size_t i = clause.token.begin; i < at.begin; ++i)
                    {
                        if (source_[i] == '\n') { ++at.line; at.column = 1; }
                        else ++at.column;
                    }
                    Fail(at, "case label cannot be null");
                }
                if (label->type != key)
                    Fail(label->token, "case value type '" + types_.DiagnosticName(label->type) + "' does not match switch value type '" + types_.DiagnosticName(key) + "'");
                for (const ConstantValue& previous : seen)
                    if (value.kind == previous.kind && (value.kind == ConstantValue::Int
                        ? value.integer == previous.integer : value.text == previous.text))
                        Fail(label->token, "duplicate case value in switch");
                seen.push_back(value);
                roots_.push_back(label.get());
            }
            checkingConstant_ = savedConstant;
            // fallthrough 가 없어 빈 본문은 조용히 아무 일도 하지 않는 함정이 된다. 의도를 명시하게 한다.
            if (clause.children.empty()) Fail(clause.token, "a switch clause needs a body; combine labels as 'case a, b:' or write ';' for no action");
            scopes_.Push();
            int body = FallsThrough;
            for (const auto& inner : clause.children)
            {
                const int next = CheckStatement(*inner);
                if (body & FallsThrough) body = (body & ~FallsThrough) | next;
            }
            scopes_.Pop();
            // 절의 끝과 break 는 모두 switch 다음으로 이어진다.
            if (body & (FallsThrough | Breaks)) flow |= FallsThrough;
            flow |= body & (Returns | Continues);
        }
        --switchDepth_;
        if (!hasDefault) flow |= FallsThrough;
        return flow;
    }

    int ScopedStatement(Statement& statement)
    {
        scopes_.Push();
        const int result = CheckStatement(statement);
        scopes_.Pop();
        return result;
    }

    int RecoverStatement(Statement& statement)
    {
        const std::size_t scopes = scopes_.size(), lambdas = activeLambdas_.size();
        const TypeId resultType = returnType_;
        const int loops = loopDepth_, switches = switchDepth_, functions = functionDepth_;
        const bool constant = checkingConstant_;
        const std::string* const function = currentFunction_;
        const std::size_t chain = chainNodes_.size();
        int flow = statement.kind == StatementKind::Return ? Returns : FallsThrough;
        try { return CheckStatement(statement); }
        catch (const Diagnostic& error) { if (!recovery_) throw; recovery_->Add(error); }
        catch (const DependentDiagnostic&)
        {
            if (!recovery_) throw;
            // 조건이나 레이블을 검사하지 못한 분기에는 확인된 후속 경로가 없다.
            // 바깥 분기의 실제 누락 경로는 그대로 남기고 여기서 반환 오류를 덧붙이지 않는다.
            if (statement.kind == StatementKind::If || statement.kind == StatementKind::Switch) flow = 0;
        }
        scopes_.Resize(scopes); activeLambdas_.resize(lambdas);
        chainNodes_.resize(chain); checkedOperand_ = nullptr;
        returnType_ = resultType; loopDepth_ = loops; switchDepth_ = switches; functionDepth_ = functions;
        checkingConstant_ = constant; currentFunction_ = function;
        CheckSkippedSyntax(statement);
        if (statement.kind == StatementKind::Declaration && !Lookup(statement.name.text) && types_.IsStorable(statement.declared.type))
        {
            try { Define(statement.name, statement.declared.type, false).invalid = true; }
            catch (const Diagnostic&) {}
        }
        return flow;
    }

    void CheckEnum(Statement& statement)
    {
        std::vector<EnumMember> members;
        members.reserve(statement.parameters.size());
        for (const Parameter& member : statement.parameters)
        {
            std::int64_t value = 0;
            if (member.initializer)
            {
                // 앞서 선언한 정수 상수와 같은 평가기를 사용한다. 생략된 값의 증가만 별도로 검사한다.
                Expr& initializer = *member.initializer;
                const bool savedConstant = checkingConstant_;
                checkingConstant_ = true;
                CheckExpr(initializer);
                Require(initializer, types_.Int(), "enum member initializer");
                ResolveConstant(initializer);
                value = initializer.evaluatedConstant->integer;
                checkingConstant_ = savedConstant;
            }
            else if (!members.empty())
            {
                if (members.back().value == (std::numeric_limits<std::int64_t>::max)())
                    Fail(member.name, "enum auto-increment exceeds the 64-bit integer range");
                value = members.back().value + 1;
            }
            members.emplace_back(member.name.text.str(), value);
        }
        std::string error;
        if (!types_.DefineEnumMembers(statement.declared.type, members, &error)) Fail(statement.name, error);
        edits_.push_back(Edit(statement.token.begin, statement.end, Lines(statement.token.begin, statement.end)));
    }

    // 등록된 내장 연산만 허용한다. 수신자와 인자 안의 호출·쓰기는 별도로 검사한다.
    static bool SafeRowCall(const Expr& call)
    {
        if (call.outCall || call.indirectCall) return false;
        if (call.api == NoApi)
            return call.enumCast || call.vectorConstructor ||
                (call.children[0]->kind == ExprKind::Name &&
                 (call.children[0]->op == "int" || call.children[0]->op == "float"));
        const auto& api = CoreApi()[call.api];
        return api.owner == "math" || (api.owner == "array" && api.name == "append") ||
            (api.name == "len" && (api.owner == "list" || api.owner == "array" ||
                api.owner == "map" || api.owner == "set" || api.owner == "string"));
    }

    // 값 필드와 중첩 구조체를 읽기만 하고 원본에 쓸 수 없을 때만 원소를 공유한다.
    bool CanBorrowRow(const Statement& body, const Symbol& row) const
    {
        std::vector<const Statement*> statements(1, &body);
        std::vector<const Expr*> expressions;
        while (!statements.empty())
        {
            const Statement& s = *statements.back();
            statements.pop_back();
            if (s.kind != StatementKind::Empty && s.kind != StatementKind::Block &&
                s.kind != StatementKind::Declaration && s.kind != StatementKind::Expression &&
                s.kind != StatementKind::If && s.kind != StatementKind::Return &&
                s.kind != StatementKind::Break && s.kind != StatementKind::Continue) return false;
            for (const auto& child : s.children) if (child) statements.push_back(child.get());
            for (const auto& e : s.expressions) if (e) expressions.push_back(e.get());
        }
        while (!expressions.empty())
        {
            const Expr& e = *expressions.back();
            expressions.pop_back();
            if (e.hostProperty || e.hostBinding || e.outTarget || (e.kind == ExprKind::Call && !SafeRowCall(e)) ||
                e.kind == ExprKind::Lambda || (e.symbol && e.symbol->hostGlobal) ||
                (e.kind == ExprKind::Unary && e.constructorType != InvalidType)) return false;
            if (e.kind == ExprKind::Member && e.children[0]->symbol == &row)
            {
                const auto kind = types_.Get(e.type).kind;
                if (IsScalarValue(e.type) || IsVector(e.type) || kind == TypeKind::Struct ||
                    kind == TypeKind::List || kind == TypeKind::Array || kind == TypeKind::Array32 ||
                    kind == TypeKind::Map || kind == TypeKind::Set) continue;
            }
            if (e.symbol == &row) return false;
            if (e.kind == ExprKind::Assignment || (e.kind == ExprKind::Unary &&
                (e.op == "++" || e.op == "--" || e.op == "post++" || e.op == "post--")))
            {
                const Expr& target = *e.children[0];
                const bool local = target.kind == ExprKind::Name && (IsScalarValue(target.type) || IsVector(target.type));
                const bool array = target.kind == ExprKind::Index && IsArray(target.children[0]->type);
                if (!local && !array) return false;
            }
            for (const auto& child : e.children) if (child) expressions.push_back(child.get());
        }
        return true;
    }

    int CheckStatement(Statement& statement)
    {
        // 분기 거리와 파서 깊이는 명령을 생성할 때 확정된다. 변환으로 열이 바뀌기 전의 문장을 남긴다.
        if (statement.deferredDepth) return CheckBody(statement);
        edits_.emplace_back(statement.token);
        if (statement.isPublic && !privateEnums_.empty() && statement.kind != StatementKind::Enum)
        {
            if (statement.kind != StatementKind::Struct) CheckPublicType(statement.declared);
            for (const Parameter& parameter : statement.parameters) CheckPublicType(parameter.type);
        }
        if (statement.kind != StatementKind::Return)
            for (const auto& expression : statement.expressions) roots_.push_back(expression.get());
        switch (statement.kind)
        {
        case StatementKind::Empty:
            return FallsThrough;
        case StatementKind::Block:
        {
            scopes_.Push();
            int flow = FallsThrough;
            for (const auto& child : statement.children)
            {
                const int next = RecoverStatement(*child);
                if (flow & FallsThrough) flow = (flow & ~FallsThrough) | next;
            }
            scopes_.Pop();
            return flow;
        }
        case StatementKind::Declaration:
        {
            if (!types_.IsStorable(statement.declared.type)) Fail(statement.declared.first, "a variable cannot have this type");
            if (statement.isConst && (IsStruct(statement.declared.type) || IsVector(statement.declared.type))) Fail(statement.name, "const structures and vectors are not supported by this compiler stage");
            if (statement.isExported && statement.isConst) Fail(statement.token, "export const is not supported; use public const");
            if (statement.isConst && statement.expressions.empty()) Fail(statement.name, "const requires an initializer");
            const bool savedConstant = checkingConstant_;
            checkingConstant_ = statement.isConst;
            std::string initial;
            if (!statement.expressions.empty())
            {
                Expr& value = *statement.expressions[0];
                Contextualize(value, statement.declared.type);
                CheckExpr(value);
                if (statement.isConst && !value.constant) Fail(value.token, "const initializer must be a constant expression");
                Convert(value, statement.declared.type);
                if (statement.isConst) ResolveConstant(value);
            }
            else
            {
                if (!Defaultable(statement.declared.type)) Fail(statement.name, "this type requires an initializer");
                initial = DefaultValue(statement.declared.type);
            }
            checkingConstant_ = savedConstant;
            Symbol& symbol = Define(statement.name, statement.declared.type, statement.isConst);
            symbol.declaration = &statement;
            if (!includeDebugInfo_ && functionDepth_ && activeLambdas_.empty() && IsStruct(symbol.type) &&
                !statement.expressions.empty() && statement.expressions[0]->kind == ExprKind::Index &&
                types_.Get(statement.expressions[0]->children[0]->type).kind == TypeKind::List)
            {
                if (!pass_ || pass_->phase == SourcePass::Phase::Layout)
                    symbol.row.reset(new RowReads());
                else if (pass_->Emitting())
                {
                    auto found = pass_->rowFields.find(symbol.name.begin);
                    if (found != pass_->rowFields.end())
                    {
                        symbol.row.reset(new RowReads());
                        symbol.row->fields = std::move(found->second);
                    }
                }
            }
            if (statement.isConst) symbol.constantValue = statement.expressions[0]->evaluatedConstant.get();
            symbol.defaultValue = initial;
            ReplaceType(statement.declared, statement.isConst ? "" : "var");
            ReplaceModifiers(statement);
            return FallsThrough;
        }
        case StatementKind::Function:
        {
            for (const Parameter& parameter : statement.parameters)
            {
                if (!parameter.initializer) continue;
                CheckDefault(*parameter.initializer, parameter.type.type);
                if (pass_ && pass_->phase == SourcePass::Phase::Layout)
                    pass_->initializers.emplace(parameter.name.begin, *parameter.initializer->evaluatedConstant);
                edits_.push_back(Edit(parameter.name.end, parameter.initializer->end,
                    Lines(parameter.name.end, parameter.initializer->end)));
            }
            ReplaceType(statement.declared, "fun");
            ReplaceModifiers(statement);
            const TypeId previousReturn = returnType_;
            const std::string* const previousFunction = currentFunction_;
            returnType_ = statement.declared.type;
            currentFunction_ = &statement.name.text.str();
            ++functionDepth_;
            scopes_.Push();
            for (const Parameter& parameter : statement.parameters)
            {
                Symbol& symbol = Define(parameter.name, parameter.type.type, false, true);
                symbol.functionBody = statement.children[0]->token.end;
                ReplaceType(parameter.type, "var");
            }
            const std::size_t errorsBeforeBody = result_.diagnostics.size();
            Statement& body = *statement.children[0];
            const bool deferred = body.deferredDepth != 0;
            const bool skip = pass_ && pass_->phase == SourcePass::Phase::Layout && !pass_->NeedsBody(statement, types_);
            if (skip) pass_->skippedBodies = true;
            const int flow = skip ? Returns : CheckStatement(body);
            // 본문 검사 후에만 공유를 허용한다. 재귀 호출과 아직 살펴보지 않은 함수는 인자를 복사한다.
            if (!skip && result_.diagnostics.size() == errorsBeforeBody)
            {
                for (Parameter& parameter : statement.parameters)
                {
                    if (!IsStruct(parameter.type.type)) continue;
                    const Symbol* symbol = Lookup(parameter.name.text);
                    parameter.readOnlyStruct = symbol && !symbol->lastWriteEnd && !symbol->captured && !symbol->boxed;
                }
            }
            if (deferred && body.height >= MaxStatementHeight) Fail(statement.token, "source nesting exceeds compiler limit");
            scopes_.Pop();
            --functionDepth_;
            if (ShouldReportMissingReturn(statement, flow, errorsBeforeBody))
                Fail(statement.name, "not all paths return a value");
            returnType_ = previousReturn;
            currentFunction_ = previousFunction;
            return FallsThrough;
        }
        case StatementKind::Expression:
        {
            Expr& expression = *statement.expressions[0];
            // 결과를 버리는 대입·증감만 표시한다. a = (b = 1) 의 안쪽 대입이나 식 안의 대입은 결과를 소비한다.
            expression.discardResult = expression.kind == ExprKind::Assignment ||
                (expression.kind == ExprKind::Unary && (expression.op == "++" || expression.op == "--" ||
                    expression.op == "post++" || expression.op == "post--"));
            CheckExpr(expression);
            return FallsThrough;
        }
        case StatementKind::If:
        {
            // else if 연쇄는 재귀 없이 검사한다. else 가지의 if 는 자기 스코프 안에서 같은 순서로 이어진다.
            int flow = 0;
            std::size_t opened = 0;
            for (Statement* node = &statement;;)
            {
                CheckExpr(*node->expressions[0]); Require(*node->expressions[0], types_.Bool(), "if condition");
                node->expressions[0]->branchCondition = true;
                flow |= ScopedStatement(*node->children[0]);
                if (node->children.size() != 2) { flow |= FallsThrough; break; }
                Statement& other = *node->children[1];
                if (other.kind != StatementKind::If) { flow |= ScopedStatement(other); break; }
                scopes_.Push(); ++opened;
                edits_.emplace_back(other.token);
                roots_.push_back(other.expressions[0].get());
                node = &other;
            }
            for (; opened != 0; --opened) scopes_.Pop();
            return flow;
        }
        case StatementKind::While:
        {
            CheckExpr(*statement.expressions[0]); Require(*statement.expressions[0], types_.Bool(), "while condition");
            statement.expressions[0]->branchCondition = true;
            ++loopDepth_;
            const int body = ScopedStatement(*statement.children[0]);
            --loopDepth_;
            return FallsThrough | (body & Returns);
        }
        case StatementKind::For:
        {
            if (statement.declared.type != types_.Int()) Fail(statement.declared.first, "a range loop requires an int variable");
            for (const auto& expression : statement.expressions)
            {
                CheckExpr(*expression); Require(*expression, types_.Int(), "range bound");
            }
            scopes_.Push();
            Define(statement.name, types_.Int(), false).forVariable = true;
            ReplaceType(statement.declared, "var");
            ++loopDepth_;
            const int body = CheckStatement(*statement.children[0]);
            --loopDepth_;
            scopes_.Pop();
            return FallsThrough | (body & Returns);
        }
        case StatementKind::Return:
            if (returnType_ == InvalidType) Fail(statement.token, "return is only allowed in a function");
            if (statement.expressions.empty())
            {
                if (returnType_ != types_.Void()) Fail(statement.token, "this function must return a value");
            }
            else
            {
                if (returnType_ == types_.Void()) Fail(statement.token, "a void function cannot return a value");
                Contextualize(*statement.expressions[0], returnType_);
                CheckExpr(*statement.expressions[0]); Convert(*statement.expressions[0], returnType_);
            }
            if (activeLambdas_.empty()) returns_.push_back(std::make_pair(&statement, irFunctions_.at(*currentFunction_)));
            else if (!statement.expressions.empty()) roots_.push_back(statement.expressions[0].get());
            return Returns;
        case StatementKind::Foreach:
        {
            CheckExpr(*statement.expressions[0]);
            const TypeId source = statement.expressions[0]->type;
            const TypeDesc& collection = types_.Get(source);
            std::vector<TypeId> expected;
            if (collection.kind == TypeKind::Map)
            {
                if (statement.parameters.size() != 2) Fail(statement.token, "map foreach requires a key and value; use values() to iterate values alone");
                expected.push_back(collection.key); expected.push_back(collection.value);
            }
            else
            {
                if (statement.parameters.size() != 1) Fail(statement.token, "this foreach requires one iteration variable");
                if (source == types_.String()) expected.push_back(types_.String());
                else if (collection.kind == TypeKind::List || collection.kind == TypeKind::Array || collection.kind == TypeKind::Array32 || collection.kind == TypeKind::Set) expected.push_back(collection.element);
                else Fail(statement.token, "foreach requires a string or collection");
            }
            scopes_.Push();
            std::vector<Symbol*> variables;
            for (std::size_t i = 0; i < expected.size(); ++i)
            {
                const Parameter& parameter = statement.parameters[i];
                if (parameter.type.type != expected[i]) Fail(parameter.name, "foreach variable type must exactly match the element type");
                Symbol& variable = Define(parameter.name, expected[i], false);
                variable.foreachVariable = true;
                if (!includeDebugInfo_ && IsStruct(variable.type) && (!pass_ || pass_->Emitting()))
                    variable.row.reset(new RowReads());
                variables.push_back(&variable);
                ReplaceType(parameter.type, i == 0 ? "var" : "");
            }
            ++loopDepth_;
            const int body = CheckStatement(*statement.children[0]);
            --loopDepth_;
            std::string initialization;
            for (Symbol* symbol : variables)
            {
                std::string value;
                if (source == types_.String()) value = "string(" + symbol->backendName + ")";
                else if (IsStruct(symbol->type) && !CanBorrowRow(*statement.children[0], *symbol))
                {
                    if (symbol->CanSplitRow()) initialization += SaveRowFields(*symbol);
                    else value = Helper("clone", symbol->type) + "(" + symbol->backendName + ")";
                }
                if (symbol->boxed)
                {
                    // 반복 명령은 원소 타입의 입력 슬롯에 쓴다. 성분 쓰기용 셀은 본문의 별도 지역 변수다.
                    initialization += "var " + symbol->backendName + "=" + Intrinsic("cellnew", symbol->name.line)
                        + "(" + symbol->BoxedInputName() + ");";
                }
                else if (!value.empty()) initialization += symbol->backendName + "=" + value + ";";
            }
            if (!initialization.empty())
            {
                edits_.push_back(Edit(statement.children[0]->token.begin, statement.children[0]->token.begin, "{" + initialization));
                edits_.push_back(Edit(statement.children[0]->end, statement.children[0]->end, "}"));
            }
            scopes_.Pop();
            return FallsThrough | (body & Returns);
        }
        case StatementKind::Yield:
            if (returnType_ == InvalidType) Fail(statement.token, "yield is only allowed in a function");
            return FallsThrough;
        case StatementKind::Switch:
            return CheckSwitch(statement);
        case StatementKind::Case:
            Fail(statement.token, "'case' and 'default' are only allowed inside a switch");
            return FallsThrough;
        case StatementKind::Break:
            if (!loopDepth_ && !switchDepth_) Fail(statement.token, "break is only allowed in a loop or switch");
            return Breaks;
        case StatementKind::Continue:
            if (!loopDepth_) Fail(statement.token, "continue is only allowed in a loop");
            return Continues;
        case StatementKind::Import:
            if (Lookup(statement.name.text) || functions_.count(statement.name.text)) Fail(statement.name, "module name conflicts with an existing declaration");
            imports_.insert(statement.name.text);
            return FallsThrough;
        case StatementKind::Struct:
        {
            const TypeDesc& description = types_.Get(statement.declared.type);
            for (std::size_t i = 0; i < statement.parameters.size() && i < description.fields.size(); ++i)
            {
                const Parameter& parameter = statement.parameters[i];
                if (!parameter.initializer) continue;
                Expr& initializer = *parameter.initializer;
                const TypeKind kind = types_.Get(parameter.type.type).kind;
                if (kind != TypeKind::Int && kind != TypeKind::Enum && kind != TypeKind::Float && kind != TypeKind::Bool && kind != TypeKind::String && !IsVector(parameter.type.type))
                    Fail(initializer.token, "only int, float, bool, string, enum and vector fields can declare a default; other fields start as null or use their own field defaults");
                const bool savedConstant = checkingConstant_;
                checkingConstant_ = true;
                CheckExpr(initializer);
                Convert(initializer, parameter.type.type);
                ResolveConstant(initializer);
                checkingConstant_ = savedConstant;
                ApplyFieldDefault(initializer.token, statement.declared.type, i, description.fields[i], *initializer.evaluatedConstant);
            }
            edits_.push_back(Edit(statement.token.begin, statement.end, Lines(statement.token.begin, statement.end)));
            return FallsThrough;
        }
        case StatementKind::Enum:
            CheckEnum(statement);
            return FallsThrough;
        }
        return FallsThrough;
    }

    // 식 전체를 타입이 붙은 트리에서 생성하여 멤버 접근·변환·참조의 부분 치환이 겹치지 않게 한다.
    std::string Lines(std::size_t begin, std::size_t end) const
    {
        std::string lines;
        for (std::size_t i = begin; i < end; ++i) if (source_[i] == '\n') lines += '\n';
        return lines;
    }

    std::string Intrinsic(const std::string& operation, int line) const
    {
        return result_.backendIntrinsicPrefix + operation + "_L" + std::to_string(line);
    }

    int BeginLine(const Expr& expression) const
    {
        return expression.token.line - static_cast<int>(std::count(source_.begin() + expression.begin, source_.begin() + expression.token.begin, '\n'));
    }

    IRValueType IRType(TypeId type) const
    {
        return types_.IsIntegerStorage(type) ? IRValueType::Int : type == types_.Float() ? IRValueType::Float
            : type == types_.Bool() ? IRValueType::Bool : type == types_.String() ? IRValueType::String
            : type == types_.Void() ? IRValueType::Void
            : type == types_.Null() || types_.IsStorable(type) ? IRValueType::Value : IRValueType::Invalid;
    }

    bool ValueStorage(const Expr& expression, IRStorageTarget* storage = nullptr, const Expr** element = nullptr) const
    {
        const Expr* root = &expression;
        std::vector<std::size_t> fields;
        while (root->kind == ExprKind::Member)
        {
            if (root->hostProperty || root->vectorComponent || !IsStruct(root->children[0]->type)) return false;
            if (fields.size() >= MaxBackendDepth) Fail(expression.token, "field access exceeds 128 levels");
            fields.push_back(root->fieldIndex);
            root = root->children[0].get();
        }
        if (element && !fields.empty() && root->kind == ExprKind::Index)
        {
            const TypeKind owner = types_.Get(root->children[0]->type).kind;
            if (owner != TypeKind::List && owner != TypeKind::Map) return false;
            *element = root;
            if (storage)
            {
                storage->kind = IRStorageKind::IndexedElement;
                storage->fields.assign(fields.rbegin(), fields.rend());
            }
            return true;
        }
        if (root->kind != ExprKind::Name || !root->symbol || root->symbol->constant || root->symbol->hostGlobal)
            return false;
        const Symbol* symbol = root->symbol;
        const bool cell = symbol->boxed;
        if (storage)
        {
            storage->kind = cell ? IRStorageKind::Cell : IRStorageKind::Variable;
            storage->backendName = symbol->backendName;
            storage->symbolId = symbol->storageId;
            storage->fields.assign(fields.rbegin(), fields.rend());
        }
        return true;
    }

    bool StorageMutationIROp(const Expr& expression, IROp& operation) const
    {
        if (expression.kind != ExprKind::Assignment && expression.kind != ExprKind::Unary) return false;
        if (!expression.Rare().hostWriteHelper.empty() || !expression.Rare().typedWriteIntrinsic.empty()) return false;
        const Expr& target = *expression.children[0];
        const bool assign = expression.kind == ExprKind::Assignment && expression.op == "=";
        // 구조체 필드의 단순 대입은 필드 타입과 관계없이 우변을 먼저 평가하고 저장 위치를 찾는다.
        if (!(assign && target.kind == ExprKind::Member) && !IsScalarValue(target.type)) return false;
        const Expr* element = nullptr;
        if (!ValueStorage(target, nullptr, &element)) return false;
        if (assign)
        { operation = IROp::Assign; return true; }
        if (!types_.IsNumeric(expression.type)) return false;
        if (expression.kind == ExprKind::Assignment)
        {
            if (expression.op == "+=") operation = IROp::AddAssign;
            else if (expression.op == "-=") operation = IROp::SubtractAssign;
            else if (expression.op == "*=") operation = IROp::MultiplyAssign;
            else if (expression.op == "/=") operation = IROp::DivideAssign;
            else if (expression.op == "%=") operation = IROp::RemainderAssign;
            else if (expression.op == "&=") operation = IROp::BitAndAssign;
            else if (expression.op == "|=") operation = IROp::BitOrAssign;
            else if (expression.op == "^=") operation = IROp::BitXorAssign;
            else if (expression.op == "<<=") operation = IROp::ShiftLeftAssign;
            else if (expression.op == ">>=") operation = IROp::ShiftRightAssign;
            else return false;
            return true;
        }
        if (expression.op == "++") operation = IROp::PreIncrement;
        else if (expression.op == "--") operation = IROp::PreDecrement;
        else if (expression.op == "post++") operation = IROp::PostIncrement;
        else if (expression.op == "post--") operation = IROp::PostDecrement;
        else return false;
        return true;
    }

    bool ScalarIROp(const Expr& expression, IROp& operation) const
    {
        if (expression.kind == ExprKind::Binary && (expression.op == "==" || expression.op == "!="))
        {
            operation = expression.op == "==" ? IROp::Equal : IROp::NotEqual;
            return true;
        }
        if (expression.kind == ExprKind::Binary && types_.IsNumeric(expression.children[0]->type)
            && types_.IsNumeric(expression.children[1]->type))
        {
            if (expression.op == "+") operation = IROp::Add;
            else if (expression.op == "-") operation = IROp::Subtract;
            else if (expression.op == "*") operation = IROp::Multiply;
            else if (expression.op == "/") operation = IROp::Divide;
            else if (expression.op == "%") operation = IROp::Remainder;
            else if (expression.op == "&") operation = IROp::BitAnd;
            else if (expression.op == "|") operation = IROp::BitOr;
            else if (expression.op == "^") operation = IROp::BitXor;
            else if (expression.op == "<<") operation = IROp::ShiftLeft;
            else if (expression.op == ">>") operation = IROp::ShiftRight;
            else if (expression.op == "<") operation = IROp::Less;
            else if (expression.op == "<=") operation = IROp::LessEqual;
            else if (expression.op == ">") operation = IROp::Greater;
            else if (expression.op == ">=") operation = IROp::GreaterEqual;
            else return false;
            return true;
        }
        if (expression.kind == ExprKind::Unary)
        {
            if (expression.op == "-" && types_.IsNumeric(expression.type)) operation = IROp::Negate;
            else if (expression.op == "~") operation = IROp::BitNot;
            else if (expression.op == "!") operation = IROp::LogicalNot;
            else return false;
            return true;
        }
        if (expression.kind == ExprKind::Call && expression.children.size() == 2)
        {
            const TypeId argument = expression.children[1]->type;
            if (expression.enumCast) operation = IROp::EnumCast;
            else if (expression.callName == "float" && argument == types_.Int()) operation = IROp::ToFloat;
            else if (expression.callName == "int" && argument == types_.Float()) operation = IROp::ToInt;
            else return false;
            return true;
        }
        return false;
    }

    std::size_t AppendIR(IRNode&& node) const
    {
        result_.typedIR.nodes.push_back(std::move(node));
        return result_.typedIR.NodeCount() - 1;
    }

    std::size_t WidenIR(std::size_t input, const IRSourceSpan& source) const
    {
        if (result_.typedIR.Node(input).type != IRValueType::Int) return input;
        IRNode conversion;
        conversion.op = IROp::ToFloat;
        conversion.type = IRValueType::Float;
        conversion.typeId = types_.Float();
        conversion.source = source;
        conversion.inputs.push_back(input);
        return AppendIR(std::move(conversion));
    }

    // 재귀 깊이마다 복사 노드를 위한 스택 공간을 잡지 않고 실제 복사 시에만 만든다.
    std::size_t CloneIR(std::size_t input, TypeId type, const IRSourceSpan& source) const
    {
        IRNode copy;
        copy.op = IROp::CopyStruct;
        copy.type = IRType(type);
        copy.typeId = type;
        copy.source = source;
        copy.inputs.push_back(input);
        copy.backendName = Helper("clone", type);
        return AppendIR(std::move(copy));
    }

    std::size_t ConvertIR(std::size_t input, TypeId target, const IRSourceSpan& source) const
    {
        if (result_.typedIR.Node(input).typeId == target) return input;
        if (target == types_.Float()) return WidenIR(input, source);
        IRNode conversion;
        conversion.op = target == types_.Int() && IsEnum(result_.typedIR.Node(input).typeId)
            ? IROp::EnumCast : IROp::NullableConvert;
        conversion.type = IRType(target);
        conversion.typeId = target;
        conversion.source = source;
        conversion.inputs.push_back(input);
        return AppendIR(std::move(conversion));
    }

    bool ScalarCollectionIR(const Expr& expression) const
    {
        const Expr& target = expression.kind == ExprKind::Assignment ? *expression.children[0] : expression;
        if (target.kind != ExprKind::Index || (!types_.IsNumeric(target.type) && !IsEnum(target.type) && target.type != types_.Bool())) return false;
        const TypeKind owner = types_.Get(target.children[0]->type).kind;
        return owner == TypeKind::List || owner == TypeKind::Map || owner == TypeKind::Array || owner == TypeKind::Array32;
    }

    // 이전 표현식이라도 단순 슬롯을 읽는 경우에는 연결 중인 문자열을 바꿀 수 없다.
    // 인덱스나 수신자가 호출·대입·호스트 속성이면 일반 보존 규칙을 따른다.
    bool ReadOnlyLegacyOperand(const Expr& expression) const
    {
        const auto simple = [](const Expr& value)
        {
            return value.kind == ExprKind::Literal ||
                (value.kind == ExprKind::Name && value.symbol && !value.symbol->hostGlobal);
        };
        if (expression.kind == ExprKind::Index)
        {
            const auto owner = types_.Get(expression.children[0]->type).kind;
            return (owner == TypeKind::List || owner == TypeKind::Map) &&
                simple(*expression.children[0]) && simple(*expression.children[1]);
        }
        if (expression.vectorComponent) return simple(*expression.children[0]);
        if (expression.kind == ExprKind::Call && expression.children.size() == 2)
        {
            const auto& value = *expression.children[1];
            return simple(value) && IsEnum(value.type) && expression.callName == Helper("enumtext", value.type);
        }
        return false;
    }

    bool DirectBuiltinCall(const Expr& expression) const
    {
        // 특수 서명과 Out 복사본은 각자의 호출 규약을 유지한다.
        return expression.kind == ExprKind::Call && expression.api != NoApi && !expression.outCall &&
            !CoreApi()[expression.api].Is(ApiCustom);
    }

    bool DirectHostCall(const Expr& expression) const
    {
        if (expression.kind == ExprKind::Name) return expression.symbol && expression.symbol->hostGlobal;
        if (expression.kind == ExprKind::Member)
            return expression.hostProperty && !expression.writeTarget && !expression.assignmentTarget &&
                !Implemented(expression.hostProperty->getter);
        return expression.kind == ExprKind::Call && expression.hostBinding && !expression.outCall &&
            !Implemented(expression.hostBinding);
    }

    // 실패하면 값을 올리지 않는다. 생성자가 던지면 소멸자가 돌지 않기 때문이다.
    struct LowerDepth
    {
        int& value;
        const int units;
        LowerDepth(int& v, int cost, const Token& at) : value(v), units(cost)
        {
            if (value + units > MaxLowerDepth) Fail(at, "expression chain exceeds compiler limit");
            value += units;
        }
        ~LowerDepth() { value -= units; }
    };

    std::size_t BuildValueIR(const Expr& expression) const
    {
        LowerDepth guard(lowerDepth_, 1, expression.token);
        IRNode node;
        node.type = IRType(expression.type);
        node.typeId = expression.type;
        node.source.begin = expression.begin;
        node.source.end = expression.end;
        node.source.line = expression.token.line;
        node.source.column = expression.token.column;
        const Expr* indexedElement = nullptr;
        if (const std::size_t saved = SavedRowSlot(expression))
        {
            node.op = IROp::Symbol;
            node.symbolId = saved;
            node.backendName = result_.typedIR.storageSymbols[saved - 1].backendName;
        }
        else if (expression.kind == ExprKind::DefaultArgument &&
            (node.type == IRValueType::Int || node.type == IRValueType::Float || node.type == IRValueType::Bool))
        {
            const ConstantValue& value = *expression.evaluatedConstant;
            node.op = node.type == IRValueType::Int ? IROp::IntLiteral
                : node.type == IRValueType::Float ? IROp::FloatLiteral : IROp::BoolLiteral;
            node.integer = value.integer; node.number = value.Number(); node.boolean = value.boolean;
        }
        else if (expression.outCall)
        {
            // 호출 자체는 검사한 API 표기 그대로 컴파일한다. Out 인자 자리에는 변수의 현재 값이 들어가고(본체가 쓰지 않으면
            // 그 값이 그대로 돌아온다), 호출이 끝난 뒤 창 슬롯의 값을 변수에 대입한다.
            node.op = IROp::ApiCall;
            node.legacyCall = true;
            node.legacySource = RenderExpr(expression, false, false);
            for (std::size_t i = 1; i < expression.children.size(); ++i)
            {
                const Expr& argument = *expression.children[i];
                if (!argument.outTarget) continue;
                IROutput output;
                // 창 안의 인자 번호다. 호스트 호출은 수신자가 첫 인자로 들어가므로 한 칸 뒤다.
                output.parameter = static_cast<std::uint32_t>(i - 1) + (expression.receiverArgument ? 1u : 0u);
                output.typeId = argument.type;
                ValueStorage(argument, &output.storage);
                if (IsStruct(argument.type)) output.cloneHelper = Helper("clone", argument.type);
                node.outputs.push_back(output);
            }
        }
        else if (expression.kind == ExprKind::Unary && expression.constructorType != InvalidType)
        {
            node.op = IROp::HostCall;
            const TypeId dest = expression.constructorType;
            const TypeId root = types_.Get(dest).nativeRoot;
            node.functionIndex = HostSignature((expression.op == "is" ? "is" : "as") + std::to_string(dest), expression.type, root);
            const auto input = BuildValueIR(*expression.children[0]);
            node.inputs.push_back(ConvertIR(input, root, node.source));
        }
        else if (DirectHostCall(expression))
        {
            node.op = IROp::HostCall;
            if (expression.kind == ExprKind::Name)
                node.functionIndex = HostGlobalSignature(*expression.symbol);
            else
            {
                const bool method = expression.kind == ExprKind::Call;
                const HostBindingId id = method ? expression.hostBinding : expression.hostProperty->getter;
                const auto& binding = *hostSchema_->FindBinding(id);
                node.functionIndex = HostMemberSignature(binding);
                const Expr& receiver = method ? *expression.children[0]->children[0] : *expression.children[0];
                const auto self = BuildValueIR(receiver);
                node.inputs.push_back(ConvertIR(self, binding.ownerType, node.source));
                for (std::size_t i = 1; i < expression.children.size(); ++i)
                {
                    const auto input = BuildValueIR(*expression.children[i]);
                    const IRSourceSpan origin = result_.typedIR.Node(input).source;
                    node.inputs.push_back(ConvertIR(input, binding.parameters[i - 1], origin));
                }
            }
        }
        else if (DirectBuiltinCall(expression))
        {
            node.op = IROp::BuiltinCall;
            node.functionIndex = expression.api;
            const auto& api = CoreApi()[expression.api];
            TypeId receiver = InvalidType;
            if (!IsCoreApiModule(api.owner) && !api.owner.empty())
            {
                const Expr& object = *expression.children.front()->children.front();
                receiver = object.type;
                node.inputs.push_back(BuildValueIR(object));
            }
            for (std::size_t i = 1; i < expression.children.size(); ++i)
            {
                const auto input = BuildValueIR(*expression.children[i]);
                const IRSourceSpan origin = result_.typedIR.Node(input).source;
                node.inputs.push_back(ConvertIR(input, ResolveApiType(types_, api.parameters[i - 1].type, receiver), origin));
            }
        }
        else if (expression.kind == ExprKind::Call && expression.callName == "string")
        {
            node.op = IROp::ToString;
            node.inputs.push_back(BuildValueIR(*expression.children[1]));
        }
        else if (expression.kind == ExprKind::Binary && expression.op == "..")
        {
            node.op = IROp::Concat;
            // 왼쪽 결합 사슬은 평평하게 보관한다. 긴 연결도 백엔드 재귀 깊이를 쓰지 않는다.
            std::vector<const Expr*> parts;
            const Expr* link = &expression;
            for (;;)
            {
                parts.push_back(link->children[1].get());
                const Expr& left = *link->children[0];
                if (!ChainLink(*link, left)) { parts.push_back(&left); break; }
                link = &left;
            }
            node.inputs.reserve(parts.size());
            for (auto it = parts.rbegin(); it != parts.rend(); ++it)
                node.inputs.push_back(BuildValueIR(**it));
        }
        else if (expression.kind == ExprKind::List)
        {
            node.op = IROp::ListLiteral;
            const TypeId element = types_.Get(expression.type).element;
            node.inputs.reserve(expression.children.size());
            for (const auto& child : expression.children)
            {
                const std::size_t input = BuildValueIR(*child);
                const IRSourceSpan origin = result_.typedIR.Node(input).source;
                node.inputs.push_back(ConvertIR(input, element, origin));
            }
        }
        else if (expression.kind == ExprKind::Conditional)
        {
            node.op = IROp::Conditional;
            node.inputs.push_back(BuildValueIR(*expression.children[0]));
            for (std::size_t i = 1; i < 3; ++i)
            {
                const std::size_t input = BuildValueIR(*expression.children[i]);
                const IRSourceSpan origin = result_.typedIR.Node(input).source;
                node.inputs.push_back(ConvertIR(input, expression.type, origin));
            }
        }
        else if (expression.collectionCopyCall)
        {
            // 수신자와 인자도 각각 자기 줄에서 평가한다. concat의 other는 수신자와 같은 타입이다.
            const Expr& receiver = *expression.children.front()->children.front();
            node.op = IROp::ScriptCall;
            node.inputs.push_back(BuildValueIR(receiver));
            if (expression.children.size() == 2)
            {
                const auto input = BuildValueIR(*expression.children[1]);
                const IRSourceSpan source = result_.typedIR.Node(input).source;
                node.inputs.push_back(ConvertIR(input, receiver.type, source));
            }
        }
        else if (expression.functionIndex != static_cast<std::size_t>(-1))
        {
            node.op = IROp::ScriptCall;
            node.functionIndex = expression.functionIndex;
            const IRFunction& function = result_.typedIR.functions[node.functionIndex];
            for (std::size_t i = 1; i < expression.children.size(); ++i)
            {
                const std::size_t input = BuildValueIR(*expression.children[i]);
                const IRSourceSpan source = result_.typedIR.Node(input).source;
                node.inputs.push_back(ConvertIR(input, function.parameterTypes[i - 1], source));
            }
        }
        else if (StorageMutationIROp(expression, node.op))
        {
            ValueStorage(*expression.children[0], &node.storage, &indexedElement);
            node.discardResult = expression.discardResult;
            if (expression.kind == ExprKind::Assignment)
            {
                std::size_t value = BuildValueIR(*expression.children[1]);
                // float 승격과 참조형 변수에 들어가는 null 은 모두 명시적 변환 노드를 거친다.
                const IRSourceSpan origin = result_.typedIR.Node(value).source;
                value = ConvertIR(value, node.typeId, origin);
                node.inputs.push_back(value);
            }
        }
        else if (expression.kind == ExprKind::Assignment && ScalarCollectionIR(expression))
        {
            const Expr& target = *expression.children[0];
            node.op = IROp::CollectionWrite;
            node.text = expression.op;
            node.discardResult = expression.discardResult;
            const std::size_t value = BuildValueIR(*expression.children[1]);
            const IRSourceSpan source = result_.typedIR.Node(value).source;
            node.inputs.push_back(ConvertIR(value, expression.type, source));
            node.inputs.push_back(BuildValueIR(*target.children[0]));
            node.inputs.push_back(BuildValueIR(*target.children[1]));
        }
        else if (ScalarCollectionIR(expression))
        {
            node.op = IROp::CollectionRead;
            node.inputs.push_back(BuildValueIR(*expression.children[0]));
            node.inputs.push_back(BuildValueIR(*expression.children[1]));
        }
        else if (ScalarIROp(expression, node.op))
        {
            const std::size_t first = expression.kind == ExprKind::Call ? 1 : 0;
            for (std::size_t i = first; i < expression.children.size(); ++i)
                node.inputs.push_back(BuildValueIR(*expression.children[i]));
            if (expression.kind == ExprKind::Binary &&
                (expression.children[0]->type == types_.Float() || expression.children[1]->type == types_.Float()))
                for (std::size_t i = 0; i < node.inputs.size(); ++i)
                {
                    const IRSourceSpan origin = result_.typedIR.Node(node.inputs[i]).source;
                    node.inputs[i] = WidenIR(node.inputs[i], origin);
                }
        }
        else if (expression.kind == ExprKind::Literal && expression.type == types_.Null())
            node.op = IROp::NullLiteral;
        else if (expression.kind == ExprKind::Literal &&
            (node.type == IRValueType::Int || node.type == IRValueType::Float || node.type == IRValueType::Bool))
        {
            node.op = node.type == IRValueType::Int ? IROp::IntLiteral
                : node.type == IRValueType::Float ? IROp::FloatLiteral : IROp::BoolLiteral;
            node.integer = expression.integerValue;
            node.number = expression.floatValue;
            node.boolean = expression.op == "true";
        }
        else if (expression.kind == ExprKind::Name && expression.symbol && !expression.symbol->hostGlobal &&
            expression.symbol->constantValue &&
            ((node.type == IRValueType::Int && expression.symbol->constantValue->kind == ConstantValue::Int) ||
             (node.type == IRValueType::Float && (expression.symbol->constantValue->kind == ConstantValue::Float ||
                 expression.symbol->constantValue->kind == ConstantValue::Int)) ||
             (node.type == IRValueType::Bool && expression.symbol->constantValue->kind == ConstantValue::Bool)))
        {
            // 이름 붙은 숫자·불린 상수(다른 모듈의 것 포함)도 리터럴 노드로 낸다. 이전 식(LegacyExpression)으로 남기면
            // 부작용을 알 수 없다고 보아, 같은 식에서 먼저 읽은 지역 변수와 수신 컨테이너(전역 배열 참조)를 식마다
            // 복사한다. 아래 문자열 상수와 같은 이유다.
            const ConstantValue& value = *expression.symbol->constantValue;
            node.op = node.type == IRValueType::Int ? IROp::IntLiteral
                : node.type == IRValueType::Float ? IROp::FloatLiteral : IROp::BoolLiteral;
            node.integer = value.integer;
            node.number = value.Number();
            node.boolean = value.boolean;
        }
        else if ((expression.kind == ExprKind::Literal && expression.token.kind == TokenKind::String) ||
            (expression.kind == ExprKind::Name && expression.symbol && expression.symbol->constantValue &&
                expression.symbol->constantValue->kind == ConstantValue::String))
        {
            // 문자열 상수를 부작용이 불명확한 이전 식으로 남기면 맵 수신자를 불필요하게 복사한다.
            node.op = IROp::StringLiteral;
            node.text = expression.kind == ExprKind::Literal ? DecodeStringLiteral(expression.token)
                : expression.symbol->constantValue->text;
        }
        else if (expression.kind == ExprKind::Name && expression.symbol && !expression.symbol->constant &&
            !expression.symbol->hostGlobal && !expression.symbol->boxed)
        {
            node.op = IROp::Symbol;
            node.symbolId = expression.symbol->storageId;
            node.backendName = expression.symbol->backendName;
        }
        else if (ValueStorage(expression, &node.storage, &indexedElement))
        {
            node.op = IROp::LoadStorage;
        }
        else if (expression.kind == ExprKind::Unary && expression.op == "+")
        {
            const std::size_t input = BuildValueIR(*expression.children[0]);
            return expression.widen ? WidenIR(input, node.source) : input;
        }
        else
        {
            // 아직 이관하지 않은 내장 호출·컨테이너·호스트 선택자는 해당 실행 순서에 도달했을 때만 방출한다.
            // 숫자 자식은 다시 IR이 될 수 있지만 현재 식의 변환과 박싱은 중복하지 않는다.
            node.op = IROp::LegacyExpression;
            node.source.line = BeginLine(expression);
            const std::size_t newline = expression.begin ? source_.rfind('\n', expression.begin - 1) : std::string::npos;
            node.source.column = static_cast<int>(expression.begin - (newline == std::string::npos ? 0 : newline + 1) + 1);
            node.legacyCall = expression.kind == ExprKind::Call;
            node.legacyMap = expression.kind == ExprKind::Map;
            node.legacyReadOnly = ReadOnlyLegacyOperand(expression);
            node.legacySource = RenderExpr(expression, false, false);
        }
        if (indexedElement)
        {
            node.inputs.push_back(BuildValueIR(*indexedElement->children[0]));
            node.inputs.push_back(BuildValueIR(*indexedElement->children[1]));
        }
        const IRSourceSpan origin = node.source;
        std::size_t result = AppendIR(std::move(node));
        if (expression.collectionCopyCall) pendingCollectionCalls_[expression.callName].push_back(result);
        if (expression.widen) result = WidenIR(result, origin);
        if (expression.clone) result = CloneIR(result, expression.type, origin);
        return result;
    }

    // 별도 변환이나 복사가 필요 없는 왼쪽 연결만 부모 IR의 피연산자로 펼친다.
    bool ChainLink(const Expr& parent, const Expr& child) const
    {
        return parent.op == ".." && child.kind == ExprKind::Binary && child.op == parent.op && child.type == parent.type &&
            child.callName.empty() && !child.evaluatedConstant && !child.constantInitializer &&
            !child.widen && !child.box && !child.clone && !child.branchCondition &&
            !child.writeTarget && !child.assignmentTarget;
    }

    // 논리식은 피연산자 순서로 한 번만 렌더링한다. 단락 여부는 백엔드의 조건 분기가 결정한다.
    std::string RenderLogical(const Expr& root) const
    {
        struct Part { const Expr* node; unsigned phase; bool grouped; };
        std::vector<Part> pending(1, Part{&root, 0, !root.branchCondition});
        std::string text;
        while (!pending.empty())
        {
            Part& part = pending.back();
            const Expr& node = *part.node;
            const Expr& left = *node.children[0];
            const Expr& right = *node.children[1];
            if (part.phase == 2)
            {
                text += Lines(right.end, node.end);
                if (part.grouped) text += ')';
                pending.pop_back();
                continue;
            }
            const bool first = part.phase++ == 0;
            const Expr& child = first ? left : right;
            if (first)
            {
                if (part.grouped) text += '(';
                text += Lines(node.begin, left.begin);
            }
            else text += Lines(left.end, node.token.begin) + " " + node.op + " " + Lines(node.token.end, right.begin);

            if (child.kind == ExprKind::Binary && (child.op == "&&" || child.op == "||") &&
                child.callName.empty() && !child.evaluatedConstant && !child.constantInitializer &&
                !child.widen && !child.box && !child.clone && !child.writeTarget && !child.assignmentTarget)
                pending.push_back(Part{&child, 0, node.op == "&&" && child.op == "||"});
            else text += RenderExpr(child);
        }
        return text;
    }

    std::string RenderLiteral(const Expr& expression) const
    {
        std::string text;
        text = IsEnum(expression.type) ? std::to_string(expression.integerValue) : expression.token.text.str();
        if (expression.token.kind == TokenKind::Float)
        {
            if (text[0] == '.') text.insert(0, "0");
            const std::size_t dot = text.find('.');
            if (dot != std::string::npos && (dot + 1 == text.size() || text[dot + 1] == 'e' || text[dot + 1] == 'E')) text.insert(dot + 1, "0");
        }
        text = Lines(expression.begin, expression.token.begin) + text + Lines(expression.token.end, expression.end);
        return text;
    }

    std::string RenderName(const Expr& expression) const
    {
        std::string text;
        if (!expression.symbol)
        {
            text = Lines(expression.begin, expression.token.begin) + expression.callName + Lines(expression.token.end, expression.end);
            return text;
        }
        text = expression.symbol->hostGlobal ? UseHost("g" + std::to_string(expression.symbol->hostGlobalIndex)) + ".call()" : expression.symbol->backendName;
        if (!expression.cellStorage && expression.symbol->boxed)
            text = IsVector(expression.type) && !expression.writeTarget
                ? Intrinsic("cellget", expression.token.line) + "(" + text + ")" : text + "[0]";
        text = Lines(expression.begin, expression.token.begin) + text + Lines(expression.token.end, expression.end);
        return text;
    }

    std::string RenderUnary(const Expr& expression) const
    {
        std::string text;
        const Expr& value = *expression.children[0];
        if (expression.constructorType != InvalidType)
            return UseHost((expression.op == "is" ? "is" : "as") + std::to_string(expression.constructorType))
                + ".call(" + RenderExpr(value) + ")" + Lines(value.end, expression.end);
        if (!expression.Rare().typedWriteIntrinsic.empty())
        {
            text = expression.Rare().typedWriteIntrinsic + "(" + (expression.Rare().typedWriteFloat ? "1.0," : "1,")
                + Lines(expression.begin, value.begin) + WriteReceiverArguments(value) + Lines(value.end, expression.end) + ")";
            return text;
        }
        if (!expression.Rare().hostWriteHelper.empty())
        {
            const Expr& receiver = *WriteRoot(value).children[0];
            text = expression.Rare().hostWriteHelper + "(" + Lines(expression.begin, receiver.begin) + RenderExpr(receiver) + Lines(receiver.end, expression.end) + ")";
            return text;
        }
        if (expression.op == "post++" || expression.op == "post--")
            text = "(" + Lines(expression.begin, value.begin) + RenderExpr(value) + Lines(value.end, expression.token.begin) + expression.op.substr(4) + Lines(expression.token.end, expression.end) + ")";
        else if (expression.op == "-" && IsArithmeticVector(value.type))
            text = Intrinsic("v" + std::to_string(VectorSize(value.type)) + "mul", expression.token.line)
                + "(" + Lines(expression.begin, expression.token.begin) + Lines(expression.token.end, value.begin)
                + RenderExpr(value) + ", -1.0" + Lines(value.end, expression.end) + ")";
        else text = "(" + Lines(expression.begin, expression.token.begin) + (expression.op == "+" ? "" : expression.op.str())
            + Lines(expression.token.end, value.begin) + RenderExpr(value) + Lines(value.end, expression.end) + ")";
        return text;
    }

    std::string RenderBinary(const Expr& expression) const
    {
        std::string text;
        const Expr& left = *expression.children[0];
        const Expr& right = *expression.children[1];
        if (!expression.callName.empty())
        {
            text = expression.callName + "(" + Lines(expression.begin, left.begin) + RenderExpr(left) + Lines(left.end, expression.token.begin)
                + "," + Lines(expression.token.end, right.begin) + RenderExpr(right) + Lines(right.end, expression.end) + ")";
            return text;
        }
        if (expression.op == "&&" || expression.op == "||")
        {
            text = RenderLogical(expression);
            return text;
        }
        if (expression.op == "..")
        {
            text = result_.typedIR.prefix + std::to_string(BuildValueIR(expression)) + "()" + Lines(expression.begin, expression.end);
            return text;
        }
        text = "(" + Lines(expression.begin, left.begin) + RenderExpr(left)
            + Lines(left.end, expression.token.begin) + " " + expression.op + " " + Lines(expression.token.end, right.begin)
            + RenderExpr(right) + Lines(right.end, expression.end) + ")";
        return text;
    }

    std::string RenderAssignment(const Expr& expression) const
    {
        std::string text;
        const Expr& target = *expression.children[0];
        const Expr& value = *expression.children[1];
        if (!expression.Rare().typedWriteIntrinsic.empty())
        {
            std::string receiver = WriteReceiverArguments(target);
            receiver.erase(std::remove(receiver.begin(), receiver.end(), '\n'), receiver.end());
            std::string argument = RenderExpr(value);
            if (expression.Rare().typedWriteFloat && value.type == types_.Int() && !value.widen)
                argument = Intrinsic("itof", BeginLine(value)) + "(" + argument + ")";
            text = expression.Rare().typedWriteIntrinsic + "(" + Lines(expression.begin, value.begin) + argument + ","
                + receiver + Lines(value.end, expression.end) + ")";
        }
        else if (!expression.Rare().hostWriteHelper.empty())
        {
            // 우변을 먼저 확정한 뒤 전체 수신 객체 경로를 한 번만 계산한다.
            std::string receiver = RenderExpr(*WriteRoot(target).children[0]);
            receiver.erase(std::remove(receiver.begin(), receiver.end(), '\n'), receiver.end());
            text = expression.Rare().hostWriteHelper + "(" + Lines(expression.begin, value.begin) + RenderExpr(value) + "," + receiver + Lines(value.end, expression.end) + ")";
        }
        else if (expression.op == "=" && target.kind == ExprKind::Index &&
            (types_.Get(target.children[0]->type).kind == TypeKind::List ||
             types_.Get(target.children[0]->type).kind == TypeKind::Map))
        {
            // 일반 컬렉션도 배열과 같이 우변, 저장소, 키 순서로 한 번씩 평가한다.
            std::string receiver = WriteReceiverArguments(target);
            receiver.erase(std::remove(receiver.begin(), receiver.end(), '\n'), receiver.end());
            text = Intrinsic("cset", expression.token.line) + "(" + Lines(expression.begin, value.begin)
                + RenderExpr(value) + "," + receiver + Lines(value.end, expression.end) + ")";
        }
        else if (IsVector(target.type) && expression.op == "=" &&
            target.kind == ExprKind::Name && target.symbol->boxed)
        {
            std::string cell = target.symbol->backendName;
            cell.erase(std::remove(cell.begin(), cell.end(), '\n'), cell.end());
            text = Intrinsic("cellset", expression.token.line) + "(" + Lines(expression.begin, value.begin)
                + RenderExpr(value) + "," + cell + Lines(value.end, expression.end) + ")";
        }
        else text = "(" + Lines(expression.begin, target.begin) + RenderExpr(target) + Lines(target.end, expression.token.begin)
            + " " + expression.op + " " + Lines(expression.token.end, value.begin) + RenderExpr(value) + Lines(value.end, expression.end) + ")";
        return text;
    }

    std::string RenderCall(const Expr& expression) const
    {
        std::string text;
        const Expr& callee = *expression.children[0];
        if (expression.scriptHostRegistration) { text = "null" + Lines(expression.begin, expression.end); return text; }
        std::string callName = expression.hostBinding ? HostCall(expression.hostBinding) : expression.callName;
        if (expression.indirectCall) callName = "(" + RenderExpr(callee) + ")";
        const bool builtinMethod = !callName.empty() && callName[0] == '.';
        if (builtinMethod)
            callName = "(" + RenderExpr(*callee.children[0]) + ")" + callName;
        text = Lines(expression.begin, callee.begin) + callName + "(";
        if (expression.jsonType != InvalidType) text += std::to_string(expression.jsonType);
        if (expression.receiverArgument)
        {
            const Expr& receiver = *callee.children[0];
            text += Lines(callee.begin, receiver.begin) + RenderExpr(receiver) + Lines(receiver.end, callee.end);
        }
        else if (builtinMethod) text += Lines(callee.children[0]->end, callee.end);
        else if (!expression.indirectCall) text += Lines(callee.begin, callee.end);
        std::size_t previous = callee.end;
        for (std::size_t i = 1; i < expression.children.size(); ++i)
        {
            if (i != 1 || expression.receiverArgument || expression.jsonType != InvalidType) text += ",";
            text += Lines(previous, expression.children[i]->begin);
            text += RenderExpr(*expression.children[i]);
            previous = expression.children[i]->end;
        }
        if (!expression.Rare().extraArgument.empty()) text += (expression.children.size() > 1 || expression.receiverArgument ? "," : "") + expression.Rare().extraArgument;
        text += Lines(previous, expression.end) + ")";
        return text;
    }

    std::string RenderMember(const Expr& expression) const
    {
        if (const std::size_t saved = SavedRowSlot(expression))
            return result_.typedIR.storageSymbols[saved - 1].backendName + Lines(expression.begin, expression.end);
        std::string text;
        const Expr& owner = *expression.children[0];
        if (expression.hostProperty)
        {
            text = HostCall(expression.hostProperty->getter) + "(" + Lines(expression.begin, owner.begin) + RenderExpr(owner)
                + Lines(owner.end, expression.end) + ")";
            return text;
        }
        if (expression.vectorComponent)
        {
            text = Intrinsic("v" + std::to_string(VectorSize(owner.type)) + "get_C" + std::to_string(expression.fieldIndex), expression.token.line)
                + "(" + Lines(expression.begin, owner.begin) + RenderExpr(owner) + Lines(owner.end, expression.end) + ")";
            return text;
        }
        text = Lines(expression.begin, owner.begin) + RenderExpr(owner) + "[" + Lines(owner.end, expression.token.begin) + std::to_string(expression.fieldIndex) + "]";
        text += Lines(expression.token.end, expression.end);
        return text;
    }

    std::string RenderIndex(const Expr& expression) const
    {
        std::string text;
        const Expr& owner = *expression.children[0];
        const Expr& key = *expression.children[1];
        if (IsArray(owner.type))
            text = Intrinsic("a" + ArrayStorage(owner.type) + "get", expression.token.line) + "("
                + Lines(expression.begin, owner.begin) + RenderExpr(owner) + Lines(owner.end, expression.token.begin) + ","
                + Lines(expression.token.end, key.begin) + RenderExpr(key) + Lines(key.end, expression.end) + ")";
        else if (expression.checkedMapRead)
            text = Intrinsic(types_.IsIntegerStorage(types_.Get(owner.type).key) ? "miread" : "msread", expression.token.line)
                + "(" + Lines(expression.begin, owner.begin) + RenderExpr(owner) + Lines(owner.end, expression.token.begin) + ","
                + Lines(expression.token.end, key.begin) + RenderExpr(key) + Lines(key.end, expression.end) + ")";
        else text = Lines(expression.begin, owner.begin) + RenderExpr(owner) + Lines(owner.end, expression.token.begin) + "["
                + Lines(expression.token.end, key.begin) + RenderExpr(key) + Lines(key.end, expression.end) + "]";
        return text;
    }

    std::string RenderMap(const Expr& expression) const
    {
        std::string text;
        text = "{";
        std::size_t previous = expression.begin;
        for (std::size_t i = 0; i < expression.children.size(); ++i)
        {
            if (i) text += i % 2 ? ":" : ",";
            text += Lines(previous, expression.children[i]->begin) + RenderExpr(*expression.children[i]);
            previous = expression.children[i]->end;
        }
        text += Lines(previous, expression.end) + "}";
        return text;
    }

    std::string RenderLambda(const Expr& expression) const
    {
        std::string text;
        text = expression.callName + "(";
        for (std::size_t i = 0; i < expression.Rare().captures.size(); ++i)
        {
            if (i) text += ",";
            text += CaptureValue(*expression.Rare().captures[i].symbol, expression.token.line);
        }
        text += ")" + Lines(expression.begin, expression.end);
        return text;
    }

    std::string RenderExpr(const Expr& expression, bool allowIR = true, bool applyWrappers = true) const
    {
        if (expression.evaluatedConstant)
        {
            std::string literal = ConstantLiteral(*expression.evaluatedConstant);
            if (applyWrappers && expression.box) literal = Intrinsic("cellnew", BeginLine(expression)) + "(" + literal + ")";
            return literal + Lines(expression.begin, expression.end);
        }
        LowerDepth guard(lowerDepth_, 2, expression.token);
        std::string text;
        IROp operation;
        if (allowIR && !expression.constantInitializer &&
            (ScalarIROp(expression, operation) || StorageMutationIROp(expression, operation) || ScalarCollectionIR(expression)
                // if/while의 단독 불리언 필드도 구조체 목록의 직접 읽기 경로로 보낸다.
                || (expression.branchCondition && expression.kind == ExprKind::Member &&
                    expression.children[0]->kind == ExprKind::Index &&
                    types_.Get(expression.children[0]->children[0]->type).kind == TypeKind::List)
                || (!expression.writeTarget && !expression.assignmentTarget && !expression.branchCondition &&
                    expression.type != InvalidType && types_.Get(expression.type).kind != TypeKind::Void && expression.kind != ExprKind::Name && expression.kind != ExprKind::Literal)
                || (expression.kind == ExprKind::Unary && expression.constructorType != InvalidType)
                || expression.kind == ExprKind::Conditional || expression.outCall || DirectBuiltinCall(expression) || DirectHostCall(expression)
                || expression.functionIndex != static_cast<std::size_t>(-1)
                || (expression.widen && !expression.constantWiden)))
        {
            const std::size_t root = BuildValueIR(expression);
            text = result_.typedIR.prefix + std::to_string(root) + "()" + Lines(expression.begin, expression.end);
            if (applyWrappers && expression.box) text = Intrinsic("cellnew", BeginLine(expression)) + "(" + text + ")";
            return text;
        }
        // 종류별 본문은 따로 둔 함수가 만든다. 한 함수에 모으면 임시 문자열이 모두 이 프레임에 잡혀,
        // 최적화하지 않는 빌드에서 재귀 한 단계가 쓰는 스택이 수십 배로 커진다.
        switch (expression.kind)
        {
        case ExprKind::Literal: text = RenderLiteral(expression); break;
        case ExprKind::Name: text = RenderName(expression); break;
        case ExprKind::Unary: text = RenderUnary(expression); break;
        case ExprKind::Binary: text = RenderBinary(expression); break;
        case ExprKind::Assignment: text = RenderAssignment(expression); break;
        case ExprKind::Call: text = RenderCall(expression); break;
        case ExprKind::Member: text = RenderMember(expression); break;
        case ExprKind::Index: text = RenderIndex(expression); break;
        case ExprKind::Map: text = RenderMap(expression); break;
        case ExprKind::Lambda: text = RenderLambda(expression); break;
        case ExprKind::List:
        case ExprKind::Conditional:
            // 목록과 삼항식은 다른 식 안에서도 타입 IR로만 방출한다.
            text = result_.typedIR.prefix + std::to_string(BuildValueIR(expression)) + "()" + Lines(expression.begin, expression.end);
            return text;
        case ExprKind::DefaultArgument:
            text = ConstantLiteral(*expression.evaluatedConstant);
            break;
        }
        if (applyWrappers && expression.widen) text = expression.constantWiden ? "(" + text + "+0.0)"
            : Intrinsic("itof", BeginLine(expression)) + "(" + text + ")";
        if (applyWrappers && expression.clone) text = Helper("clone", expression.type) + "(" + text + ")";
        if (applyWrappers && expression.box) text = Intrinsic("cellnew", BeginLine(expression)) + "(" + text + ")";
        return text;
    }

    static std::string ArithmeticSuffix(const std::string& operation)
    {
        if (operation == "+") return "add";
        if (operation == "-") return "sub";
        if (operation == "*") return "mul";
        if (operation == "/") return "div";
        if (operation == "%") return "mod";
        if (operation == "&") return "and";
        if (operation == "|") return "or";
        if (operation == "^") return "xor";
        if (operation == "<<") return "shl";
        if (operation == ">>") return "shr";
        throw std::logic_error("unsupported typed arithmetic operation");
    }

    std::string CaptureValue(const Symbol& symbol, int line) const
    {
        std::string value = symbol.backendName;
        if (symbol.boxed) value = Intrinsic("cellget", line) + "(" + value + ")";
        if (IsStruct(symbol.type)) value = Helper("clone", symbol.type) + "(" + value + ")";
        if (symbol.boxed) value = Intrinsic("cellnew", line) + "(" + value + ")";
        return value;
    }

    void HelperStorage(const std::string& owner, const std::string& name, TypeId type, bool parameter = false)
    {
        // 백엔드가 파일 상수를 치환하므로 생성한 인자와 지역 변수도 사용자 이름과 겹치면 안 된다.
        assert(name.compare(0, internalPrefix_.size(), internalPrefix_) == 0);
        IRStorageSymbol symbol;
        symbol.ownerFunction = owner;
        symbol.backendName = name;
        symbol.type = type;
        symbol.boxed = false;
        symbol.parameter = parameter;
        result_.typedIR.storageSymbols.push_back(std::move(symbol));
    }

    std::string HelperDefinition(const std::string& name, TypeId result,
        const std::vector<std::pair<std::string, TypeId>>& parameters)
    {
        IRFunction signature;
        signature.internalHelper = true;
        signature.backendName = name;
        signature.returnType = result;
        std::string source = "\nfun " + name + "(";
        for (std::size_t i = 0; i < parameters.size(); ++i)
        {
            if (i) source += ",";
            source += "var " + parameters[i].first;
            signature.parameterTypes.push_back(parameters[i].second);
            HelperStorage(name, parameters[i].first, parameters[i].second, true);
        }
        const auto pending = pendingCollectionCalls_.find(name);
        if (pending != pendingCollectionCalls_.end())
        {
            for (auto index : pending->second)
                if (stream_) stream_->FixHelper(index, result_.typedIR.functions.size());
                else result_.typedIR.nodes[index].functionIndex = result_.typedIR.functions.size();
            pendingCollectionCalls_.erase(pending);
        }
        result_.typedIR.functions.push_back(std::move(signature));
        return source + "){";
    }

    std::string Helpers()
    {
        std::string result;
        // 선언, 본문의 참조, 타입 저장 정보에 같은 내부 이름을 사용한다.
        const std::string self = internalPrefix_ + "self", arg = internalPrefix_ + "a";
        const std::string input = internalPrefix_ + "input", stored = internalPrefix_ + "value";
        const std::string previous = internalPrefix_ + "old", vector = internalPrefix_ + "vector";
        const std::string record = internalPrefix_ + "s";
        // Bind 선언은 실행식으로 남지 않는다. 래퍼에서만 쓰는 호출도 일반 호스트 호출과 같은 서명으로 등록한다.
        std::string apiCall;
        if (!scriptImplementations_.empty())
        {
            const Symbol* api = Lookup(scriptHost_->apiGlobal);
            if (!api || !api->hostGlobal) throw std::logic_error("missing script host API global");
            const auto getter = HostGlobalSignature(*api);
            apiCall = result_.typedIR.nativeCalls[getter].backendName + ".call()";
        }
        for (const auto& implementation : scriptImplementations_)
        {
            const HostBinding& binding = *hostSchema_->FindBinding(implementation.first);
            const auto validator = scriptHost_->validators.find(binding.ownerType);
            const HostBinding* check = validator == scriptHost_->validators.end() ? nullptr : hostSchema_->FindBinding(validator->second);
            if (!check) throw std::logic_error("missing script host receiver validator");
            const auto validate = HostMemberSignature(*check);
            std::vector<std::pair<std::string, TypeId>> parameters{{self, binding.ownerType}};
            for (std::size_t i = 0; i < binding.parameters.size(); ++i)
                parameters.push_back(std::make_pair(arg + std::to_string(i), binding.parameters[i]));
            result += HelperDefinition(HostCall(binding.id), binding.returnType, parameters);
            result += result_.typedIR.nativeCalls[validate].backendName + ".call(" + apiCall + "," + self + ");return " + implementation.second + "(" + self;
            for (std::size_t i = 1; i < parameters.size(); ++i) result += "," + parameters[i].first;
            result += ");}";
        }
        for (const HostWrite& write : hostWrites_)
        {
            const bool increment = write.operation == "++" || write.operation == "--" || write.operation == "post++" || write.operation == "post--";
            const bool postfix = write.operation == "post++" || write.operation == "post--";
            const TypeId storedType = write.component >= 0 ? types_.Float() : write.fieldType;
            const HostBinding& setter = *hostSchema_->FindBinding(write.property->setter);
            std::vector<std::pair<std::string, TypeId>> parameters;
            if (!increment) parameters.push_back(std::make_pair(write.operation == "=" ? stored : input,
                write.operation == "=" ? storedType : write.valueType));
            parameters.push_back(std::make_pair(self, setter.ownerType));
            result += HelperDefinition(write.name, storedType, parameters);
            // 입력과 저장 결과의 타입이 다를 수 있으므로 같은 슬롯을 재사용하지 않는다.
            if (write.operation != "=")
            {
                HelperStorage(write.name, previous, storedType);
                HelperStorage(write.name, stored, storedType);
            }
            // 구조체 속성은 getter에서 독립된 값을 받는다. 중첩 필드를 같은 복사본에서
            // 바꾸고 최상위 구조체를 setter에 한 번만 넘긴다. 컬렉션 필드의 참조는 공유된다.
            std::string field;
            if (!write.fields.empty())
            {
                HelperStorage(write.name, record, write.property->type);
                result += "var " + record + "=" + HostCall(write.property->getter) + "(" + self + ");";
                field = record;
                for (auto it = write.fields.rbegin(); it != write.fields.rend(); ++it)
                    field += "[" + std::to_string(*it) + "]";
            }
            std::string read = field;
            if (read.empty() && (write.component >= 0 || write.operation != "="))
                read = HostCall(write.property->getter) + "(" + self + ")";
            if (write.component >= 0)
            {
                HelperStorage(write.name, vector, write.fieldType);
                result += "var " + vector + "=" + read + ";";
                read = Intrinsic("v" + std::to_string(VectorSize(write.fieldType)) + "get_C" + std::to_string(write.component), write.line)
                    + "(" + vector + ")";
            }
            if (write.operation != "=")
            {
                result += "var " + previous + "=" + read + ";";
                const std::string operation = increment ? (write.operation.find("++") != std::string::npos ? "+" : "-") : write.operation.substr(0, write.operation.size() - 1);
                std::string argument = increment ? (storedType == types_.Float() ? "1.0" : "1") : input;
                if (!increment && write.valueType == types_.Int() && storedType != types_.Int())
                    argument = Intrinsic("itof", write.line) + "(" + argument + ")";
                const std::string prefix = storedType == types_.Int() ? "i" : storedType == types_.Float() ? "f"
                    : "v" + std::to_string(VectorSize(storedType));
                const std::string calculation = Intrinsic(prefix + ArithmeticSuffix(operation), write.line) + "(" + previous + "," + argument + ")";
                result += "var " + stored + "=" + calculation + ";";
            }
            if (write.component >= 0)
            {
                result += vector + "=" + Intrinsic("v" + std::to_string(VectorSize(write.fieldType)) + "set_C" + std::to_string(write.component), write.line)
                    + "(" + vector + "," + stored + ");";
            }
            const std::string& updated = write.component >= 0 ? vector : stored;
            if (!field.empty()) result += field + "=" + updated + ";";
            result += HostCall(write.property->setter) + "(" + self + "," + (field.empty() ? updated : record) + ");";
            // 후위 증감은 변경 전 값, 벡터 성분은 실제 저장 폭으로 반올림된 값을 돌려준다.
            const bool readComponent = write.component >= 0 && !write.discardResult;
            result += "return " + (postfix ? previous : readComponent ? read : stored) + ";}";
        }
        const std::string item = internalPrefix_ + "v";
        for (TypeId type : enumTextHelpers_)
        {
            result += HelperDefinition(Helper("enumtext", type), types_.String(), {{item, type}}) + "switch(" + item + "){";
            for (const EnumMember& member : types_.Get(type).EnumMembers())
                result += "case " + std::to_string(member.value) + ":return " + QuotedLiteral(member.name) + ";";
            result += "default:return string(" + item + ");}}";
        }
        for (TypeId type : structures_)
        {
            const TypeDesc& description = types_.Get(type);
            std::vector<std::pair<std::string, TypeId>> parameters;
            bool plain = !description.fields.empty();
            for (std::size_t i = 0; i < description.fields.size(); ++i)
            {
                const TypeId field = description.fields[i].type;
                parameters.push_back(std::make_pair(arg + std::to_string(i), field));
                plain = plain && (types_.IsIntegerStorage(field) || field == types_.Float() ||
                    field == types_.Bool() || IsVector(field));
            }
            result += HelperDefinition(Helper("make", type), type, parameters) + "return [";
            for (std::size_t i = 0; i < description.fields.size(); ++i)
            {
                if (i) result += ",";
                result += parameters[i].first;
            }
            result += "]; }" + HelperDefinition(Helper("clone", type), type, {{record, type}});
            // 값 필드만 있는 구조체는 같은 배치의 독립 저장소로 한 번에 복사한다.
            if (plain)
                result += "return " + record + ApiMethodText("list", "clone") + "();}";
            else
            {
                result += "return [";
                for (std::size_t i = 0; i < description.fields.size(); ++i)
                {
                    if (i) result += ",";
                    std::string value = record + "[" + std::to_string(i) + "]";
                    if (IsStruct(description.fields[i].type)) value = Helper("clone", description.fields[i].type) + "(" + value + ")";
                    result += value;
                }
                result += "]; }";
            }
            if (Defaultable(type))
            {
                result += HelperDefinition(Helper("default", type), type, {}) + "return [";
                for (std::size_t i = 0; i < description.fields.size(); ++i)
                {
                    if (i) result += ",";
                    result += FieldDefaultValue(description.fields[i]);
                }
                result += "];}";
            }
        }
        const std::string count = internalPrefix_ + "n", fill = internalPrefix_ + "fill";
        const std::string output = internalPrefix_ + "r", index = internalPrefix_ + "i";
        for (TypeId type : resizeHelpers_)
        {
            // 기본값의 저장 타입만 확정한다. 늘어난 구간은 VM이 한 번에 채운다.
            const std::string name = internalPrefix_ + "resize_typed_" + std::to_string(type);
            result += HelperDefinition(name, types_.Void(), {{arg, type}, {count, types_.Int()}, {fill, types_.Get(type).element}});
            result += arg + ApiMethodText("list", "resize") + "(" + count + "," + fill + ");}";
        }
        for (TypeId type : structMapValues_)
        {
            const std::string name = internalPrefix_ + "mapvalues_" + std::to_string(type);
            const TypeDesc& map = types_.Get(type);
            const TypeId list = types_.ListOf(map.value);
            const std::string key = internalPrefix_ + "k";
            result += HelperDefinition(name, list, {{arg, type}});
            HelperStorage(name, output, list);
            HelperStorage(name, key, map.key);
            HelperStorage(name, item, map.value);
            result += "var " + output + "=[];foreach(var " + key + "," + item + " in " + arg + ")"
                + output + ApiMethodText("list", "append") + "(" + Helper("clone", map.value) + "(" + item + "));return " + output + ";}";
        }
        for (TypeId type : structListResizes_)
        {
            const std::string name = internalPrefix_ + "resize_" + std::to_string(type);
            result += HelperDefinition(name, types_.Void(), {{arg, types_.ListOf(type)}, {count, types_.Int()}, {fill, type}});
            HelperStorage(name, previous, types_.Int());
            HelperStorage(name, index, types_.Int());
            result += "if(" + count + "<0)" + count + "=0;var " + previous + "=" + arg + ApiMethodText("list", "len") + "();"
                + arg + ApiMethodText("list", "reserve") + "(" + count + ");if(" + count + "<" + previous + ")"
                + arg + ApiMethodText("list", "resize") + "(" + count + ");else for(var " + index + " in " + previous + "," + count + ")"
                + arg + ApiMethodText("list", "append") + "(" + Helper("clone", type) + "(" + fill + "));}";
        }
        for (TypeId type : structListConcats_)
        {
            const std::string name = internalPrefix_ + "concat_" + std::to_string(type);
            const TypeId list = types_.ListOf(type);
            const std::string other = internalPrefix_ + "b";
            result += HelperDefinition(name, list, {{arg, list}, {other, list}});
            HelperStorage(name, output, list);
            HelperStorage(name, index, types_.Int());
            // 새 리스트에만 구조체 복사본을 넣는다. 중첩된 참조 필드는 공유한다.
            const std::string element = output + "[" + index + "]";
            result += "var " + output + "=" + arg + ApiMethodText("list", "concat") + "(" + other + ");for(var " + index + " in 0,"
                + output + ApiMethodText("list", "len") + "())" + element + "=" + Helper("clone", type) + "(" + element + ");return " + output + ";}";
        }
        for (const Expr* lambda : lambdas_)
        {
            std::vector<std::pair<std::string, TypeId>> parameters;
            for (const ExprExtra::Capture& capture : lambda->Rare().captures)
            {
                const Symbol& symbol = *capture.symbol;
                parameters.push_back(std::make_pair(symbol.backendName,
                    symbol.boxed ? types_.ListOf(symbol.type) : symbol.type));
            }
            if (!parameters.empty())
            {
                std::vector<bool>& access = result_.typedIR.lambdaCaptureWrites[lambda->callName];
                for (const ExprExtra::Capture& capture : lambda->Rare().captures) access.push_back(capture.writable);
            }
            result += HelperDefinition(lambda->callName, lambda->type, parameters) + "return fun(";
            for (std::size_t i = 0; i < lambda->Rare().lambdaParameters.size(); ++i)
            {
                if (i) result += ",";
                result += "var " + lambda->Rare().lambdaParameters[i]->backendName
                    + (lambda->Rare().lambdaParameters[i]->boxed ? "$input" : "");
            }
            const Statement& body = *lambda->Rare().lambda->children[0];
            const std::string loweredBody = ApplyEdits(body.token.begin, body.end,
                result_.loweredSource.size() + result.size() + 1);
            if (includeDebugInfo_)
            {
                const int generatedLine = 1 + static_cast<int>(std::count(result_.loweredSource.begin(), result_.loweredSource.end(), '\n'))
                    + static_cast<int>(std::count(result.begin(), result.end(), '\n'));
                const int bodyLines = static_cast<int>(std::count(loweredBody.begin(), loweredBody.end(), '\n'));
                for (int line = 0; line <= bodyLines; ++line)
                    result_.hostWriteSourceLines.push_back(std::make_pair(generatedLine + line, body.token.line + line));
            }
            result += ")" + loweredBody + ";}";
        }
        return result;
    }

    std::string ApplyEdits(std::size_t begin, std::size_t end, std::size_t base = 0) const
    {
        std::vector<const Edit*> selected;
        if (begin == written_) selected.reserve(edits_.size());
        for (const Edit& edit : edits_)
            if (edit.begin >= begin && edit.end <= end) selected.push_back(&edit);
        std::stable_sort(selected.begin(), selected.end(), [](const Edit* a, const Edit* b)
        {
            if (a->begin != b->begin) return a->begin < b->begin;
            if (a->end == a->begin || b->end == b->begin) return a->end == a->begin && b->end != b->begin;
            return a->end > b->end;
        });
        std::string output;
        std::size_t edit = 0;
        for (std::size_t position = begin; position <= end;)
        {
            while (edit < selected.size() && selected[edit]->begin < position) ++edit;
            while (edit < selected.size() && selected[edit]->begin == position && selected[edit]->end == position)
            {
                const Edit& change = *selected[edit++];
                if (change.line)
                    result_.typedIR.statements.push_back({ base + output.size(), change.line, change.column });
                else output += change.text;
            }
            if (edit < selected.size() && selected[edit]->begin == position)
            {
                output += selected[edit]->text;
                position = selected[edit++]->end;
            }
            else
            {
                if (position == end) break;
                output += source_[position++];
            }
        }
        return output;
    }

};

ConstantValue EvaluateApiDefault(const TypeRegistry& types, TypeId type, const std::string& text)
{
    StaticCompileResult result;
    result.types = types;
    TokenTexts texts;
    try
    {
        Parser parser(Lexer(text, texts).Read(), result.types);
        std::unique_ptr<Expr> expression = parser.ReadDefault();
        return Checker(text, result, nullptr).CheckDefault(*expression, type);
    }
    catch (const Diagnostic& error)
    {
        // 지역 토큰 글자 표가 사라지기 전에 메시지만 복사하여 올린다.
        Fail(Token(), error.message);
    }
    return ConstantValue();
}

// 타입 검사가 끝난 원본 트리만 읽는다. 상수 접기와 코드 생성에는 관여하지 않는다.
class UnusedDeclarations
{
public:
    UnusedDeclarations(const std::vector<std::unique_ptr<Statement>>& program,
        const std::map<std::string, std::string>* names) : program_(program), names_(names)
    {
        for (const auto& node : program_)
        {
            if (node->kind != StatementKind::Declaration && node->kind != StatementKind::Function) continue;
            uses_.insert(std::make_pair(node.get(), Use()));
            if (node->kind == StatementKind::Function) functions_[node->name.text] = node.get();
        }
    }

    void Observe(const Statement& statement, const Statement* owner) { Visit(statement, owner); }

    void Collect(std::vector<CompileDiagnostic>& warnings)
    {
        for (const auto& node : program_) Visit(*node, nullptr);
        for (const auto& node : program_)
        {
            const auto found = uses_.find(node.get());
            if (found == uses_.end() || node->isExported || found->second.read) continue;
            const auto name = names_ ? names_->find(node->name.text) : std::map<std::string, std::string>::const_iterator();
            const std::string display = names_ && name != names_->end() ? name->second : node->name.text;
            CompileDiagnostic warning;
            warning.line = node->name.line; warning.column = node->name.column;
            if (node->kind == StatementKind::Function) warning.message = "unused function '" + display + "'";
            else if (node->isConst) warning.message = "unused constant '" + display + "'";
            else if (found->second.written) warning.message = "global variable '" + display + "' is written but never read";
            else warning.message = "unused global variable '" + display + "'";
            warnings.push_back(std::move(warning));
        }
    }

private:
    struct Use { bool read = false, written = false; };
    const std::vector<std::unique_ptr<Statement>>& program_;
    const std::map<std::string, std::string>* names_;
    std::map<const Statement*, Use> uses_;
    std::map<std::string, const Statement*> functions_;

    void FunctionUse(const std::string& name, const Statement* owner)
    {
        const auto found = functions_.find(name);
        // 자기 호출만 있는 함수도 외부 참조가 없으면 미사용으로 보고한다.
        if (found != functions_.end() && found->second != owner) uses_[found->second].read = true;
    }

    void Visit(const Statement& node, const Statement* owner)
    {
        if (node.kind == StatementKind::Function && uses_.count(&node)) owner = &node;
        for (const auto& expression : node.expressions) Visit(*expression, owner, false);
        // 구조체 필드 기본값과 case 레이블의 상수 참조도 원본 트리에 남아 있다.
        for (const Parameter& parameter : node.parameters)
            if (parameter.initializer) Visit(*parameter.initializer, owner, false);
        for (const auto& child : node.children) Visit(*child, owner);
    }

    void Visit(const Expr& expression, const Statement* owner, bool writeOnly)
    {
        if (expression.kind == ExprKind::Name)
        {
            const Symbol* symbol = expression.symbol;
            if (symbol && symbol->fileGlobal && symbol->declaration)
            {
                const auto found = uses_.find(symbol->declaration);
                if (found != uses_.end())
                {
                    if (writeOnly) found->second.written = true;
                    else found->second.read = true;
                }
            }
            else if (!symbol) FunctionUse(expression.callName, owner);
            return;
        }
        if (expression.kind == ExprKind::Assignment)
        {
            Visit(*expression.children[0], owner, expression.op == "=");
            Visit(*expression.children[1], owner, false);
            return;
        }
        if (expression.kind == ExprKind::Call && !expression.indirectCall)
            FunctionUse(expression.callName, owner);
        // 멤버·원소 쓰기도 소유 값과 첨자를 읽는다. 이름이 같은 지역변수는 별도 Symbol이다. 호스트는 out 인자에 복사된 기존 값도 읽을 수 있다.
        for (const auto& child : expression.children) Visit(*child, owner, child->outTarget && !expression.hostBinding);
        if (expression.Rare().lambda) Visit(*expression.Rare().lambda, owner);
    }
};

}

// 상수 구문·타입 검증이 필요하므로 타입 모델의 메타데이터와 분리하여 프런트엔드에서 구현한다.
bool HostSchema::SetMethodDefaults(HostBindingId method, const std::vector<std::string>& defaults)
{
    lastError_.clear();
    const HostBinding* binding = FindBinding(method);
    if (!binding || binding->kind != HostBindingKind::Method || !binding->eventName.empty())
        return Fail("default arguments require an ordinary host method");
    if (defaults.size() > binding->parameters.size()) return Fail("too many default arguments");
    const std::size_t first = binding->parameters.size() - defaults.size();
    for (std::size_t i = 0; i < defaults.size(); ++i)
    {
        const std::size_t parameter = first + i;
        if (parameter < binding->parameterModes.size() && binding->parameterModes[parameter] == ApiParameterMode::Out)
            return Fail("out parameters cannot have default arguments");
        if (!binding->parameterEnums.empty() && !binding->parameterEnums[parameter].empty())
            return Fail("enum parameters cannot have integer defaults");
        try { EvaluateApiDefault(types_, binding->parameters[parameter], defaults[i]); }
        catch (const Diagnostic& error)
        { return Fail("default argument " + std::to_string(parameter + 1) + ": " + error.message); }
    }
    bindings_[method - 1].parameterDefaults = defaults;
    return true;
}

PredefinedSymbols PrepareSymbols(const std::vector<CompileDefine>& defines,
    const std::vector<CompileEnum>& enums, std::string& error)
{
    auto table = std::make_shared<StaticDefineTable>();
    int line, column;
    if (!table->Prepare(defines, error, line, column, &enums)) return {};
    return table;
}

bool StaticDefineTable::Prepare(const std::vector<CompileDefine>& defines, std::string& error, int& line, int& column,
    const std::vector<CompileEnum>* enums)
{
    error.clear(); line = column = 1;
    try
    {
        StaticDefineTable table;
        const std::size_t count = defines.size() + (enums ? enums->size() : 0);
        table.names_.reserve(count);
        table.entries_.reserve(count);
        const auto add = [&](const std::string& name) -> Symbol& {
            table.names_.push_back(name);
            const std::string& key = table.names_.back();
            const auto entry = table.entries_.emplace(NameRef{key.data(), key.size()}, Symbol());
            if (!entry.second) Fail(Token(), "duplicate compile define: " + name);
            table.firstCharacters_[static_cast<unsigned char>(name.front())] = true;
            table.shortest_ = (std::min)(table.shortest_, name.size());
            table.longest_ = (std::max)(table.longest_, name.size());
            return entry.first->second;
        };
        for (const CompileDefine& define : defines)
        {
            std::string literal = DefineLiteral(define);
            Symbol& symbol = add(define.name);
            symbol.literal = std::move(literal);
            TokenTexts texts;
            Lexer lexer(symbol.literal, texts);
            Token part;
            while (lexer.Next(part, false))
                symbol.parts.push_back({part.begin, part.end, part.kind == TokenKind::Identifier});
        }
        if (enums) for (const CompileEnum& definition : *enums)
        {
            const auto valid = [](const std::string& name) {
                return !name.empty() && IdentifierStart(name.front()) &&
                    std::all_of(name.begin() + 1, name.end(), IdentifierPart) && !IsReserved(name);
            };
            const TypeRegistry& builtins = NeoCoreInternal::ProcessConstant<TypeRegistry>();
            const std::string& name = definition.name;
            if (!valid(name) || name == "fn" || name == "set" || name == "coroutine" ||
                name == "JobPool" || name == "JobResult" || IsCoreApiModule(name) || builtins.LookupNamed(name) != InvalidType)
                Fail(Token(), "invalid predefined enum name: " + name);
            for (const auto& member : definition.members)
                if (!valid(member.name)) Fail(Token(), "invalid predefined enum member: " + name + "." + member.name);
            std::string why;
            auto ready = PreparedEnum::Create(name, definition.members, why);
            if (!ready) Fail(Token(), name + ": " + why);
            add(name).enumeration = std::move(ready);
        }
        *this = std::move(table);
        return true;
    }
    catch (const Diagnostic& diagnostic)
    {
        error = diagnostic.message; line = diagnostic.token.line; column = diagnostic.token.column;
        return false;
    }
}

const StaticDefineTable::Symbol* StaticDefineTable::Find(const char* text, std::size_t size) const
{
    if (size < shortest_ || size > longest_ || !firstCharacters_[static_cast<unsigned char>(text[0])]) return nullptr;
    const auto found = entries_.find(NameRef{text, size});
    return found == entries_.end() ? nullptr : &found->second;
}

bool StaticDefineTable::Expand(const std::string& input, std::vector<StaticDefineReplacement>& replacements,
    std::string& error, int& line, int& column) const
{
    replacements.clear(); error.clear(); line = column = 1;
    if (Empty()) return true;
    try
    {
        TokenTexts texts;
        std::string normalized;
        const std::string& source = NormalizeScriptNewlines(input, normalized);
        Lexer lexer(source, texts);
        Token token;
        while (lexer.Next(token, false))
        {
            if (token.kind != TokenKind::Identifier) continue;
            const std::size_t length = token.end - token.begin;
            const Symbol* found = Find(source.data() + token.begin, length);
            if (!found || found->enumeration) continue;
            StaticDefineReplacement replacement;
            replacement.begin = token.begin; replacement.end = token.end; replacement.text = found->literal;
            replacements.push_back(replacement);
        }
        return true;
    }
    catch (const Diagnostic& diagnostic)
    {
        replacements.clear(); error = diagnostic.message;
        line = diagnostic.token.line; column = diagnostic.token.column;
        return false;
    }
}

bool ExpandStaticDefines(const std::string& source, const std::vector<CompileDefine>& defines,
    std::vector<StaticDefineReplacement>& replacements, std::string& error, int& line, int& column)
{
    replacements.clear();
    StaticDefineTable table;
    return table.Prepare(defines, error, line, column) && table.Expand(source, replacements, error, line, column);
}

static bool CompileStaticSourceImpl(const std::string& input, StaticCompileResult& result, const HostSchema* hostSchema,
    const std::vector<CompileDefine>* defines, std::size_t diagnosticLimit,
    const ScriptHostCompileConfig* scriptHost, const std::function<bool(int)>& implementationSource,
    const std::map<std::string, std::string>* diagnosticNames, std::vector<CompileDiagnostic>* unusedWarnings,
    const std::vector<std::shared_ptr<const PreparedEnum>>* usedEnums, bool streamBodies, bool includeDebugInfo, bool bundled)
{
    if (unusedWarnings) unusedWarnings->clear();
    result = StaticCompileResult();
    Recovery recovery(result, diagnosticLimit);
    // 토큰과 AST가 가리키는 글자의 표. 오류를 던진 토큰을 처리하는 동안에도 살아 있어야 하므로 try 밖에 둔다.
    TokenTexts texts;
    // 구문 트리 노드의 덩어리. 트리(program)와 검사기보다 오래 살도록 try 밖에 둔다.
    NodeArena nodes;
    std::vector<CompileDiagnostic> layoutErrors;
    const auto prepareTypes = [&](TypeRegistry& types)
    {
        if (hostSchema) types = hostSchema->Types();
        if (usedEnums) for (const auto& definition : *usedEnums)
        {
            const auto& existing = types.Get(types.LookupNamed(definition->Name())).preparedEnum;
            if (existing && existing->Matches(*definition)) continue;
            if (types.ImportEnum(definition) == InvalidType)
                Fail(Token(), "predefined enum conflicts with a host type: " + definition->Name());
        }
        if (diagnosticNames) types.SetDiagnosticNames(*diagnosticNames);
    };
    std::string normalized;
    const std::string& source = NormalizeScriptNewlines(input, normalized);
    bool streamed = false;
    try
    {
        if (!bundled)
        {
            Token at;
            if (const char* error = ScriptEncodingError(source, at.line, at.column)) Fail(at, error);
        }
        if (hostSchema && !hostSchema->IsPrepared() && !hostSchema->Validate(result.errorMessage)) return false;
        prepareTypes(result.types);
        std::vector<StaticDefineReplacement> replacements;
        if (defines && !ExpandStaticDefines(source, *defines, replacements, result.errorMessage, result.errorLine, result.errorColumn))
            return false;
        // 런타임은 모듈 병합 시 define을 처리했다. 원본 IR을 수정하는 도구는 전체 노드를 요청할 수 있다.
        SourcePass pass(source, texts);
        SourcePass* streaming = streamBodies && replacements.empty() ? &pass : nullptr;
        std::vector<Token> tokens;
        if (streaming)
        {
            tokens = pass.Scan(!includeDebugInfo);
            streamed = true;
            // 뒤의 성분 쓰기, 캡처, 행 전체 사용이 앞선 선언의 저장 방식을 결정한다.
            // 기본값은 선언 위치의 상수와 함께 한 번 확정한다.
            if (pass.CheckWrites() || pass.defaults || scriptHost)
            {
                StaticCompileResult layout;
                layout.types = result.types;
                Recovery diagnostics(layout, diagnosticLimit);
                NodeArena scratch;
                pass.phase = SourcePass::Phase::Layout;
                try
                {
                    auto headers = Parser(tokens, layout.types, &diagnostics, &scratch).Read(&pass);
                    Checker layoutChecker(source, layout, hostSchema, &diagnostics, scriptHost, implementationSource);
                    layoutChecker.Check(headers, replacements, &pass, false);
                }
                catch (const DiagnosticLimit&) {}
                pass.phase = SourcePass::Phase::Emit;
                if (!layout.diagnostics.empty())
                {
                    if (!pass.skippedBodies)
                    {
                        result.diagnosticsTruncated = layout.diagnosticsTruncated;
                        result.diagnostics.swap(layout.diagnostics);
                        throw DiagnosticLimit();
                    }
                    // 기본값이나 호스트 선언 검사에서 건너뛴 본문도 확인한다.
                    // 첫 검사의 임시 트리를 해제하고 문장별로 진단만 수집한다.
                    layoutErrors.swap(layout.diagnostics);
                    pass.phase = SourcePass::Phase::Diagnostics;
                }
            }
        }
        else
        {
            tokens = Lexer(source, texts).Read();
            ApplyDefineTokens(tokens, replacements, texts);
            // 이스케이프는 디코딩한 뒤의 UTF-8 바이트로 센다. 짧은 리터럴은 다시 읽지 않는다.
            for (const Token& token : tokens)
            {
                if (token.kind == TokenKind::String && token.text.size() > MaxEncodedBytes + 2 &&
                    DecodeStringLiteral(token).size() > MaxEncodedBytes)
                    Fail(token, "string literal exceeds 32767 UTF-8 bytes");
                if (token.kind == TokenKind::Identifier && token.text.size() > MaxEncodedBytes)
                    Fail(token, "identifier exceeds 32767 UTF-8 bytes");
            }
        }
        auto program = Parser(std::move(tokens), result.types, &recovery, &nodes).Read(streaming);
        std::unique_ptr<UnusedDeclarations> unused;
        if (unusedWarnings)
        {
            unused.reset(new UnusedDeclarations(program, diagnosticNames));
            pass.observe = [&](const Statement& statement, const Statement* owner) { unused->Observe(statement, owner); };
        }
        Checker checker(source, result, hostSchema, &recovery, scriptHost, implementationSource);
        checker.Check(program, replacements, streaming, includeDebugInfo);
        if (result.diagnostics.empty() && !layoutErrors.empty()) result.diagnostics.swap(layoutErrors);
        result.success = result.diagnostics.empty();
        if (result.success)
        {
            // 옵션을 켠 호출만 별도로 순회한다. 일반 타입 검사 중에는 사용 횟수를 기록하지 않는다.
            if (unused) unused->Collect(*unusedWarnings);
            return true;
        }
    }
    catch (const Diagnostic& diagnostic)
    {
        try { recovery.Add(diagnostic); } catch (const DiagnosticLimit&) {}
    }
    catch (const DiagnosticLimit&) {}
    if (streamed && result.diagnosticsTruncated)
    {
        // 전체 트리에서는 문법 오류가 타입 오류보다 먼저 한도를 채운다. 한도에 닿은 경우에만
        // 본문을 한 문장씩 다시 읽고, 남은 자리를 기존 진단으로 채운 뒤 소스 위치순으로 정렬한다.
        std::vector<CompileDiagnostic> previous;
        previous.swap(result.diagnostics);
        try
        {
            TypeRegistry types;
            prepareTypes(types);
            SourcePass syntax(source, texts);
            NodeArena scratch;
            Parser(syntax.Scan(false), types, &recovery, &scratch, Parser::Mode::SyntaxOnly).Read(&syntax);
            for (const auto& diagnostic : previous) recovery.Add(diagnostic);
        }
        catch (const DiagnosticLimit&) {}
    }
    std::stable_sort(result.diagnostics.begin(), result.diagnostics.end(), [](const CompileDiagnostic& a, const CompileDiagnostic& b) {
        return a.line < b.line || (a.line == b.line && a.column < b.column);
    });
    if (!result.diagnostics.empty())
    {
        const CompileDiagnostic& first = result.diagnostics.front();
        result.errorMessage = first.message; result.errorLine = first.line; result.errorColumn = first.column;
    }
    result.loweredSource.clear(); result.typedIR = TypedIR();
    return false;
}

bool CompileStaticSource(const std::string& input, StaticCompileResult& result, const HostSchema* hostSchema,
    const std::vector<CompileDefine>* defines, std::size_t diagnosticLimit,
    const ScriptHostCompileConfig* scriptHost, const std::function<bool(int)>& implementationSource,
    const std::map<std::string, std::string>* diagnosticNames, std::vector<CompileDiagnostic>* unusedWarnings,
    const std::vector<std::shared_ptr<const PreparedEnum>>* usedEnums, bool streamBodies, bool includeDebugInfo)
{
    return CompileStaticSourceImpl(input, result, hostSchema, defines, diagnosticLimit, scriptHost, implementationSource,
        diagnosticNames, unusedWarnings, usedEnums, streamBodies, includeDebugInfo, false);
}

bool CompileBundledSource(const ModuleBundle& bundle, StaticCompileResult& result, const HostSchema* hostSchema,
    std::size_t diagnosticLimit, const ScriptHostCompileConfig* scriptHost,
    const std::function<bool(int)>& implementationSource, std::vector<CompileDiagnostic>* unusedWarnings,
    bool streamBodies, bool includeDebugInfo)
{
    return CompileStaticSourceImpl(bundle.source, result, hostSchema, nullptr, diagnosticLimit, scriptHost,
        implementationSource, &bundle.symbolNames, unusedWarnings, &bundle.usedEnums, streamBodies, includeDebugInfo, true);
}

static TypeId ReadEditorType(TypeRegistry& types, const std::string& text, bool parameter = false)
{
    TokenTexts texts;
    try
    {
        return Parser(Lexer(text, texts).Read(), types, nullptr, nullptr, Parser::Mode::Editor).ReadEditorType(parameter);
    }
    catch (const Diagnostic&) { return InvalidType; }
}

// 별칭이 붙은 타입부터 모두 등록한 뒤 서로 참조하는 필드와 반환 타입을 해석한다.
static void PrepareEditorTypes(TypeRegistry& types, const StaticEditorInputs& inputs,
    const std::set<std::string>& predefinedTypes, const std::map<std::string, std::string>& results,
    std::map<std::string, TypeId>& imported)
{
    if (inputs.host) types = inputs.host->Types();
    for (const auto& name : predefinedTypes) types.DeclareEnum(name);
    if (inputs.predefinedEnums)
        for (const auto& item : *inputs.predefinedEnums) types.DeclareEnum(item.first);
    if (!inputs.modules)
    {
        for (const auto& d : results) imported[d.first] = ReadEditorType(types, d.second);
        return;
    }
    const auto& modules = *inputs.modules;
    if (!modules.indirectNames.empty()) types.SetDiagnosticNames(modules.indirectNames);
    for (const auto& item : modules.indirectNames)
    {
        if (modules.indirectStructures.count(item.first)) types.DeclareStruct(item.first);
        else types.DeclareEnum(item.first);
    }
    for (const auto& item : modules.members)
        if (item.first.find('.') != std::string::npos && !modules.typeAliases.count(item.first)) types.DeclareEnum(item.first);
    for (const auto& s : modules.structures)
        if (!modules.typeAliases.count(s.first)) types.DeclareStruct(s.first);
    for (const auto& alias : modules.typeAliases)
        types.AddEditorAlias(alias.first, types.LookupNamed(alias.second));
    const auto defineFields = [&](const std::string& name, const std::map<std::string, std::string>& members)
    {
        std::vector<StructField> fields;
        for (const auto& f : members)
        {
            const auto id = ReadEditorType(types, f.second);
            if (id != InvalidType) fields.emplace_back(f.first, id);
        }
        types.DefineStructFields(types.LookupNamed(name), fields);
    };
    for (const auto& s : modules.structures)
        if (!modules.typeAliases.count(s.first)) defineFields(s.first, s.second);
    for (const auto& s : modules.indirectStructures) defineFields(s.first, s.second);
    for (const auto& d : results)
        if (!modules.functionResults.count(d.first)) imported[d.first] = ReadEditorType(types, d.second);
    for (const auto& d : modules.functionResults) imported[d.first] = ReadEditorType(types, d.second);
    for (const auto& d : modules.globals) imported[d.first] = ReadEditorType(types, d.second);
}

// 형제 블록, 완료된 함수 및 다른 case의 변수는 현재 위치로 들이지 않는다.
// 초기화 중인 선언은 이름 토큰에서만 자기 자신을 가리키며, 초기값 식에서는 바깥 변수가 보인다.
class EditorVariableLookup
{
public:
    EditorVariableLookup(const std::string& text, std::size_t offset, TypeRegistry& registry,
        StaticEditorContext& context, std::size_t first, const std::map<std::string, TypeId>& results,
        const StaticEditorInputs& environment, const std::map<std::string, const Statement*>& declaredFunctions,
        bool definition)
        : source(text), cursor(offset), types(registry), editor(context), firstWord(first),
          importedResults(results), inputs(environment), functions(declaredFunctions), locating(definition) {}
    std::map<std::size_t, EditorReceiver> receivers;
    const Token* selected = nullptr;
    bool insideString = false;
    const std::map<std::string, TypeId>& Variables() const { return variables; }
    void AddCallableSignatures() const
    {
        // 현재 범위에서 보이는 함수형 변수는 선언된 인자 타입을 사용한다.
        for (const auto& entry : variables)
        {
            const auto& type = types.Get(entry.second);
            if (type.kind != TypeKind::Function) continue;
            StaticDeclaration signature;
            signature.function = true;
            signature.name = entry.first;
            signature.type = types.DiagnosticName(type.returnType);
            for (auto parameter : type.parameters) signature.parameters.push_back(types.DiagnosticName(parameter));
            editor.declarations.push_back(std::move(signature));
        }
    }
    void Visit(const Statement& statement)
    {
        if (statement.token.begin > cursor) return;
        const std::size_t end = statement.children.empty() ? statement.end : (std::max)(statement.end, statement.children.back()->end);
        const bool inside = cursor < end;
        if (statement.kind == StatementKind::Declaration &&
            (!inside || OnName(statement.name)))
            Select(statement.name, statement.declared);
        if (statement.kind == StatementKind::Import) imports.insert(statement.name.text);
        if (!inside) return;
        // 열거형 항목은 선언 자체에서만 이름으로 선택한다. 같은 이름의 전역 변수를 가리지 않는다.
        if (statement.kind == StatementKind::Enum)
        {
            if (locating)
                for (const auto& item : statement.parameters)
                    if (OnName(item.name)) { selected = &item.name; break; }
            return;
        }
        const bool inBody = !statement.children.empty() && cursor >= statement.children.front()->token.begin;
        if (statement.kind == StatementKind::For && (inBody || OnName(statement.name)))
            Select(statement.name, statement.declared);
        for (const Parameter& parameter : statement.parameters)
            if ((inBody && statement.kind != StatementKind::Struct) || OnName(parameter.name))
                Select(parameter.name, parameter.type);
        for (const auto& expression : statement.expressions) Visit(*expression);
        for (const auto& child : statement.children)
            if (statement.kind == StatementKind::Block || statement.kind == StatementKind::Case || (cursor >= child->token.begin && cursor < child->end))
                Visit(*child);
    }
private:
    const std::string& source;
    std::size_t cursor;
    TypeRegistry& types;
    StaticEditorContext& editor;
    std::size_t firstWord;
    const std::map<std::string, TypeId>& importedResults;
    const StaticEditorInputs& inputs;
    const std::map<std::string, const Statement*>& functions;
    const bool locating;
    std::map<std::string, TypeId> variables;
    std::set<std::string> imports;
    bool OnName(const Token& token) const { return token.begin <= cursor && cursor < token.end; }
    void Describe(StaticEditorVariable& variable, TypeId type) const
    {
        const TypeDesc& desc = types.Get(type);
        if (variable.type.empty()) variable.type = types.DiagnosticName(type);
        variable.methodOwner = desc.kind == TypeKind::Array32 ? "array32" : CoreApiOwner(types, type);
        variable.excludedApiFlags = ExcludedApiFlags(types, desc);
    }
    void Select(const Token& token, const TypeSyntax& type)
    {
        variables[token.text] = type.type;
        if (locating)
        {
            if (token.text == editor.identifier) selected = &token;
            return;
        }
        StaticEditorVariable& variable = editor.variables[token.text];
        variable.type = source.substr(type.first.begin, type.end - type.first.begin);
        Describe(variable, type.type);
    }

    enum class Access { Read, Write, ReadWrite };

    // 작성 중인 인자가 불완전해도 수신자의 선언과 API 반환 타입만으로 다음 메서드를 찾는다.
    TypeId ReceiverType(const Expr& expr, Access access = Access::Read) const
    {
        switch (expr.kind)
        {
        case ExprKind::Literal:
            return LiteralType(types, expr);
        case ExprKind::Name:
        {
            const auto variable = variables.find(expr.op);
            if (variable != variables.end()) return variable->second;
            if (access != Access::Read) return InvalidType;
            if (inputs.host)
                if (const auto* global = inputs.host->FindGlobal(expr.op)) return global->type;
            const auto function = functions.find(expr.op);
            return function == functions.end() ? InvalidType : FunctionValueType(types, *function->second);
        }
        case ExprKind::Unary:
            return expr.op == "as" ? expr.constructorType : InvalidType;
        case ExprKind::Binary:
            return expr.op == ".." ? types.String() : InvalidType;
        case ExprKind::Assignment:
        {
            // 대입식의 결과는 변환을 마친 저장값이다. null, 빈 컬렉션, 파생 객체도 왼쪽 선언을 따른다.
            const Expr& target = *expr.children[0];
            if (target.kind != ExprKind::Name && target.kind != ExprKind::Member && target.kind != ExprKind::Index)
                return InvalidType;
            return ReceiverType(target, expr.op == "=" ? Access::Write : Access::ReadWrite);
        }
        case ExprKind::Call:
        {
            const Expr& callee = *expr.children[0];
            if (callee.constructorType != InvalidType) return callee.constructorType;
            if (callee.jsonType != InvalidType) return callee.jsonType;
            if (callee.kind == ExprKind::Name)
            {
                const auto function = functions.find(callee.op);
                // 직접 호출에는 반환 타입만 필요하다. 함수값으로 참조할 때만 전체 서명을 만든다.
                if (function != functions.end()) return function->second->declared.type;
                const auto type = types.LookupNamed(callee.op);
                if (type != InvalidType) return type;
            }
            if (callee.kind == ExprKind::Member)
            {
                const Expr& object = *callee.children[0];
                if (object.kind == ExprKind::Name && imports.count(object.op) && !variables.count(object.op))
                {
                    const auto* api = FindCoreApi(object.op, callee.op);
                    if (!api) return InvalidType;
                    // system.set의 T는 수신자 대신 첫 번째 인자의 리스트에서 얻는다.
                    TypeId binding = InvalidType;
                    if (api->key == "system.set" && expr.children.size() == 2)
                    {
                        binding = ReceiverType(*expr.children[1]);
                        if (types.Get(binding).kind != TypeKind::List) return InvalidType;
                    }
                    return ResolveApiType(types, api->result, binding);
                }
                if (object.kind == ExprKind::Name && !variables.count(object.op))
                {
                    const auto key = object.op + "." + callee.op;
                    const auto result = importedResults.find(key);
                    if (result != importedResults.end())
                    {
                        if (inputs.modules && inputs.modules->globals.count(key)) return types.Get(result->second).returnType;
                        return result->second;
                    }
                    if (inputs.modules && inputs.modules->structures.count(key)) return types.LookupNamed(key);
                }
                const auto owner = ReceiverType(object);
                if (inputs.host)
                    if (const auto* method = inputs.host->FindMethod(owner, callee.op)) return method->returnType;
                const auto module = CoreApiOwner(types, owner);
                const auto* api = module.empty() ? nullptr : FindCoreApi(module, callee.op);
                if (api && !(api->flags & ExcludedApiFlags(types, types.Get(owner))))
                    return ResolveApiType(types, api->result, owner);
                const auto* field = types.FindStructField(owner, callee.op);
                return field ? types.Get(field->type).returnType : InvalidType;
            }
            return types.Get(ReceiverType(callee)).returnType;
        }
        case ExprKind::Member:
        {
            const auto& object = *expr.children[0];
            if (inputs.modules && object.kind == ExprKind::Name && !variables.count(object.op))
            {
                const auto key = object.op + "." + expr.op;
                const auto result = importedResults.find(key);
                if (result != importedResults.end())
                {
                    if (inputs.modules->globals.count(key)) return result->second;
                    if (access != Access::Read) return InvalidType;
                    const auto params = inputs.modules->functionParameters.find(key);
                    if (params == inputs.modules->functionParameters.end()) return InvalidType;
                    std::vector<TypeId> parameters;
                    parameters.reserve(params->second.size());
                    for (const auto& parameter : params->second)
                        parameters.push_back(ReadEditorType(types, parameter, true));
                    return types.FunctionOf(result->second, parameters);
                }
            }
            const auto owner = ReceiverType(object);
            if (inputs.host)
                if (const auto* property = inputs.host->FindProperty(owner, expr.op))
                {
                    // 단순 대입은 setter만 필요하다. 대상에 이르는 중간 속성은 계속 읽기로 조회한다.
                    if (access != Access::Write && !property->getter) return InvalidType;
                    if (access != Access::Read && !property->setter) return InvalidType;
                    return property->type;
                }
            const auto* field = types.FindStructField(owner, expr.op);
            return field ? field->type : InvalidType;
        }
        case ExprKind::Index:
        {
            const TypeDesc& owner = types.Get(ReceiverType(*expr.children[0]));
            // element는 파생 네이티브 타입의 부모 등도 가리킨다. 첨자를 허용하는 타입만 처리한다.
            if (owner.kind == TypeKind::Array || owner.kind == TypeKind::Array32 || owner.kind == TypeKind::List)
                return owner.element;
            if (owner.kind == TypeKind::Map && access != Access::ReadWrite) return owner.value;
            return InvalidType;
        }
        case ExprKind::Lambda:
            return FunctionValueType(types, *expr.Rare().lambda);
        case ExprKind::Conditional:
        {
            // 참 가지만으로 삼항식 전체의 타입을 추측하지 않는다.
            if (expr.children.size() < 3) return InvalidType;
            const auto yes = ReceiverType(*expr.children[1]);
            const auto no = ReceiverType(*expr.children[2]);
            return ConditionalType(types, yes, no);
        }
        default: return InvalidType;
        }
    }
    void ResolveEvent(EditorReceiver& receiver, const Expr& member, const Expr& call) const
    {
        if (!inputs.host || types.Get(receiver.type).kind != TypeKind::Native || call.children.size() < 2) return;
        const auto& name = *call.children[1];
        if (name.kind != ExprKind::Literal || name.token.kind != TokenKind::String) return;
        // 편집 중인 Bind 경로도 컴파일러와 같은 타입 표를 사용한다. 잘못된 이스케이프는 진단에 맡긴다.
        try
        {
            if (inputs.scriptHost && inputs.scriptHost->apiType == receiver.type && member.op == "Bind")
            {
                const auto id = inputs.scriptHost->Resolve(*inputs.host, DecodeStringLiteral(name.token));
                receiver.bindCallback = inputs.scriptHost->CallbackType(id);
                return;
            }
            const auto* method = inputs.host->FindMethod(receiver.type, member.op);
            if (method && !method->eventName.empty())
                receiver.event = inputs.host->FindEvent(receiver.type, member.op, DecodeStringLiteral(name.token));
        }
        catch (const Diagnostic&) {}
    }
    void Visit(const Expr& expression)
    {
        // 입력 중인 이름의 마지막 글자 바로 뒤도 해당 멤버의 완성 위치다.
        if (cursor < expression.begin || cursor > expression.end) return;
        const Expr& member = expression.kind == ExprKind::Call ? *expression.children[0] : expression;
        if (member.kind == ExprKind::Member)
        {
            if (insideString && expression.kind == ExprKind::Call && expression.children.size() >= 2)
            {
                // 문자열을 직접 첫 인자로 받은 호출만 허용한다. 중첩 호출이나 문자열 결합은 제외한다.
                const Expr& name = *expression.children[1];
                if (name.kind == ExprKind::Literal && name.token.begin == cursor)
                {
                    const TypeId owner = ReceiverType(*member.children[0]);
                    if (types.Get(owner).kind == TypeKind::Native)
                        BuildEditorEventNames(*inputs.host, owner, member.op, source[cursor], editor);
                    return;
                }
            }
            const auto dot = member.Rare().editorDot;
            if (dot >= firstWord && dot - firstWord < editor.words.size())
            {
                const auto end = dot - firstWord + 1;
                if (end == editor.words.size() || (expression.kind == ExprKind::Call && cursor >= member.end))
                {
                    const TypeId type = ReceiverType(*member.children[0]);
                    if (type != InvalidType)
                    {
                        auto& receiver = receivers[end];
                        receiver.type = type;
                        if (!locating)
                        {
                            if (expression.kind == ExprKind::Call)
                                ResolveEvent(receiver, member, expression);
                            Describe(editor.receivers[end], type);
                        }
                    }
                }
            }
        }
        if (expression.Rare().lambda) Visit(*expression.Rare().lambda);
        for (const auto& child : expression.children) Visit(*child);
    }
};

// 편집 중인 문서의 토큰을 재사용한다. 실제 타입 오류 판정은 CompileStaticSource가 담당한다.
static std::set<std::string> ScanStaticDeclarations(const std::string& source, const std::vector<Token>& tokens,
    const std::set<std::string>& predefinedTypes, std::vector<StaticDeclaration>& declarations)
{
    std::set<std::string> types = {"void", "int", "float", "bool", "string", "Vector2", "Vector3", "Vector4",
        "Quaternion", "TimeSpan", "Stopwatch", "AsyncRequest", "JobPool", "JobResult", "list", "map", "set", "array", "array32", "fn", "coroutine"};
    std::set<std::string> aliases;
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i)
    {
        if (tokens[i + 1].kind != TokenKind::Identifier) continue;
        if (tokens[i].text == "struct" || tokens[i].text == "enum") types.insert(tokens[i + 1].text);
        if (tokens[i].text == "import")
        {
            const bool renamed = i + 3 < tokens.size() && tokens[i + 2].text == "as" && tokens[i + 3].kind == TokenKind::Identifier;
            aliases.insert(tokens[i + (renamed ? 3 : 1)].text);
        }
    }
    const auto readType = [&](std::size_t first, std::size_t& last) -> std::string
    {
        last = first;
        const auto known = [&](const std::string& name, bool alias) {
            return alias ? aliases.count(name) != 0 : types.count(name) || predefinedTypes.count(name);
        };
        if (!ScanEditorType(tokens, last, known)) return "";
        return source.substr(tokens[first].begin, tokens[last - 1].end - tokens[first].begin);
    };
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i)
    {
        if (i && tokens[i - 1].text == ".") continue;
        std::size_t name = i;
        const std::string type = readType(i, name);
        if (type.empty() || name + 1 >= tokens.size() || tokens[name].kind != TokenKind::Identifier) continue;
        StaticDeclaration declaration;
        declaration.name = tokens[name].text; declaration.type = type; declaration.offset = tokens[name].begin;
        declaration.function = tokens[name + 1].text == "(";
        if (declaration.function)
        {
            auto first = i;
            while (first && (tokens[first - 1].text == "public" || tokens[first - 1].text == "export")) --first;
            declaration.declarationStart = tokens[first].begin;
            std::size_t parameter = name + 2;
            bool complete = false;
            while (parameter < tokens.size())
            {
                if (tokens[parameter].text == ")") { complete = true; break; }
                std::size_t parameterName = parameter;
                const std::string parameterType = readType(parameter, parameterName);
                if (parameterType.empty() || parameterName >= tokens.size() || tokens[parameterName].kind != TokenKind::Identifier) break;
                declaration.parameters.push_back(parameterType + " " + tokens[parameterName].text);
                parameter = parameterName + 1;
                if (parameter < tokens.size() && tokens[parameter].text == "=")
                {
                    const std::size_t start = ++parameter;
                    int depth = 0;
                    while (parameter < tokens.size())
                    {
                        const auto& token = tokens[parameter];
                        if (token.text == "(" || token.text == "[" || token.text == "{") ++depth;
                        else if (token.text == ")" || token.text == "]" || token.text == "}")
                        { if (!depth) break; --depth; }
                        else if (token.text == "," && !depth) break;
                        ++parameter;
                    }
                    if (parameter == start) break;
                    declaration.parameters.back() += " = " + source.substr(tokens[start].begin,
                        tokens[parameter - 1].end - tokens[start].begin);
                }
                if (parameter < tokens.size() && tokens[parameter].text == ",") ++parameter;
                else if (parameter >= tokens.size() || tokens[parameter].text != ")") break;
            }
            if (!complete || parameter + 1 >= tokens.size() || tokens[parameter + 1].text != "{") continue;
        }
        declarations.push_back(std::move(declaration));
    }
    return aliases;
}

void CollectStaticDeclarations(const std::string& input, std::vector<StaticDeclaration>& declarations)
{
    declarations.clear();
    std::string normalized;
    const std::string& source = NormalizeScriptNewlines(input, normalized);
    TokenTexts texts;
    try { ScanStaticDeclarations(source, Lexer(source, texts).Read(), {}, declarations); }
    catch (const Diagnostic&) {}
}

namespace
{
// 문서 목록과 정의 이동은 같은 구문 트리의 선언을 사용한다. 지역 이름은 위치에 따라 달라지므로
// 이 표에 넣지 않고 EditorVariableLookup이 현재 범위에서 마지막으로 선택한 선언을 쓴다.
struct EditorNavigation
{
    std::vector<StaticEditorSymbol> symbols;
    std::map<std::string, std::size_t> definitions;

    EditorNavigation(const std::vector<std::unique_ptr<Statement>>& statements, std::size_t length)
    {
        for (const auto& s : statements)
        {
            StaticEditorSymbol symbol;
            switch (s->kind)
            {
            case StatementKind::Declaration:
                symbol.kind = s->isConst ? StaticEditorSymbol::Constant : StaticEditorSymbol::Variable;
                break;
            case StatementKind::Function: symbol.kind = StaticEditorSymbol::Function; break;
            case StatementKind::Struct: symbol.kind = StaticEditorSymbol::Struct; break;
            case StatementKind::Enum: symbol.kind = StaticEditorSymbol::Enum; break;
            default: continue;
            }
            symbol.name = s->name.text;
            symbol.begin = s->token.begin;
            symbol.nameBegin = s->name.begin;
            // 닫는 중괄호를 아직 입력하지 않은 블록의 복원 위치는 파일 끝을 한 바이트 넘는다.
            const auto end = s->children.empty() ? s->end : s->children.back()->end;
            symbol.end = (std::min)(length, (std::max)(s->name.end, end));
            if (s->kind != StatementKind::Declaration) definitions.emplace(symbol.name, symbol.nameBegin);
            if (s->kind == StatementKind::Struct || s->kind == StatementKind::Enum)
            {
                for (const auto& p : s->parameters)
                {
                    StaticEditorSymbol child;
                    const bool field = s->kind == StatementKind::Struct;
                    child.kind = field ? StaticEditorSymbol::Field : StaticEditorSymbol::EnumMember;
                    child.name = p.name.text;
                    child.begin = field ? p.type.first.begin : p.name.begin;
                    child.nameBegin = p.name.begin;
                    child.end = p.initializer ? p.initializer->end : p.name.end;
                    definitions.emplace(symbol.name + "." + child.name, child.nameBegin);
                    symbol.children.push_back(std::move(child));
                }
            }
            symbols.push_back(std::move(symbol));
        }
    }
};

// 토큰의 글자와 구문 트리가 빌린 저장소는 트리보다 나중에 소멸해야 한다.
struct EditorSnapshot
{
    TokenTexts texts;
    NodeArena arena;
    TypeRegistry types;
    std::vector<Token> tokens;
    Lexer::CommentRanges comments;
    std::vector<StaticDeclaration> declarations;
    ModuleEnumHints localSymbols;
    std::map<std::size_t, TypeId> constructors;
    std::map<std::string, TypeId> imported;
    std::vector<std::unique_ptr<Statement>> statements;
    std::map<std::string, const Statement*> functions;
    std::vector<const Statement*> globals;

    EditorSnapshot(const std::string& input, const StaticEditorInputs& inputs,
        const std::set<std::string>& predefinedTypes, const std::map<std::string, std::string>& results)
    {
        std::string normalized;
        const auto& source = NormalizeScriptNewlines(input, normalized);
        Lexer lexer(source, texts, &comments);
        tokens.reserve(source.size() / 7 + 16);
        Token token;
        while (lexer.NextEditor(token)) tokens.push_back(token);
        tokens.push_back(token);
        PrepareEditorTypes(types, inputs, predefinedTypes, results, imported);
        std::set<std::string> known = predefinedTypes;
        for (const auto& type : types.NamedTypes()) known.insert(type.first);
        const auto aliases = ScanStaticDeclarations(source, tokens, known, declarations);
        try { statements = Parser(tokens, types, nullptr, &arena, Parser::Mode::Editor, &constructors, &aliases).Read(); }
        catch (const Diagnostic&) { return; }
        for (const auto& s : statements)
        {
            if (s->kind == StatementKind::Function) functions[s->name.text] = s.get();
            if (s->kind == StatementKind::Enum && !inputs.modules)
                for (const auto& item : s->parameters) localSymbols.members[s->name.text].push_back(item.name.text);
            if (s->kind == StatementKind::Declaration || s->kind == StatementKind::Import) globals.push_back(s.get());
        }
    }

    std::unique_ptr<EditorNavigation> navigation;
    const EditorNavigation& Navigation(std::size_t length)
    {
        if (!navigation) navigation.reset(new EditorNavigation(statements, length));
        return *navigation;
    }

    bool ResolveDefinition(std::size_t index, const EditorVariableLookup& lookup,
        const StaticEditorContext& context, const ModuleEnumHints* modules, StaticEditorLocation& result,
        std::size_t length)
    {
        const auto& name = context.identifier;
        std::string key = name;
        if (index && tokens[index - 1].text == ".")
        {
            const auto receiver = lookup.receivers.find(context.words.size());
            if (receiver != lookup.receivers.end())
            {
                // 표시용 타입 이름은 간접 import 사이에서 중복될 수 있다. 타입 표의 원래 키로 찾는다.
                const auto& type = types.Get(receiver->second.type);
                if (type.kind != TypeKind::Struct) return false;
                key = type.name + "." + name;
            }
            else
            {
                // 수신자가 값이 아닌 경우에는 모듈.선언, 열거형.항목, 모듈.열거형.항목만 허용한다.
                if (index < 2 || tokens[index - 2].kind != TokenKind::Identifier) return false;
                std::size_t first = index - 2;
                std::string owner = tokens[first].text;
                if (first >= 2 && tokens[first - 1].text == "." && tokens[first - 2].kind == TokenKind::Identifier)
                {
                    first -= 2;
                    owner = tokens[first].text + "." + owner;
                }
                if ((first && tokens[first - 1].text == ".") || lookup.Variables().count(tokens[first].text)) return false;
                if (types.Get(types.LookupNamed(owner)).kind != TypeKind::Enum &&
                    (!modules || !modules->definitions.count(owner) || first != index - 2)) return false;
                key = owner + "." + name;
            }
        }
        else if (lookup.selected)
        {
            result.begin = lookup.selected->begin;
            result.end = lookup.selected->end;
            return true;
        }
        else if (index && tokens[index - 1].text == "import" && index + 2 < tokens.size() && tokens[index + 1].text == "as")
            key = tokens[index + 2].text;

        const auto& local = Navigation(length).definitions;
        const auto found = local.find(key);
        if (found != local.end()) result.begin = found->second;
        else
        {
            if (!modules) return false;
            const auto imported = modules->definitions.find(key);
            if (imported == modules->definitions.end()) return false;
            result.sourceName = imported->second.first.str();
            result.begin = imported->second.second;
            // import 파일명과 별칭은 해당 파일의 시작으로 이동한다.
            if (key.find('.') == std::string::npos) return true;
        }
        result.end = result.begin + name.size();
        return true;
    }

    bool Query(const std::string& source, std::size_t cursor, bool signatureHelp, StaticEditorContext& context,
        const StaticEditorInputs& inputs, std::size_t* memberBegin = nullptr, StaticEditorLocation* definition = nullptr)
    {
        if (cursor > source.size()) return false;
        const auto comment = std::upper_bound(comments.begin(), comments.end(), cursor,
            [](std::size_t pos, const std::pair<std::size_t, std::size_t>& range) { return pos < range.first; });
        if (comment != comments.begin() && cursor < (comment - 1)->second) return false;

        // 끝 토큰을 제외하고 커서 앞의 토큰 수를 찾는다. 식별자의 맨 끝도 입력 중인 이름에 속한다.
        const auto next = std::upper_bound(tokens.begin(), tokens.end() - 1, cursor,
            [](std::size_t pos, const Token& t) { return pos < t.end; });
        std::size_t end = static_cast<std::size_t>(next - tokens.begin());
        const Token* literal = nullptr;
        if (!signatureHelp)
        {
            if ((next->kind == TokenKind::String || next->kind == TokenKind::OpenString) && next->begin < cursor)
                literal = &*next;
            else if (end && tokens[end - 1].kind == TokenKind::OpenString && tokens[end - 1].end == cursor)
                literal = &tokens[--end];
            if (literal)
            {
                if (definition || !inputs.host || !end || tokens[end - 1].text != "(") return false;
                const auto begin = literal->begin + 1;
                // 미완성 문자열은 커서 뒤에 있는 코드까지 지우지 않는다.
                const auto finish = literal->kind == TokenKind::String ? literal->end - 1 : cursor;
                context.identifier = source.substr(begin, finish - begin);
                context.prefix = source.substr(begin, cursor - begin);
                cursor = literal->begin;
            }
            else
            {
                if (end && tokens[end - 1].end == cursor && tokens[end - 1].kind == TokenKind::Identifier) --end;
                const Token& at = tokens[end];
                if (at.kind == TokenKind::Identifier && at.begin <= cursor)
                {
                    context.identifier = at.text;
                    context.prefix = source.substr(at.begin, cursor - at.begin);
                }
            }
        }
        if (definition)
        {
            if (context.identifier.empty()) return false;
            cursor = tokens[end].begin;
        }
        const auto after = std::upper_bound(statements.begin(), statements.end(), cursor,
            [](std::size_t pos, const std::unique_ptr<Statement>& s) { return pos < s->token.begin; });
        const Statement* active = after == statements.begin() ? nullptr : (after - 1)->get();
        std::size_t first = end;
        if (signatureHelp)
        {
            // 바깥 호출의 괄호를 잃지 않도록 현재 최상위 문장의 시작까지만 거슬러 간다.
            const auto start = active ? active->token.begin : 0;
            while (first && tokens[first - 1].begin >= start) --first;
        }
        else
        {
            while (first && (tokens[first - 1].kind == TokenKind::Identifier || tokens[first - 1].text == ".")) --first;
            if (memberBegin && end && tokens[end - 1].text == "." && tokens[end - 1].end == cursor - context.prefix.size())
                *memberBegin = tokens[end - 1].end;
        }
        context.words.reserve(end - first);
        for (std::size_t i = first; i < end; ++i)
        {
            if (tokens[i].kind == TokenKind::Identifier || tokens[i].kind == TokenKind::Symbol)
                context.words.push_back(tokens[i].text);
            else context.words.emplace_back();
        }
        if (!definition && !literal) context.declarations = declarations;
        EditorVariableLookup lookup(source, cursor, types, context, first, imported, inputs, functions, definition != nullptr);
        lookup.insideString = literal != nullptr;
        for (const auto* s : globals)
        {
            if (s->token.begin > cursor) break;
            if (s != active) lookup.Visit(*s);
        }
        if (active) lookup.Visit(*active);
        if (literal) return context.eventName;
        if (definition) return ResolveDefinition(end, lookup, context, inputs.modules, *definition, source.size());
        if (signatureHelp) lookup.AddCallableSignatures();
        // 문서 캐시는 이름을 지웠다가 다시 입력하는 경우에도 쓸 수 있도록 전체 후보를 받는다.
        std::string prefix;
        if (memberBegin && *memberBegin != std::string::npos) prefix.swap(context.prefix);
        auto visible = inputs;
        if (!visible.modules && !localSymbols.members.empty()) visible.modules = &localSymbols;
        BuildEditorResults(types, lookup.receivers, lookup.Variables(), constructors, first, visible, signatureHelp, context);
        if (memberBegin && *memberBegin != std::string::npos) prefix.swap(context.prefix);
        return true;
    }
};
}

bool AnalyzeStaticEditor(const std::string& input, std::size_t cursor, const std::set<std::string>& predefinedTypes,
    bool signatureHelp, StaticEditorContext& context, const std::map<std::string, std::string>& importedResults,
    const StaticEditorInputs& inputs)
{
    context = StaticEditorContext();
    if (cursor > input.size()) return false;
    EditorSnapshot snapshot(input, inputs, predefinedTypes, importedResults);
    return snapshot.Query(input, cursor, signatureHelp, context, inputs);
}

struct StaticEditorDocument::State
{
    std::string source;
    std::int64_t version = 0;
    StaticEditorStats stats;
    std::unique_ptr<EditorSnapshot> tree;
    StaticEditorInputs environment;
    std::size_t hostBindings = 0, hostGlobals = 0;
    StaticEditorContext member;
    std::size_t begin = std::string::npos;

    void CheckEnvironment(const StaticEditorInputs& inputs)
    {
        const auto bindings = inputs.host ? inputs.host->Bindings().size() : 0;
        const auto globals = inputs.host ? inputs.host->Globals().size() : 0;
        if (environment.revision != inputs.revision || environment.host != inputs.host ||
            environment.scriptHost != inputs.scriptHost ||
            environment.modules != inputs.modules || environment.predefinedEnums != inputs.predefinedEnums ||
            hostBindings != bindings || hostGlobals != globals)
        {
            Clear();
            environment = inputs;
            hostBindings = bindings;
            hostGlobals = globals;
        }
    }
    EditorSnapshot& Snapshot(const StaticEditorInputs& inputs)
    {
        if (tree) ++stats.treeReuses;
        else
        {
            tree.reset(new EditorSnapshot(source, inputs, {}, {}));
            ++stats.fullParses;
        }
        return *tree;
    }
    void Filter(StaticEditorContext& context) const
    {
        context.hover.clear();
        auto& items = context.candidates;
        items.erase(std::remove_if(items.begin(), items.end(), [&](const StaticEditorItem& item) {
            if (item.name == context.identifier) context.hover = item.detail;
            return item.name.compare(0, context.prefix.size(), context.prefix) != 0;
        }), items.end());
    }
    void Clear()
    {
        tree.reset();
        member = StaticEditorContext();
        begin = std::string::npos;
    }
    bool UpdateMember(std::size_t from, std::size_t to, const std::string& text)
    {
        if (begin == std::string::npos || from < begin || to > begin + member.identifier.size()) return false;
        std::string name = member.identifier;
        name.replace(from - begin, to - from, text);
        if (!name.empty() && (!IdentifierStart(name.front()) || !std::all_of(name.begin(), name.end(), IdentifierPart) ||
            IsReserved(name))) return false;
        const auto end = begin + member.identifier.size();
        if (end < source.size() && std::string(";,)}\r\n").find(source[end]) == std::string::npos) return false;
        for (auto& d : member.declarations)
        {
            if (d.offset >= end) d.offset = d.offset - member.identifier.size() + name.size();
            if (d.declarationStart != std::string::npos && d.declarationStart >= end)
                d.declarationStart = d.declarationStart - member.identifier.size() + name.size();
        }
        member.identifier = std::move(name);
        return true;
    }
};

StaticEditorDocument::StaticEditorDocument() : state_(new State) {}
StaticEditorDocument::~StaticEditorDocument() = default;
void StaticEditorDocument::Open(std::string source, std::int64_t version)
{
    state_.reset(new State);
    state_->source = std::move(source);
    state_->version = version;
}
void StaticEditorDocument::Invalidate() { state_->Clear(); }
const std::string& StaticEditorDocument::Text() const { return state_->source; }
std::int64_t StaticEditorDocument::Version() const { return state_->version; }
StaticEditorStats StaticEditorDocument::Stats() const { return state_->stats; }

bool StaticEditorDocument::Change(std::size_t begin, std::size_t end, const std::string& text,
    std::int64_t version, bool* memberEdit)
{
    if (memberEdit) *memberEdit = false;
    State& s = *state_;
    if (version <= s.version || end < begin || end > s.source.size()) return false;
    for (auto offset : {begin, end})
        if (offset < s.source.size() && (s.source[offset] & 0xc0) == 0x80) return false;
    if (s.UpdateMember(begin, end, text))
    {
        s.tree.reset();
        if (memberEdit) *memberEdit = true;
    }
    else s.Clear();
    s.source.replace(begin, end - begin, text);
    s.version = version;
    return true;
}

bool StaticEditorDocument::Definition(std::size_t cursor, StaticEditorLocation& result, const StaticEditorInputs& inputs)
{
    State& s = *state_;
    result = StaticEditorLocation();
    if (cursor > s.source.size()) return false;
    s.CheckEnvironment(inputs);
    StaticEditorContext context;
    return s.Snapshot(inputs).Query(s.source, cursor, false, context, inputs, nullptr, &result);
}

const std::vector<StaticEditorSymbol>& StaticEditorDocument::DocumentSymbols(const StaticEditorInputs& inputs)
{
    state_->CheckEnvironment(inputs);
    return state_->Snapshot(inputs).Navigation(state_->source.size()).symbols;
}

bool StaticEditorDocument::Analyze(std::size_t cursor, bool signatureHelp, StaticEditorContext& context,
    const StaticEditorInputs& inputs)
{
    State& s = *state_;
    context = StaticEditorContext();
    if (cursor > s.source.size()) return false;
    s.CheckEnvironment(inputs);
    if (!signatureHelp && s.begin != std::string::npos && cursor >= s.begin &&
        cursor <= s.begin + s.member.identifier.size())
    {
        context = s.member;
        context.prefix = s.source.substr(s.begin, cursor - s.begin);
        s.Filter(context);
        ++s.stats.prefixReuses;
        return true;
    }
    std::size_t begin = std::string::npos;
    if (!s.Snapshot(inputs).Query(s.source, cursor, signatureHelp, context, inputs, &begin)) return false;
    if (begin != std::string::npos && !context.candidates.empty())
    {
        s.begin = begin;
        s.member = context;
        s.Filter(context);
    }
    return true;
}


}
