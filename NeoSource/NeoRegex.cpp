#include "NeoRegex.h"
#define PCRE2_STATIC 1
#define PCRE2_CODE_UNIT_WIDTH 8
#include "../ThirdParty/pcre2/pcre2.h"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <list>
#include <stdexcept>

namespace NeoScript {
namespace {
const size_t TextLimit = 8 * 1024 * 1024;
const size_t CacheLimit = 2 * 1024 * 1024;
// 백트래킹 한도이자 작업 예산의 기본값. 예산은 입력 길이에 비례해 늘어난다.
const uint32_t WorkLimit = 1000000;
const uint64_t WorkPerByte = 32;
struct CodeFree { void operator()(pcre2_code* p) const { pcre2_code_free(p); } };
struct CompileFree { void operator()(pcre2_compile_context* p) const { pcre2_compile_context_free(p); } };
struct MatchFree { void operator()(pcre2_match_context* p) const { pcre2_match_context_free(p); } };
struct DataFree { void operator()(pcre2_match_data* p) const { pcre2_match_data_free(p); } };
typedef std::unique_ptr<pcre2_code, CodeFree> Code;

// 인라인 옵션 중 줄 주석에 영향을 주는 x만 추적한다. (?x)는 현재 그룹을 바꾸고 (?x:...)는 새 그룹이다.
bool ReadInlineOptions(const std::string& pattern, size_t& pos, bool& comments)
{
    if (pos == pattern.size() || pattern[pos] != '?') return false;
    bool set = true, enabled = comments;
    for (size_t i = pos + 1; i < pattern.size(); ++i)
    {
        const char flag = pattern[i];
        if (flag == ':' || flag == ')')
        {
            comments = enabled;
            pos = i + 1;
            return flag == ')';
        }
        if (flag == '^') enabled = false;
        else if (flag == '-') set = false;
        else if (flag == 'x') enabled = set;
        else if (!std::isalpha(static_cast<unsigned char>(flag))) break;
    }
    return false;
}

// 패턴 앞의 지시문만 읽는다. (*UCP)는 문자 클래스의 뜻을 바꾸고, 줄바꿈 설정은
// 확장 모드의 # 주석이 끝나는 위치를 정한다. 인용 구간에 적힌 지시문은 무시한다.
uint32_t ReadPatternDirectives(const std::string& pattern, bool& unicodeProperties)
{
    uint32_t newline = PCRE2_NEWLINE_LF;
    for (size_t i = 0; pattern.compare(i, 2, "(*") == 0; )
    {
        const size_t end = pattern.find(')', i + 2);
        if (end == std::string::npos) break;
        const size_t length = end - i - 2;
        if (pattern.compare(i + 2, length, "UCP") == 0) unicodeProperties = true;
        else if (pattern.compare(i + 2, length, "CR") == 0) newline = PCRE2_NEWLINE_CR;
        else if (pattern.compare(i + 2, length, "LF") == 0) newline = PCRE2_NEWLINE_LF;
        else if (pattern.compare(i + 2, length, "CRLF") == 0) newline = PCRE2_NEWLINE_CRLF;
        else if (pattern.compare(i + 2, length, "ANY") == 0) newline = PCRE2_NEWLINE_ANY;
        else if (pattern.compare(i + 2, length, "ANYCRLF") == 0) newline = PCRE2_NEWLINE_ANYCRLF;
        else if (pattern.compare(i + 2, length, "NUL") == 0) newline = PCRE2_NEWLINE_NUL;
        i = end + 1;
    }
    return newline;
}

size_t CommentEnd(const std::string& pattern, size_t pos, uint32_t newline)
{
    switch (newline)
    {
    case PCRE2_NEWLINE_CR: return pattern.find('\r', pos);
    case PCRE2_NEWLINE_LF: return pattern.find('\n', pos);
    case PCRE2_NEWLINE_CRLF: return pattern.find("\r\n", pos);
    case PCRE2_NEWLINE_ANY:
        for (size_t i = pos; i < pattern.size(); ++i)
            if ((pattern[i] >= '\n' && pattern[i] <= '\r') || pattern.compare(i, 2, "\xC2\x85") == 0 ||
                pattern.compare(i, 3, "\xE2\x80\xA8") == 0 || pattern.compare(i, 3, "\xE2\x80\xA9") == 0)
                return i;
        return std::string::npos;
    case PCRE2_NEWLINE_ANYCRLF: return pattern.find_first_of("\r\n", pos);
    default: return pattern.find('\0', pos);
    }
}

// PCRE2 기본 문법의 \x{...}와 기존 \uHHHH를 한 패턴에서 함께 쓴다.
// 바꿀 이스케이프가 없으면 원본을 그대로 컴파일하며, 인용한 구간과 이스케이프된 역슬래시는 건드리지 않는다.
std::string PreparePattern(const std::string& pattern, bool& disableAutoPossess)
{
    std::string expanded;
    if (pattern.find('\\') == std::string::npos) return expanded;
    // 주석 안의 \Q는 인용을 시작하지 않는다. (?x) 옵션은 그룹을 나가면 이전 값으로 돌아간다.
    const bool hasComments = pattern.find('#') != std::string::npos;
    bool unicodeProperties = false, asciiSpaceClass = false, unicodeSpaceClass = false;
    const uint32_t newline = ReadPatternDirectives(pattern, unicodeProperties);
    std::vector<bool> extended;
    bool comments = false;
    size_t classStart = std::string::npos;
    size_t copied = 0;
    for (size_t i = 0; i < pattern.size(); )
    {
        if (!hasComments)
        {
            i = pattern.find('\\', i);
            if (i == std::string::npos) break;
        }
        else if (pattern[i] != '\\')
        {
            const char c = pattern[i++];
            if (classStart != std::string::npos)
            {
                // [[:alpha:]#]에서 안쪽 ]는 문자 클래스 전체를 닫지 않는다.
                if (c == '[' && i < pattern.size() && pattern[i] == ':')
                {
                    size_t end = i + 1;
                    if (end < pattern.size() && pattern[end] == '^') ++end;
                    while (end < pattern.size() && std::isalpha(static_cast<unsigned char>(pattern[end]))) ++end;
                    if (pattern.compare(end, 2, ":]") == 0) i = end + 2;
                }
                else if (c == ']' && i - 1 > classStart) classStart = std::string::npos;
            }
            else if (c == '[') classStart = i + (i < pattern.size() && pattern[i] == '^' ? 1 : 0);
            else if (c == '#' && comments) i = CommentEnd(pattern, i, newline);
            else if (c == '(' && pattern.compare(i, 2, "?#") == 0)
            {
                i = pattern.find(')', i + 2);
                if (i != std::string::npos) ++i;
            }
            else if (c == '(')
            {
                const bool outer = comments;
                if (!ReadInlineOptions(pattern, i, comments)) extended.push_back(outer);
            }
            else if (c == ')' && !extended.empty())
            {
                comments = extended.back();
                extended.pop_back();
            }
            continue;
        }
        if (i + 1 == pattern.size()) break;
        const char escape = pattern[i + 1];
        if (escape == 'Q')
        {
            const size_t end = pattern.find("\\E", i + 2);
            if (end == std::string::npos) break;
            i = end + 2;
            continue;
        }
        if (escape == 'p' || escape == 'P') unicodeProperties = true;
        if (escape == 's' || escape == 'S') asciiSpaceClass = true;
        if (escape == 'h' || escape == 'v' || escape == 'R') unicodeSpaceClass = true;
        if (escape == 'u' && pattern.size() - i >= 6 &&
            std::all_of(pattern.begin() + i + 2, pattern.begin() + i + 6,
                [](unsigned char c) { return std::isxdigit(c) != 0; }))
        {
            expanded.append(pattern, copied, i - copied);
            expanded.append("\\x{").append(pattern, i + 2, 4).push_back('}');
            i += 6;
            copied = i;
        }
        // \c 다음 문자는 역슬래시여도 제어 문자 표기의 일부다.
        else i += escape == 'c' ? 3 : 2;
    }
    // PCRE2 10.50은 겹치는 유니코드 속성이나 ASCII 기준 \s·\S와 \h·\v·\R을 서로
    // 배타적이라고 볼 수 있다. 해당 패턴만 자동 소유 반복을 막아 뒤 항목에 문자를
    // 돌려줄 수 있게 한다. 직접 지정한 ++ 등의 소유 반복은 그대로 적용된다.
    disableAutoPossess = unicodeProperties || (asciiSpaceClass && unicodeSpaceClass);
    if (copied) expanded.append(pattern, copied, std::string::npos);
    return expanded;
}

// 매칭 예산. 콜아웃마다 1단위, 직전 콜아웃 위치에서 전진한 입력 바이트마다 1단위를 쓴다.
// 소유·탐욕 반복은 콜아웃 없이 입력을 삼키므로 전진량을 다음 콜아웃에서 과금한다.
// 뒤로 돌아간 뒤 같은 구간을 다시 읽어도 전진이므로 다시 과금되고(전방 탐색 반복 등),
// 시작 위치가 바뀌면 그 위치부터 센다. 시작 위치마다 끝까지 훑는 제곱 시간도 이렇게 걸린다.
struct WorkBudget
{
    uint64_t remaining;
    PCRE2_SIZE startMatch;
    PCRE2_SIZE lastPosition;
    const std::string* pattern;
};

// 역참조(, \g{n}, \k<name>, (?P=name))는 콜아웃 없이 캡처 길이만큼 비교하고, 실패하면 위치도
// 전진하지 않는다. 다음 항목이 역참조이면 그 비교 비용의 상한인 가장 긴 캡처 길이를 미리 과금한다.
bool NextItemIsBackReference(const std::string& pattern, PCRE2_SIZE position, PCRE2_SIZE length)
{
    if (length < 2 || position > pattern.size() || length > pattern.size() - position) return false;
    const char* item = pattern.data() + position;
    if (item[0] == '\\') return (item[1] >= '1' && item[1] <= '9') || item[1] == 'g' || item[1] == 'k';
    return length >= 4 && item[0] == '(' && item[1] == '?' && item[2] == 'P' && item[3] == '=';
}

uint64_t LongestCapture(const pcre2_callout_block* block)
{
    uint64_t longest = 0;
    for (uint32_t i = 1; i < block->capture_top; ++i)
    {
        const PCRE2_SIZE begin = block->offset_vector[i * 2], end = block->offset_vector[i * 2 + 1];
        if (begin != PCRE2_UNSET && end != PCRE2_UNSET && end > begin && end - begin > longest) longest = end - begin;
    }
    return longest;
}

int CountWork(pcre2_callout_block* block, void* data)
{
    WorkBudget& budget = *static_cast<WorkBudget*>(data);
    if (block->start_match != budget.startMatch)
    {
        budget.startMatch = block->start_match;
        budget.lastPosition = block->start_match;
    }
    uint64_t cost = 1;
    if (block->current_position > budget.lastPosition)
        cost += block->current_position - budget.lastPosition;
    budget.lastPosition = block->current_position;
    if (NextItemIsBackReference(*budget.pattern, block->pattern_position, block->next_item_length))
        cost += LongestCapture(block);
    if (budget.remaining < cost)
    {
        budget.remaining = 0;
        return PCRE2_ERROR_CALLOUT;
    }
    budget.remaining -= cost;
    return 0;
}

// PCRE2 한도 오류를 종류별로 알린다. (*LIMIT_DEPTH=...) 같은 패턴 내 지시로도 깊이 한도에 걸릴 수 있다.
const char* LimitMessage(int status)
{
    if (status == PCRE2_ERROR_CALLOUT) return "regular expression work limit exceeded";
    if (status == PCRE2_ERROR_MATCHLIMIT) return "regular expression backtracking limit exceeded";
    if (status == PCRE2_ERROR_DEPTHLIMIT) return "regular expression depth limit exceeded";
    if (status == PCRE2_ERROR_HEAPLIMIT) return "regular expression memory limit exceeded";
    if (status <= PCRE2_ERROR_UTF8_ERR1 && status >= PCRE2_ERROR_UTF8_ERR21) return "regular expression subject is not valid UTF-8";
    return "regular expression matching failed";
}

void Append(std::string& output, const std::string& input, size_t offset, size_t size)
{
    if (size > TextLimit - output.size())
        throw std::runtime_error("regular expression output exceeds limit");
    output.append(input, offset, size);
}

void Replace(std::string& output, const std::string& format, const std::string& input,
    PCRE2_SIZE* offsets, size_t groups, uint64_t& remaining)
{
    for (size_t i = 0; i < format.size(); ++i)
    {
        if (remaining == 0) throw std::runtime_error("regular expression work limit exceeded");
        --remaining;
        if (format[i] != '$' || i + 1 == format.size()) { Append(output, format, i, 1); continue; }
        const char c = format[i + 1];
        if (c == '$') { Append(output, format, ++i, 1); continue; }
        if (c == '`') { Append(output, input, 0, offsets[0]); ++i; continue; }
        if (c == '\'') { Append(output, input, offsets[1], input.size() - offsets[1]); ++i; continue; }
        size_t group = 0;
        if (c != '&')
        {
            if (c < '0' || c > '9') { Append(output, format, i, 1); continue; }
            group = static_cast<size_t>(c - '0');
            if (i + 2 < format.size() && format[i + 2] >= '0' && format[i + 2] <= '9')
            {
                group = group * 10 + static_cast<size_t>(format[i + 2] - '0');
                ++i;
            }
        }
        ++i;
        if (group < groups && offsets[group * 2] != PCRE2_UNSET)
            Append(output, input, offsets[group * 2], offsets[group * 2 + 1] - offsets[group * 2]);
    }
}
}

struct RegexEngine::Impl {
    struct Compiled {
        Code code;
        std::string expanded;
        const std::string& Source(const std::string& original) const
        {
            return expanded.empty() ? original : expanded;
        }
    };
    struct Entry {
        std::string pattern;
        bool ignoreCase;
        Compiled compiled;
        size_t bytes;
    };
    std::list<Entry> cache;
    size_t bytes = 0;

