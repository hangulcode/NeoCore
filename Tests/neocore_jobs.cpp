#include "NeoCore.h"
#include "NeoCoreJobs.h"
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <thread>

// 현재 스레드에서 지정한 순번의 할당 하나만 실패시킨다.
static thread_local int failAfter = -1;
void* operator new(std::size_t bytes)
{
    if (failAfter == 0) { failAfter = -1; throw std::bad_alloc(); }
    if (failAfter > 0) --failAfter;
    if (void* p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept
{
    try { return ::operator new(bytes); }
    catch (...) { return nullptr; }
}
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p) noexcept { std::free(p); }
#if defined(__cpp_sized_deallocation)
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#endif

namespace
{
using namespace NeoCore;
std::mutex mutex;
std::condition_variable wake;
std::set<std::thread::id> inside;
bool together = false;
std::thread::id batchHead, batchTail;
bool batchOverlap = false;

void Check(bool ok, const std::string& message)
{
    if (!ok) throw std::runtime_error(message);
}

// 서로 다른 VM이 export 본문에 동시에 도달해야 풀린다. 실행 시간으로 병렬성을 추측하지 않는다.
void Log(const char* message)
{
    const bool head = std::strstr(message, "batch-head") != nullptr;
    const bool tail = std::strstr(message, "batch-tail") != nullptr;
    if (head || tail)
    {
        // 세 번째 입력까지 도달했으면 두 번째 결과는 이미 저장됐다. 첫 번째 입력은 여기서 기다린다.
        std::unique_lock<std::mutex> lock(mutex);
        (head ? batchHead : batchTail) = std::this_thread::get_id();
        if (batchHead != std::thread::id() && batchTail != std::thread::id() && batchHead != batchTail)
        {
            batchOverlap = true;
            wake.notify_all();
        }
        wake.wait_for(lock, std::chrono::seconds(5), [] { return batchOverlap; });
        return;
    }
    if (!std::strstr(message, "parallel-barrier")) return;
    std::unique_lock<std::mutex> lock(mutex);
    inside.insert(std::this_thread::get_id());
    if (inside.size() == 2) { together = true; wake.notify_all(); }
    wake.wait_for(lock, std::chrono::seconds(5), [] { return together; });
}

const char* worker = R"(
import arithmetic;
int count = 0;
float bias = 0.0;
export void Setup(array<float> a) { bias = a[0]; }
export void Work(array<float> a, array<float> f, array<int> i) {
    count += 1;
    print("parallel-barrier");
    f.resize(1); i.resize(1);
    f[0] = arithmetic.Add(a[0], bias); i[0] = count;
}
export void BatchItem(array<float> a, array<float> f, array<int> i) {
    int value = int(a[0]);
    if (value == 1) print("batch-head");
    if (value == 3) print("batch-tail");
    f.resize(1); i.resize(1);
    if (value == 4) { f[0] = a[9]; }
    f[0] = a[0] + bias; i[0] = value;
}
export void Small(array<float> a, array<float> f, array32<int> i) {
    i.resize(1); i[0] = -123;
}
export void Yielding(array<float> a, array<float> f, array<int> i) {
    f.resize(1); yield; f[0] = a[0];
}
)";

const char* mainSource = R"(
import jobs;
JobPool pool = jobs.open("worker", 2);
array<float> a = array<float>(1);
array<float> f = array<float>(0);
array<int> i = array<int>(0);
array32<int> small = array32<int>(1);
array<int> info = array<int>(3);
export void Start() {
    a[0] = 5.0; pool.broadcast("Setup", a);
    a[0] = 10.0; pool.post("Work", a);
    a[0] = 20.0; pool.post("Work", a);
}
export int Take() {
    int id = pool.take(f, i, info);
    if (id == 0) return 0;
    if (id < 0) {
        if (info[1] != 1 || info[2] != 1) return -10;
        f.resize(info[1]); i.resize(info[2]);
        if (pool.take(f, i, info) != -id) return -11;
        id = -id;
    }
    if (info[0] != 1 || i[0] != 1 || f[0] != 5.0 + id * 10) return -12;
    return id;
}
export void More() { pool.post32("Small", a); pool.post("Absent", a); }
export bool Ordered() {
    list<array<float>> inputs = [];
    if (pool.run("BatchItem", inputs).len() != 0) return false;
    for (int j in 1, 8) {
        array<float> item = array<float>(1); item[0] = float(j);
        inputs.append(item);
    }
    list<JobResult> output = pool.run("BatchItem", inputs);
    if (output.len() != inputs.len()) return false;
    for (int k in 0, output.len()) {
        JobResult r = output[k];
        if (k == 3) {
            if (r.ok || r.error == "" || r.floats.len() != 0 || r.ints.len() != 0) return false;
        } else {
            if (!r.ok || r.error != "" || r.floats[0] != inputs[k][0] + 5.0 || r.ints[0] != k + 1) return false;
        }
    }
    return true;
}
export int SmallResult() {
    int id = pool.take32(f, small, info);
    if (id != 0 && (info[0] != 1 || small[0] != -123)) return -1;
    return id;
}
export int FailedResult() {
    int id = pool.take(f, i, info);
    if (id != 0 && (info[0] != 0 || pool.error() == "")) return -1;
    return id;
}
export bool YieldRejected() {
    list<array<float>> inputs = [a];
    list<JobResult> r = pool.run("Yielding", inputs);
    if (r.len() != 1 || r[0].ok || r[0].floats.len() != 0) return false;
    return r[0].error.find("yield is not allowed outside a coroutine") >= 0;
}
export void InvalidBatch() { list<array<float>> inputs = [a, null]; pool.run("BatchItem", inputs); }
export bool QueuedTimeout() {
    list<array<float>> inputs = [a, a];
    list<JobResult> r = pool.run("BatchItem", inputs, 0.02);
    return r.len() == 2 && r[0].error == "job timed out" && r[1].error == "job timed out";
}
export int Pending() { return pool.pending(); }
export void Discard() { pool.clear(); }
export void Close() { pool.close(); pool.close(); }
)";

