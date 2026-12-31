#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>

struct sljit_compiler;

namespace NeoCore {
namespace Jit {

// 한 프로그램의 코드만 보관한다. 빌드와 조회는 호출자가 동기화하며,
// 발행된 함수 주소는 캐시가 파괴될 때까지 유지된다.
class CodeCache
{
public:
    explicit CodeCache(std::size_t byteLimit);
    ~CodeCache();
    CodeCache(const CodeCache&) = delete;
    CodeCache& operator=(const CodeCache&) = delete;

    // 한 묶음의 함수가 페이지를 공유한다. 발행 전에는 주소를 노출하지 않는다.
    static bool CanPublish();
    bool Begin(std::size_t bytes);
    bool Emit(std::uint32_t functionId, sljit_compiler* compiler);
    bool Publish();
    void Discard();
    void* Find(std::uint32_t functionId) const;
    std::size_t PageSize() const { return pageSize_; }
    std::size_t MappedBytes() const { return mappedBytes_; }

private:
    struct Block;
    struct Entry { Block* block; void* address; };
    const std::size_t limit_;
    const std::size_t pageSize_;
    std::size_t mappedBytes_ = 0;
    Block* pending_ = nullptr;
    Block* published_ = nullptr;
    std::unordered_map<std::uint32_t, Entry> entries_;
};

} // namespace Jit
} // namespace NeoCore
