#pragma once

#include "NeoCore.h"
#include <chrono>
#include <cstdio>
#include <thread>

inline void PrintExecutionProfile(const NeoCore::ProfileSnapshot& snapshot)
{
    std::printf("[PROFILE] active=%.6f ms complete=%s; sorted by self time\n",
        snapshot.activeNanoseconds / 1000000.0, snapshot.complete ? "true" : "false");
    std::puts("[PROFILE] kind\tcalls\tself_ms\tinclusive_ms\tself_%\tname\tsource:line");
    for (const auto& entry : snapshot.entries) {
        const double percent = snapshot.activeNanoseconds ? 100.0 * entry.selfNanoseconds / snapshot.activeNanoseconds : 0.0;
        // 줄을 적지 못한 구간의 함수는 파일 이름 뒤에 '?' 를 적는다.
        char line[16];
        if (entry.line == NeoCore::DebugLineUnknown) std::snprintf(line, sizeof(line), "?");
        else std::snprintf(line, sizeof(line), "%d", entry.line);
        std::printf("[PROFILE] %s\t%llu\t%.6f\t%.6f\t%.2f\t%s\t%s:%s\n",
            entry.kind == NeoCore::ProfileKind::Host ? "host" : "script",
            static_cast<unsigned long long>(entry.calls), entry.selfNanoseconds / 1000000.0,
            entry.inclusiveNanoseconds / 1000000.0, percent, entry.name.c_str(), entry.sourceName.c_str(), line);
    }
}

inline void PrintObjectStats(const NeoCore::ObjectStats& stats)
{
    std::puts("[OBJECTS] kind\tcreated\tdestroyed\tpending\toutstanding");
    const auto print = [](const char* kind, const NeoCore::ObjectCounts& counts) {
        if (!counts.created) return;
        std::printf("[OBJECTS] %s\t%llu\t%llu\t%llu\t%llu\n", kind,
            static_cast<unsigned long long>(counts.created), static_cast<unsigned long long>(counts.destroyed),
            static_cast<unsigned long long>(counts.pendingDestruction), static_cast<unsigned long long>(counts.Outstanding()));
    };
    print("plainRecords", stats.plainRecords);
    print("ownedRecords", stats.ownedRecords);
    print("lists", stats.lists);
    print("cells", stats.cells);
    print("maps", stats.maps);
    print("sets", stats.sets);
    print("closures", stats.closures);
    print("arrays", stats.arrays);
    print("strings", stats.strings);
    print("nativeFunctions", stats.nativeFunctions);
    print("coroutines", stats.coroutines);
    print("modules", stats.modules);
    print("asyncs", stats.asyncs);
}

inline void PrintAllocationStats()
{
    const NeoCore::AllocationStats stats = NeoCore::GetAllocationStats();
    std::printf("[ALLOC] process-global str=%d map=%d list=%d array=%d buffer=%lld bytes "
        "set=%d cor=%d mod=%d async=%d closure=%d vec=%d pool=%lld bytes\n",
        stats.strings, stats.maps, stats.lists, stats.arrays, static_cast<long long>(stats.bufferBytes),
        stats.sets, stats.coroutines, stats.modules, stats.asyncs, stats.closures, stats.vectors,
        static_cast<long long>(stats.poolBytes));
    std::printf("[ALLOC] stringIdle=%lld bytes\n", static_cast<long long>(stats.stringIdleBytes));
}

namespace NeoCoreConsoleDiagnostics
{
inline void Error(const NeoCore::Error& error)
{
    std::fprintf(stderr, "[pooltrim] %s:%d:%d: %s\n", error.sourceName.c_str(),
        error.line, error.column, error.message.c_str());
}

inline std::int64_t PrintPool(const char* stage)
{
    const NeoCore::AllocationStats stats = NeoCore::GetAllocationStats();
    std::printf("[pooltrim] %-18s pool=%lld bytes stringIdle=%lld bytes (str=%d list=%d)\n",
        stage, static_cast<long long>(stats.poolBytes), static_cast<long long>(stats.stringIdleBytes),
        stats.strings, stats.lists);
    return stats.poolBytes;
}

inline bool Call(NeoCore::Program& program, const NeoCore::ExecutionLimits& limits, const char* name, std::int64_t expected,
    const std::vector<NeoCore::Scalar>& arguments = {})
{
    const NeoCore::Result result = program.Call(name, arguments, limits);
    if (!result.ok()) { Error(result.error); return false; }
    if (result.suspended() || result.value.kind() != NeoCore::Scalar::Kind::Int || result.value.asInt() != expected)
    {
        std::fprintf(stderr, "[pooltrim] unexpected result from %s\n", name);
        return false;
    }
    return true;
}

inline int RunPoolTrim(bool debug, bool measure, bool enableJit)
{
    NeoCore::ExecutionLimits limits;
    limits.enableJit = enableJit;
    // 정적 구조체와 리스트로 값을 보유한 뒤 명시적으로 비워 풀 페이지 회수를 검사한다.
    const char* source =
        "struct Record { string path; int id; };\n"
        "list<Record> keep = [];\n"
        "export int Build(int count) {\n"
        "  for (int i in 0, count)\n"
        "    keep.append(Record(\"map/area/segment/\" .. string(i) .. \"/mesh.bin\", i));\n"
        "  return keep.len();\n"
        "}\n"
        "export int Drop() { keep = []; return keep.len(); }\n"
        "struct Node { list<Node> edges; };\n"
        "export int Cycle(int count) {\n"
        "  list<Node> edges = []; Node node = Node(edges);\n"
        "  for (int i in 0, count) edges.append(node);\n"
        "  return edges.len();\n"
        "}\n";
    const std::int64_t count = measure ? 30000 : 2048;
    const std::vector<NeoCore::Scalar> buildArguments{NeoCore::Scalar::Int(count)};
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, "pooltrim.nc", debug);
    if (!program) { Error(error); return 1; }
    // 실제 호스트에서는 프레임마다 한 번만 호출한다. 여기서는 프레임을 모의 실행한다.
    if (!Call(*program, limits, "Cycle", 512, {NeoCore::Scalar::Int(512)})) return 1;
    int steps = 0;
    while (program->GetCollectionStats().HasPendingWork() && steps < 1000)
    {
        program->CollectGarbage();
        ++steps;
    }
    const auto gc = program->GetCollectionStats();
    std::printf("[cycles] steps=%d unreachable=%llu\n", steps, static_cast<unsigned long long>(gc.unreachable));
    if (steps < 2 || gc.HasPendingWork() || gc.unreachable < 513) return 1;
    program->CollectGarbage(true);
    PrintPool("start");
    if (!Call(*program, limits, "Build", count, buildArguments)) return 1;
    const std::int64_t peak = PrintPool("after build");
    program->SetDeferredDestruction(true);
    if (!Call(*program, limits, "Drop", 0)) return 1;
    int releases = 0;
    while (program->GetCollectionStats().HasPendingWork() && releases < 10000)
    {
        program->CollectGarbage();
        ++releases;
    }
    if (releases < 2 || program->GetCollectionStats().HasPendingWork()) return 1;
    std::printf("[destroy] steps=%d\n", releases);
    program->SetDeferredDestruction(false);
    const std::int64_t dropped = PrintPool("after drop");