int Poll(Program& main, const char* function)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do
    {
        auto result = main.Call(function);
        Check(result.ok(), result.error.message);
        const int id = static_cast<int>(result.value.asInt());
        if (id != 0) return id;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < until);
    throw std::runtime_error(function);
}

// 대기 중인 실행 요청을 보관해 clear/reset 이후 실행기로 돌아오는 경우를 결정적으로 재현한다.
class DeferredExecutor final : public IJobExecutor
{
public:
    unsigned Concurrency() const override
    {
        if (onConcurrency) onConcurrency();
        return 2;
    }
    std::function<void()> onConcurrency, onPost;
    void Post(std::function<void()> task) override
    {
        tasks.push_back(std::move(task));
        if (onPost) onPost();
    }
    void Flush()
    {
        for (auto& task : tasks) std::thread(std::move(task)).join();
        tasks.clear();
    }
    std::vector<std::function<void()>> tasks;
};

// 한 워커에 여러 작업을 미리 넣고 마지막 작업 안에서 직전 작업까지의 생존 수를 읽는다.
// Flush가 스레드를 합치므로 대기열이 비었을 때의 통계도 시간 추정 없이 확인할 수 있다.
AllocationStats beforeLastJob;
void CollectionLog(const char* message)
{
    if (std::strstr(message, "worker-gc-probe")) beforeLastJob = GetAllocationStats();
}

// 같은 이미지 로더와 작업 후 정리 경로에서 큰 전역 테이블을 읽기만 해도
// 각 작업이 전체 표를 다시 순회하던 문제를 실행 시간 대신 실제 방문 수로 확인한다.
void TestWorkerTable()
{
    std::vector<std::uint8_t> image;
    Error error;
    Check(Program::CompileImage(R"(
        struct Row { int id; string name; list<int> bag; };
        list<Row> rows = [];
        export void Setup() {
            for (int i in 0,4096) rows.append(Row(i,"row",[i]));
        }
        int Find(list<Row> input, int id) { return input[id].id; }
        export int Read(int id) { return Find(rows, id); }
    )", image, error, "table.nc", true), "compile worker table");
    std::atomic<bool> stop(false);
    auto program = InstanceJobs::LoadWorker(image, stop, error);
    Check(program && program->Run().ok() && program->Call("Setup").ok(), "prepare worker table");
    auto backlog = InstanceJobs::CollectWorker(*program, true, 0);
    const auto start = program->GetCollectionStats();
    for (int i = 0; i < 64; ++i) {
        const auto result = program->Call("Read", {Scalar::Int(i)});
        Check(result.ok() && result.value.asInt() == i, "read worker table");
        backlog = InstanceJobs::CollectWorker(*program, i == 63, backlog);
    }
    const auto end = program->GetCollectionStats();
    Check(!backlog && !end.HasPendingWork() && end.objects == start.objects && end.slots == start.slots,
        "busy and idle workers must not traverse the retained table");
}

void TestWorkerCollection()
{
    CompileOptions options;
    auto executor = std::make_shared<DeferredExecutor>();
    options.jobExecutor = executor;
    options.moduleLoader = [](const std::string&, const std::string&, ModuleSource& out, Error&) {
        out.sourceName = "worker.nc";
        out.source = R"(
int serial = 0;
int setups = 0;
list<fn()->int> saved = [];
export void Setup(array<float> input) {
    setups += 1;
    int n = int(input[0]);
    saved.append(fn()->int { return n + saved.len(); });
}
void MakeCycle(int k) {
    list<fn()->int> items = [];
    items.append(fn()->int { return k + items.len(); });
}
export void Work(array<float> input, array<float> f, array<int> i) {
    if (input[1] > 0.0) print("worker-gc-probe");
    for (int k in 0, int(input[0])) MakeCycle(k);
    i.resize(3);
    i[0] = ++serial;
    i[1] = setups;
    i[2] = saved[0]();
})";
        return true;
    };
    const auto initial = GetAllocationStats();
    const std::string owner = "owner.nc";
    InstanceJobs jobs(options, owner);
    auto pool = jobs.Open("worker", 1);
    pool->Broadcast("Setup", {41.0});
    int serial = 0;
    auto submit = [&](int count, int cycles, bool probe) {
        for (int n = 0; n < count; ++n)
            pool->Post("Work", {double(cycles), probe && n + 1 == count ? 1.0 : 0.0}, false);
        executor->Flush();
        Check(pool->Pending() == count, "collection changed pending result count");
        for (int n = 0; n < count; ++n) {
            const auto* result = pool->Peek(false);
            Check(result && result->error.empty(), result ? result->error : "missing worker output");
            Check(result->ints == std::vector<std::int64_t>({++serial, 1, 42}),
                "worker collection changed globals, broadcast data or copied output");
            pool->Consume(false);
        }
        Check(pool->Pending() == 0, "worker still pending after consuming results");
    };
    submit(1, 0, false);
    const auto warm = GetAllocationStats();
    Check(warm.closures == initial.closures + 1, "setup closure retained");
    const int cycles = 1024;
    SetLogHandler(CollectionLog, nullptr);
    submit(9, cycles, true);
    SetLogHandler(nullptr, nullptr);
    Check(beforeLastJob.closures >= warm.closures && beforeLastJob.closures <= warm.closures + 2 * cycles,
        "busy worker did not catch up on cyclic garbage");
    for (int n = 0; n < 3; ++n) {
        if (n) submit(1, cycles, false);
        const auto idle = GetAllocationStats();
        Check(idle.closures == warm.closures && idle.lists == warm.lists, "idle worker retained garbage");
        Check(idle.poolBytes < beforeLastJob.poolBytes, "idle worker retained empty pool pages");
    }
    pool->Close();

    // run의 결과를 받자마자 다시 제출하거나 닫는다. 정리 중인 작업은 pending에 포함되지 않는다.
    options.jobExecutor.reset();
    pool = jobs.Open("worker", 1);
    pool->Broadcast("Setup", {41.0});
    for (int n = 1; n <= 4; ++n) {
        auto batch = pool->Run("Work", {{double(cycles), 0.0}}, std::chrono::steady_clock::time_point::max());
        Check(batch.size() == 1 && batch[0].error.empty() &&
            batch[0].ints == std::vector<std::int64_t>({n, 1, 42}), "lost worker state across batches");
        Check(pool->Pending() == 0, "published batch is still counted as executing");
    }
    pool->Close();
    const auto closed = GetAllocationStats();
    Check(closed.closures == initial.closures && closed.lists == initial.lists, "worker globals leaked on close");
}

