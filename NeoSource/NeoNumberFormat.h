#pragma once

#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <locale.h>
#ifdef __APPLE__
#include <xlocale.h>
#endif

namespace NeoScript
{
namespace round_trip_detail
{
// C 로캘은 한 번만 만들고 모든 작업 스레드에서 읽기 전용으로 공유한다.
struct NumericLocale
{
#ifdef _WIN32
    _locale_t handle = _create_locale(LC_ALL, "C");
    ~NumericLocale() { _free_locale(handle); }
#else
    locale_t handle = newlocale(LC_ALL_MASK, "C", nullptr);
    ~NumericLocale() { freelocale(handle); }
#endif
    NumericLocale() { if (!handle) throw std::bad_alloc(); }
    NumericLocale(const NumericLocale&) = delete;
    NumericLocale& operator=(const NumericLocale&) = delete;
};

inline const NumericLocale& ClassicLocale()
{
    static const NumericLocale locale;
    return locale;
}

#ifndef _WIN32
// POSIX에서 문자열을 읽을 때만 strtod에 C 로캘을 적용한다. 숫자 출력은 로캘을 사용하지 않는다.
struct ScopedClassicLocale
{
    locale_t previous = uselocale(ClassicLocale().handle);
    ~ScopedClassicLocale() { uselocale(previous); }
};
#endif
}

// NaN의 부호와 페이로드에 따라 C 런타임마다 다른 문자열을 내므로 출력 경로에서 표기를 통일한다.
template<std::size_t N>
inline bool FormatNonFiniteNumber(double value, char (&text)[N])
{
    static_assert(N >= sizeof("-inf"), "non-finite number buffer too small");
    if (std::isfinite(value)) return false;
    const char* spelling = std::isnan(value) ? "nan" : value < 0 ? "-inf" : "inf";
    std::memcpy(text, spelling, std::strlen(spelling) + 1);
    return true;
}

inline double ParseFloatText(const char* text)
{
#ifdef _WIN32
    return _strtod_l(text, nullptr, round_trip_detail::ClassicLocale().handle);
#else
    const round_trip_detail::ScopedClassicLocale scope;
    return std::strtod(text, nullptr);
#endif
}

// 숫자 리터럴과 int(text)·float(text)의 10진 변환 결과. 문자열 전체가 문법에 맞아야 하며 공백, 16진, inf·nan 철자는 받지 않는다.
enum class NumberTextStatus { Ok, Invalid, OutOfRange };

// 문법: [+-]숫자+. 부호 있는 64비트 범위를 벗어나면 OutOfRange다.
inline NumberTextStatus ParseIntTextStrict(const char* text, std::size_t size, std::int64_t& value)
{
    const bool negative = size != 0 && text[0] == '-';
    std::size_t at = size != 0 && (text[0] == '-' || text[0] == '+') ? 1 : 0;
    if (at == size) return NumberTextStatus::Invalid;
    for (std::size_t i = at; i < size; ++i)
        if (text[i] < '0' || text[i] > '9') return NumberTextStatus::Invalid;
    const std::uint64_t limit = negative ? 9223372036854775808ull : 9223372036854775807ull;
    std::uint64_t magnitude = 0;
    for (; at < size; ++at)
    {
        const std::uint64_t digit = static_cast<std::uint64_t>(text[at] - '0');
        if (magnitude > (limit - digit) / 10) return NumberTextStatus::OutOfRange;
        magnitude = magnitude * 10 + digit;
    }
    if (!negative) value = static_cast<std::int64_t>(magnitude);
    else value = magnitude == 0 ? 0 : -static_cast<std::int64_t>(magnitude - 1) - 1;
    return NumberTextStatus::Ok;
}

// 문법: [+-](숫자+[.숫자*] | .숫자+)[(e|E)[+-]숫자+]. 유한한 값으로 반올림되지 않으면 OutOfRange다.
// 컴파일러, 백엔드와 float(text)가 같은 C 로캘에서 한 번만 변환한다. 호스트의 소수점 기호와 무관하다.
// 아주 작은 값은 비정규수나 0으로 반올림돼도 유효하므로, 언더플로에도 설정되는 ERANGE로 거부하지 않는다.
// text[size]는 종료 문자여야 하며 성공했을 때만 value를 갱신한다.
inline NumberTextStatus ParseFloatTextStrict(const char* text, std::size_t size, double& value)
{
    std::size_t at = 0, digits = 0;
    if (at < size && (text[at] == '-' || text[at] == '+')) ++at;
    for (; at < size && text[at] >= '0' && text[at] <= '9'; ++at) ++digits;
    if (at < size && text[at] == '.')
        for (++at; at < size && text[at] >= '0' && text[at] <= '9'; ++at) ++digits;
    if (digits == 0) return NumberTextStatus::Invalid;
    if (at < size && (text[at] == 'e' || text[at] == 'E'))
    {
        ++at;
        if (at < size && (text[at] == '-' || text[at] == '+')) ++at;
        const std::size_t exponent = at;
        while (at < size && text[at] >= '0' && text[at] <= '9') ++at;
        if (at == exponent) return NumberTextStatus::Invalid;
    }
    if (at != size) return NumberTextStatus::Invalid;
    const double parsed = ParseFloatText(text);
    const double largest = (std::numeric_limits<double>::max)();
    if (parsed > largest || parsed < -largest) return NumberTextStatus::OutOfRange;
    value = parsed;
    return NumberTextStatus::Ok;
}

// binary64 최댓값의 부호·정수 309자리·점·소수 9자리·종료 문자를 모두 담는다.
static const std::size_t FixedNumberBufferSize = 384;

namespace number_format_detail
{
// 유한한 값의 절댓값을 가수 × 2^shift로 분해한다. 정규수는 생략된 최상위 1을 복원하고,
// 비정규수는 그 비트 없이 최하위 비트의 가중치를 2^-1074로 둔다. 부호는 -0에도 남긴다.
struct Binary64
{
    std::uint64_t significand;
    int shift;
    bool negative;

