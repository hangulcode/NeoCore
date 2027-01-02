#include "NeoCore.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreDebugger.h"
#include "NeoNumberFormat.h"

#include <cfenv>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace
{
int checks = 0;
int failures = 0;

void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition)
    {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label.c_str());
    }
}

struct FloatCase
{
    const char* expression;
    double expected;
    double tolerance;
};

const FloatCase floatCases[] = {
    {"math.abs(-2)", 2, 0},
    {"math.acos(0)", 1.5707963267948966, 1e-14},
    {"math.asin(1)", 1.5707963267948966, 1e-14},
    {"math.atan(1)", 0.7853981633974483, 1e-14},
    {"math.ceil(-1.2)", -1, 0},
    {"math.floor(-1.2)", -2, 0},
    {"math.round(-1.5)", -2, 0},
    {"math.sin(0)", 0, 0},
    {"math.cos(0)", 1, 0},
    {"math.tan(0)", 0, 0},
    {"math.log(1)", 0, 0},
    {"math.log10(100)", 2, 1e-14},
    {"math.exp(0)", 1, 0},
    {"math.pow(2, 5)", 32, 0},
    {"math.deg(math.rad(90))", 90, 1e-12},
    {"math.sqrt(81)", 9, 0},
    {"math.atan2(1, -1)", 2.356194490192345, 1e-14},
    {"math.hypot(3, 4)", 5, 0},
    {"math.hypot(1e-300, 2e-300)", std::sqrt(5.0) * 1e-300, 1e-315},
    {"math.Distance2(0, 0, 1e200, 2e200)", std::sqrt(5.0) * 1e200, 1e185},
    {"math.Length3(Vector3(1e-30, 2e-30, 0))", std::sqrt(5.0) * 1e-30, 1e-37},
    {"math.Distance3(Vector3(), Vector3(1e20, 2e20, 0))", std::sqrt(5.0) * 1e20, 1e13},
    {"math.DistanceSquared3(Vector3(2e38, 0, 0), Vector3(-2e38, 0, 0))", 1.6e77, 2e70},
    {"math.fmod(-5, 2)", -1, 0},
    {"(math.IsNaN(math.fmod(5, 0)) ? 1.0 : 0.0)", 1, 0},
    {"(math.IsNaN(math.fmod(0, -0.0)) ? 1.0 : 0.0)", 1, 0},
    {"math.trunc(-1.8)", -1, 0},
    {"math.fract(-1.25)", 0.75, 0},
    {"math.fract(-1.0e-43)", std::nextafter(1.0, 0.0), 0},
    {"math.sinh(0)", 0, 0},
    {"math.cosh(0)", 1, 0},
    {"math.tanh(0)", 0, 0},
    {"math.Sign(-2)", -1, 0},
    {"math.Min(4, 2)", 2, 0},
    {"math.Max(4, 2)", 4, 0},
    {"math.Clamp01(-3)", 0, 0},
    {"math.Clamp(4, 1, 3)", 3, 0},
    {"math.SmoothStep01(0.5)", 0.5, 0},
    {"math.Lerp(10, 20, 1.5)", 25, 0},
    {"math.Lerp(1.0e20, 1, 1)", 1, 0},
    {"math.Lerp(1.0e308, -1.0e308, 0)", 1e308, 0},
    {"math.Lerp(-1.0e308, 1.0e308, 0.5)", 0, 0},
    // 무한대 끝값은 어느 쪽에 있어도 0 < t < 1 에서 그 무한대를 돌려준다. 비교 결과를 유한한 값으로 바꿔 확인한다.
    {"(math.Lerp(0, math.exp(1000), 0.75) == math.exp(1000) ? 1.0 : 0.0)", 1, 0},
    {"(math.Lerp(math.exp(1000), 0, 0.25) == math.exp(1000) ? 1.0 : 0.0)", 1, 0},
    {"(math.Lerp(0, -math.exp(1000), 0.75) == -math.exp(1000) ? 1.0 : 0.0)", 1, 0},
    {"(math.Lerp(math.exp(1000), math.exp(1000), 0.5) == math.exp(1000) ? 1.0 : 0.0)", 1, 0},
    {"(math.Remap(0.75, 0, 1, 0, math.exp(1000)) == math.exp(1000) ? 1.0 : 0.0)", 1, 0},
    {"math.Lerp(5, math.exp(1000), 0)", 5, 0},
    {"math.Lerp3(Vector3(30000,0,0), Vector3(0.001,0,0), 1).x", static_cast<double>(0.001f), 0},
    {"math.Remap(100, 0, 100, 10, 0.1)", 0.1, 0},
    {"math.Repeat(-5, 3)", 1, 0},
    {"math.PingPong(4, 3)", 2, 0},
    {"math.WrapAngle(7)", 0.7168146928204138, 1e-14},
    {"math.DeltaAngle(3, -3)", 0.2831853071795862, 1e-14},
    {"math.LerpAngle(3, -3, 0.5)", 3.141592653589793, 1e-14},
    {"math.MoveToward(1, 4, 2)", 3, 0},
    {"math.MoveTowardAngle(3, -3, 1)", -3, 1e-14},
    {"math.InverseLerp(10, 20, 25)", 1.5, 0},
    {"math.InverseLerp(2, 2, 9)", 0, 0},
    {"math.InverseLerp(-1.0e308, 1.0e308, 0)", 0.5, 0},
    {"math.InverseLerp(1.0e308, -1.0e308, -1.0e308)", 1, 0},
    {"math.InverseLerp(-1.0e308, 0, 1.0e308)", 2, 0},
    {"math.SmoothStep(1.0e308, -1.0e308, 0)", 0.5, 0},
    {"math.Remap(0, -1.0e308, 1.0e308, 10, 20)", 15, 0},
    {"math.Remap(2, 0, 4, 10, 20)", 15, 0},
    {"math.SmoothStep(10, 20, 15)", 0.5, 0},
    {"math.Distance2(1, 2, 4, 6)", 5, 0},
    {"math.Dot3(Vector3(1, 2, 3), Vector3(4, 5, 6))", 32, 0},
    // 상쇄 후 남는 1은 첫 예에서 float32, 둘째 예에서 단순한 double 합산으로도 잃는다.
    {"math.Dot3(Vector3(4096,1,4096), Vector3(4096,1,-4096))", 1, 0},
    {"math.Dot3(Vector3(1e20,1,1e20), Vector3(1e20,1,-1e20))", 1, 0},
    {"math.Dot3(Vector3(16777216,1,0), Vector3(1,1,0))", 16777217, 0},
    {"math.Dot3(Vector3(1e-30,0,0), Vector3(1e-30,0,0))", static_cast<double>(1e-30f) * 1e-30f, 0},
    {"math.Normalize3(Vector3(3,4,5), Vector3()).z", static_cast<float>(std::sqrt(0.5)), 0},
    // 90도 회전은 w와 해당 축 성분이 모두 sqrt(1/2)다.
    {"math.quat_from_basis(Vector3(0,1,0),Vector3(-1,0,0),Vector3(0,0,1)).z",
        static_cast<float>(std::sqrt(0.5)), 0},
    {"math.quat_slerp(Quaternion(1,0,0,0), Quaternion(0,1,0,0), 0.5).w",
        static_cast<float>(std::sqrt(0.5)), 0},
    {"math.Length3(Vector3(0, 3, 4))", 5, 0},
    {"math.Distance3(Vector3(1, 2, 3), Vector3(1, 5, 7))", 5, 0},
    {"math.DistanceSquared3(Vector3(1, 2, 3), Vector3(1, 5, 7))", 25, 0}
};