void TestJobReentry(bool debug)
{
    const char* source = R"(
        import jobs;
        JobPool saved;
        array<float> data = array<float>(1);
        export int Notify(int n) { return 12 / n; }
        export string OpenText() { JobPool p=jobs.open("worker", 2); return "opened"; }
        export int OpenCount() { JobPool p=jobs.open("worker", 2); return p.workers(); }
        export list<int> OpenList() { JobPool p=jobs.open("worker", 2); return [p.workers()]; }
        export void Keep() { saved=jobs.open("worker", 2); }
        export int Pending() { return saved.pending(); }
        export int Submit() { return saved.post("Work", data); }
        export int Compact() { JobPool p=jobs.open("worker", 2); return p.post32("Small", data); }
        export int Batch() {
            list<array<float>> inputs=[data,data];
            return saved.run("Work", inputs, 2.0).len();
        }
    )";
    CompileOptions options;
    auto executor = std::make_shared<DeferredExecutor>();
    options.jobExecutor = executor;
    std::function<void()> onLoad, onImport, onKey;
    int loads = 0;
    options.moduleLoader = [&](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        ++loads;
        const auto& notify = name == "worker" ? onLoad : onImport;
        if (notify) notify();
        out.source = name == "worker" ?
            "import dep; export void Work(array<float> a,array<float> f,array<int> i){dep.Touch();}" :
            "public void Touch(){}";
        out.sourceName = name + ".nc";
        return true;
    };
    options.moduleCacheKey = [&](const std::string& name, const std::string&) {
        if (onKey) onKey();
        return name;
    };
    Error error;
    auto program = Program::Compile(source, error, "job_callbacks.nc", debug, options);
    Check(bool(program), error.message);
    auto self = program->CreateInstance(error);
    auto other = program->CreateInstance(error);
    Check(self && other, error.message);
    const auto expectInt = [&](const char* name, std::int64_t expected) {
        auto result = self->Call(name);
        Check(result.ok() && result.value.asInt() == expected, std::string(name) + " " + result.error.message);
    };
    const auto fail = [&] { self->Call("Notify", {Scalar::Int(0)}); };
    std::string expected = "integer division by zero";
    const auto expectFailure = [&](const char* name) {
        const auto live = program->GetObjectStats().nativeFunctions.Outstanding();
        const auto result = self->Call(name);
        Check(!result.ok() && result.error.message.find(expected) != std::string::npos,
            std::string(name) + " must report the nested error: " + result.error.message);
        Check(program->GetObjectStats().nativeFunctions.Outstanding() == live, std::string(name) + " leaked a pool");
        auto next = self->Call("Notify", {Scalar::Int(3)});
        Check(next.ok() && next.value.asInt() == 4, std::string(name) + " prevented the next call");
    };

    // 다른 인스턴스의 실패와 거부는 콜백이 처리한다.
    onLoad = [&] {
        Check(!other->Call("Missing").ok(), "other instance refusal");
        Check(!other->Call("Notify", {Scalar::Int(0)}).ok(), "other instance failure");
        Check(self->Call("Notify", {Scalar::Int(2)}).ok(), "successful loader reentry");
    };
    expectInt("OpenCount", 2);

    // 자기 인스턴스를 잘못 부르면 실행 중 실패와 같이 로딩과 제출을 멈춘다.
    ExecutionLimits limits;
    limits.instructionBudget = 1000;
    const std::vector<std::pair<const char*, std::function<void()>>> refusals = {
        {"exported function not found: Missing", [&] { self->Call("Missing"); }},
        {"time-limited execution is not allowed", [&] { self->Call("Notify", {Scalar::Int(2)}, limits); }},
    };
    for (const auto& refusal : refusals)
    {
        expected = refusal.first;
        loads = 0;
        onLoad = {};
        executor->onConcurrency = refusal.second;
        expectFailure("OpenCount");
        Check(loads == 0, "called loader after a refused call in the executor query");
        executor->onConcurrency = {};
        onLoad = refusal.second;
        expectFailure("OpenText");
        Check(loads == 1, "loaded an import after a refused call in the entry loader");
        onLoad = {};
        Check(self->Call("Keep").ok(), "save pool for refused calls");
        executor->onPost = refusal.second;
        expectFailure("Submit");
        expectInt("Pending", 0);
        executor->Flush();
        expectFailure("Batch");
        expectInt("Pending", 0);
        executor->onPost = {};
        executor->Flush();
    }
    expected = "integer division by zero";
    loads = 0;
    executor->onConcurrency = fail;
    expectFailure("OpenCount");
    Check(loads == 0, "called loader after executor query failed");
    executor->onConcurrency = {};
    onLoad = fail;
    for (const char* name : {"OpenList", "OpenText", "OpenCount"}) expectFailure(name);
    Check(loads == 3, "loaded an import after the entry loader failed");
    onLoad = {};
    onKey = fail;
    expectFailure("OpenText");
    Check(loads == 4, "called the dependency loader after the cache key failed");
    onKey = {};
    onImport = fail;
    expectFailure("OpenList");
    onImport = {};
    expectInt("OpenCount", 2);

    // 실행기가 이미 받은 작업자 콜백은 남겨 두되 실패한 호출의 작업은 취소한다.
    Check(self->Call("Keep").ok(), "save pool");
    executor->onPost = fail;
    expectFailure("Compact");
    executor->Flush();
    expectFailure("Batch");
    Check(executor->tasks.size() == 1, "scheduled another worker after a nested failure");
    expectInt("Pending", 0);
    executor->Flush();
    expectFailure("Submit");
    expectInt("Pending", 0);
    executor->Flush();
    executor->onPost = [&] { Check(self->Call("Notify", {Scalar::Int(2)}).ok(), "successful executor reentry"); };
    auto posted = self->Call("Submit");
    Check(posted.ok() && posted.value.asInt() > 0, "submit after callback failures");
    executor->onPost = fail;
    expectFailure("Batch");
    expectInt("Pending", 1);
    executor->Flush();
    expectInt("Pending", 1);
}

