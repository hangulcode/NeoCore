#include "NeoProcessStorage.h"
#include "NeoCoreJobs.h"
#include "NeoCore.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <climits>
#include <deque>
#include <limits>
#include <list>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace NeoCore
{
namespace
{
using NeoCoreBackend::JobCall;
using NeoCoreBackend::JobResult;

// 기본 실행기는 모든 풀에서 공유한다. 실제 요청이 늘 때만 스레드를 만든다.
class ThreadExecutor final : public IJobExecutor
{
public:
    ThreadExecutor() : limit_(std::max(1u, std::thread::hardware_concurrency())) {}
#ifdef _WIN32
    // 기본 실행기는 소멸을 시작할 때까지 워커를 줄이지 않는다. 작업을 시작할 수 있는
    // 모든 스레드가 이미 끝났다면 DLL 종료 중에 완료 통지를 보낼 워커가 남아 있지 않다.
    bool AllWorkersExited() const
    {
        const unsigned count = published_.load(std::memory_order_acquire);
        if (!count) return false;
        for (unsigned i = 0; i < count; ++i)
            if (!handles_[i] || WaitForSingleObject(handles_[i], 0) != WAIT_OBJECT_0) return false;
        return true;
    }
#endif
    ~ThreadExecutor()
    {
#ifdef _WIN32
        // 종료된 스레드가 소유한 잠금을 다시 잡지 않는다.
        if (!AllWorkersExited())
#endif
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stopping_ = true;
            }
            wake_.notify_all();
        }
        for (auto& thread : threads_) thread.join();
#ifdef _WIN32
        const unsigned count = published_.load(std::memory_order_acquire);
        for (unsigned i = 0; i < count; ++i)
            if (handles_[i]) CloseHandle(handles_[i]);
#endif
    }
    unsigned Concurrency() const override { return limit_; }
    void Post(std::function<void()> task) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_back(std::move(task));
        try
        {
            if (threads_.size() < limit_ && queue_.size() + busy_ > threads_.size())
                threads_.emplace_back(&ThreadExecutor::Run, this);
        }
        catch (...) { queue_.pop_back(); throw; }
        wake_.notify_one();
    }
private:
    void Run()
    {
        std::unique_lock<std::mutex> lock(mutex_);
#ifdef _WIN32
        // 첫 작업 전에 핸들을 한 번만 기록한다. 종료 확인은 실행기 잠금이나
        // 표준 라이브러리별 native_handle 형식에 의존하지 않는다.
        const unsigned index = published_.load(std::memory_order_relaxed);
        handles_[index] = OpenThread(SYNCHRONIZE, FALSE, GetCurrentThreadId());
        published_.store(index + 1, std::memory_order_release);
#endif
        for (;;)
        {
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) return;
            auto task = std::move(queue_.front());
            queue_.pop_front();
            ++busy_;
            lock.unlock();
            task();
            lock.lock();
            --busy_;
        }
    }
    const unsigned limit_;
#ifdef _WIN32
    std::unique_ptr<HANDLE[]> handles_{new HANDLE[limit_]};
    std::atomic<unsigned> published_{0};
#endif
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> threads_;
    size_t busy_ = 0;
    bool stopping_ = false;
};

std::shared_ptr<IJobExecutor> DefaultExecutor()
{
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
    // 첫 작업을 제출할 때까지 미루지 않고 jobs.open에서 워커 모듈을 읽기 전에 거부한다.
    throw std::runtime_error("jobs.open requires thread support");
#else
    // main에서 처음 만든 실행기를 static으로 소유하면 전역 호스트보다 먼저
    // 소멸하면서 아직 중단 신호를 받지 못한 작업의 종료를 기다리게 된다.
    // 공유 지점에는 약한 참조만 두고 한 인스턴스가 처음 풀을 열 때만 잠근다.
    struct Registry
    {
        std::mutex mutex;
        std::weak_ptr<IJobExecutor> current;
    };
    static NeoCoreInternal::ProcessStorage<Registry> storage;
    Registry& registry = storage.Get();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto executor = registry.current.lock();
    if (!executor)
    {
        executor = std::make_shared<ThreadExecutor>();
        registry.current = executor;
    }
    return executor;
#endif
}

std::string Describe(const Error& error)
{
    if (error.sourceName.empty()) return error.message;
    return error.sourceName + ":" + std::to_string(error.line) + ": " + error.message;
}