const char* otherCases = R"nc(
Vector3 globalEnd = Vector3(8, 12, 16);
float globalTime = 0.5;
export bool MathSlotCopies()
{
    Vector3 start = Vector3(0, 4, 8);
    Vector3 saved = start;
    Vector3 endCopy = globalEnd;
    float t = globalTime;
    float zero = 0;
    float one = 1;
    for (int i in 0, 32)
    {
        start = math.Lerp3(saved, globalEnd, t);
        Vector3 shared = start;
        start = math.Lerp3(start, start, one);
        globalEnd = math.Lerp3(start, globalEnd, one);
        if (shared.x != 4 || shared.y != 8 || shared.z != 12 || start.z != 12) return false;
        t = math.Lerp(zero, one, t);
        if (math.Clamp01(t) != t || math.SmoothStep01(t) != t || math.Clamp(t, zero, one) != t) return false;
        if (math.Min(t, one) != t || math.Max(zero, t) != t) return false;
        if (math.sin(zero) != zero || math.cos(zero) != one || math.sqrt(one) != one) return false;
        if (math.ColorARGB(one, one, zero, zero) != -16776961) return false;
    }
    return saved.x == 0 && saved.z == 8 && endCopy.y == 12 && globalEnd.z == 16 && t == globalTime;
}

