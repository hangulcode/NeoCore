#pragma once
#include <cstdint>

namespace NeoCore
{
// VM별 누적 작업량과 조회 시점의 대기열 상태. 같은 런타임을 쓰는 프로그램은 공유한다.
struct CollectionStats
{
    std::uint64_t candidates = 0;
    std::uint64_t objects = 0;
    std::uint64_t slots = 0;
    std::uint64_t unreachable = 0;
    std::uint64_t pendingCandidates = 0;
    std::uint64_t scratchBytes = 0;
    std::uint64_t restarts = 0;
    bool inProgress = false;
    bool HasPendingWork() const { return inProgress || pendingCandidates != 0; }
};
}