void TestExecutorLifetime()
{
    CompileOptions options;
    options.moduleLoader = [](const std::string&, const std::string&, ModuleSource& out, Error&) {
        out.source = "export void Work(array<float> a, array<float> f, array<int> i) {}";
        out.sourceName = "worker.nc";
        return true;
    };
    const std::string owner = "owner.nc";
    InstanceJobs jobs(options, owner);
    auto executor = std::make_shared<DeferredExecutor>();
    options.jobExecutor = executor;
    std::weak_ptr<IJobExecutor> lifetime = executor;
    auto pool = jobs.Open("worker", 1);
    pool->Post("Work", {}, false);
    Check(executor->tasks.size() == 1, "submitted one worker callback");

    // close가 끝난 뒤에도 워커가 마지막 풀 참조를 가진 상태로 실행기를 먼저 해제한다.
    auto task = std::move(executor->tasks.front());
    std::mutex gate;
    std::unique_lock<std::mutex> hold(gate);
    bool drained = false;
    std::thread lateWorker([pool, &gate, &task, &drained] {
        std::lock_guard<std::mutex> lock(gate);
        task();
        drained = pool->Pending() == 0;
    });
    pool->Close();
    pool.reset();
    options.jobExecutor.reset();
    executor.reset();
    const bool released = lifetime.expired();
    hold.unlock();
    lateWorker.join();
    Check(drained, "late callback leaves the closed pool empty");
    Check(released, "worker-held pool must not keep the executor alive");

    // 실행기가 먼저 사라졌다면 요청을 대기열에 남기거나 배치 완료를 기다리지 않는다.
    options.jobExecutor = std::make_shared<DeferredExecutor>();
    auto abandoned = jobs.Open("worker", 1);
    options.jobExecutor.reset();
    bool postRejected = false, runRejected = false;
    try { abandoned->Post("Work", {}, false); }
    catch (const std::runtime_error&) { postRejected = true; }
    Check(postRejected && abandoned->Pending() == 0, "expired executor rejects post and rolls back");
    try { abandoned->Run("Work", {{1.0}, {2.0}}, std::chrono::steady_clock::now() + std::chrono::seconds(2)); }
    catch (const std::runtime_error&) { runRejected = true; }
    Check(runRejected && abandoned->Pending() == 0, "expired executor rejects the entire batch");
    abandoned->Close();
}

// 단일 코어 CI에서도 두 OS 스레드가 차례로 장벽에 들어갈 수 있다.
class TwoThreadExecutor final : public IJobExecutor
{
public:
    unsigned Concurrency() const override { return 2; }
    void Post(std::function<void()> task) override { threads.emplace_back(std::move(task)); }
    ~TwoThreadExecutor() { for (auto& thread : threads) thread.join(); }
private:
    std::vector<std::thread> threads;
};

std::set<std::thread::id> spinning;
int unexpected = 0;

void CloseLog(const char* message)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (std::strstr(message, "worker-spinning")) spinning.insert(std::this_thread::get_id());
    else ++unexpected;
    wake.notify_all();
}

void CloseError(const char*)
{
    std::lock_guard<std::mutex> lock(mutex);
    ++unexpected;
    wake.notify_all();
}

