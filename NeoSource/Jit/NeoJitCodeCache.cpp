#include "NeoJitCodeCache.h"
#include "NeoSljit.h"
#include <new>
#include <algorithm>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstring>
#include <vector>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace NeoCore {
namespace Jit {

static std::size_t SystemPageSize()
{
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
#else
    const long size = sysconf(_SC_PAGESIZE);
    return size > 0 ? static_cast<std::size_t>(size) : 0;
#endif
}

#ifdef NEOCORE_WIN64_UNWIND
// 코드 슬롯이 홀수이면 끝에 빈 슬롯 하나를 둬서 4바이트 정렬을 유지한다.
static std::size_t UnwindSize(const NeoWin64Unwind* info)
{
    return (4u + 2u * info->count + 3u) & ~3u;
}
#endif

struct CodeCache::Block
{
    unsigned char* data;
    std::size_t size;
    std::size_t used;
    Block* next;
#ifdef NEOCORE_WIN64_UNWIND
    // 블록 앞에서부터 기계어를 쓰고, 뒤에서부터 복구 정보를 쓴다.
    std::size_t infoStart;
    std::vector<RUNTIME_FUNCTION> functions;
    PRUNTIME_FUNCTION registered;
#endif

    explicit Block(std::size_t bytes) : data(nullptr), size(bytes), used(0), next(nullptr)
#ifdef NEOCORE_WIN64_UNWIND
        , infoStart(bytes), registered(nullptr)
#endif
    {}

    std::size_t CodeLimit() const
    {
#ifdef NEOCORE_WIN64_UNWIND
        return infoStart - functions.size() * sizeof(RUNTIME_FUNCTION);
#else
        return size;
#endif
    }