export bool Vectors()
{
    Vector2 v2 = Vector2(1, 2);
    Vector3 a = Vector3(0, 0, 0);
    Vector3 b = Vector3(2, 4, 6);
    Vector4 v4 = Vector4(1, 2, 3, 4);
    Quaternion q = Quaternion(1, 0, 0, 0);
    Vector3 middle = math.Lerp3(a, b, 0.5);
    Vector3 unit = math.Normalize3(Vector3(0, 3, 4), Vector3(1, 0, 0));
    Vector3 fallback = math.Normalize3(a, Vector3(1, 0, 0));
    Vector3 cross = math.Cross3(Vector3(1, 0, 0), Vector3(0, 1, 0));
    Vector3 rotated = math.RotateVectorByQuat(q, b);
    Quaternion basis = math.quat_from_basis(Vector3(1, 0, 0), Vector3(0, 1, 0), Vector3(0, 0, 1));
    Quaternion blended = math.quat_slerp(q, basis, 0.5);
    Vector3 after = math.RotateVectorByQuat(blended, b);
    Quaternion large = math.quat_from_basis(Vector3(1e20,0,0), Vector3(0,2e20,0), Vector3(0,0,3e20));
    Vector3 largeAxis = math.RotateVectorByQuat(large, Vector3(1,0,0));
    Vector3 far = Vector3(2e38,0,1);
    Vector3 halfTurn = math.RotateVectorByQuat(Quaternion(0,0,0,1), far);
    return v2.y == 2 && v4.w == 4 && q.w == 1
        && middle.x == 1 && middle.y == 2 && middle.z == 3
        && math.abs(unit.y - 0.6) < 0.000001 && math.abs(unit.z - 0.8) < 0.000001
        && fallback.x == 1 && cross.z == 1
        && rotated.x == 2 && rotated.y == 4 && rotated.z == 6
        && after.x == 2 && after.y == 4 && after.z == 6
        && halfTurn.x == -far.x && halfTurn.y == 0 && halfTurn.z == 1
        && largeAxis.x == 1 && largeAxis.y == 0 && largeAxis.z == 0
        && a.x == 0 && b.z == 6;
}
export bool CrossPrecision()
{
    Vector3 fallback = Vector3(0,1,0);
    for (int i in 1, 200)
    {
        Vector3 v = Vector3(i * 0.37, i * 1.13, i * -0.71);
        Vector3 c = math.Cross3(v, v);
        if (c.x != 0 || c.y != 0 || c.z != 0) return false;
        Vector3 n = math.Normalize3(c, fallback);
        if (n.x != 0 || n.y != 1 || n.z != 0) return false;
    }
    Vector3 large = Vector3(1e20, -1e20, 1e20);
    Vector3 zero = math.Cross3(large, large);
    Vector3 a = Vector3(4097, 4096, 0);
    Vector3 b = Vector3(4098, 4097, 0);
    return zero.x == 0 && zero.y == 0 && zero.z == 0
        && math.Cross3(a,b).z == 1 && math.Cross3(b,a).z == -1;
}
export bool LerpPrecision()
{
    Vector3 a = Vector3(11184811,0,0);
    Vector3 b = Vector3(-33554432,0,0);
    float t = 0.25;
    Vector3 backward = math.Lerp3(b,a,1-t);
    a = math.Lerp3(a,b,t);
    return a.x == 0.25 && backward.x == 0.25;
}
export bool VectorBoundaries()
{
    Vector3 axis = Vector3(0,0,1);
    Vector3 near = math.Normalize3(Vector3(4e-8,0.00009999999,0),axis);
    Vector3 tiny = math.Normalize3(Vector3(1e-6,0,0),axis);
    Vector3 huge = math.Normalize3(Vector3(1e30,0,0),axis);
    Vector3 end = math.Lerp3(Vector3(1e8,0,0),Vector3(),0.99999999);
    Quaternion turn = math.quat_slerp(Quaternion(1,0,0,0),Quaternion(0,1,0,0),0.99999999);
    Quaternion big = Quaternion(1e30,0,0,0);
    Quaternion unit = math.quat_slerp(big,big,0.5);
    return near.y > 0.99 && near.z == 0 && tiny.z == 1 && huge.x == 1 && unit.w == 1
        && end.x == 0 && turn.w == 0 && turn.x == 1;
}
export bool VectorNonFinite()
{
    float inf = math.exp(1000);
    Vector3 a = Vector3(inf, 1, 1);
    Vector3 b = Vector3(1, -1, 0);
    Quaternion invalid = math.quat_slerp(Quaternion(inf,0,0,0),Quaternion(1,0,0,0),0.5);
    return math.IsNaN(invalid.w) && math.IsNaN(invalid.x) && math.IsNaN(invalid.y) && math.IsNaN(invalid.z)
        && math.Dot3(a,b) == inf && math.IsNaN(math.Dot3(a,Vector3()))
        && math.IsInfinity(math.Cross3(Vector3(1e20,0,0),Vector3(0,1e20,0)).z)
        && math.Lerp3(Vector3(),a,0.5).x == inf;
}
export bool ShortestArc()
{
    Quaternion a = Quaternion(0.5, 0.5, 0.5, 0.5);
    Quaternion b = Quaternion(0.4999999701976776, 0.5, -0.5, -0.5);
    Quaternion neg = Quaternion(-b.w, -b.x, -b.y, -b.z);
    Vector3 x = Vector3(1,0,0);
    Vector3 p = math.RotateVectorByQuat(math.quat_slerp(a, b, 0.5), x);
    Vector3 q = math.RotateVectorByQuat(math.quat_slerp(a, neg, 0.5), x);
    if (p.x > -0.999999 || p.x != q.x || p.y != q.y || p.z != q.z) return false;
    a = Quaternion(0.70710678, 1e-30, 0.70710678, 0);
    b = Quaternion(0.70710678, -1e-30, -0.70710678, 0);
    neg = Quaternion(-b.w, -b.x, -b.y, -b.z);
    p = math.RotateVectorByQuat(math.quat_slerp(a, b, 0.5), x);
    q = math.RotateVectorByQuat(math.quat_slerp(a, neg, 0.5), x);
    return p.x < -0.999999 && p.x == q.x && p.y == q.y && p.z == q.z;
}
export float BasisAxis(float length)
{
    Quaternion basis = math.quat_from_basis(Vector3(length,0,0), Vector3(0,1,0), Vector3(0,0,1));
    return math.RotateVectorByQuat(basis, Vector3(1,0,0)).x;
}
export bool Colors()
{
    int white = math.ColorRGB(1, 1, 1);
    int red = math.ColorRGB(1, 0, 0);
    int translucent = math.ColorARGB(0.5, 1, 0, 0);
    int clamped = math.ColorRGB(2, -1, 0);
    int invalid = math.ColorRGB(math.sqrt(-1), 0, 0);
    return white == -1 && red == -16776961 && translucent == 2130706687
        && clamped == red && invalid == -16777216;
}
export bool Random()
{
    math.srand(123);
    int first = math.rand();
    float second = math.Rand01();
    float third = math.RandRange(-4, 7);
    math.srand(123);
    if (first != math.rand() || second != math.Rand01() || third != math.RandRange(-4, 7)) return false;
    if (first < 0 || first > 32767 || second < 0 || second > 1 || third < -4 || third > 7) return false;
    math.srand(30091);
    if (math.RandRange(-30000.0, -1.0e-14) != -1.0e-14) return false;
    math.srand(1);
    float draw = math.RandRange(-1.0e308, 1.0e308);
    if (!(draw >= -1.0e308 && draw <= 1.0e308)) return false;
    return math.RandRange(3, 3) == 3 && math.Hash32(0) == 0 && math.Hash32(1) == 1753845952;
}
bool FiniteOnly(float value)
{
    return math.IsFinite(value) && !math.IsNaN(value) && !math.IsInfinity(value);
}
export bool FractionIndex()
{
    list<int> items = [1, 2, 3, 4];
    float f = math.fract(-1.0e-43);
    return f < 1.0 && items[int(f * items.len())] == 4;
}
export bool FiniteValues()
{
    int n = -42;
    return FiniteOnly(0.0) && FiniteOnly(-0.0) && FiniteOnly(-2.5) && FiniteOnly(1.0e308)
        && math.IsFinite(n) && !math.IsNaN(n) && !math.IsInfinity(n);
}
// 0으로 나누는 연산을 VM에서 실행해 NaN과 양쪽 부호의 무한대를 구분하는지 확인한다.
export bool NaNValue()
{
    float zero = 0.0;
    float value = zero / zero;
    return math.IsNaN(value) && !math.IsFinite(value) && !math.IsInfinity(value)
        && string(value) == "nan" && string(-value) == "nan" && ("v=" .. value) == "v=nan"
        && math.tostr(value) == "nan" && math.fixed(math.sqrt(-1.0), 2) == "nan";
}
export int ToInteger(float value) { return int(value); }
export string Render(float value)
{
    print(value);
    return string(value) .. "|" .. value .. "|" .. math.tostr(value) .. "|" .. math.fixed(value, 2);
}
export bool InfiniteValues()
{
    float zero = 0.0;
    float pos = 1.0 / zero;
    float neg = -1.0 / zero;
    return math.IsInfinity(pos) && !math.IsNaN(pos) && !math.IsFinite(pos)
        && math.IsInfinity(neg) && !math.IsNaN(neg) && !math.IsFinite(neg);
}
export bool Format()
{
    float value = 0.1 + 0.2;
    string text = math.tostr(value);
    return float(text) == value && text != "0.3" && math.tostr(42) == "42";
}
const int FIXED_PLACES = 3;
export bool Fixed()
{
    return math.fixed(12.75, 1) == "12.8" && math.fixed(2.0, 1) == "2.0"
        && math.fixed(0.07, 1) == "0.1" && math.fixed(-0.05, 1) == "-0.1"
        && math.fixed(-0.04, 1) == "0.0" && math.fixed(-0.0, 2) == "0.00"
        && math.fixed(0.25, 1) == "0.2" && math.fixed(0.15, 1) == "0.1"
        && math.fixed(2.5, 0) == "2" && math.fixed(-2.5, 0) == "-2"
        && math.fixed(3.5, 0) == "4" && math.fixed(0.125, 2) == "0.12"
        && math.fixed(123456.789, 1) == "123456.8" && math.fixed(1.0/3.0, FIXED_PLACES) == "0.333"
        && math.fixed(0.0000001, 2) == "0.00" && math.fixed(1.0e20, 1) == "100000000000000000000.0"
        && math.fixed(42, 2) == "42.00" && math.fixed(Vector2(0.1, 0.0).x, 3) == "0.100"
        && math.fixed(0.0000000005, 9) == "0.000000001"
        && math.fixed(math.sqrt(-1), 2) == string(math.sqrt(-1))
        && math.fixed(math.pow(10, 400), 2) == string(math.pow(10, 400))
        && math.fixed(-math.pow(10, 400), 2) == string(-math.pow(10, 400));
}
export string FixedValue(float value, int decimals) { return math.fixed(value, decimals); }
export string FixedLiteralLow() { return math.fixed(1.0, -1); }
export string FixedLiteralHigh() { return math.fixed(1.0, 10); }
export string FixedLiteralWide() { return math.fixed(1.0, 4294967296); }
const int FIXED_INVALID_PLACES = 10;
export string FixedConstantHigh() { return math.fixed(1.0, FIXED_INVALID_PLACES); }
float cursor = 0;
float Next() { cursor += 1; return cursor; }
export bool EvaluationOrder()
{
    cursor = 0;
    Vector3 v = Vector3(Next(), Next(), Next());
    return v.x == 1 && v.y == 2 && v.z == 3 && cursor == 3;
}
)nc";

