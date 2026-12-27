#pragma once
#include <atomic>
#include "NeoCoreOptions.h"
#include "NeoJobLibrary.h"

namespace NeoCore
{
class Program;
// 소유 인스턴스가 리셋되거나 사라지면 다른 인스턴스에 핸들 별칭이 남아 있어도 풀을 닫는다.
class InstanceJobs final : public NeoCoreBackend::JobFactory
{
public:
    InstanceJobs(const CompileOptions& options, const std::string& requester)
        : options_(options), requester_(requester) {}
    ~InstanceJobs() { Close(); }
    std::shared_ptr<NeoCoreBackend::JobPool> Open(std::string module, std::int64_t workers,
        NeoCoreBackend::JobCall call = {}) override;
    static std::unique_ptr<Program> LoadWorker(const std::vector<std::uint8_t>& image,
        const std::atomic<bool>& stop, Error& error);
    static std::uint64_t CollectWorker(Program& program, bool idle, std::uint64_t previous);
    void Close();
private:
    const CompileOptions& options_;
    const std::string& requester_;
    // 기본 실행기의 마지막 소유권은 작업 풀을 닫은 호스트 스레드에서 놓는다.
    std::shared_ptr<IJobExecutor> defaultExecutor_;
    std::vector<std::weak_ptr<NeoCoreBackend::JobPool>> pools_;
};
}