struct InvocationData
{
    std::string name;
    std::vector<double> input;
};
struct Initializer : InvocationData
{
    std::uint64_t serial;
};
using Setup = std::vector<std::shared_ptr<const Initializer>>;
// 배치 결과는 입력 인덱스에 직접 넣고 마지막 항목이 완료되면 호출자를 깨운다.
struct Batch
{
    using Clock = std::chrono::steady_clock;
    Batch(size_t count, Clock::time_point until) : results(count), remaining(count), deadline(until)
    {
        // 완료된 항목만 덮어쓴다. 마감 때 미완료 입력도 원래 위치에 바로 반환할 수 있다.
        if (deadline != Clock::time_point::max())
            for (auto& result : results) result.error = "job timed out";
    }
    bool DeadlineReached() const { return deadline != Clock::time_point::max() && Clock::now() >= deadline; }
    void Finish(size_t index, JobResult result)
    {
        if (expired) return;
        results[index] = std::move(result);
        if (--remaining == 0) ready.notify_one();
    }
    std::vector<JobResult> results;
    size_t remaining;
    const Clock::time_point deadline;
    bool expired = false;
    std::condition_variable ready;
};
struct Task : InvocationData
{
    std::int64_t id = 0;
    std::uint64_t epoch = 0;
    bool compact = false;
    std::shared_ptr<const Setup> setup;
    std::shared_ptr<Batch> batch;
    size_t index = 0;
};
struct Worker
{
    // 슬롯은 주소가 고정된다. 풀 잠금 밖에서 VM이 읽는 것은 이 워커의 종료 신호 하나다.
    std::atomic<bool> stop{false};
    Batch* batch = nullptr;
    std::unique_ptr<Program> program;
    std::uint64_t serial = 0;
    std::uint64_t backlog = 0;

    void Reset()
    {
        program.reset();
        serial = backlog = 0;
    }
};

void Complete(const Result& result)
{
    if (!result.ok()) throw std::runtime_error(Describe(result.error));
    if (result.suspended()) throw std::runtime_error("worker export suspended");
}

Scalar MakeArray(Program& program, const char* type)
{
    Error error;
    auto array = program.CreateValue(type, error);
    if (!error.ok()) throw std::runtime_error(Describe(error));
    return array;
}

template<class T> void ReadOutput(const Scalar& array, std::vector<T>& out)
{
    // 이 복사 뒤에도 결과나 오류를 전달할 메모리가 남아야 한다.
    NeoCoreBackend::EnsureCopyMemory(sizeof(T) * array.Count());
    out.resize(array.Count());
    if (!out.empty()) array.ReadArray(out.data(), out.size());
}

void Invoke(Program& program, const InvocationData& call, JobResult* result, bool compact)
{
    std::vector<Scalar> args;
    args.push_back(MakeArray(program, "array<float>"));
    if (!call.input.empty())
    {
        args.front().Resize(call.input.size());
        args.front().WriteArray(call.input.data(), call.input.size());
    }
    if (result)
    {
        args.push_back(MakeArray(program, "array<float>"));
        args.push_back(MakeArray(program, compact ? "array32<int>" : "array<int>"));
    }
    Complete(program.Call(call.name, args));
    if (result)
    {
        ReadOutput(args[1], result->floats);
        if (compact) ReadOutput(args[2], result->compactInts);
        else ReadOutput(args[2], result->ints);
    }
}

class Pool final : public NeoCoreBackend::JobPool, public std::enable_shared_from_this<Pool>
{
public:
    Pool(std::vector<std::uint8_t> image, const std::shared_ptr<IJobExecutor>& executor, int limit, bool isDefault)
        : image_(std::move(image)), executor_(executor), limit_(limit), setup_(new Setup())
    {
#ifdef _WIN32
        usesDefaultExecutor_ = isDefault;
#else
        (void)isDefault;
#endif
        idle_.reserve(limit);
    }