std::string printed;
void CapturePrint(const char* text) { printed += text; }

void CheckNonFiniteText(NeoCore::Program& program)
{
    const double infinity = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const auto low = (std::numeric_limits<std::int64_t>::min)();
    const auto high = (std::numeric_limits<std::int64_t>::max)();
    const struct { double input; std::int64_t expected; } integers[] = {
        {-3.75, -3}, {1e300, high}, {-1e300, low}, {infinity, high}, {-infinity, low}, {nan, 0}
    };
    for (const auto& item : integers)
    {
        const auto converted = program.Call("ToInteger", {NeoCore::Scalar::Float(item.input)});
        Check(converted.ok() && converted.value.asInt() == item.expected, "float to int boundary");
    }
    // C 런타임이 nan("42")의 인자를 무시해도 다른 페이로드를 검사한다.
    const std::uint64_t bits = 0x7ff800000000002aULL;
    double payload;
    std::memcpy(&payload, &bits, sizeof(payload));
    const struct Case { double value; const char* expected; } cases[] = {
        {nan, "nan"}, {-nan, "nan"}, {payload, "nan"}, {-payload, "nan"},
        {infinity, "inf"}, {-infinity, "-inf"}
    };
    NeoCore::SetLogHandler(CapturePrint, nullptr);
    for (const auto& test : cases)
    {
        printed.clear();
        const auto result = program.Call("Render", {NeoCore::Scalar::Float(test.value)});
        const std::string text = test.expected;
        Check(printed == text, "print non-finite value: " + printed);
        Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::String &&
            result.value.asString() == text + "|" + text + "|" + text + "|" + text,
            "string, concatenation, math.tostr and math.fixed agree on " + text);
    }
    NeoCore::SetLogHandler(nullptr, nullptr);
}

