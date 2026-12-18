#pragma once

#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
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
// POSIX snprintf에는 로캘 인수가 없다. 변환하는 스레드에만 적용하고 호스트의 로캘을 복원한다.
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

template<std::size_t N>
inline void FormatDisplayNumber(double value, char (&text)[N])
{
    if (!FormatNonFiniteNumber(value, text))
        std::snprintf(text, N, "%g", value);
}

inline void FormatRoundTripNumber(double value, char (&text)[64])
{
    if (FormatNonFiniteNumber(value, text)) return;
#ifdef _WIN32
    _sprintf_s_l(text, sizeof(text), "%.17g", round_trip_detail::ClassicLocale().handle, value);
#else
    const round_trip_detail::ScopedClassicLocale scope;
    std::snprintf(text, sizeof(text), "%.17g", value);
#endif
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

// int(text)·float(text)의 판정. 문자열 전체가 문법에 맞아야 하며 공백, 16진, inf·nan 철자는 받지 않는다.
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
// text[size]는 종료 문자여야 한다. 0으로 반올림되는 작은 값은 받는다.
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

namespace fixed_format_detail
{
// 가수에 5^decimals를 곱하고 2의 거듭제곱을 적용한다. 최대 1054비트이므로 힙 저장소가 필요 없다.
class Unsigned
{
    std::uint32_t words_[34];
    int count_;

    void Normalize() { while (count_ > 1 && words_[count_ - 1] == 0) --count_; }
    bool Bit(unsigned bit) const
    { return bit / 32 < static_cast<unsigned>(count_) && ((words_[bit / 32] >> (bit % 32)) & 1u) != 0; }
    bool Below(unsigned bit) const
    {
        const unsigned whole = bit / 32;
        for (unsigned i = 0; i < whole && i < static_cast<unsigned>(count_); ++i)
            if (words_[i] != 0) return true;
        return whole < static_cast<unsigned>(count_) && bit % 32 != 0 &&
            (words_[whole] & ((std::uint32_t(1) << (bit % 32)) - 1u)) != 0;
    }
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
    void RoundRight(unsigned shift)
    {
        assert(shift != 0);
        // 버리는 최상위 비트가 1이면 절반 이상이다. 남은 비트가 없을 때만 몫의 홀짝으로 동점을 푼다.
        const bool up = Bit(shift - 1) && (Below(shift - 1) || Bit(shift));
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
    }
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
}

// 유한한 값만 변환한다. NaN·무한대는 false를 돌려 호출자가 기존 string() 표기를 재사용하게 한다.
// 부동소수 연산·로케일 API 없이 정수로 계산하므로 스레드의 반올림 모드와 FTZ 설정도 결과에 영향을 주지 않는다.
inline bool FormatFixedNumber(double value, unsigned decimals, char (&output)[FixedNumberBufferSize])
{
    static_assert(sizeof(double) == sizeof(std::uint64_t) && std::numeric_limits<double>::is_iec559,
        "Fixed formatting requires IEEE binary64");
    assert(decimals <= 9);
    std::uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const unsigned exponent = static_cast<unsigned>((bits >> 52) & 0x7ffu);
    if (exponent == 0x7ffu) return false;
    const std::uint64_t fraction = bits & ((std::uint64_t(1) << 52) - 1u);
    fixed_format_detail::Unsigned integer(exponent ? fraction | (std::uint64_t(1) << 52) : fraction);
    static const std::uint32_t powersOfFive[] = { 1, 5, 25, 125, 625, 3125, 15625, 78125, 390625, 1953125 };
    integer.Multiply(powersOfFive[decimals]);
    const int shift = (exponent ? static_cast<int>(exponent) - 1075 : -1074) + static_cast<int>(decimals);
    if (shift < 0) integer.RoundRight(static_cast<unsigned>(-shift));
    else integer.ShiftLeft(static_cast<unsigned>(shift));
    const bool negative = (bits >> 63) != 0 && !integer.Zero();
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
