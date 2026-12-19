#pragma once
#include <cstdint>

namespace NeoCore
{
// VM별 누적 작업량과 조회 시점의 대기열 상태. 같은 런타임을 쓰는 프로그램은 공유한다.
struct CollectionStats
{
    // 누적값이다. 두 시점의 차이로 실제 작업량을 구한다. 재시작한 방문도 포함한다.
    // slots는 탐색 위치 수다. 해시 테이블은 빈 버킷도 한 칸으로 센다.
    std::uint64_t candidates = 0;
    std::uint64_t objects = 0;
    std::uint64_t slots = 0;
    std::uint64_t unreachable = 0;
    // 아래 값은 조회 시점의 크기다. 대기 중인 후보 수가 0이어도 탐색이 남을 수 있다.
    std::uint64_t pendingCandidates = 0;
    std::uint64_t scratchBytes = 0;
    // 가장 최근 CollectGarbage 호출이 반환한 빈 풀 페이지의 바이트 수다.
    // 반환할 페이지가 없으면 0이다. 순환 탐색 버퍼나 객체 자체의 크기는 제외한다.
    std::int64_t lastTrimmedBytes = 0;
    // 취소한 탐색 횟수와 파괴 경로를 지난 객체 수는 VM 생성 이후 누적값이다.
    std::uint64_t restarts = 0;
    std::uint64_t destroyed = 0;
    // 현재 처리 중인 부모를 포함한 지연 파괴 잔량이다. 순환 그룹의 작업은 inProgress로 본다.
    std::uint64_t pendingDestruction = 0;
    // 진행 중인 그래프 탐색과 소유자 없이 완료되어 회수를 기다리는 HTTP 요청을 포함한다.
    bool inProgress = false;
    bool HasPendingWork() const { return inProgress || pendingCandidates != 0 || pendingDestruction != 0; }
};
}