bool nativeEntered = false, releaseNative = false, queuedRan = false;
void TimeoutLog(const char* message)
{
    std::unique_lock<std::mutex> lock(mutex);
    if (std::strstr(message, "timeout-native"))
    {
        nativeEntered = true;
        wake.wait_for(lock, std::chrono::seconds(8), [] { return releaseNative; });
    }
    else if (std::strstr(message, "unexpected queued item")) queuedRan = true;
}

void TestTimeout()
{
    const char* owner = R"(
import jobs;
JobPool p = jobs.open("worker", 1);
array<float> a = array<float>(1);
export bool Partial(float seconds) {
    list<array<float>> items = [];
    for (int n in 1, 5) {
        array<float> item = array<float>(1); item[0] = float(n); items.append(item);
    }
    p.post("Quick", a);
    list<JobResult> r = p.run("Timed", items, seconds);
    if (r.len() != 4 || !r[0].ok || r[0].ints[0] != 7) return false;
    if (r[1].ok || r[1].error == "" || r[1].error == "job timed out") return false;
    for (int j in 2, 4)
        if (r[j].ok || r[j].error != "job timed out" || r[j].floats.len() != 0 || r[j].ints.len() != 0) return false;
    return true;
}
export bool Quick(float seconds) {
    list<array<float>> items = [a];
    JobResult r = p.run("Quick", items, seconds)[0];
    if (seconds == 0) return !r.ok && r.error == "job timed out";
    return r.ok && r.ints[0] == 7;
}
export bool TakePosted() {
    array<int> info = array<int>(3); array<int> i = array<int>(1); array<float> f = array<float>(0);
    return p.take(f, i, info) == 1 && info[0] == 1 && i[0] == 7 && p.pending() == 0;
}
)";
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        if (name != "worker") return false;
        out.sourceName = "worker.nc";
        out.source = R"(
int state = 7;
export void Quick(array<float> a, array<float> f, array<int> i) { i.resize(1); i[0] = state; }
export void Timed(array<float> a, array<float> f, array<int> i) {
    int n = int(a[0]);
    if (n == 1) { Quick(a, f, i); return; }
    if (n == 2) { i.resize(1); i[0] = int(a[9]); return; }
    if (n == 3) { state = 99; print("timeout-native"); while (true) { state += 1; } }
    print("unexpected queued item");
})";
        return true;
    };
    Error e;
    auto main = Program::Compile(owner, e, "timeout.nc", false, options);
    Check(bool(main), e.message);
    SetLogHandler(TimeoutLog, nullptr);
    const auto start = std::chrono::steady_clock::now();
    auto partial = main->Call("Partial", { Scalar::Float(0.5) });
    const auto waited = std::chrono::steady_clock::now() - start;
    {
        std::lock_guard<std::mutex> lock(mutex);
        releaseNative = true;
        wake.notify_all();
        Check(nativeEntered, "batch did not enter the blocking native call");
    }
    Check(partial.ok() && partial.value.asBool(), "wrong partial batch results: " + partial.error.message);
    Check(waited >= std::chrono::milliseconds(490) && waited < std::chrono::seconds(7),
        "timeout did not bound the wait independently of the native call");
    // 중단된 VM의 전역을 버리고 새 VM으로 진행하며 앞선 post 결과도 남아 있어야 한다.
    for (double seconds : {0.0, 10.0, -1.0, (std::numeric_limits<double>::max)()})
    {
        auto quick = main->Call("Quick", { Scalar::Float(seconds) });
        Check(quick.ok() && quick.value.asBool(), "pool unavailable after timeout: " + quick.error.message);
    }
    auto posted = main->Call("TakePosted");
    Check(posted.ok() && posted.value.asBool(), "timeout affected independent post");
    for (double seconds : {-2.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
        Check(!main->Call("Quick", { Scalar::Float(seconds) }).ok(), "invalid timeout accepted");
    main.reset();
    Check(!queuedRan, "expired queued item ran");
}

// 풀에 도착하기 전에 호스트 시간이 소진된 경우를 만든다. 대기 시간 추정 대신
// 실행기에 제출된 작업이 없는지 확인해 호스트 제한을 새로 시작하는 회귀도 잡는다.
void SpendSlice(const char* message)
{
    if (std::strstr(message, "spend-slice")) std::this_thread::sleep_for(std::chrono::milliseconds(30));
}

void TestHostDeadline()
{
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        if (name != "worker") return false;
        out.sourceName = "worker.nc";
        out.source = R"(
export void Spin(array<float> a, array<float> f, array<int> i) { int n=0; while(true) { n+=1; } }
export void Quick(array<float> a, array<float> f, array<int> i) { i.resize(1); i[0]=42; }
)";
        return true;
    };
    const std::string setup = R"(