    explicit Binary64(double value)
    {
        static_assert(sizeof(double) == sizeof(std::uint64_t) && std::numeric_limits<double>::is_iec559,
            "Number formatting requires IEEE binary64");
        std::uint64_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        const int exponent = static_cast<int>((bits >> 52) & 0x7ffu);
        const std::uint64_t high = std::uint64_t(1) << 52;
        significand = (bits & (high - 1)) | (exponent ? high : 0);
        shift = exponent ? exponent - 1075 : -1074;
        negative = (bits >> 63) != 0;
    }
};

// 고정 소수점 출력의 최댓값은 (2^1024 - 2^971) × 10^9로 1054비트다.
// 유효숫자 출력은 아래의 Scale에서 이보다 작은 범위를 쓰므로 같은 저장소를 공유한다.
class Unsigned
{
    std::uint32_t words_[34];
    int count_;

    // 나눗셈이나 오른쪽 이동 후 값이 0이 된 상위 워드를 뺀다. 숫자 0도 한 워드는 유지한다.
    void Normalize() { while (count_ > 1 && words_[count_ - 1] == 0) --count_; }
    // 최하위 비트부터 0으로 센다. 보관된 범위보다 큰 위치의 비트는 0이다.
    bool Bit(unsigned bit) const
    { return bit / 32 < static_cast<unsigned>(count_) && ((words_[bit / 32] >> (bit % 32)) & 1u) != 0; }
    // [0, bit) 구간에 1이 있는지 검사한다. 반올림 경계와 정확히 같은 값인지 판별할 때 쓴다.
    bool Below(unsigned bit) const
    {
        const unsigned whole = bit / 32;
        for (unsigned i = 0; i < whole && i < static_cast<unsigned>(count_); ++i)
            if (words_[i] != 0) return true;
        return whole < static_cast<unsigned>(count_) && bit % 32 != 0 &&
            (words_[whole] & ((std::uint32_t(1) << (bit % 32)) - 1u)) != 0;
    }
    // 상위 워드부터 10^9으로 나눈 몫을 제자리에 쓰고, 하위 십진수 아홉 자리를 반환한다.
    std::uint32_t DivideBillion()
    {
        std::uint64_t remainder = 0;
        for (int i = count_ - 1; i >= 0; --i)
        {
            const std::uint64_t value = (remainder << 32) | words_[i];
            words_[i] = static_cast<std::uint32_t>(value / 1000000000u);
            remainder = value % 1000000000u;
        }
        Normalize();
        return static_cast<std::uint32_t>(remainder);
    }

public:
    explicit Unsigned(std::uint64_t value) : count_(value >> 32 ? 2 : 1)
    { words_[0] = static_cast<std::uint32_t>(value); words_[1] = static_cast<std::uint32_t>(value >> 32); }
    bool Zero() const { return count_ == 1 && words_[0] == 0; }
    // 한 워드 크기의 배수를 곱한다. 각 워드의 곱과 이전 자리의 올림은 64비트 안에 들어간다.
    void Multiply(std::uint32_t scale)
    {
        std::uint64_t carry = 0;
        for (int i = 0; i < count_; ++i)
        {
            const std::uint64_t value = std::uint64_t(words_[i]) * scale + carry;
            words_[i] = static_cast<std::uint32_t>(value);
            carry = value >> 32;
        }
        if (carry) { assert(count_ < 34); words_[count_++] = static_cast<std::uint32_t>(carry); }
    }
    // 2의 양의 지수를 적용한다. 아직 읽지 않은 워드를 덮지 않도록 상위 워드부터 채운다.
    void ShiftLeft(unsigned shift)
    {
        const int whole = static_cast<int>(shift / 32), bits = static_cast<int>(shift % 32);
        const int previous = count_;
        count_ += whole + (bits != 0 ? 1 : 0);
        assert(count_ <= 34);
        for (int i = count_ - 1; i >= 0; --i)
        {
            const int from = i - whole;
            std::uint32_t value = from >= 0 && from < previous ? words_[from] << bits : 0;
            if (bits && from > 0 && from - 1 < previous) value |= words_[from - 1] >> (32 - bits);
            words_[i] = value;
        }
        Normalize();
    }
    // 2의 음의 지수를 적용한다. 고정 소수점이면 여기서 가장 가까운 정수로 반올림한다.
    // 버리는 첫 비트가 1이고 나머지가 0인 정확한 중간값은 몫이 홀수일 때만 올린다.
    // 유효숫자 출력은 십진수에서 한 번만 반올림해야 하므로 여기서는 소수부의 유무만 돌려준다.
    bool ShiftRight(unsigned shift, bool round)
    {
        assert(shift != 0);
        const bool remainder = !round && Below(shift);
        const bool up = round && Bit(shift - 1) && (Below(shift - 1) || Bit(shift));
        const unsigned whole = shift / 32, bits = shift % 32;
        if (whole >= static_cast<unsigned>(count_)) { count_ = 1; words_[0] = 0; }
        else
        {
            const int previous = count_;
            count_ -= static_cast<int>(whole);
            for (int i = 0; i < count_; ++i)
            {
                const int from = i + static_cast<int>(whole);
                words_[i] = words_[from] >> bits;
                if (bits && from + 1 < previous) words_[i] |= words_[from + 1] << (32 - bits);
            }
            Normalize();
        }
        if (up)
        {
            int i = 0;
            while (i < count_ && ++words_[i] == 0) ++i;
            if (i == count_) { assert(count_ < 34); words_[count_++] = 1; }
        }
        return remainder;
    }

