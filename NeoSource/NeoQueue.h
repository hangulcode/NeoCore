#pragma once

#include <chrono>
#include <list>
#include <map>

namespace NeoScript
{
struct AsyncInfo;

// 전송은 제출 순서, 만료는 기한 순서다. 앞에 무제한 요청이 있어도 만료된 항목을
// 찾으려고 매번 전체 큐를 순회하지 않는다. 두 인덱스는 VM의 HTTP 잠금 안에서만 바꾼다.
class HttpQueue
{
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Fifo = std::list<AsyncInfo*>;
    using Timers = std::multimap<Time, Fifo::iterator>;

    bool Empty() const { return fifo_.empty(); }
    void Push(AsyncInfo* request);
    AsyncInfo* Pop();
    AsyncInfo* PopExpired(Time now);

private:
    Fifo fifo_;
    Timers timers_;
};
}
