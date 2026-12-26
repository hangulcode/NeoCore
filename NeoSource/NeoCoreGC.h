#pragma once
#include <cstdint>

namespace NeoCore
{
// created와 destroyed는 VM 생성 이후 누적값이다. 아직 반환하지 않은 수에는 지연 해제 대기도 포함된다.
struct ObjectCounts
{
    std::uint64_t created = 0;
    std::uint64_t destroyed = 0;
    std::uint64_t pendingDestruction = 0;
    std::uint64_t Outstanding() const { return created - destroyed; }
};

// 공유 VM의 객체 수명 통계. 같은 풀을 쓰는 구조체, 목록, 캡처 셀도 따로 집계한다.
struct ObjectStats
{
    ObjectCounts plainRecords;  // 소유 참조 필드가 없는 구조체
    ObjectCounts ownedRecords;  // 소유 참조 필드가 있는 구조체
    ObjectCounts lists;         // 일반 목록과 타입 정보가 없는 태그 저장소
    ObjectCounts cells;
    ObjectCounts maps;
    ObjectCounts sets;
    ObjectCounts closures;
    ObjectCounts arrays;
    ObjectCounts strings;
    ObjectCounts nativeFunctions;
    ObjectCounts coroutines;
    ObjectCounts modules;
    ObjectCounts asyncs;
};

// 프레임 수집 한 번의 지연 파괴 작업량이다. 순환 검사와 빈 페이지 반환은 따로 진행한다.
struct FrameCollectionStats
{
    std::uint32_t budget = 0;         // 이번 호출에 배정한 기본 예산
    std::uint32_t nextBudget = 0;     // 다음 호출의 기본 예산
    std::uint32_t ceiling = 0;        // 다음 호출의 가변 상한
    std::uint64_t pendingUnits = 0;   // 부모 완료와 아직 방문하지 않은 칸
    std::uint64_t processedUnits = 0; // 추가 작업을 포함한 실제 처리량
    std::uint32_t extraUnits = 0;     // 여유 시간으로 처리한 양
};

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
    // 순환 탐색 작업 목록과 전역 경로 표가 확보한 메모리의 합이다.
    std::uint64_t scratchBytes = 0;
    // 긴급 회수를 포함해 가장 최근 정리에서 반환한 빈 풀 페이지의 바이트 수다.
    // 반환할 페이지가 없으면 0이다. 순환 탐색 버퍼나 객체 자체의 크기는 제외한다.
    std::int64_t lastTrimmedBytes = 0;
    // 취소한 탐색 횟수와 파괴 경로를 지난 객체 수는 VM 생성 이후 누적값이다.
    std::uint64_t restarts = 0;
    std::uint64_t destroyed = 0;
    // 현재 처리 중인 부모를 포함한 지연 파괴 잔량이다. 순환 그룹의 작업은 inProgress로 본다.
    std::uint64_t pendingDestruction = 0;
    // 진행 중인 그래프 탐색과 소유자 없이 완료되어 회수를 기다리는 HTTP 요청을 포함한다.
    bool inProgress = false;
    // 연속 순증을 확인하고 최외곽 스크립트 호출이 끝난 뒤 완료한 전체 회수 횟수다.
    std::uint64_t emergencyCollections = 0;
    bool HasPendingWork() const { return inProgress || pendingCandidates != 0 || pendingDestruction != 0; }
};
}