import jobs;
JobPool p=jobs.open("worker",1);
list<array<float>> inputs=[array<float>(1)];
int calls=0;
bool TimedOut(list<JobResult> r) {
    return r.len()==1 && !r[0].ok && r[0].error=="job timed out" && r[0].ints.len()==0;
}
)";
    Error error;
    auto main = Program::Compile(setup + R"(
export bool Batch(float seconds) { calls+=1; return TimedOut(p.run("Spin",inputs,seconds)); }
export bool FromResume() { sleep(0); calls+=1; return TimedOut(p.run("Spin",inputs)); }
export int After() { return calls*100+p.run("Quick",inputs,5.0)[0].ints[0]; }
)", error, "host-deadline.nc", false, options);
    Check(bool(main), error.message);
    Check(main->Run().ok(), "prepare host deadline test");
    ExecutionLimits limits;
    limits.timeoutMs = 20;
    // 실행을 중단한 위치는 이미 결과가 저장된 run 다음이다. 재개해도 배치를 다시 제출하지 않는다.
    const auto start = std::chrono::steady_clock::now();
    auto result = main->Call("Batch", {Scalar::Float(2.0)}, limits);
    Check(result.ok() && result.suspended() && std::chrono::steady_clock::now() - start < std::chrono::seconds(1),
        "long batch did not yield to the host after run");
    result = main->Resume();
    Check(result.ok() && !result.suspended() && result.value.asBool(), "lost batch timeout result on resume");
    result = main->Call("FromResume", {}, limits);
    Check(result.ok() && result.suspended(), "expected sleep before batch");
    result = main->Resume();
    Check(result.ok() && result.suspended(), "resume must also bound a batch without an explicit timeout");
    result = main->Resume();
    Check(result.ok() && !result.suspended() && result.value.asBool(), "default batch timeout result");
    limits.timeoutMs = 5000;
    result = main->Call("Batch", {Scalar::Float(0.01)}, limits);
    Check(result.ok() && !result.suspended() && result.value.asBool(), "shorter user timeout must win");
    result = main->Call("After");
    Check(result.ok() && result.value.asInt() == 342, "pool reuse or batch execution count");

    auto executor = std::make_shared<DeferredExecutor>();
    options.jobExecutor = executor;
    auto top = Program::Compile(setup + R"(
print("spend-slice");
list<JobResult> batch=p.run("Quick",inputs,0.2);
export bool CheckResult() { return TimedOut(batch); }
)", error, "top-deadline.nc", true, options);
    Check(bool(top), error.message);
    limits.timeoutMs = 10;
    SetLogHandler(SpendSlice, nullptr);
    result = top->Run(limits);
    SetLogHandler(nullptr, nullptr);
    Check(result.ok() && result.suspended() && executor->tasks.empty(), "spent host time must prevent submission");
    result = top->Resume();
    Check(result.ok() && !result.suspended(), "top level resumes after the completed batch");
    result = top->Call("CheckResult");
    Check(result.ok() && result.value.asBool(), "top-level timeout result");
}

enum class CloseVia { Script, Reset, Destroy };

void TestClose(const std::string& workerEntry, const char* setup, CloseVia via)
{
    // 실제 워커 둘이 진입한 뒤 종료한다. 무한 루프를 놓친 회귀는 CTest 제한 시간에서 실패한다.
    const std::string workerSource = R"(
import coroutine;
void Spin() {
    list<string> values = ["owned"];
    array<int> buffer = array<int>(4);
    print("worker-spinning");
    while (true) { buffer[0] += values.len(); }
}
export void Queued(array<float> a, array<float> f, array<int> i) { print("unexpected job"); }
)" + workerEntry;
    const std::string owner = std::string(R"(
import jobs;
JobPool p = jobs.open("worker", 2);
array<float> a = array<float>(1);
export void Start() {
)") + setup + R"(
    p.post("Work", a); p.post("Work", a);
    for (int j in 0, 9) p.post("Queued", a);
}
export int Close() { p.close(); p.close(); return p.pending(); }
)";
    Error error;
    CompileOptions options;
    if (std::thread::hardware_concurrency() < 2) options.jobExecutor = std::make_shared<TwoThreadExecutor>();
    options.moduleLoader = [&](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        if (name != "worker") return false;
        out.source = workerSource; out.sourceName = "worker.nc"; return true;
    };
    const auto before = NeoCore::GetAllocationStats();
    auto main = Program::Compile(owner, error, "close.nc", false, options);
    Check(bool(main), error.message);
    {
        std::lock_guard<std::mutex> lock(mutex);
        spinning.clear();
        unexpected = 0;
    }
    auto started = main->Call("Start");
    Check(started.ok(), started.error.message);
    {
        std::unique_lock<std::mutex> lock(mutex);
        Check(wake.wait_for(lock, std::chrono::seconds(5), [] { return spinning.size() == 2 || unexpected; })
            && spinning.size() == 2, "two workers did not enter the expected script");
    }
    if (via == CloseVia::Script)
    {
        auto result = main->Call("Close");
        Check(result.ok() && result.value.asInt() == 0, "close left jobs or failed");
    }
    else if (via == CloseVia::Reset)
        Check(main->Reset(error), error.message);
    main.reset();
    {
        std::lock_guard<std::mutex> lock(mutex);
        Check(!unexpected, "a queued job ran, a cancelled callback resumed, or cancellation logged a script error");
    }
    const auto after = NeoCore::GetAllocationStats();
    Check(after.lists == before.lists && after.arrays == before.arrays && after.strings == before.strings
        && after.closures == before.closures && after.coroutines == before.coroutines && after.bufferBytes == before.bufferBytes,
        "worker allocations remained after close");
}

// 한 파일의 65536번째 줄에 있는 람다는 정확한 줄 번호 없이도 워커 이미지에서 실행된다.
void TestLateWorkerLambda()
{
    CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        if (name != "worker") return false;
        out.sourceName = "worker.nc";
        out.source = std::string(65533, '\n') +
            "export void Best(array<float> data, array<float> f, array<int> i){\n"
            "    list<int> all = [1, 2];\n"
            "    all.sort(fn(int x, int y)->bool {return x > y;});\n"
            "    i.resize(1); i[0] = all[0];\n"
            "}\n";
        return true;
    };
    Error error;
    auto program = Program::Compile(R"(
import jobs;
export string Probe() {
    JobPool pool = jobs.open("worker", 1);
    list<array<float>> inputs = [array<float>(1)];
    list<JobResult> results = pool.run("Best", inputs);
    pool.close();
    if (!results[0].ok) return results[0].error;
    return results[0].ints[0] == 2 ? "ok" : "wrong sort order";
}
)", error, "main.nc", false, options);
    Check(bool(program), "compile late lambda job: " + error.message);
    const Result result = program->Call("Probe");
    Check(result.ok(), "run late lambda job: " + result.error.message);
    Check(result.value.asString() == "ok", "worker lambda on line 65536: " + result.value.asString());
}