    int Workers() const override { return limit_; }
    void Broadcast(std::string name, std::vector<double> args) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        RequireOpen();
        auto item = std::make_shared<Initializer>();
        item->serial = ++serial_;
        item->name = std::move(name);
        item->input = std::move(args);
        auto next = std::make_shared<Setup>();
        for (const auto& old : *setup_)
            if (old->name != item->name) next->push_back(old);
        next->push_back(item);
        setup_ = std::move(next);
    }

    std::int64_t Post(std::string name, std::vector<double> args, bool compact, JobCall call) override
    {
        // Post 콜백에서 마지막 스크립트 참조를 잃어도 잠금을 풀 때까지 풀을 유지한다.
        const auto self = shared_from_this();
        std::lock_guard<std::mutex> lock(mutex_);
        RequireOpen();
        if (id_ == (std::numeric_limits<std::int64_t>::max)()) throw std::overflow_error("job id exhausted");
        // 결과를 담을 자리도 지금 잡는다. 워커는 메모리가 없어도 끝난 작업을 전달해야 한다.
        NeoCoreBackend::EnsureCopyMemory(sizeof(Task) + sizeof(JobResult) + name.size());
        std::list<JobResult> place(1);
        Task task;
        task.name = std::move(name);
        task.input = std::move(args);
        task.id = ++id_;
        task.epoch = epoch_;
        task.compact = compact;
        task.setup = setup_;
        queue_.push_back(std::move(task));
        places_.splice(places_.end(), place);
        try { StartWorkers(self, call); }
        catch (...) { queue_.pop_back(); places_.pop_back(); throw; }
        return id_;
    }

    std::vector<JobResult> Run(const std::string& name, std::vector<std::vector<double>> inputs,
        Batch::Clock::time_point deadline, JobCall call) override
    {
        const auto self = shared_from_this();
        std::unique_lock<std::mutex> lock(mutex_);
        RequireOpen();
        if (inputs.empty()) return {};
        NeoCoreBackend::EnsureCopyMemory(inputs.size() * (sizeof(Task) + sizeof(JobResult) + name.size()));
        auto batch = std::make_shared<Batch>(inputs.size(), deadline);
        if (batch->DeadlineReached()) return std::move(batch->results);
        const size_t previous = queue_.size();
        try
        {
            for (size_t i = 0; i < inputs.size(); ++i)
            {
                Task task;
                task.name = name;
                task.input = std::move(inputs[i]);
                task.epoch = epoch_;
                task.setup = setup_;
                task.batch = batch;
                task.index = i;
                queue_.push_back(std::move(task));
            }
            StartWorkers(self, call);
        }
        catch (...)
        {
            // 잠금을 보유하므로 이번 호출이 추가한 일은 아직 다른 스레드가 가져갈 수 없다.
            while (queue_.size() > previous) queue_.pop_back();
            throw;
        }
        const auto done = [&batch] { return batch->remaining == 0 || batch->expired; };
        if (deadline == Batch::Clock::time_point::max())
            batch->ready.wait(lock, done);
        else if (!batch->ready.wait_until(lock, deadline, done))
            Expire(*batch);
        return std::move(batch->results);
    }

    const JobResult* Peek(bool compact) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& queue = results_[compact];
        return queue.empty() ? nullptr : &queue.front();
    }
    void Consume(bool compact) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& queue = results_[compact];
        lastError_ = std::move(queue.front().error);
        queue.pop_front();
    }
    const std::string& ErrorText() const override { return lastError_; }
    std::int64_t Pending() const override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size() + active_ + results_[0].size() + results_[1].size();
    }
    void Clear() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Discard();
    }
    void Close() override
    {
#ifdef _WIN32
        // 풀의 잠금도 종료된 워커가 소유했을 수 있다. 사용자 실행기의 수명은 호스트가 관리한다.
        const auto executor = usesDefaultExecutor_ ? std::static_pointer_cast<ThreadExecutor>(executor_.lock()) : nullptr;
        if (executor && executor->AllWorkersExited()) return;
#endif
        std::unique_lock<std::mutex> lock(mutex_);
        closed_ = true;
        for (auto& worker : workers_) worker.stop.store(true, std::memory_order_relaxed);
        Discard();
        const auto done = [this] { return active_ == 0 && cleaning_ == 0; };
#ifdef _WIN32
        if (executor)
        {
            // 대기 시간은 생존 여부를 다시 확인하는 간격이다. 시간 경과만으로 VM을 해제하지 않는다.
            while (!finished_.wait_for(lock, std::chrono::milliseconds(100), done))
                if (executor->AllWorkersExited()) return;
        }
        else
#endif
            finished_.wait(lock, done);
        idle_.clear();
        workers_.clear();
        setup_.reset();
    }