void Verify(NeoCore::Program& program, bool debug)
{
    CheckNonFiniteText(program);
    NeoCore::ExecutionLimits limits;
    limits.instructionBudget = 1;
    NeoCore::Result sliced = program.Call("MathSlotCopies", {}, limits);
    unsigned slices = 0;
    while (sliced.suspended() && slices < 10000)
    {
        sliced = program.Resume(0.0, 1);
        ++slices;
    }
    Check(slices > 1 && sliced.ok() && !sliced.suspended() &&
        sliced.value.kind() == NeoCore::Scalar::Kind::Bool && sliced.value.asBool(),
        "math argument copies survive single-instruction resumes: " + sliced.error.message);
    for (std::size_t i = 0; i < sizeof(floatCases) / sizeof(floatCases[0]); ++i)
    {
        const FloatCase& test = floatCases[i];
        const NeoCore::Result result = program.Call("F" + std::to_string(i));
        const bool floating = result.ok() && !result.suspended() &&
            result.value.kind() == NeoCore::Scalar::Kind::Float;
        Check(floating, std::string(test.expression) + " returns float: " + result.error.message);
        if (floating)
            Check(std::fabs(result.value.asFloat() - test.expected) <= test.tolerance,
                std::string(test.expression) + " value");
    }
    for (double scale : {0.000999, 1e-39})
    {
        const auto axis = program.Call("BasisAxis", {NeoCore::Scalar::Float(scale)});
        Check(axis.ok() && axis.value.asFloat() == 1, "small nonzero basis axis preserves orientation");
    }
    Check(!program.Call("BasisAxis", {NeoCore::Scalar::Float(0)}).ok(), "zero basis axis fails");
    const char* boolTests[] = {"Vectors", "MathSlotCopies", "CrossPrecision", "LerpPrecision",
        "VectorBoundaries", "VectorNonFinite", "ShortestArc", "Colors", "Random",
        "FractionIndex", "FiniteValues", "NaNValue", "InfiniteValues", "Format", "Fixed", "EvaluationOrder"};
    for (const char* name : boolTests)
    {
        const NeoCore::Result result = program.Call(name);
        Check(result.ok() && !result.suspended() && result.value.kind() == NeoCore::Scalar::Kind::Bool &&
            result.value.asBool(), std::string(name) + ": " + result.error.message);
    }
    const std::int64_t badDecimals[] = { -1, 10, 4294967296LL, (std::numeric_limits<std::int64_t>::max)() };
    for (std::int64_t decimals : badDecimals)
    {
        std::vector<NeoCore::Scalar> arguments;
        arguments.push_back(NeoCore::Scalar::Float(1.25));
        arguments.push_back(NeoCore::Scalar::Int(decimals));
        const NeoCore::Result result = program.Call("FixedValue", arguments);
        Check(!result.ok() && result.error.message.find("math.fixed decimals must be in [0, 9]") != std::string::npos,
            "fixed rejects runtime precision before narrowing");
        if (debug) Check(result.error.line > 0, "fixed runtime error has a source line");
    }
    const char* badConstants[] = { "FixedLiteralLow", "FixedLiteralHigh", "FixedLiteralWide", "FixedConstantHigh" };
    for (const char* name : badConstants)
    {
        const NeoCore::Result result = program.Call(name);
        Check(!result.ok() && result.error.message.find("math.fixed decimals must be in [0, 9]") != std::string::npos,
            "fixed checks constant and variable precisions at runtime");
        if (debug) Check(result.error.line > 0, "fixed constant runtime error has a source line");
    }
}

void Run(bool debug)
{
    std::string source = "import math;\n";
    for (std::size_t i = 0; i < sizeof(floatCases) / sizeof(floatCases[0]); ++i)
        source += "export float F" + std::to_string(i) + "() { return " + floatCases[i].expression + "; }\n";
    source += otherCases;
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, "math.nc", debug);
    Check(bool(program), "math compile: " + error.message);
    if (!program) return;
    Verify(*program, debug);
    std::vector<std::uint8_t> image;
    Check(NeoCore::Program::CompileImage(source, image, error, "math.nc", debug), "save math image: " + error.message);
    std::unique_ptr<NeoCore::Program> restored = NeoCore::Program::LoadImage(image, error);
    Check(bool(restored), "load math image: " + error.message);
    if (restored) Verify(*restored, debug);
}

void Rejected()
{
    const char* invalid[] = {
        "float x = math.Clamp(1, 0, 2);",
        "import math; float x = math.Clamp(1, 0);",
        "import math; float x = math.atan2(true, 1);",
        "import math; float x = math.RandRange(\"0\", 1);",
        "import math; int x = math.Clamp(1, 0, 2);",
        "import math; int x = math.Min(1, 2);",
        "import math; bool x = math.IsNaN();",
        "import math; bool x = math.IsFinite(1, 2);",
        "import math; bool x = math.IsInfinity(true);",
        "import math; bool x = math.IsNaN(\"NaN\");",
        "import math; float x = math.IsFinite(0);",
        "import math; math.srand(1.5);",
        "import math; int x = math.Hash32(1.5);",
        "import math; int x = math.ColorRGB(1, 0);",
        "import math; int x = math.ColorARGB(true, 1, 0, 0);",
        "import math; float x = math.Dot3(Vector2(1, 2), Vector3());",
        "import math; Vector3 x = math.Normalize3(Vector3());",
        "import math; Quaternion x = math.quat_slerp(Vector4(), Quaternion(), 0.5);",
        "import math; Vector3? value = null; float x = math.Length3(value);",
        "Vector3 x = Vector3(1, 2);",
        "import math; Vector2 x = math.Vector2(1, 2);",
        "import math; Vector3 x = math.Vector3(1, 2, 3);",
        "import math; Vector4 x = math.Vector4(1, 2, 3, 4);",
        "import math; Quaternion x = math.Quaternion(1, 0, 0, 0);",
        "import math;string s=math.fixed(1.0,2.0);",
        "import math;string s=math.fixed(\"1\",2);",
        "import math;int n=math.fixed(1.0,2);",
        "string s=math.fixed(1.0,2);"
    };
    for (const char* source : invalid)
    {
        NeoCore::Error error;
        Check(!NeoCore::Program::Compile(source, error, "invalid_math.nc") && !error.ok(), source);
    }
}