// 이미지의 진입 코드는 생성할 때 확정된다. 워커와 그 의존 모듈은 jobs.open에서
// 별도로 컴파일하므로 LoadImage에 전달한 정의를 사용한다.
void TestImageJobDefinitions()
{
    const char* source = R"(
import jobs;
export int EntryRate() { return RATE; }
export int WorkerRate() {
    JobPool pool = jobs.open("worker", 1);
    list<array<float>> inputs = [array<float>(1)];
    list<JobResult> results = pool.run("Read", inputs);
    pool.close();
    return results[0].ints[0];
}
)";
    Error error;
    CompileOptions options;
    int opens = 0;
    options.moduleLoader = [&](const std::string& name, const std::string& requester, ModuleSource& out, Error&) {
        out.sourceName = name + ".nc";
        if (name == "worker" && requester == "main.nc")
        {
            ++opens;
            out.source = R"(
import rates;
export void Read(array<float> a, array<float> f, array<int> i) {
    i.resize(1);
    i[0] = rates.Value();
}
)";
            return true;
        }
        if (name != "rates" || requester != "worker.nc") return false;
        out.source = "public int Value() { return RATE; }";
        return true;
    };
    options.defines.emplace_back("RATE", CompileDefineKind::Int, "3");
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(source, image, error, "main.nc", false, options), error.message);
    Check(opens == 0, "image compilation opened a worker");

    const auto verify = [&](int expected, const char* failure) {
        const int before = opens;
        auto program = Program::LoadImage(image, error, options);
        Check(bool(program), "load entry image: " + error.message);
        auto entry = program->Call("EntryRate");
        Check(entry.ok() && entry.value.asInt() == 3, "entry lost its compiled rate: " + entry.error.message);
        Check(opens == before, "worker loaded before jobs.open");
        auto result = program->Call("WorkerRate");
        Check(opens == before + 1, "jobs.open did not load the worker exactly once");
        if (failure)
            Check(!result.ok() && result.error.message.find(failure) != std::string::npos,
                std::string("expected worker error ") + failure + ", got " + result.error.message);
        else
            Check(result.ok() && result.value.asInt() == expected,
                "expected worker rate " + std::to_string(expected) + ": " + result.error.message);
    };
    verify(3, nullptr);
    options.defines.front().text = "9";
    verify(9, nullptr);
    options.defines.front().text = "bad";
    verify(0, "invalid literal for compile define: RATE");
    options.defines.clear();
    verify(0, "unknown variable 'RATE'");
    std::string why;
    options.symbols = PrepareSymbols({{"RATE", CompileDefineKind::Int, "7"}}, {}, why);
    Check(bool(options.symbols), why);
    verify(7, nullptr);
}

// 워커의 어느 할당이 실패해도 게시한 작업마다 결과나 오류가 하나씩 도착하고 풀을 닫을 수 있어야 한다.
void TestFailedAllocation()
{
#if !defined(_ITERATOR_DEBUG_LEVEL) || _ITERATOR_DEBUG_LEVEL == 0 // 검사용 반복자는 noexcept 이동에서도 할당한다.
    auto executor = std::make_shared<DeferredExecutor>();
    CompileOptions options;
    options.jobExecutor = executor;
    options.moduleLoader = [](const std::string& name, const std::string&, ModuleSource& out, Error&) {
        out.sourceName = name;
        out.source = "export void LongWorkerExportName(array<float> a, array<float> f, array<int> i) { i.resize(1); i[0] = 42; }";
        return name == "worker";
    };
    Error error;
    std::vector<std::uint8_t> image;
    const bool compiled = Program::CompileImage(R"(
import jobs;
JobPool p = jobs.open("worker", 1);
array<float> a = array<float>(1);
array<float> f = array<float>(1);
array<int> i = array<int>(1);
array<int> info = array<int>(3);
export void Start() { for (int n in 0,2) p.post("LongWorkerExportName", a); }
export int Finish() {
    int count = 0;
    while (p.take(f, i, info) > 0) {
        if (info[0] == 1 && i[0] != 42) return -1;
        if (info[0] == 0 && p.error() == "") return -2;
        count += 1;
    }
    if (p.pending() != 0) return -3;
    p.close();
    return count;
}
)", image, error, "failed_allocation.nc", false, options);
    Check(compiled, "failed allocation compile: " + error.message);
    for (int position = 0, reached = 1; reached; ++position)
    {
        auto main = Program::LoadImage(image, error, options);
        Check(main && main->Call("Start").ok() && executor->tasks.size() == 1, "failed allocation start");
        const auto task = std::move(executor->tasks.front());
        executor->tasks.clear();
        bool escaped = false;
        failAfter = position;
        try { task(); }
        catch (...) { escaped = true; }
        reached = failAfter < 0;
        failAfter = -1;
        const auto place = " at allocation " + std::to_string(position);
        Check(!escaped, "exception left the worker" + place);
        const auto finished = main->Call("Finish");
        Check(finished.ok() && finished.value.asInt() == 2, "lost job result" + place);
    }
#endif
}