    // 가수에 10^places를 곱할 때 5^places와 2^places로 나눠 계산한다.
    // 5^13은 32비트에 들어가는 가장 큰 5의 거듭제곱이다. 2의 지수는 원래 지수와 합친다.
    // round가 false이면 정수부 아래에 버린 값이 있는지를 반환한다.
    bool Scale(int shift, unsigned places, bool round)
    {
        static const std::uint32_t powers[] = {
            1, 5, 25, 125, 625, 3125, 15625, 78125, 390625, 1953125, 9765625, 48828125, 244140625, 1220703125
        };
        shift += static_cast<int>(places);
        while (places >= 13) { Multiply(powers[13]); places -= 13; }
        if (places) Multiply(powers[places]);
        if (shift < 0) return ShiftRight(static_cast<unsigned>(-shift), round);
        if (shift > 0) ShiftLeft(static_cast<unsigned>(shift));
        return false;
    }

    // 정수가 96비트를 넘으면 10^9씩 나눠 하위 자리를 생략한다. 마지막 나눗셈 뒤에도
    // 2^96 / 10^9 이상의 값이 남아 최대 유효숫자 17자리와 반올림 판정 자리를 확보한다.
    // 생략한 자릿수는 지수 계산에, 0이 아닌 나머지는 정확한 중간값 판정에 반영한다.
    int TrimForSignificantDigits(bool& remainder)
    {
        int removed = 0;
        while (count_ > 3)
        {
            if (DivideBillion() != 0) remainder = true;
            removed += 9;
        }
        return removed;
    }

