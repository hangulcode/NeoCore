#include "NeoCore.h"
#include <chrono>
#include <memory>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace NeoCore;
using Clock = std::chrono::steady_clock;

const char* source = R"NC(
    import system;
    import coroutine;
    struct Node { int score; list<Node> links; };
    int frame = 0;
    int value = 0;
    void Add(int delta) { value += delta; yield; value += 2; }
    export int Tick(int actor) {
        frame += 1;
        int delta = (frame + actor) % 97;
        list<Node> dead = [];
        dead.append(Node(delta, dead));
        list<int> saved = [frame, delta, actor];
        list<int> loaded = system.jsonDecode<list<int>>(system.jsonEncode(saved));
        fn(int)->int apply = fn(int index)->int { return loaded[index] + actor; };
        value = 0;
        coroutine<fn(int)->void> task = coroutine.create(Add);
        coroutine.resume(task, apply(1));
        if (frame % 31 == 0) sleep(0);
        coroutine.resume(task, 0);
        return value + loaded[0] + dead[0].score;
    }
)NC";

void Check(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

bool SameLive(const AllocationStats& a, const AllocationStats& b)
{
    return a.strings == b.strings && a.maps == b.maps && a.lists == b.lists &&
        a.sets == b.sets && a.coroutines == b.coroutines && a.modules == b.modules &&
        a.asyncs == b.asyncs && a.vectors == b.vectors && a.arrays == b.arrays &&
        a.closures == b.closures && a.bufferBytes == b.bufferBytes;
}

void Report(const char* state, long long elapsed, long long frames, const AllocationStats& a)
{
    std::cout << state << " active_ms=" << elapsed << " frames=" << frames
        << " strings=" << a.strings << " lists=" << a.lists << " coroutines=" << a.coroutines
        << " modules=" << a.modules << " closures=" << a.closures
        << " buffers=" << a.bufferBytes << " pool=" << a.poolBytes
        << " idle=" << a.stringIdleBytes << std::endl;
}

void Tick(Instance& instance, int actor, long long frame)
{
    Result r = instance.Call("Tick", {Scalar::Int(actor)});
    const std::string where = "frame " + std::to_string(frame) + " actor " + std::to_string(actor);
    Check(r.ok() && r.suspended() == (frame % 31 == 0), where + " suspension " + r.error.message);
    if (r.suspended()) r = instance.Resume();
    const long long expected = frame + actor + 2 + 2 * ((frame + actor) % 97);
    Check(r.ok() && !r.suspended() && r.value.kind() == Scalar::Kind::Int &&
        r.value.asInt() == expected, where + " result " + r.error.message);
}

const char* sceneSource = R"NC(
    import coroutine;
    struct Node { int id; list<Node> links; };
    list<Node> nodes = [];
    int state = 0;
    void Wave(int id) {
        list<int> data = [id, 17];
        fn()->int score = fn()->int { return data[0] + data[1]; };
        yield;
        state = score();
    }
    export int Spawn(int id) {
        nodes.append(Node(id, nodes));
        coroutine<fn(int)->void> task = coroutine.create(Wave);
        coroutine.resume(task, id);
        sleep(0);
        coroutine.resume(task, id);
        return state + nodes[0].id;
    }
)NC";

void Scenes(Runtime& runtime, Program& program, int count)
{
    Error error;
    AllocationStats baseline;
    for (int scene = 0; scene < count; ++scene) {
        const std::string where = "scene " + std::to_string(scene);
        auto player = program.CreateInstance(error);
        Check(player && error.ok(), where + " player " + error.message);
        auto npc = program.CreateInstance(error);
        Check(npc && error.ok(), where + " npc " + error.message);
        const auto a = player->Id(), b = npc->Id();
        Check(a != b && runtime.FindInstance(a) == player.get() && runtime.FindInstance(b) == npc.get(),
            where + " identity");
        Check(player->Call("Spawn", {Scalar::Int(scene)}).suspended(), where + " player spawn");
        Check(npc->Call("Spawn", {Scalar::Int(scene + 1)}).suspended(), where + " npc spawn");
        runtime.CollectGarbage();
        switch (scene % 4) {
        case 0: {
            const auto r = npc->Resume();
            Check(r.ok() && !r.suspended() && r.value.kind() == Scalar::Kind::Int &&
                r.value.asInt() == 2LL * (scene + 1) + 17, where + " npc resume " + r.error.message);
            break;
        }
        case 1: Check(npc->Cancel(error), where + " cancel " + error.message); break;
        case 2: Check(npc->Reset(error) && npc->Id() == b, where + " reset " + error.message); break;
        case 3: break;
        }
        npc.reset();
        Check(!runtime.FindInstance(b), where + " stale npc");
        runtime.CollectGarbage();
        const auto r = player->Resume();
        Check(r.ok() && !r.suspended() && r.value.kind() == Scalar::Kind::Int &&
            r.value.asInt() == 2LL * scene + 17, where + " player resume " + r.error.message);
        player.reset();
        Check(!runtime.FindInstance(a), where + " stale player");
        runtime.CollectGarbage();
        if (scene == 0 || (scene + 1) % 1000 == 0 || scene + 1 == count) {
            runtime.CollectGarbage(true);
            const auto stats = GetAllocationStats();
            if (!scene) baseline = stats;
            Check(SameLive(stats, baseline) && !runtime.GetCollectionStats().HasPendingWork(),
                where + " unfinished scene cleanup");
            if (!scene || (scene + 1) % 10000 == 0 || scene + 1 == count)
                std::cout << "scenes=" << scene + 1 << " instances=" << 2LL * (scene + 1)
                          << " pool=" << stats.poolBytes << " lists=" << stats.lists
                          << " coroutines=" << stats.coroutines << " closures=" << stats.closures << std::endl;
        }
    }
}