// 호출자가 선택한 숫자 로케일에서 직접 컴파일한 프로그램과 디버그 이미지를 각각 실행한다.
// 소수점이 바뀌면 문자열 비교와 float 재변환도 달라지므로 출력, 비교, 변환을 모두 확인한다.
// 디버거에서는 예외 직후 보존한 인자와 배열 원소, 벡터 성분에 같은 표기가 쓰이는지 확인한다.
void CheckDisplayLocale()
{
    using namespace NeoCore;
    Error error;
    auto runtime = Runtime::Create(error);
    if (!runtime) { Check(false, error.message); return; }
    const std::string source =
        "export string Show(float x){print(x);return string(x)..\"|\"..x;}\n"
        "export bool Read(float x){return string(x)==\"0.5\" && float(\"\"..x)==x;}\n"
        "export void Inspect(float x){array<float> a=array<float>(1,x); Vector2 v=Vector2(x,2.5);"
        "int z=0;print(1/z);}\n";
    std::vector<std::uint8_t> bytes;
    Check(runtime->CompileImage(source, bytes, error, "display.nc", true), "display image: " + error.message);
    for (bool image : {false, true})
    {
        auto program = image ? runtime->LoadImage(bytes, error) : runtime->Compile(source, error, "display.nc", false);
        Check(bool(program), "display program: " + error.message);
        if (!program) continue;
        SetLogHandler(CapturePrint, nullptr);
        printed.clear();
        const auto result = program->Call("Show", {Scalar::Float(1234567.25)});
        SetLogHandler(nullptr, nullptr);
        Check(printed == "1.23457e+06" && result.ok() && result.value.kind() == Scalar::Kind::String &&
            result.value.asString() == "1.23457e+06|1.23457e+06", "print, string and concatenation use a dot: " + printed);
        const auto read = program->Call("Read", {Scalar::Float(0.5)});
        Check(read.ok() && read.value.kind() == Scalar::Kind::Bool && read.value.asBool(),
            "display text compares and parses in every locale");
        if (!image) continue;
        auto instance = program->CreateInstance(error);
        auto* debugger = runtime->GetDebugger();
        if (!instance || !debugger || !debugger->Attach(*instance, error)) { Check(false, "attach display debugger"); continue; }
        const auto fault = instance->Call("Inspect", {Scalar::Float(0.5)});
        std::vector<DebugStackFrame> frames;
        std::vector<DebugVariable> vars;
        Check(!fault.ok() && debugger->GetStackTrace(*instance, frames) && !frames.empty() &&
            debugger->GetFrameVariables(*instance, frames[0].frameId, vars), "inspect float variables");
        bool scalar = false, array = false, vector = false;
        for (const auto& var : vars)
        {
            if (var.name == "x") scalar = var.value == "0.5";
            if (var.name == "a") array = var.children.size() == 1 && var.children[0].value == "0.5";
            if (var.name == "v") vector = var.value == "(0.5, 2.5)";
        }
        Check(scalar && array && vector, "debugger uses a dot for floats, array elements and vectors");
    }
}

// 호스트의 반올림 모드를 바꿔도 표시와 저장 결과는 같아야 한다. 정확히 절반인 값과
// 그 양옆의 binary64 값으로 짝수 반올림을 구별하고, 올림으로 지수 표기가 바뀌는 경계도 검사한다.
void SignificantDigits()
{
    const struct Case { double value; const char* text; } cases[] = {
        {0.0, "0"}, {-0.0, "-0"}, {0.1, "0.1"}, {-12.375, "-12.375"},
        {0.0001, "0.0001"}, {0.00001, "1e-05"}, {0.00009999999, "0.0001"},
        {123456.5, "123456"}, {123457.5, "123458"}, {999999.5, "1e+06"},
        {std::nextafter(123456.5, 0.0), "123456"}, {std::nextafter(123456.5, 1e6), "123457"},
        {99999.96, "100000"}, {1234567.25, "1.23457e+06"}, {1.25e-100, "1.25e-100"},
        {(std::numeric_limits<double>::denorm_min)(), "4.94066e-324"},
        {(std::numeric_limits<double>::min)(), "2.22507e-308"},
        {-(std::numeric_limits<double>::max)(), "-1.79769e+308"}
    };
    const int saved = std::fegetround();
    for (int mode : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO})
    {
        if (std::fesetround(mode) != 0) continue;
        char text[64];
        for (const auto& sample : cases)
        {
            NeoScript::FormatDisplayNumber(sample.value, text);
            Check(std::strcmp(text, sample.text) == 0, std::string("display expected ") + sample.text + ", got " + text);
        }
        NeoScript::FormatRoundTripNumber(0.1, text);
        Check(std::strcmp(text, "0.10000000000000001") == 0, "17 digits ignore the host rounding mode");
        Check(std::fegetround() == mode, "formatting leaves the host rounding mode unchanged");
    }
    if (saved != -1) std::fesetround(saved);
}

// 같은 소스를 소수점 기호가 다른 환경에서 컴파일해도 값, 이미지, 오류 위치가 같아야 한다.
void FloatLiterals(const std::string& locale, std::vector<std::uint8_t>& reference)
{
    using namespace NeoCore;
    const std::string source =
        "const float BIG=1.7976931348623157e308; float tiny=5e-324;"
        "export float Largest(){return BIG;} export float Smallest(){return tiny;}"
        "export float Rounded(){return 1.7976931348623158e308;}"
        "export float Underflow(){return -1e-400;} export float Decimal(){return .5+1.+2.5E-1;}"
        "const float TIE = 24703606621329.720703125;"
        "export float Lower(){return TIE;}"
        "export float Upper(){return 24703606621329.724609375;}"
        "float DefaultValue(float x = 4.940721324265817578125e13){return x;}"
        "export float DefaultTie(){return DefaultValue();}"
        "export float DefinedTie(){return DEFINED_TIE;}"
        "export float EmptyFraction(){return 18446744073709553665.e0;}";
    Error error;
    std::vector<std::uint8_t> image;
    CompileOptions options;
    options.defines.emplace_back("DEFINED_TIE", CompileDefineKind::Float, "-24703606621329.720703125");
    const bool built = Program::CompileImage(source, image, error, "literal.nc", false, options);
    Check(built, "compile finite literals in " + locale + ": " + error.message);
    if (locale == "C") reference = image;
    else Check(image == reference, "same literal image in " + locale);
    auto program = built ? Program::LoadImage(image, error) : nullptr;
    Check(bool(program), "load finite literals in " + locale);
    if (program)
    {
        const struct { const char* name; double expected; } cases[] = {
            {"Largest", (std::numeric_limits<double>::max)()}, {"Smallest", (std::numeric_limits<double>::denorm_min)()},
            {"Rounded", (std::numeric_limits<double>::max)()}, {"Underflow", -0.0}, {"Decimal", 1.75},
            {"Lower", 24703606621329.71875}, {"Upper", 24703606621329.7265625},
            {"DefaultTie", 49407213242658.171875}, {"DefinedTie", -24703606621329.71875},
            {"EmptyFraction", 18446744073709555712.0}
        };
        for (const auto& c : cases)
        {
            const auto result = program->Call(c.name);
            const bool ok = result.ok() && result.value.kind() == Scalar::Kind::Float;
            const double actual = ok ? result.value.asFloat() : 0.0;
            Check(ok && std::memcmp(&actual, &c.expected, sizeof(actual)) == 0, locale + " literal " + c.name);
        }
    }

    // 최대 유한값 바로 위의 이 입력은 기존 쉼표 로캘 경로에서 최대 유한값으로 잘못 읽혔다.
    const char* invalid[] = {
        "export float F(){\n  return 1.7976931348623159e308;}",
        "const float X=1.7976931348623159e308;", "float x=-1e999;",
        "struct S{float x=1e400;};", "void F(float x=1e400){}"
    };
    const std::string message = "floating-point literal is outside the binary64 range";
    for (const char* text : invalid)
    {
        StaticCompileResult result;
        const bool valid = CompileStaticSource(text, result);
        Check(!valid && result.errorMessage.find(message) != std::string::npos,
            locale + " reject literal in static analysis: " + text + " " + result.errorMessage);
        const auto rejected = Program::Compile(text, error, "overflow.nc");
        Check(!rejected && error.message.find(message) != std::string::npos &&
            error.line == result.errorLine && error.column == result.errorColumn,
            locale + " reject literal at the same location: " + text + " " + error.message);
    }
    Check(!Program::CompileImage(invalid[0], image, error, "overflow.nc") &&
        error.sourceName == "overflow.nc" && error.line == 2 && error.column == 10,
        "image compilation points to the overflowing literal in " + locale);
    Check(locale == std::setlocale(LC_NUMERIC, nullptr), "literal conversion preserves host locale " + locale);
}