    const Compiled& Compile(const std::string& pattern, bool ignoreCase, Compiled& pending)
    {
        for (auto i = cache.begin(); i != cache.end(); ++i)
            if (i->ignoreCase == ignoreCase && i->pattern == pattern)
            {
                cache.splice(cache.begin(), cache, i);
                return cache.front().compiled;
            }
        std::unique_ptr<pcre2_compile_context, CompileFree> context(pcre2_compile_context_create(nullptr));
        if (!context) throw std::bad_alloc();
        pcre2_set_parens_nest_limit(context.get(), 128);
        pcre2_set_max_pattern_compiled_length(context.get(), 1024 * 1024);
        int error = 0;
        PCRE2_SIZE offset = 0;
        // (*COMMIT)·(*SKIP) 같은 제어 구문은 시작 최적화가 시도를 건너뛰면 의미가 달라진다.
        // 그런 패턴만 최적화를 끄고, 일반 패턴은 첫 문자·필수 문자·최소 길이 최적화를 그대로 쓴다.
        const bool controlVerbs = pattern.find("(*") != std::string::npos;
        bool disableAutoPossess = false;
        pending.expanded = PreparePattern(pattern, disableAutoPossess);
        // 패턴과 대상은 UTF-8 코드 포인트 단위로 해석한다. \C 는 코드 포인트를 바이트로 쪼갤 수 있어 막는다.
        // \d·\w·\s·\b 는 ASCII 기준이며, 패턴 앞의 (*UCP) 로만 유니코드 속성 기준으로 바꾼다.
        const uint32_t options = PCRE2_MATCH_UNSET_BACKREF | PCRE2_DOLLAR_ENDONLY |
            PCRE2_UTF | PCRE2_NEVER_BACKSLASH_C | PCRE2_AUTO_CALLOUT |
            (disableAutoPossess ? PCRE2_NO_AUTO_POSSESS : 0) |
            (controlVerbs ? PCRE2_NO_START_OPTIMIZE : 0) | (ignoreCase ? PCRE2_CASELESS : 0);
        const std::string& source = pending.Source(pattern);
        pending.code.reset(pcre2_compile(reinterpret_cast<PCRE2_SPTR>(source.data()), source.size(), options,
            &error, &offset, context.get()));
        if (!pending.code)
        {
            PCRE2_UCHAR message[256] = {};
            pcre2_get_error_message(error, message, sizeof(message));
            throw std::runtime_error(std::string("invalid regular expression: ") +
                reinterpret_cast<const char*>(message));
        }
        PCRE2_SIZE compiledBytes = 0;
        pcre2_pattern_info(pending.code.get(), PCRE2_INFO_SIZE, &compiledBytes);
        const size_t retained = compiledBytes + pattern.size() + pending.expanded.size();
        if (retained > CacheLimit) return pending;
        while (!cache.empty() && (cache.size() >= 16 || bytes + retained > CacheLimit))
        {
            bytes -= cache.back().bytes;
            cache.pop_back();
        }
        cache.push_front(Entry{pattern, ignoreCase, std::move(pending), retained});
        bytes += retained;
        return cache.front().compiled;
    }
};

RegexEngine::RegexEngine() {}
RegexEngine::~RegexEngine() {}

RegexResult RegexEngine::Run(const std::string& subject, const std::string& pattern,
    const std::string& replacement, int operation, bool ignoreCase)
{
    if (subject.size() > TextLimit || replacement.size() > TextLimit)
        throw std::runtime_error("regular expression input exceeds limit");
    if (!_impl) _impl.reset(new Impl());
    Impl::Compiled pending;
    const auto& compiled = _impl->Compile(pattern, ignoreCase, pending);
    pcre2_code* code = compiled.code.get();
    std::unique_ptr<pcre2_match_context, MatchFree> context(pcre2_match_context_create(nullptr));
    std::unique_ptr<pcre2_match_data, DataFree> data(pcre2_match_data_create_from_pattern(code, nullptr));
    if (!context || !data) throw std::bad_alloc();
    // PCRE2가 돌려주는 역참조 위치는 이스케이프를 바꾼 뒤의 패턴 기준이다.
    WorkBudget budget = { WorkLimit + WorkPerByte * static_cast<uint64_t>(subject.size()),
        static_cast<PCRE2_SIZE>(-1), 0, &compiled.Source(pattern) };
    pcre2_set_callout(context.get(), CountWork, &budget);
    pcre2_set_match_limit(context.get(), WorkLimit);
    // 매칭 프레임은 힙에 쌓이므로 깊이는 힙 한도가 묶는다. 고정 깊이 한도는 반복 그룹의
    // 반복 횟수까지 제한해 평범한 패턴을 깨뜨리므로 두지 않는다.
    pcre2_set_heap_limit(context.get(), 8192);
    RegexResult result;
    size_t search = 0, copied = 0;
    uint32_t newline = 0;
    if (operation == 2) pcre2_pattern_info(code, PCRE2_INFO_NEWLINE, &newline);
    const bool crlf = newline == PCRE2_NEWLINE_CRLF || newline == PCRE2_NEWLINE_ANYCRLF || newline == PCRE2_NEWLINE_ANY;
    bool retryNonempty = false;
    // 첫 호출이 대상 전체의 UTF-8 유효성을 검사한다. 그 뒤 호출은 검사를 생략해 치환 횟수만큼
    // 남은 대상을 다시 훑지 않는다. 시작 위치는 항상 코드 포인트 경계에 둔다.
    bool validated = false;
    for (;;)
    {
        if (budget.remaining == 0) throw std::runtime_error("regular expression work limit exceeded");
        --budget.remaining;
        uint32_t options = operation == 0 ? PCRE2_ANCHORED | PCRE2_ENDANCHORED : 0;
        if (retryNonempty) options |= PCRE2_NOTEMPTY_ATSTART | PCRE2_ANCHORED;
        if (validated) options |= PCRE2_NO_UTF_CHECK;
        const int status = pcre2_match(code, reinterpret_cast<PCRE2_SPTR>(subject.data()),
            subject.size(), search, options, data.get(), context.get());
        validated = true;
        if (status == PCRE2_ERROR_NOMATCH)
        {
            if (retryNonempty && search < subject.size())
            {
                ++search;
                if (crlf && subject[search - 1] == '\r' && search < subject.size() && subject[search] == '\n') ++search;
                // 빈 일치 뒤에는 코드 포인트 하나를 통째로 건너뛴다.
                while (search < subject.size() && (static_cast<unsigned char>(subject[search]) & 0xC0) == 0x80) ++search;
                retryNonempty = false;
                continue;
            }
            break;
        }
        if (status < 0) throw std::runtime_error(LimitMessage(status));
        result.matched = true;
        PCRE2_SIZE* offsets = pcre2_get_ovector_pointer(data.get());
        const size_t groups = pcre2_get_ovector_count(data.get());
        if (operation == 0) return result;
        if (operation == 1)
        {
            size_t captured = 0;
            for (size_t i = 0; i < groups; ++i)
            {
                const size_t length = offsets[i * 2] == PCRE2_UNSET ? 0 : offsets[i * 2 + 1] - offsets[i * 2];
                if (length > TextLimit - captured) throw std::runtime_error("regular expression capture output exceeds limit");
                captured += length;
                result.captures.push_back(length ? subject.substr(offsets[i * 2], length) : std::string());
            }
            return result;
        }
        Append(result.text, subject, copied, offsets[0] - copied);
        Replace(result.text, replacement, subject, offsets, groups, budget.remaining);
        copied = offsets[1];
        search = copied;
        retryNonempty = offsets[0] == offsets[1];
        if (retryNonempty && search == subject.size()) break;
    }
    if (operation == 2) Append(result.text, subject, copied, subject.size() - copied);
    return result;
}
}