using Actors = std::vector<std::unique_ptr<Instance>>;

Actors CreateActors(Program& program)
{
    Error error;
    Actors actors;
    for (int i = 0; i < 16; ++i) {
        actors.push_back(program.CreateInstance(error));
        Check(actors.back() && error.ok(), error.message);
    }
    return actors;
}

void Frame(Runtime& runtime, const Actors& actors, long long number)
{
    int id = 0;
    for (const auto& actor : actors) Tick(*actor, id++, number);
    runtime.CollectGarbage();
}

void Drain(Runtime& runtime, Program& program, int budget)
{
    const auto actors = CreateActors(program);
    Frame(runtime, actors, 1);
    runtime.CollectGarbage(true);
    const auto baseline = GetAllocationStats();
    for (int i = 2; i <= 4800; ++i) Frame(runtime, actors, i);
    const auto queued = runtime.GetCollectionStats();
    std::cout << "budget=" << budget << " pending=" << queued.pendingDestruction
              << " candidates=" << queued.pendingCandidates << std::endl;
    // 새 입력을 중지한 다음 강제 수집 없이 원래의 생존 객체 수로 돌아오는지 확인한다.
    int calls = 0;
    const int limit = 30000 + 8000000 / budget;
    while (runtime.GetCollectionStats().HasPendingWork() && calls < limit) {
        runtime.CollectGarbage();
        ++calls;
    }
    const auto stats = GetAllocationStats();
    std::cout << "idle_calls=" << calls << " lists=" << stats.lists
              << " closures=" << stats.closures << std::endl;
    Check(!runtime.GetCollectionStats().HasPendingWork() && SameLive(stats, baseline),
        "idle collection did not return to baseline");
}

void Soak(Runtime& runtime, Program& program, int seconds)
{
    const auto actors = CreateActors(program);
    auto previous = Clock::now();
    Clock::duration active = Clock::duration::zero();
    long long frames = 0;
    AllocationStats baseline;
    do {
        const auto start = Clock::now();
        Frame(runtime, actors, ++frames);
        if (frames == 1 || frames % 3600 == 0) {
            runtime.CollectGarbage(true);
            const auto stats = GetAllocationStats();
            if (frames == 1) baseline = stats;
            Report("running", std::chrono::duration_cast<std::chrono::milliseconds>(active).count(), frames, stats);
            Check(SameLive(stats, baseline) && !runtime.GetCollectionStats().HasPendingWork(),
                "live allocations changed at checkpoint");
        }
        std::this_thread::sleep_until(start + std::chrono::microseconds(16667));
        const auto now = Clock::now();
        if (now - previous < std::chrono::seconds(2)) active += now - previous;
        else std::cout << "gap_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(now - previous).count()
                       << " excluded at frame " << frames << std::endl;
        previous = now;
    } while (active < std::chrono::seconds(seconds));
    runtime.CollectGarbage(true);
    Check(SameLive(GetAllocationStats(), baseline), "live allocations changed at end");
    Report("elapsed", std::chrono::duration_cast<std::chrono::milliseconds>(active).count(), frames, GetAllocationStats());
}
}

int main(int argc, char** argv)
{
    try {
        Check(argc == 3, "use --soak-seconds N, --scenes N or --drain-budget N");
        const bool scenes = std::string(argv[1]) == "--scenes";
        const bool drain = std::string(argv[1]) == "--drain-budget";
        Check(scenes || drain || std::string(argv[1]) == "--soak-seconds", "unexpected mode");
        const std::string arg = argv[2];
        Check(!arg.empty() && arg.find_first_not_of("0123456789") == std::string::npos, "invalid count");
        const int count = std::stoi(arg);
        Check(count > 0, "expected a positive count");
        const auto before = GetAllocationStats();
        Error error;
        auto runtime = Runtime::Create(error);
        Check(runtime && error.ok(), error.message);
        runtime->SetCollectionBudget(drain ? count : 256);
        runtime->SetDeferredDestruction(true);
        auto program = runtime->Compile(scenes ? sceneSource : source, error, "endurance.nc");
        Check(program && error.ok(), error.message);
        if (scenes) Scenes(*runtime, *program, count);
        else if (drain) Drain(*runtime, *program, count);
        else Soak(*runtime, *program, count);
        program.reset();
        runtime->CollectGarbage(true);
        Check(!runtime->GetCollectionStats().HasPendingWork(), "unfinished cleanup");
        runtime.reset();
        const auto after = GetAllocationStats();
        Report("teardown", 0, 0, after);
        Check(SameLive(before, after) && before.poolBytes == after.poolBytes, "leak after teardown");
        std::cout << "PASS" << std::endl;
        return 0;
    }
    catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << std::endl;
        return 1;
    }
}