// 2^44와 2^45 구간에서는 인접한 binary64 값의 간격이 각각 1/256과 1/128이다.
// 정확히 중간인 입력은 가수의 끝 비트가 0인 쪽으로, 중간을 조금 넘으면 그 위로 반올림한다.
void DecimalRounding(NeoCore::Program& program)
{
    using namespace NeoCore;
    const std::string midpoint = "1.00000000000000011102230246251565404236316680908203125";
    // 1 바로 위의 중간값보다 작은 수의 소수점을 옮겨 정수부를 770자리로 만든다.
    // yyjson이 긴 가수를 자를 때 소수점 위치와 뒤따르는 0의 유무를 모두 구분해야 한다.
    const std::string below = "100000000000000011102230246251565404236316680908203124";
    const struct { std::string text; double expected; } cases[] = {
        {"24703606621329.720703125", 24703606621329.71875},
        {"24703606621329.724609375", 24703606621329.7265625},
        {"-2.4703606621329720703125e13", -24703606621329.71875},
        {"49407213242658.17578125", 49407213242658.171875},
        {"24703606621329.72070312500001", 24703606621329.72265625},
        {below + std::string(770 - below.size(), '0') + ".1e-769", 1.0},
        {midpoint, 1.0},
        {midpoint + std::string(800, '0'), 1.0},
        {midpoint + std::string(800, '0') + "1", std::nextafter(1.0, 2.0)}
    };
    for (const auto& c : cases)
    {
        for (const char* name : {"Read", "ReadOr", "ReadJson"})
        {
            const auto r = program.Call(name, {Scalar::String(c.text)});
            Check(r.ok() && r.value.kind() == Scalar::Kind::Float && r.value.asFloat() == c.expected,
                std::string(name) + " rounds " + c.text.substr(0, 30) + " (" + std::to_string(c.text.size()) + " bytes)");
        }
    }
}

void NumberTextRoundTrips()
{
    using NeoCore::Scalar;
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(
        "import math; import system; export string Save(float v){return math.tostr(v);}"
        "export float Read(string s){return float(s);}"
        "export float ReadOr(string s){return system.floatOr(s,-1.0);}"
        "export float ReadJson(string s){return system.jsonDecode<float>(s);}", error, "numeric-text.nc");
    Check(bool(program), "compile numeric text round-trip fixture: " + error.message);
    if (!program) return;

    const std::string original = std::setlocale(LC_NUMERIC, nullptr);
    std::vector<std::string> locales(1, "C");
    for (const char* name : {"de_DE.ISO-8859-1", "de_DE.UTF-8", "German_Germany.1252", "de-DE"})
    {
        const char* active = std::setlocale(LC_NUMERIC, name);
        if (active && std::strcmp(std::localeconv()->decimal_point, ",") == 0)
        {
            locales.push_back(active);
            break;
        }
    }
    if (locales.size() == 1) std::puts("Numeric text: comma-decimal locale unavailable");
    const double values[] = {1.25, 0.1, -0.0, 12345.5, std::nextafter(1.0, 2.0), -1.2e-150,
        (std::numeric_limits<double>::denorm_min)(), (std::numeric_limits<double>::min)(),
        (std::numeric_limits<double>::max)()};
    std::vector<std::string> canonical;
    std::vector<std::uint8_t> literalImage;
    for (const auto& writer : locales)
    {
        Check(std::setlocale(LC_NUMERIC, writer.c_str()) != nullptr, "select writer locale " + writer);
        FloatLiterals(writer, literalImage);
        DecimalRounding(*program);
        CheckDisplayLocale();
        SignificantDigits();
        std::vector<std::string> saved;
        for (double value : values)
        {
            const auto result = program->Call("Save", {Scalar::Float(value)});
            const bool ok = result.ok() && result.value.kind() == Scalar::Kind::String;
            Check(ok, "math.tostr in " + writer + ": " + result.error.message);
            saved.push_back(ok ? result.value.asString() : "");
        }
        Check(saved.front() == "1.25", "math.tostr uses a decimal point in " + writer);
        if (writer == "C") canonical = saved;
        else Check(saved == canonical, "math.tostr produces identical text in " + writer);
        Check(writer == std::setlocale(LC_NUMERIC, nullptr) &&
            std::strcmp(std::localeconv()->decimal_point, writer == "C" ? "." : ",") == 0,
            "math.tostr preserves writer locale");
        for (const auto& reader : locales)
        {
            Check(std::setlocale(LC_NUMERIC, reader.c_str()) != nullptr, "select reader locale " + reader);
            std::printf("Numeric text: %s -> %s\n", writer.c_str(), reader.c_str());
            for (std::size_t i = 0; i < saved.size(); ++i)
            {
                const auto result = program->Call("Read", {Scalar::String(saved[i])});
                const bool ok = result.ok() && result.value.kind() == Scalar::Kind::Float;
                const double actual = ok ? result.value.asFloat() : 0.0;
                Check(ok && std::memcmp(&actual, &values[i], sizeof(actual)) == 0,
                    "float(text) restores original bits for '" + saved[i] + "' from " + writer + " in " + reader);
            }
            Check(reader == std::setlocale(LC_NUMERIC, nullptr) &&
                std::strcmp(std::localeconv()->decimal_point, reader == "C" ? "." : ",") == 0,
                "float(text) preserves reader locale");
        }
    }
    Check(std::setlocale(LC_NUMERIC, original.c_str()) != nullptr, "restore original numeric locale");
}

