#pragma once

#include <chrono>
#include <ctime>
#include <vector>

namespace NeoScript
{
class CNeoVMWorker;
struct BoundaryValue;
class ValueRef;

namespace TimeLibrary
{
typedef std::chrono::steady_clock MonotonicClock;
static_assert(sizeof(MonotonicClock::rep) >= 8, "NeoCore requires a 64-bit monotonic clock");

inline double ElapsedSeconds(MonotonicClock::duration elapsed)
{
    return std::chrono::duration<double>(elapsed).count();
}

// 긴 절전이나 장기간 중단 후에도 경과 시간을 먼저 좁히면 남은 시간이 다시 늘어날 수 있다.
inline int RemainingSleepMilliseconds(int remaining, std::chrono::milliseconds elapsed)
{
    if (elapsed.count() <= 0) return remaining;
    return elapsed.count() >= remaining ? 0 : remaining - static_cast<int>(elapsed.count());
}

bool Clock(CNeoVMWorker* worker, ValueRef, short args);
bool TimeMilliseconds(CNeoVMWorker* worker, ValueRef, short args);
bool TimeSpan(CNeoVMWorker* worker, ValueRef, short args);
bool TimeSpanMilliseconds(CNeoVMWorker* worker, ValueRef, short args);
bool TimeSpanSeconds(CNeoVMWorker* worker, ValueRef, short args);
bool UtcTimeMilliseconds(CNeoVMWorker* worker, ValueRef, short args);
bool UtcParts(CNeoVMWorker* worker, ValueRef, short args);
bool UtcFormatMilliseconds(CNeoVMWorker* worker, ValueRef, short args);
bool UtcParseMilliseconds(CNeoVMWorker* worker, ValueRef, short args);
bool Stopwatch(CNeoVMWorker* worker, ValueRef, short args);
// 시간 객체의 메서드. 수신자는 TimeSpan/Stopwatch 값이다.
bool SpanTotalMilliseconds(CNeoVMWorker* worker, ValueRef receiver, short args);
bool SpanTotalSeconds(CNeoVMWorker* worker, ValueRef receiver, short args);
bool SpanParts(CNeoVMWorker* worker, ValueRef receiver, short args);
bool SpanFormat(CNeoVMWorker* worker, ValueRef receiver, short args);
bool SpanAdd(CNeoVMWorker* worker, ValueRef receiver, short args);
bool SpanSubtract(CNeoVMWorker* worker, ValueRef receiver, short args);
bool SpanCompare(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchElapsed(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchElapsedMilliseconds(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchElapsedMicroseconds(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchElapsedSeconds(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchStart(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchStop(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchReset(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchRestart(CNeoVMWorker* worker, ValueRef receiver, short args);
bool WatchIsRunning(CNeoVMWorker* worker, ValueRef receiver, short args);
bool UtcCalendar(long long seconds, std::tm& calendar);
}
}
