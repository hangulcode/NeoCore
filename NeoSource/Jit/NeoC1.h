#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>

namespace NeoScript { class CNeoVMProgram; class CNeoVMWorker; struct VarInfo; }

namespace NeoCore {
struct JitStats;
namespace Jit {

class C1State;
void Destroy(C1State* state);
bool PrepareProgram(NeoScript::CNeoVMProgram& program, std::string* error,
    std::size_t byteLimit = 32u * 1024 * 1024);

// 생성 코드 호출 규약. 2 이상은 검사에 실패한 명령, 0은 호출자로 정상 복귀한다.
enum Status { Returned = 0, Taken = 1, Redispatch = -1, Stopped = -2, CompileFailed = -3 };
struct JitVM;
using Service = std::intptr_t (*)(JitVM*, std::intptr_t);
struct JitVM
{
    NeoScript::VarInfo* frame = nullptr;
    std::intptr_t reserved = 0; // 현재 호출 창에서 이미 확보된 슬롯 수
    static constexpr int MaxInlineDepth = 3;
    int inlineCalls[MaxInlineDepth] = {}; // 검사 실패 시 바깥 호출부터 복원할 원본 명령 위치
    NeoScript::VarInfo* globals = nullptr;
    NeoScript::CNeoVMWorker* worker = nullptr;
    NeoScript::CNeoVMProgram* program = nullptr;
    C1State* state = nullptr;
    std::exception_ptr exception;
    unsigned depth = 0;
    std::uint64_t calls = 0;
    std::uint64_t direct = 0;
    std::uint64_t resumes = 0;
    bool guardFailed = false;
    bool compileFailed = false;

    JitVM(NeoScript::CNeoVMWorker& vm, NeoScript::CNeoVMProgram& image);
    ~JitVM();
    JitVM(const JitVM&) = delete;
    JitVM& operator=(const JitVM&) = delete;
    static bool Execute(NeoScript::CNeoVMWorker& worker, int breakingCallStack,
        bool debug, bool limited, bool profile);
    bool Run();
    void RefreshFrame();
    static NeoScript::VarInfo* ReserveInline(JitVM* ctx, std::intptr_t pc, std::intptr_t slots);
    int Enter(int id, int pc);
    std::intptr_t Target(int id);
    static Service ServiceFor(unsigned code);
};

JitStats ReadStats(const NeoScript::CNeoVMProgram& program);

} // namespace Jit
} // namespace NeoCore