void FixedFormatting()
{
    struct FixedCase { double value; unsigned decimals; const char* expected; };
    const FixedCase cases[] = {
        { 0.25, 1, "0.2" }, { 0.15, 1, "0.1" }, { -0.05, 1, "-0.1" },
        { -0.04, 1, "0.0" }, { -0.0, 9, "0.000000000" }, { 3.5, 0, "4" },
        { -2.5, 0, "-2" }, { 0.125, 2, "0.12" }, { 1.0e20, 1, "100000000000000000000.0" },
        { (std::numeric_limits<double>::denorm_min)(), 9, "0.000000000" },
        { 9.999, 2, "10.00" }, { -9.999, 2, "-10.00" }
    };
    const int savedRounding = std::fegetround();
    const char* previousLocale = std::setlocale(LC_NUMERIC, nullptr);
    const std::string savedLocale = previousLocale ? previousLocale : "C";
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(
        "import math;export string F(float value,int decimals){return math.fixed(value,decimals);}", error);
    Check(bool(program), "fixed environment test compiles: " + error.message);
    // 각 환경을 바꾼 뒤에도 같은 결과를 내며 호출한 쪽의 설정을 건드리지 않아야 한다.
    const char* locales[] = { "C", "de-DE", "de_DE.UTF-8", "German_Germany.1252" };
    const int rounding[] = { FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO };
    for (const char* locale : locales)
    {
        if (!std::setlocale(LC_NUMERIC, locale)) continue;
        const std::string activeLocale = std::setlocale(LC_NUMERIC, nullptr);
        for (int mode : rounding)
        {
            if (std::fesetround(mode) != 0) continue;
            for (const FixedCase& sample : cases)
            {
                char text[NeoScript::FixedNumberBufferSize];
                Check(NeoScript::FormatFixedNumber(sample.value, sample.decimals, text) && text == std::string(sample.expected),
                    "fixed ignores locale and rounding mode");
                if (program)
                {
                    std::vector<NeoCore::Scalar> arguments;
                    arguments.push_back(NeoCore::Scalar::Float(sample.value));
                    arguments.push_back(NeoCore::Scalar::Int(sample.decimals));
                    const NeoCore::Result result = program->Call("F", arguments);
                    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::String &&
                        result.value.asString() == sample.expected, "fixed runtime ignores locale and rounding mode");
                }
            }
            Check(std::fegetround() == mode && std::string(std::setlocale(LC_NUMERIC, nullptr)) == activeLocale,
                "fixed leaves caller rounding and locale untouched");
        }
    }
    std::setlocale(LC_NUMERIC, "C");
    std::fesetround(FE_TONEAREST);
    // 독립적인 CRT 변환과 정상·비정규·최댓값을 포함한 임의 binary64 비트 패턴을 대조한다.
    std::uint64_t state = 0x7f4a7c159e3779b9ULL;
    for (unsigned i = 0; i < 10000; ++i)
    {
        state ^= state << 13; state ^= state >> 7; state ^= state << 17;
        if (((state >> 52) & 0x7ffu) == 0x7ffu) continue;
        double value;
        std::memcpy(&value, &state, sizeof(value));
        char actual[NeoScript::FixedNumberBufferSize], reference[NeoScript::FixedNumberBufferSize];
        const unsigned decimals = i % 10;
        std::snprintf(reference, sizeof(reference), "%.*f", static_cast<int>(decimals), value);
        std::string expected(reference);
        if (expected[0] == '-' && expected.find_first_of("123456789") == std::string::npos) expected.erase(0, 1);
        Check(NeoScript::FormatFixedNumber(value, decimals, actual) && actual == expected, "fixed agrees with nearest CRT formatting");
        char general[64];
        std::snprintf(reference, sizeof(reference), "%.6g", value);
        NeoScript::FormatDisplayNumber(value, general);
        Check(std::strcmp(reference, general) == 0, "display agrees with nearest C locale formatting");
        std::snprintf(reference, sizeof(reference), "%.17g", value);
        NeoScript::FormatRoundTripNumber(value, general);
        Check(std::strcmp(reference, general) == 0, "round-trip text agrees with nearest C locale formatting");
    }
    char text[NeoScript::FixedNumberBufferSize];
    const double maximum = (std::numeric_limits<double>::max)();
    Check(NeoScript::FormatFixedNumber(-maximum, 9, text) && std::strlen(text) == 320 &&
        std::string(text).substr(310) == ".000000000", "fixed holds the full negative binary64 maximum");
    Check(!NeoScript::FormatFixedNumber(std::numeric_limits<double>::infinity(), 0, text) &&
        !NeoScript::FormatFixedNumber(std::numeric_limits<double>::quiet_NaN(), 0, text), "fixed delegates non-finite spelling");
    std::setlocale(LC_NUMERIC, savedLocale.c_str());
    if (savedRounding != -1) std::fesetround(savedRounding);
}
}

int main()
{
    Run(false);
    Run(true);
    Rejected();
    NumberTextRoundTrips();
    FixedFormatting();
    std::printf("NeoCore math: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