    // 정수를 소모하며 십진수 자릿수만 기록한다. 맨 앞 묶음 외에는 0을 채워 아홉 자리로 맞춘다.
    // 부호, 소수점, 지수와 종료 문자는 호출자가 붙인다.
    std::size_t Decimal(char* output)
    {
        std::uint32_t chunks[36];
        int count = 0;
        do { assert(count < 36); chunks[count++] = DivideBillion(); } while (!Zero());
        char reversed[10];
        int digits = 0;
        std::uint32_t leading = chunks[--count];
        do { reversed[digits++] = static_cast<char>('0' + leading % 10); leading /= 10; } while (leading);
        char* cursor = output;
        while (digits) *cursor++ = reversed[--digits];
        while (count)
        {
            const std::uint32_t chunk = chunks[--count];
            for (std::uint32_t divisor = 100000000; divisor != 0; divisor /= 10)
                *cursor++ = static_cast<char>('0' + (chunk / divisor) % 10);
        }
        return static_cast<std::size_t>(cursor - output);
    }
};

// 유효숫자 바로 다음 자리가 5이면 그 뒤에 0이 아닌 값이 있는지 확인한다.
// 이진 소수부나 생략한 십진수도 나머지에 포함한다. 정확히 절반일 때만 짝수 쪽을 택한다.
// 999999.5처럼 올림이 맨 앞까지 이어지면 첫 자리를 1로 바꾸고 십진 지수도 올린다.
inline int RoundDigits(char* digits, int length, int precision, bool remainder, int& exponent)
{
    assert(length > precision);
    if (digits[precision] == '5')
    {
        for (int i = precision + 1; i < length; ++i)
            if (digits[i] != '0') remainder = true;
    }
    if (digits[precision] > '5' ||
        (digits[precision] == '5' && (remainder || (digits[precision - 1] - '0') % 2 != 0)))
    {
        int i = precision - 1;
        while (i >= 0 && digits[i] == '9') digits[i--] = '0';
        if (i < 0) { digits[0] = '1'; ++exponent; }
        else ++digits[i];
    }
    // %g처럼 불필요한 끝자리 0을 지운다. 정수부에 필요한 0은 출력 때 지수를 보고 채운다.
    while (precision > 1 && digits[precision - 1] == '0') --precision;
    return precision;
}

// 첫 자리가 10^exponent 자리에 오는 숫자를 쓴다. 지수 표기에서는 맨 앞 한 자리 뒤에
// 소수점을 두고, 지수 부호와 적어도 두 자리의 지수를 붙인다. 일반 표기에서는
// 소수점이 첫 숫자보다 앞에 오거나 마지막 숫자보다 뒤에 올 때 필요한 0을 채운다.
inline void WriteDigits(char* out, const char* digits, int count, int exponent, bool scientific)
{
    const int point = scientific ? 1 : exponent + 1;
    if (point <= 0) *out++ = '0';
    for (int i = (point < 0 ? point : 0); i < count || i < point; ++i)
    {
        if (i == point) *out++ = '.';
        *out++ = i < 0 || i >= count ? '0' : digits[i];
    }
    if (scientific)
    {
        *out++ = 'e';
        *out++ = exponent < 0 ? '-' : '+';
        if (exponent < 0) exponent = -exponent;
        if (exponent >= 100) *out++ = static_cast<char>('0' + exponent / 100);
        *out++ = static_cast<char>('0' + exponent / 10 % 10);
        *out++ = static_cast<char>('0' + exponent % 10);
    }
    *out = '\0';
}

// %g의 유효숫자와 표기 전환 규칙을 정수 연산만으로 구현한다. 표시용은 6자리,
// 저장용은 17자리다. 호스트의 로캘이나 부동소수점 반올림 설정을 읽거나 바꾸지 않는다.
inline void FormatGeneral(double value, char* out, int precision)
{
    assert(precision == 6 || precision == 17);
    const Binary64 number(value);
    if (number.negative) *out++ = '-';
    if (!number.significand) { *out++ = '0'; *out = '\0'; return; }

    // 절댓값이 2^order 이상임을 이용해 필요한 십진 이동량을 정한다. 비정규수는 가장
    // 작은 값인 2^-1074를 하한으로 쓴다. log10(2)를 30103/100000으로 근사할 때
    // 정수 나눗셈까지 포함한 오차가 두 자리 미만이므로 두 자리를 더 확보한다.
    // 실제 지수는 변환된 자릿수로 정한다. 최대 이동량은 342자리로 가수 × 5^342는 848비트 이하다.
    const int order = number.shift == -1074 ? -1074 : number.shift + 52;
    int places = precision + 2 - order * 30103 / 100000;
    if (places < 0) places = 0;
    Unsigned integer(number.significand);
    bool remainder = integer.Scale(number.shift, static_cast<unsigned>(places), false);
    places -= integer.TrimForSignificantDigits(remainder);
    char digits[29]; // 96비트 정수의 최대 십진 자릿수
    const int length = static_cast<int>(integer.Decimal(digits));
    int exponent = length - places - 1;
    const int count = RoundDigits(digits, length, precision, remainder, exponent);

    // 반올림으로 경계를 넘을 수 있으므로 표기 방법은 마지막에 정한다.
    WriteDigits(out, digits, count, exponent, exponent < -4 || exponent >= precision);
}
}

// print, string, 문자열 연결과 디버거가 같은 소수점과 유효숫자 6자리를 사용한다.
// 가장 긴 형태는 부호와 지수를 포함한 -1.23456e-308이다.
template<std::size_t N>
inline void FormatDisplayNumber(double value, char (&text)[N])
{
    static_assert(N >= sizeof("-1.23456e-308"), "display number buffer too small");
    if (!FormatNonFiniteNumber(value, text)) number_format_detail::FormatGeneral(value, text, 6);
}

// math.tostr는 유한한 binary64 값을 다시 읽어 같은 비트를 얻을 수 있게 17자리까지 쓴다.
// 일반 표시와 마찬가지로 음의 0은 -0으로 유지하며 무한대와 NaN은 공통 표기를 쓴다.
inline void FormatRoundTripNumber(double value, char (&text)[64])
{
    if (!FormatNonFiniteNumber(value, text)) number_format_detail::FormatGeneral(value, text, 17);
}

// 유한한 값만 변환한다. NaN·무한대는 false를 돌려 호출자가 기존 string() 표기를 재사용하게 한다.
// 부동소수 연산·로케일 API 없이 정수로 계산하므로 스레드의 반올림 모드와 FTZ 설정도 결과에 영향을 주지 않는다.
inline bool FormatFixedNumber(double value, unsigned decimals, char (&output)[FixedNumberBufferSize])
{
    assert(decimals <= 9);
    if (!std::isfinite(value)) return false;
    const number_format_detail::Binary64 number(value);
    number_format_detail::Unsigned integer(number.significand);
    integer.Scale(number.shift, decimals, true);
    const bool negative = number.negative && !integer.Zero();
    char* digits = output + (negative ? 1 : 0);
    const std::size_t length = integer.Decimal(digits);
    std::size_t size = length;
    if (decimals)
    {
        if (length <= decimals)
        {
            const std::size_t zeros = decimals - length;
            std::memmove(digits + 2 + zeros, digits, length);
            digits[0] = '0'; digits[1] = '.';
            std::memset(digits + 2, '0', zeros);
            size = 2 + decimals;
        }
        else
        {
            const std::size_t whole = length - decimals;
            std::memmove(digits + whole + 1, digits + whole, decimals);
            digits[whole] = '.';
            size = length + 1;
        }
    }
    if (negative) output[0] = '-';
    digits[size] = '\0';
    return true;
}
}