    ~Block()
    {
        if (!data) return;
#ifdef _WIN32
#ifdef NEOCORE_WIN64_UNWIND
        // 등록 해제 실패 시 OS가 참조하는 표와 코드를 함께 보존한다.
        if (registered && !RtlDeleteFunctionTable(registered)) return;
#endif
        VirtualFree(data, 0, MEM_RELEASE);
#else
        munmap(data, size);
#endif
    }
};

CodeCache::CodeCache(std::size_t byteLimit)
    : limit_(byteLimit), pageSize_(SystemPageSize())
{
}

CodeCache::~CodeCache()
{
    delete pending_;
    while (published_)
    {
        Block* block = published_;
        published_ = block->next;
        delete block;
    }
}

// 빌드에 컴파일러가 있어도 실행 페이지를 발행할 수 없는 환경이 있다.
// 실제 코드와 같은 할당·보호 경로만 거치고 시험용 코드는 실행하지 않는다.
bool CodeCache::CanPublish()
{
    CodeCache probe(1024 * 1024);
    if (!probe.Begin(1)) return false;
    sljit_compiler* compiler = sljit_create_compiler(nullptr);
    if (!compiler) return false;
    const bool emitted = sljit_emit_enter(compiler, 0, SLJIT_ARGS0V(), 1, 0, 0) == SLJIT_SUCCESS &&
        sljit_emit_return_void(compiler) == SLJIT_SUCCESS && probe.Emit(0, compiler);
    sljit_free_compiler(compiler);
    return emitted && probe.Publish();
}

bool CodeCache::Begin(std::size_t bytes)
{
    if (pending_ || !bytes || !pageSize_) return false;
    const std::size_t pages = 1 + (bytes - 1) / pageSize_;
    if (pages > (limit_ - mappedBytes_) / pageSize_) return false;
    const std::size_t size = pages * pageSize_;
    Block* block = new (std::nothrow) Block(size);
    if (!block) return false;
#ifdef _WIN32
    void* memory = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (memory == MAP_FAILED) memory = nullptr;
#endif
    if (!memory)
    {
        delete block;
        return false;
    }
    block->data = static_cast<unsigned char*>(memory);
    pending_ = block;
    mappedBytes_ += size;
    return true;
}

bool CodeCache::ReserveFor(std::size_t maxBytes)
{
    if (!maxBytes || !pageSize_) return false;
    if (pending_)
    {
        const std::size_t offset = (pending_->used + 15) & ~std::size_t(15);
        const std::size_t limit = pending_->CodeLimit();
        if (offset < limit && maxBytes <= limit - offset) return true;
        if (!Publish()) return false;
    }

    // 작은 프로그램은 한 페이지부터 시작한다. 큰 함수 하나는 여러 페이지에 걸쳐도 된다.
    const std::size_t preferred = (std::min)(mappedBytes_, std::size_t(64 * 1024));
    const std::size_t remaining = limit_ - mappedBytes_;
    const std::size_t available = remaining - remaining % pageSize_;
    return Begin((std::max)(maxBytes, (std::min)(preferred, available)));
}

bool CodeCache::Append(std::uint32_t functionId, sljit_compiler* compiler)
{
    if (!compiler || sljit_get_compiler_error(compiler) != SLJIT_SUCCESS) return false;
    // SLJIT의 최대 길이는 x64에서는 바이트, ARM64에서는 32비트 명령 수다.
    std::size_t bytes = compiler->size;
#if defined(SLJIT_CONFIG_ARM_64) && SLJIT_CONFIG_ARM_64
    bytes *= sizeof(std::uint32_t);
#endif
#ifdef NEOCORE_WIN64_UNWIND
    const auto* info = static_cast<const NeoWin64Unwind*>(sljit_compiler_get_user_data(compiler));
    if (!info || !info->prolog) return false;
    const std::size_t extra = UnwindSize(info) + sizeof(RUNTIME_FUNCTION);
    if (extra > limit_ || bytes > limit_ - extra) return false;
    bytes += extra;
#endif
    return ReserveFor(bytes) && Emit(functionId, compiler);
}

bool CodeCache::Emit(std::uint32_t functionId, sljit_compiler* compiler)
{
    if (!pending_ || !compiler || sljit_get_compiler_error(compiler) != SLJIT_SUCCESS ||
        entries_.count(functionId)) return false;

    // 기계어 시작 주소를 16바이트 경계에 둔다. 저장하는 슬롯은 실제 생성한 함수뿐이다.
    const std::size_t offset = (pending_->used + 15) & ~std::size_t(15);
    std::size_t limit = pending_->CodeLimit();
#ifdef NEOCORE_WIN64_UNWIND
    const auto* info = static_cast<const NeoWin64Unwind*>(sljit_compiler_get_user_data(compiler));
    if (!info || !info->prolog) return false;
    const std::size_t infoBytes = UnwindSize(info);
    // 연속된 함수의 프롤로그가 같으면 직전에 저장한 복구 정보를 공유한다.
    const bool reuse = infoBytes <= pending_->size - pending_->infoStart &&
        std::memcmp(pending_->data + pending_->infoStart, info, infoBytes) == 0;
    const std::size_t extra = sizeof(RUNTIME_FUNCTION) + (reuse ? 0 : infoBytes);
    if (extra > limit) return false;
    limit -= extra;
#endif
    if (offset >= limit) return false;
    sljit_generate_code_buffer buffer = {pending_->data + offset, limit - offset, 0};
    void* code = sljit_generate_code(compiler, SLJIT_GENERATE_CODE_BUFFER, &buffer);
    if (!code || code != buffer.buffer) return false;
    const std::size_t length = sljit_get_generated_code_size(compiler);
    if (!length || length > buffer.size) return false;

    try
    {
        entries_.emplace(functionId, Entry{pending_, code});
#ifdef NEOCORE_WIN64_UNWIND
        RUNTIME_FUNCTION entry = {};
        entry.BeginAddress = static_cast<DWORD>(offset);
        entry.EndAddress = static_cast<DWORD>(offset + length);
        entry.UnwindData = static_cast<DWORD>(pending_->infoStart - (reuse ? 0 : infoBytes));
        pending_->functions.push_back(entry);
        if (!reuse)
        {
            pending_->infoStart = entry.UnwindData;
            std::memcpy(pending_->data + pending_->infoStart, info, infoBytes);
        }
#endif
    }
    catch (const std::bad_alloc&)
    {
        entries_.erase(functionId);
        return false;
    }
    pending_->used = offset + length;
    return true;
}

bool CodeCache::Publish()
{
    if (!pending_ || !pending_->used) return false;
    Block* block = pending_;
#ifdef _WIN32
#ifdef NEOCORE_WIN64_UNWIND
    // 생성 순서가 곧 주소 순서다. 영구 표는 읽기 전용으로 바뀔 블록 안에 둔다.
    const DWORD count = static_cast<DWORD>(block->functions.size());
    auto* table = reinterpret_cast<PRUNTIME_FUNCTION>(block->data + block->CodeLimit());
    std::memcpy(table, block->functions.data(), count * sizeof(RUNTIME_FUNCTION));
    std::vector<RUNTIME_FUNCTION>().swap(block->functions);
#endif
    DWORD previous;
    if (!VirtualProtect(block->data, block->size, PAGE_EXECUTE_READ, &previous) ||
        !FlushInstructionCache(GetCurrentProcess(), block->data, block->used)
#ifdef NEOCORE_WIN64_UNWIND
        || !RtlAddFunctionTable(table, count, reinterpret_cast<DWORD64>(block->data))
#endif
        )
#else
    if (mprotect(block->data, block->size, PROT_READ | PROT_EXEC) != 0)
#endif
    {
        Discard();
        return false;
    }
#ifdef NEOCORE_WIN64_UNWIND
    block->registered = table;
#elif !defined(_WIN32)
    __builtin___clear_cache(reinterpret_cast<char*>(block->data),
                            reinterpret_cast<char*>(block->data + block->used));
#endif
    // 발행된 페이지에는 다시 쓰지 않는다.
    block->next = published_;
    published_ = block;
    pending_ = nullptr;
    return true;
}

void CodeCache::Discard()
{
    if (!pending_) return;
    for (auto it = entries_.begin(); it != entries_.end(); )
    {
        if (it->second.block == pending_) it = entries_.erase(it);
        else ++it;
    }
    mappedBytes_ -= pending_->size;
    delete pending_;
    pending_ = nullptr;
}

void* CodeCache::Find(std::uint32_t functionId) const
{
    const auto it = entries_.find(functionId);
    if (it == entries_.end() || it->second.block == pending_) return nullptr;
    return it->second.address;
}

} // namespace Jit
} // namespace NeoCore
