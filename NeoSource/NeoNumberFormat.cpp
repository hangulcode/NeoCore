#include "NeoNumberFormat.h"
#include <string>
#include "../ThirdParty/yyjson/yyjson.h"

namespace NeoScript
{
// 문법: [+-](숫자+[.숫자*] | .숫자+)[(e|E)[+-]숫자+].
// 리터럴과 문자열 변환 모두 입력 전체를 먼저 검사한다. 뒤에 문자가 붙은 수와
// 잘못된 지수는 앞부분의 크기와 관계없이 범위 초과가 아닌 문법 오류다.
NumberTextStatus ParseFloatTextStrict(const char* text, std::size_t size, double& value)
{
    const bool negative = size != 0 && text[0] == '-';
    const std::size_t begin = size != 0 && (negative || text[0] == '+') ? 1 : 0;
    std::size_t at = begin;
    while (at < size && text[at] >= '0' && text[at] <= '9') ++at;
    const std::size_t integerEnd = at;
    bool trailingPoint = false;
    if (at < size && text[at] == '.')
    {
        const std::size_t fraction = ++at;
        while (at < size && text[at] >= '0' && text[at] <= '9') ++at;
        trailingPoint = at == fraction;
        if (integerEnd == begin && trailingPoint) return NumberTextStatus::Invalid;
    }
    else if (integerEnd == begin) return NumberTextStatus::Invalid;
    if (at < size && (text[at] == 'e' || text[at] == 'E'))
    {
        ++at;
        if (at < size && (text[at] == '-' || text[at] == '+')) ++at;
        const std::size_t exponent = at;
        while (at < size && text[at] >= '0' && text[at] <= '9') ++at;
        if (at == exponent) return NumberTextStatus::Invalid;
    }
    if (at != size) return NumberTextStatus::Invalid;

    // yyjson에 표준 JSON 숫자만 넘긴다. 정수부의 불필요한 0은 복사 없이 건너뛴다.
    // 소수점 한쪽이 빈 경우에만 .5를 0.5로, 1.e2를 1.0e2로 맞춘다.
    // 확장 문법을 켜지 않아도 긴 가수와 지수를 일반 JSON과 같은 경로로 처리할 수 있다.
    std::size_t first = begin;
    while (first + 1 < integerEnd && text[first] == '0') ++first;
    const char* magnitude = text + first;
    std::size_t length = size - first;
    std::string normalized;
    if (integerEnd == begin || trailingPoint)
    {
        const std::size_t insert = trailingPoint ? integerEnd + 1 : begin;
        normalized.reserve(length + 1);
        normalized.append(magnitude, insert - first);
        normalized.push_back('0');
        normalized.append(text + insert, size - insert);
        magnitude = normalized.c_str();
        length = normalized.size();
    }

    // JSON과 같은 변환기로 한 번만 반올림한다. 정수 0에는 부호가 없으므로
    // 마지막에 부호를 적용해 -0과 음수의 언더플로를 모두 보존한다.
    yyjson_val number;
    const char* end = yyjson_read_number(magnitude, &number, 0, nullptr, nullptr);
    if (!end) return NumberTextStatus::OutOfRange;
    if (end != magnitude + length) return NumberTextStatus::Invalid;
    const double parsed = yyjson_get_num(&number);
    value = negative ? -parsed : parsed;
    return NumberTextStatus::Ok;
}
}