    program->SetEmptyPageHoldSeconds(5.0f);
    program->CollectGarbage(true);
    // 객체 회수와 페이지 반환을 함께 실행한 직후, 이 VM이 반환한 풀 페이지만 센다.
    const std::int64_t freed = program->GetCollectionStats().lastTrimmedBytes;
    const std::int64_t trimmed = PrintPool("after force trim");
    std::printf("[pooltrim] forced reclaim=%lld bytes\n", static_cast<long long>(freed));

    if (!Call(*program, limits, "Build", count, buildArguments) || !Call(*program, limits, "Drop", 0)) return 1;
    program->SetEmptyPageHoldSeconds(measure ? 1.0f : 0.01f);
    // 보유 시간은 첫 회수 요청이 빈 페이지를 발견한 시각부터 시작한다.
    program->CollectGarbage();
    const std::int64_t tooEarly = program->GetCollectionStats().lastTrimmedBytes;
    std::this_thread::sleep_for(std::chrono::milliseconds(measure ? 1100 : 20));
    program->CollectGarbage();
    const std::int64_t afterHold = program->GetCollectionStats().lastTrimmedBytes;
    std::printf("[pooltrim] before hold=%lld bytes after hold=%lld bytes\n",
        static_cast<long long>(tooEarly), static_cast<long long>(afterHold));

    if (!Call(*program, limits, "Build", count, buildArguments) || !Call(*program, limits, "Drop", 0)) return 1;
    program->SetEmptyPageHoldSeconds(0.0f);
    program->SetTrimPagesPerCall(4);
    const std::int64_t incrementalStart = PrintPool("before incremental");
    std::int64_t worstBytes = 0;
    double totalUs = 0.0;
    double worstUs = 0.0;
    int calls = 0;
    for (; calls < 100000; )
    {
        std::chrono::steady_clock::time_point started;
        if (measure) started = std::chrono::steady_clock::now();
        program->CollectGarbage();
        ++calls;
        if (measure)
        {
            const double elapsed = std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - started).count();
            totalUs += elapsed;
            if (elapsed > worstUs) worstUs = elapsed;
        }
        const std::int64_t released = program->GetCollectionStats().lastTrimmedBytes;
        if (released > worstBytes) worstBytes = released;
        if (released == 0) break;
    }
    const std::int64_t incrementalEnd = PrintPool("after incremental");
    // 현재 풀의 최대 페이지 크기는 16 KiB 이내이며, 호출당 네 장으로 제한했다.
    const bool budgetKept = worstBytes <= 4 * 16 * 1024;
    std::printf("[pooltrim] incremental calls=%d maxReleased=%lld bytes budget=%s\n",
        calls, static_cast<long long>(worstBytes), budgetKept ? "OK" : "FAIL");

    // 자동 기능 검사는 실행 시간을 측정하거나 유휴 호출 벤치를 돌리지 않는다.
    if (measure)
    {
        std::printf("[pooltrim] incremental max=%.1f us avg=%.2f us\n", worstUs, totalUs / calls);
        double idleUs = 0.0;
        for (int i = 0; i < 1000; ++i)
        {
            const auto started = std::chrono::steady_clock::now();
            program->CollectGarbage();
            idleUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
        }
        std::printf("[pooltrim] idle average=%.4f us\n", idleUs / 1000.0);
    }
    const bool passed = peak > 0 && freed > 0 && trimmed < dropped && tooEarly == 0 && afterHold > 0 &&
        budgetKept && incrementalEnd < incrementalStart && calls < 100000;
    std::printf("[%s] %s\n", measure ? "pooltrim" : "pooltrim-check", passed ? "passed" : "FAILED");
    return passed ? 0 : 1;
}
}

inline int RunPoolTrim(bool debug, bool enableJit)
{
    return NeoCoreConsoleDiagnostics::RunPoolTrim(debug, true, enableJit);
}

inline int RunPoolTrimChecks(bool debug, bool enableJit)
{
    return NeoCoreConsoleDiagnostics::RunPoolTrim(debug, false, enableJit);
}
