#include "NeoC1.h"
#include "../NeoVMWorker.h"
#include "../NeoTime.h"

namespace NeoCore {
namespace Jit {

using namespace NeoScript;

// 실행 시작 시에만 모드를 확인한다. 인터프리터로 전환하는 경로는 없다.
bool JitVM::Execute(CNeoVMWorker& w, int breakingCallStack, bool debug, bool limited, bool profile)
{
    if (!w._isInitialized) return false;
    const char* error = nullptr;
    if (w.GetVM()->jitFailed.load(std::memory_order_relaxed)) error = "JIT unavailable after compilation failure";
    else if (debug || w._pProgram->IsDebugInfo()) error = "JIT does not support debugging";
    else if (limited) error = "JIT does not support time or instruction limits";
    else if (profile) error = "JIT does not support profiling";
    else if (w.jobStop) error = "JIT does not support cancellable jobs";
    if (error)
    {
        w.SetError(error);
        w.handle_ERROR(*w.GetOP());
        return false;
    }

    w.m_bCooperativeSleepPending = false;
    if (w._iRemainSleep > 0)
    {
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - w._sleepClock);
        w._iRemainSleep = TimeLibrary::RemainingSleepMilliseconds(w._iRemainSleep, elapsed);
        if (w._iRemainSleep > 0)
        {
            if (elapsed.count() > 0) w._sleepClock += elapsed;
            return true;
        }
    }

    w.m_iBreakingCallStack = breakingCallStack;
    JitVM vm(w, *w._pProgram);
    return vm.Run();
}

bool JitVM::Run()
{
    auto& w = *worker;
    while (!w.IsErrorTrap())
    {
        if (w.CurrentOpIndex() == 1)
        {
            // 비동기 콜백의 프레임 준비는 저장소 처리기와 같은 번역 단위에서 수행한다.
            const auto status = ServiceFor(NOP_IDLE)(this, 1, 0);
            if (exception) std::rethrow_exception(exception);
            if (status == Stopped) return true;
            continue;
        }
        RefreshFrame();
        globals = w.m_pVarGlobal_Pointer;
        depth = 0;
        const int status = Enter(w._functionIndex, w.CurrentOpIndex());
        if (exception) std::rethrow_exception(exception);
        if (status == Stopped) return true;
        if (status == Redispatch) continue;
        if (status >= 2)
        {
            // 검사에서 보류한 쓰기는 없다. 해당 명령의 오류 처리기만 호출한다.
            // 인라인 슬롯에는 실패 직전까지의 값이 남아 있다. 이전 명령을 반복하지 않는다.
            const bool inlined = inlineCalls[0] != 0;
            for (int& location : inlineCalls)
            {
                if (!location) break;
                const int pc = location;
                location = 0;
                const auto& call = w._pCodeBegin[pc];
                w.SetOpIndex(pc + 1);
                w.PushScriptFrame<false>(call.n23, w.Functions()[call.n23], w._iSP_Vars + call.n1, false);
            }
            auto op = w._pCodeBegin[status];
            if (IsRuntimeOpcode(op.op)) NormalizeRuntimeOp(op);
            const auto handler = ServiceFor(op.op);
            if (handler) handler(this, status, 0);
            if (exception) std::rethrow_exception(exception);
            // 간접 배치 목록은 처리기가 읽은 뒤 피호출자의 다음 명령부터 JIT로 재개한다.
            if (inlined && handler && !w.IsErrorTrap() &&
                (op.op == NOP_LIST_NUMBER_LOAD || op.op == NOP_LIST_BOOL_LOAD)) continue;
            guardFailed = true;
            if (!w.IsErrorTrap()) w.SetError("JIT guard failed");
        }
        else
        {
            // 앞선 명령에 부작용이 있을 수 있으므로 인터프리터로 재실행하지 않는다.
            w.GetVM()->jitFailed = true;
            compileFailed = true;
            w.SetError("JIT compilation failed: code cache limit, unavailable executable memory or unsupported function");
        }
    }
    w.handle_ERROR(*w.GetOP());
    return false;
}

} // namespace Jit
} // namespace NeoCore