private:
    void StartWorkers(const std::shared_ptr<Pool>& self, JobCall call)
    {
        const auto executor = executor_.lock();
        if (!executor) throw std::runtime_error("job executor is no longer available");
        std::weak_ptr<Pool> weak = self;
        while (scheduled_ < limit_ && static_cast<size_t>(scheduled_) < active_ + cleaning_ + queue_.size())
        {
            if (idle_.empty())
            {
                workers_.emplace_back();
                idle_.push_back(workers_.size() - 1);
            }
            const size_t slot = idle_.back();
            executor->Post([weak, slot] { if (auto pool = weak.lock()) pool->Drain(slot); });
            idle_.pop_back();
            ++scheduled_;
            // 실행기가 이미 받은 슬롯을 먼저 기록한다. 오류 시 이번 호출의 큐 항목만 되돌린다.
            call.Check();
        }
    }

    void RequireOpen() const
    {
        if (closed_) throw std::runtime_error("job pool is closed");
    }
    void Expire(Batch& batch)
    {
        if (batch.expired) return;
        batch.expired = true;
        for (auto& worker : workers_)
            if (worker.batch == &batch) worker.stop.store(true, std::memory_order_relaxed);
        queue_.erase(std::remove_if(queue_.begin(), queue_.end(), [&batch](const Task& task) {
            return task.batch.get() == &batch;
        }), queue_.end());
        batch.ready.notify_one();
    }
    void Discard()
    {
        ++epoch_;
        for (const Task& task : queue_)
        {
            if (!task.batch) { places_.pop_front(); continue; }
            JobResult canceled;
            canceled.error = "job cleared before execution";
            task.batch->Finish(task.index, std::move(canceled));
        }
        queue_.clear();
        results_[0].clear();
        results_[1].clear();
        lastError_.clear();
    }

    void Execute(Worker& worker, const Task& task, JobResult& result) const
    {
        if (!worker.program)
        {
            Error error;
            worker.program = InstanceJobs::LoadWorker(image_, worker.stop, error);
            if (!worker.program) throw std::runtime_error(Describe(error));
            Complete(worker.program->Run());
        }
        // 제출 시점의 준비 상태를 같은 VM에 한 번씩 적용한다.
        for (const auto& init : *task.setup)
        {
            if (init->serial <= worker.serial) continue;
            Invoke(*worker.program, *init, nullptr, false);
            worker.serial = init->serial;
        }
        Invoke(*worker.program, task, &result, task.compact);
    }

    void ExecuteAndPublish(Worker& worker, const Task& task, std::unique_lock<std::mutex>& lock)
    {
        worker.batch = task.batch.get();
        ++active_;
        lock.unlock();
        JobResult result;
        result.id = task.id;
        const auto fail = [&](const char* message)
        {
            result = JobResult();
            result.id = task.id;
            try { result.error = task.name + ": " + message; }
            catch (const std::bad_alloc&) { result.error = "out of memory"; } // 짧은 문구는 할당하지 않는다.
            worker.Reset();
        };
        try { Execute(worker, task, result); }
        catch (const std::bad_alloc&) { fail("out of memory"); }
        catch (const std::exception& error) { fail(error.what()); }
        lock.lock();
        if (task.batch)
        {
            if (task.batch->DeadlineReached()) Expire(*task.batch);
            task.batch->Finish(task.index, std::move(result));
        }
        else if (epoch_ == task.epoch)
        {
            auto& ready = results_[task.compact];
            places_.front() = std::move(result);
            ready.splice(ready.end(), places_, places_.begin());
        }
        else places_.pop_front();
        worker.batch = nullptr;
        --active_;
    }

    void Drain(size_t slot)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        bool needsIdlePass = false;
        while (!queue_.empty() || needsIdlePass)
        {
            Worker& worker = workers_[slot];
            if (!queue_.empty())
            {
                Task task = std::move(queue_.front());
                queue_.pop_front();
                if (task.batch && task.batch->DeadlineReached()) { Expire(*task.batch); continue; }
                ExecuteAndPublish(worker, task, lock);
            }

            // 결과 전달과 기한 판정은 끝났다. 정리 중인 슬롯은 pending()에서 빼되,
            // 잠금을 풀어도 close()가 VM을 파괴하거나 실행기가 슬롯을 재사용할 수 없게 한다.
            const bool idle = queue_.empty();
            ++cleaning_;
            lock.unlock();
            if (worker.stop.load(std::memory_order_relaxed))
            {
                // 중간에 끊긴 전역 상태를 다음 작업에 넘기지 않는다.
                worker.Reset();
            }
            else if (worker.program)
            {
                try { worker.backlog = InstanceJobs::CollectWorker(*worker.program, idle, worker.backlog); }
                catch (const std::bad_alloc&)
                {
                    // 탐색용 할당 실패 시 VM은 후보를 복구한다. 전달한 결과와 전역은 유지하고 다음에 재시도한다.
                }
            }
            lock.lock();
            --cleaning_;
            worker.stop.store(false, std::memory_order_relaxed);
            // 분할 수집 도중 다른 워커나 clear(), 기한 만료가 남은 작업을 모두 꺼낼 수 있다.
            needsIdlePass = !closed_ && !idle && worker.program;
        }
        if (!closed_) idle_.push_back(slot);
        --scheduled_;
        finished_.notify_all();
    }
    const std::vector<std::uint8_t> image_;
    // 워커가 풀의 마지막 참조를 놓을 때 실행기까지 파괴하면 자기 스레드를 join하게 된다.
    const std::weak_ptr<IJobExecutor> executor_;
    const int limit_;