void Test()
{
    Error error;
    CompileOptions options;
    if (std::thread::hardware_concurrency() < 2) options.jobExecutor = std::make_shared<TwoThreadExecutor>();
    const auto caller = std::this_thread::get_id();
    std::string why;
    options.symbols = PrepareSymbols({{"BASE", CompileDefineKind::Int, "4"}},
        {{"Mode", {{"Off", 0}, {"On", 4}}}}, why);
    Check(bool(options.symbols), why);
    int entries = 0, dependencies = 0;
    options.moduleLoader = [&](const std::string& name, const std::string& requester, ModuleSource& out, Error&) {
        Check(std::this_thread::get_id() == caller, "worker invoked the source loader");
        out.sourceName = name + ".nc";
        if (name == "worker" && requester == "main.nc") { ++entries; out.source = worker; return true; }
        if (name == "arithmetic" && requester == "worker.nc")
        { ++dependencies; out.source = "public float Add(float x,float y){return x+y+(int(Mode.On)-BASE);}"; return true; }
        return false;
    };
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(mainSource, image, error, "main.nc", false, options), error.message);
    auto main = Program::LoadImage(image, error, options);
    Check(bool(main), error.message);
    SetLogHandler(Log, nullptr);
    auto started = main->Call("Start");
    Check(started.ok(), started.error.message);
    std::set<int> ids;
    ids.insert(Poll(*main, "Take"));
    ids.insert(Poll(*main, "Take"));
    Check(ids == std::set<int>({1, 2}), "wrong job id, setup, isolation or resized result");
    Check(together && !inside.count(caller), "worker scripts did not execute concurrently");
    auto more = main->Call("More");
    Check(more.ok(), more.error.message);
    auto ordered = main->Call("Ordered");
    Check(ordered.ok(), ordered.error.message);
    Check(ordered.value.asBool(), "ordered batch values or error isolation");
    Check(batchOverlap && caller != batchHead && caller != batchTail, "batch did not execute concurrently");
    Check(main->Call("Pending").value.asInt() == 2, "batch consumed an asynchronous result");
    Check(Poll(*main, "SmallResult") == 3, "compact output");
    Check(Poll(*main, "FailedResult") == 4, "missing export");
    Check(main->Call("Pending").value.asInt() == 0, "unconsumed results");
    // 워커 export의 yield는 완료로 보고되지 않는다.
    auto yielded = main->Call("YieldRejected");
    Check(yielded.ok() && yielded.value.asBool(), "worker export yield reported completion: " + yielded.error.message);
    Check(!main->Call("InvalidBatch").ok(), "accepted null batch item");
    Check(main->Call("Pending").value.asInt() == 0, "partially submitted invalid batch");
    Check(main->Call("Close").ok(), "idempotent close");
    Check(!main->Call("Ordered").ok(), "closed pool ran an empty batch");
    Check(!main->Call("More").ok(), "closed pool accepted work");
    Check(entries == 1 && dependencies == 1, "module loaded more than once");
    auto deferred = std::make_shared<DeferredExecutor>();
    options.jobExecutor = deferred;
    main = Program::LoadImage(image, error, options);
    Check(main && main->Call("Start").ok() && deferred->tasks.size() == 2, "injected executor");
    auto queued = main->Call("QueuedTimeout");
    Check(queued.ok() && queued.value.asBool() && main->Call("Pending").value.asInt() == 2,
        "timeout did not remove just its own queued items");
    Check(main->Call("Discard").ok(), "clear");
    deferred->Flush();
    Check(main->Call("Pending").value.asInt() == 0, "cleared jobs produced results");
    Check(main->Call("More").ok() && main->Reset(error), "reset with pending work");
    deferred->Flush();
    Check(entries == 2 && dependencies == 2, "unexpected load on clear or reset");
    SetLogHandler(CloseLog, CloseError);
    const char* spin = "export void Work(array<float> a, array<float> f, array<int> i) { Spin(); }";
    TestClose(spin, "", CloseVia::Script);
    const std::string unreachable = R"(export void Work(array<float> a, array<float> f, array<int> i) { print("unexpected export"); })";
    TestClose(unreachable + " Spin();", "", CloseVia::Destroy);
    TestClose(unreachable + " export void Setup(array<float> a) { Spin(); }",
        "p.broadcast(\"Setup\", a);", CloseVia::Reset);
    TestClose(R"(
export void Work(array<float> a, array<float> f, array<int> i) {
    list<int> values = [2, 1]; int bias = 1;
    values.sort(fn(int x, int y)->bool { Spin(); return x + bias < y; });
    print("unexpected return from sort");
})", "", CloseVia::Script);
    TestClose(R"(
export void Work(array<float> a, array<float> f, array<int> i) {
    coroutine<fn()->void> task = coroutine.create(Spin);
    coroutine.resume(task);
    print("unexpected coroutine return");
})", "", CloseVia::Script);
    TestTimeout();
    SetLogHandler(nullptr, nullptr);
    TestHostDeadline();
    TestExecutorLifetime();
    TestJobReentry(false);
    TestJobReentry(true);
}
}
int main()
{
    try { TestLateWorkerLambda(); TestImageJobDefinitions(); TestWorkerTable(); TestWorkerCollection(); TestFailedAllocation(); Test(); }
    catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); return 1; }
    std::puts("parallel jobs passed");
    return 0;
}