#ifdef _WIN32
    bool usesDefaultExecutor_;
#endif
    mutable std::mutex mutex_;
    std::condition_variable finished_;
    std::list<Task> queue_;
    std::list<JobResult> results_[2];
    std::list<JobResult> places_; // 대기하거나 실행 중인 게시 작업마다 하나씩 있다.
    bool closed_ = false;
    std::deque<Worker> workers_;
    std::vector<size_t> idle_;
    std::shared_ptr<const Setup> setup_;
    std::string lastError_;
    std::int64_t id_ = 0;
    std::uint64_t serial_ = 0, epoch_ = 0;
    size_t active_ = 0, cleaning_ = 0;
    int scheduled_ = 0;
};
}

std::shared_ptr<NeoCoreBackend::JobPool> InstanceJobs::Open(std::string module, std::int64_t workers, JobCall call)
{
    if (workers < 0) throw std::runtime_error("jobs.open worker count must be nonnegative");
    if (module.empty() || module.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos ||
        (module.front() >= '0' && module.front() <= '9'))
        throw std::runtime_error("jobs.open expects an import module name");
    if (!options_.jobExecutor && !defaultExecutor_) defaultExecutor_ = DefaultExecutor();
    const auto& executor = options_.jobExecutor ? options_.jobExecutor : defaultExecutor_;
    const unsigned available = executor->Concurrency();
    call.Check();
    if (!available) throw std::runtime_error("job executor has no workers");
    const auto limit = std::min<std::int64_t>(workers ? workers : available, std::min<unsigned>(available, INT_MAX));
    Error error;
    ModuleSource entry;
    std::vector<std::uint8_t> image;
    // 진입 모듈과 그 의존 모듈 모두 콜백 직후 확인한다. 오류 후 다음 로더를 부르지 않는다.
    CompileOptions checked = options_;
    checked.moduleLoader = [this, call](const std::string& name, const std::string& from, ModuleSource& out, Error& err) {
        const bool loaded = options_.moduleLoader(name, from, out, err);
        call.Check();
        return loaded;
    };
    if (options_.moduleCacheKey)
        checked.moduleCacheKey = [this, call](const std::string& name, const std::string& from) {
            auto key = options_.moduleCacheKey(name, from);
            call.Check();
            return key;
        };
    if (!checked.moduleLoader(module, requester_, entry, error))
        throw std::runtime_error("cannot load worker module " + module + ": " + Describe(error));
    if (!Program::CompileImage(entry.source, image, error, entry.sourceName.empty() ? module : entry.sourceName, true, checked))
        throw std::runtime_error(Describe(error));
    auto pool = std::make_shared<Pool>(std::move(image), executor, static_cast<int>(limit), executor == defaultExecutor_);
    pools_.erase(std::remove_if(pools_.begin(), pools_.end(),
        [](const std::weak_ptr<NeoCoreBackend::JobPool>& p) { return p.expired(); }), pools_.end());
    pools_.push_back(pool);
    return pool;
}

std::uint64_t InstanceJobs::CollectWorker(Program& program, bool idle, std::uint64_t previous)
{
    if (idle)
    {
        // 다음 요청이 없으면 순환 회수와 빈 페이지 반환을 이 워커에서 끝낸다.
        program.CollectGarbage(true);
        return 0;
    }

    program.CollectGarbage();
    const auto stats = program.GetCollectionStats();
    const auto remaining = stats.pendingCandidates + stats.pendingDestruction + (stats.inProgress ? 1 : 0);
    if (previous && remaining > previous)
    {
        // 두 작업 사이에 잔량이 더 늘면 순환 회수만 마친다. 다음 작업에서 쓸 풀은 남긴다.
        program.CollectCycles(true);
        return 0;
    }
    return remaining;
}

void InstanceJobs::Close()
{
    for (const auto& weak : pools_)
        if (auto pool = weak.lock()) pool->Close();
    pools_.clear();
    // 모든 중단·정리가 끝난 다음에만 마지막 실행기가 스레드를 합류시킬 수 있다.
    defaultExecutor_.reset();
}
}
