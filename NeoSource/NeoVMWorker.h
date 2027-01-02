#pragma once
#include "NeoNumberFormat.h"
#include <cstring>
#include <memory>

#include <atomic>
#include <cassert>

#include <chrono>

#include "NeoVMInternal.h"
#include "NeoStringLimits.h"
#include "NeoNumeric.h"
#include "NeoVMError.h"
#include "UTFString.h"   // foreach의 UTF-8 글자 순회

#include "NeoVMProgram.h"
#include "NeoCoreProfile.h"



namespace NeoCoreBackend { class JobFactory; }
namespace NeoCore { namespace Jit { struct JitVM; } }

namespace NeoScript
{
extern std::string GetDataType(VAR_TYPE t);

// NEOS_OP_CALL_NORESULT 는 NeoVMInternal.h 의 argFlag 비트 정의로 이동
// JMP_FOREACH 전용: foreach(var k, v in ...) 2변수 형태. 대상이 list 인지는 런타임에만 알 수
// 있으므로, 컴파일러가 이 플래그만 실어 보내고 미지원 판정/에러는 ForEach 런타임에서 한다.


#define NEOS_GLOBAL_VAR(idx) (m_pVarGlobal_Pointer + (idx))

class mRND 
{
public:
	void seed(unsigned int s) {
		_seed = s;
	}
	int rnd() // 0 ~ 0x7fff
	{
		_seed = (a * _seed + c) % m;
		return (_seed >> 16);
	}
	mRND() {}
protected:
	int a = 214013;
	int c = 2531011;
	unsigned int m = 2147483648;
	unsigned int _seed = 0;
};


struct neo_libs;
class CNeoVM;
class CNeoVMWorker : public INeoVMWorker, public AllocBase, public CoroutineBase
{
	friend		CNeoVM;
	friend		MapInfo;
	friend		neo_libs;
private:
	class NativeFrameScope;
	class NativeCallerClosure;
	// 컴파일 이미지(코드/함수테이블/디버그정보/상수)는 프로그램이 소유하고 워커들이 공유한다.
	CNeoVMProgram*			_pProgram = nullptr;
	const SVMOperation*		_pCodeBegin = nullptr;   // = _pProgram->GetCodeBegin()

public:
	// 같은 워커로 재진입한 호출은 최초 오류를 공유한다. 다른 워커는 독립적인 오류를 가진다.
	struct ErrorState
	{
		// 스택을 풀기 전에 실제 오류 명령과 내부 도우미를 호출한 사용자 명령을 함께 보존한다.
		int opIndex = 0;
		int sourceOpIndex = -1;
		std::string reason;
		std::string detail;
		std::vector<NeoDebugStackFrame> frames;
		std::vector<std::vector<NeoDebugVariable>> variables;
		bool stackTruncated = false;
		enum class Status : unsigned char { Recorded, Handled, Logged };
		Status status = Status::Recorded;
		// 오류 명령 처리 전에는 호출자에게 최초 원인만 노출한다.
		const std::string& Message() const { return status == Status::Recorded ? reason : detail; }
	};
private:
	// 오류가 없는 인스턴스는 문자열과 디버거 스냅샷을 위한 공간을 할당하지 않는다.
	std::unique_ptr<ErrorState> m_error;
	void CaptureErrorStack(ErrorState& error);
	const char* HandleErrorDetail();
	void SetDebugFrameLayout(NeoDebugStackFrame& frame);
	void ReadFrameVariables(const NeoDebugStackFrame& frame, std::vector<NeoDebugVariable>& vars,
        const std::string* requested = nullptr);

	bool					_isInitialized = false;
	int						_iRemainSleep = 0;
	// sleep 카운트다운 기준 시각. 슬라이스 타임아웃 측정(_preClock)과 반드시 분리해야 한다 —
	// 같은 변수를 쓰면 실행 루프가 타임아웃용으로 덮어써서 남은 sleep 이 밀린다.
	std::chrono::steady_clock::time_point _sleepClock;
	std::chrono::steady_clock::time_point _preClock;

	int m_iTimeout = -1;
	// NeoCore의 sleep(0)도 한 번 양보한다. 기존 호스트의 동기 sleep 동작은 유지한다.
	bool m_bCooperativeSleep = false;
	bool m_bCooperativeSleepPending = false;
	bool m_bWaitingHttp = false;
	int m_iCheckOpCount = NEO_DEFAULT_CHECKOP;
	int m_op_process = 0;
	bool m_jobCancelled = false; // 워커 스레드가 종료를 관찰하면 중첩 호출도 같은 상태로 복귀한다.
	uint64_t m_instructionBudget = 0;
	bool m_budgetRestrictsNested = true;
	bool m_bSliceExpired = false; // 시간 제한으로 다음 ResumeTop까지 보류됨
	int m_iBreakingCallStack = 0;
	bool m_bTopExec = false;   // 최상위 실행/재개 중(=완료까지 실행)인지
	// std::bad_alloc이 실행 중 발생한 워커는 중간 상태의 안전성을 보장할 수 없다.
	// 이 플래그는 worker-local이며 VM 전체나 다른 인스턴스에는 영향을 주지 않는다.
	bool m_bOutOfMemoryPoisoned = false;
	// 인터프리터 루프(Run) 안인지. 중첩 Run 을 고려해 저장/복원한다.
	// 실행 중에는 실행 컨텍스트를 해제할 수 없으므로 CancelExecution 이 이 플래그로 거부한다.
	bool m_bInRun = false;

    enum EDebugRunMode
    {
        DBG_CONTINUE,
        DBG_STEP_INTO,
        DBG_STEP_OVER,
        DBG_STEP_OUT,
        DBG_PAUSED,
    };

    INeoVMDebugListener* m_pDebugListener = nullptr;
    std::vector<u8> m_sDebugBreakLineBits;
    std::vector<std::vector<u8>> m_sDebugBreakLocationBits;
    int m_iDebugBreakCount = 0;
    NeoDebugLocation m_sDebugLocation;
    EDebugRunMode m_eDebugRunMode = DBG_CONTINUE;
    bool m_bDebugPauseRequested = false;
	bool m_bDebugFaulted = false;
    struct DebugLineSkip
    {
        CoroutineInfo* context;
        int depth;
        int file;
        int line;
        int lastOp;
        int stoppedOp;
    };
    std::vector<DebugLineSkip> m_sDebugLineSkips;
    // Step Over와 Step Out이 멈출 수 있는 최대 호출 깊이. 진입 함수의 Step Out은 재개자가 정해질 때까지 -1이다.
    int m_iDebugStepTargetDepth = -1;
    void PruneDebugLineSkips(CoroutineInfo* context, int maxDepth);
    CoroutineInfo* m_pDebugStepContext = nullptr;
    void ClearDebugStep();
    void FollowDebugResumer(CoroutineInfo* resumer);
    void PrepareDebugResume(EDebugRunMode mode);
    int m_iDebugSuppressCount = 0;
    // 같은 워커의 동기 재진입만 구분한다. 스레드 전체의 재진입 한도는 Run에서 검사한다.
    int m_iNativeScriptCallDepth = 0;
    // 첫 HTTP 요청 때만 만든다. 요청이 워커보다 오래 살아도 완료 큐는 유지된다.
    std::shared_ptr<AsyncCompletionQueue> _asyncCompletions;

    void ClearDebugBreakpoints();
    void SetDebugBreakLineBit(std::vector<u8>& bits, int line);
    bool IsDebugBreakLineBit(const std::vector<u8>& bits, int line) const;
    bool IsDebugBreakpoint(int file, int line) const;

	bool BeginAsyncDispatch(AsyncInfo* request);

	NEOS_FORCEINLINE const SVMOperation*	GetOP()
	{
		return _pCodeCurrent++;
	}
	int GetDebugLine(int iOPIndex);
    bool CheckDebugStop(int iOPIndex);
    bool CheckDebugLocation(int iOPIndex, const debug_info& info);
    bool DebugStopsOnError() const
    {
        return m_pDebugListener || m_iDebugBreakCount > 0 || m_eDebugRunMode != DBG_CONTINUE || m_bDebugPauseRequested;
    }
    void StopDebug(int iOPIndex, NeoDebugStopReason reason, const debug_info& info);
	void ResetFaultStateForNewExecution();
	void FormatErrorDetail(ErrorState& error, size_t omittedFrames);

	// 호출과 복귀는 바이트 단위를 유지한다. 큰 오프셋도 부호 있는 정수로 좁히지 않는다.
	NEOS_FORCEINLINE u32 CurrentByteOffset() const
	{
		return static_cast<u32>(reinterpret_cast<std::uintptr_t>(_pCodeCurrent) - reinterpret_cast<std::uintptr_t>(_pCodeBegin));
	}
	NEOS_FORCEINLINE void SetByteOffset(u32 offset)
	{
		_pCodeCurrent = reinterpret_cast<const SVMOperation*>(reinterpret_cast<const u8*>(_pCodeBegin) + offset);
	}
	NEOS_FORCEINLINE int CurrentOpIndex() const { return static_cast<int>(_pCodeCurrent - _pCodeBegin); }
	NEOS_FORCEINLINE void SetOpIndex(int index) { _pCodeCurrent = _pCodeBegin + index; }

	NEOS_FORCEINLINE void SetCodeIncPtr(int opOff) { _pCodeCurrent += opOff; }
	NEOS_FORCEINLINE bool IsErrorTrap() const { return _pCodeCurrent == _pCodeBegin; }
	NEOS_FORCEINLINE void SetComparisonJump(int opOff)
	{
		// A failed comparison has already selected the error opcode.
		if (!IsErrorTrap()) SetCodeIncPtr(opOff);
	}

	// 워커 고유 상태 = 전역 변수 슬롯([static | global] 단일 배열).
	// static 구간은 로드 시 프로그램의 상수 서술자에서 이 VM 의 할당자로 실체화한다.
	std::vector<VarInfo>	m_sVarGlobal;

	NEOS_FORCEINLINE const std::vector<SFunctionTable>& Functions() const { return _pProgram->functions; }
	// switch table 은 Program 소유(읽기 전용 공유). 매칭 실패/지원 외 타입이면 default offset
	// 을 돌려주는 것이 정상 동작이다. n1 은 short 저장이지만 인덱스는 부호 없이 해석한다(0~65535).
	// 테이블 인덱스가 범위를 벗어나는 건 손상된 이미지/VM 버그뿐이므로 호출측에서 에러 처리한다.
	NEOS_FORCEINLINE bool TryGetSwitchJumpOffset(u16 tableIndex, const VarInfo* pKey, SwitchPath path, int& outOffset) const
	{
		const std::vector<ProgramSwitchTable>& t = _pProgram->switchTables;
		if ((size_t)tableIndex >= t.size())
			return false;
		outOffset = t[tableIndex].Find(pKey, path);
		return true;
	}
	// 검사값과 두 경계가 모두 같은 숫자 타입인 범위 점프(로드 시 선택). 뷰와 타입 검사 없이 payload만
	// 비교한다. 실수 비교식은 아래 IsRangeInside의 실수 경로와 같아 NaN 결과가 같고, 오류가 없어 순서도 무관하다.
	template<bool Float, bool negateOutside>
	NEOS_FORCEINLINE bool IsRangeInsideRT(const SVMOperation& op)
	{
		const ProgramRangeJump& range = _pProgram->rangeJumps[(u16)op.n3];
		const VarInfo* test = GetVarRaw2(op);
		const VarInfo* lower = (range.flags & NEOS_RANGE_LOWER_LOCAL) ? GetVarRaw_L(range.lower) : GetVarRaw_G(range.lower);
		const VarInfo* upper = (range.flags & NEOS_RANGE_UPPER_LOCAL) ? GetVarRaw_L(range.upper) : GetVarRaw_G(range.upper);
		const bool lowerInclusive = (range.flags & NEOS_RANGE_LOWER_INCLUSIVE) != 0;
		const bool upperInclusive = (range.flags & NEOS_RANGE_UPPER_INCLUSIVE) != 0;
		if (Float)
		{
			const NS_FLOAT v = test->_float, lo = lower->_float, hi = upper->_float;
			if (negateOutside)
				return !((lowerInclusive ? lo > v : lo >= v) || (upperInclusive ? v > hi : v >= hi));
			return (lowerInclusive ? v >= lo : v > lo) && (upperInclusive ? hi >= v : hi > v);
		}
		const NS_INT v = test->_int, lo = lower->_int, hi = upper->_int;
		return (lowerInclusive ? v >= lo : v > lo) && (upperInclusive ? hi >= v : hi > v);
	}
	template<bool negateOutside = false>
	NEOS_FORCEINLINE bool IsRangeInside(const SVMOperation& op)
	{
		const ProgramRangeJump& range = _pProgram->rangeJumps[(u16)op.n3];
        VarInfo* test = GetVarRaw2(op);
        VarInfo* lower = (range.flags & NEOS_RANGE_LOWER_LOCAL) ? GetVarRaw_L(range.lower) : GetVarRaw_G(range.lower);
        VarInfo* upper = (range.flags & NEOS_RANGE_UPPER_LOCAL) ? GetVarRaw_L(range.upper) : GetVarRaw_G(range.upper);
        const bool lowerInclusive = (range.flags & NEOS_RANGE_LOWER_INCLUSIVE) != 0;
        const bool upperInclusive = (range.flags & NEOS_RANGE_UPPER_INCLUSIVE) != 0;
        const bool upperFirst = (range.flags & NEOS_RANGE_UPPER_FIRST) != 0;
        if (range.flags & NEOS_RANGE_ANY_FLOAT)
        {
            // 두 정수끼리 비교하는 쪽은 53비트를 넘는 정밀도까지 보존한다.
            const bool real = (range.flags & NEOS_RANGE_TEST_FLOAT) != 0;
            const NS_FLOAT x = real ? test->_float : static_cast<NS_FLOAT>(test->_int);
            const NS_FLOAT lo = range.flags & NEOS_RANGE_LOWER_FLOAT ? lower->_float : static_cast<NS_FLOAT>(lower->_int);
            const NS_FLOAT hi = range.flags & NEOS_RANGE_UPPER_FLOAT ? upper->_float : static_cast<NS_FLOAT>(upper->_int);
            const bool above = !real && !(range.flags & NEOS_RANGE_LOWER_FLOAT)
                ? (lowerInclusive ? test->_int >= lower->_int : test->_int > lower->_int)
                : negateOutside ? !(lowerInclusive ? lo > x : lo >= x) : (lowerInclusive ? x >= lo : x > lo);
            const bool below = !real && !(range.flags & NEOS_RANGE_UPPER_FLOAT)
                ? (upperInclusive ? upper->_int >= test->_int : upper->_int > test->_int)
                : negateOutside ? !(upperInclusive ? x > hi : x >= hi) : (upperInclusive ? hi >= x : hi > x);
            return above && below;
        }
		// OR ranges require !(x < lower || x > upper), not x >= lower &&
		// x <= upper: those differ for unordered (NaN) operands.
		if (negateOutside)
		{
			if (upperFirst)
			{
				if (upperInclusive ? TextOrder(test, upper, false) : TextOrder(test, upper, true)) return false;
				if (IsErrorTrap()) return false;
				return !(lowerInclusive ? TextOrder(lower, test, false, true) : TextOrder(lower, test, true, true));
			}
			if (lowerInclusive ? TextOrder(lower, test, false, true) : TextOrder(lower, test, true, true)) return false;
			if (IsErrorTrap()) return false;
			return !(upperInclusive ? TextOrder(test, upper, false) : TextOrder(test, upper, true));
		}
		if (upperFirst)
		{
			if (!(upperInclusive ? TextOrder(upper, test, true, true) : TextOrder(upper, test, false, true))) return false;
			return lowerInclusive ? TextOrder(test, lower, true) : TextOrder(test, lower, false);
		}
		if (!(lowerInclusive ? TextOrder(test, lower, true) : TextOrder(test, lower, false))) return false;
		return upperInclusive ? TextOrder(upper, test, true, true) : TextOrder(upper, test, false, true);
	}
	NEOS_FORCEINLINE const std::vector<debug_info>& DebugData() const { return _pProgram->debugData; }

	inline bool IsDebugInfo() { return _pProgram->IsDebugInfo(); }

	virtual int FindFunction(const std::string& name) override
	{
		return _pProgram->FindFunction(name);
	}

	ValueStack*	m_pVarStack_Base;
	// 프레임 진입 검사는 캐시된 사용 가능 슬롯 수만 읽는다. 확장과 컨텍스트
	// 전환 시 SetVarStackBase로 크기와 기준 주소를 함께 갱신한다.
	int						m_iVarStackSize;
	VarInfo*				m_pVarStack_Pointer;
	// 현재 프레임 함수의 기록. SelectFunction이 _functionIndex와 함께 바꾼다.
	// 실행 명령은 로더가 선택한 연산으로 payload만 다룬다.
	// 반환·호출 계획 선택은 함수 기록 포인터를 바로 읽어 함수 표 색인을 피한다.
	const SFunctionTable*	m_pFunction = nullptr;
    const SVMOperation* m_inlineCall = nullptr; // 빠른 실행에서만 사용한다. 인라인 본문은 다른 호출을 하지 않는다.
    NEOS_FORCEINLINE const SVMOperation* InlineStart(const SVMOperation& call) const
    {
        return _pProgram->inlineCode.data() + m_pFunction->inlineBase + call.InlineOffset() - 1;
    }
	struct WorkerProfile;
	std::unique_ptr<WorkerProfile> m_profile;
	bool IsProfilingEnabled() const;
	void ProfileRefresh(int base = -1);
	void ProfileEntered(int functionIndex);
	void ProfileRunBegin();
	void ProfileRunEnd();
	class ProfileRunScope;
	// 일반 루프는 검사 자체를 제거하고 공용 루프만 전달받은 프로파일 설정을 확인한다.
	template<bool CHECK_PROFILE>
	NEOS_FORCEINLINE void SelectFunction(int index, const SFunctionTable& fun, int frameBase = -1, bool profileEnabled = false)
	{
		_functionIndex = index;
		m_pFunction = &fun;
		if (CHECK_PROFILE && profileEnabled) ProfileRefresh(frameBase);
	}
	template<bool CHECK_PROFILE>
	NEOS_FORCEINLINE void SelectFunction(int index, bool profileEnabled = false) { SelectFunction<CHECK_PROFILE>(index, _pProgram->functions[index], -1, profileEnabled); }
	// 호스트 재진입·코루틴 전환처럼 루프 밖에서 공유하는 경계는 실행 시 설정을 확인한다.
	NEOS_FORCEINLINE void SelectFunction(int index, const SFunctionTable& fun, int frameBase = -1)
	{
		SelectFunction<false>(index, fun, frameBase);
		if (m_profile) ProfileRefresh(frameBase);
	}
	NEOS_FORCEINLINE void SelectFunction(int index) { SelectFunction(index, _pProgram->functions[index]); }
	// 저장된 레지스터(_info)를 되살린 뒤 배치표를 함수 번호에 맞춘다.
	NEOS_FORCEINLINE void RestoreFrameTables()
	{
		if (_functionIndex >= 0) SelectFunction(_functionIndex);
		else m_pFunction = nullptr;
	}

	// 둘이 어긋나면 스택 범위 검사가 조용히 틀리므로 항상 함께 바꾼다.
	NEOS_FORCEINLINE void SetVarStackBase(ValueStack* p)
	{
		m_pVarStack_Base = p;
		m_iVarStackSize = (p != nullptr) ? (int)p->size() : 0;
		m_pVarStackData = (p != nullptr) ? p->data() : nullptr;
	}
	VarInfo* m_pVarStackData = nullptr;
	ExecutionStack<SCallStack>* m_pCallStack;
	ExecutionStack<SClosureCallState>* m_pClosureCallStack;
	// 현재 실행 프레임이 어떤 값 캡처 closure에서 시작됐는지. 호출 중에는
	// 보조 closure 스택이 부모 프레임을 보존하고, return/error에서 캡처 슬롯
	// 변경을 동기화한 뒤 실행 보유 참조를 푼다.
	ClosureInfo* m_pActiveClosure = nullptr;

	std::vector<VarInfo>*	m_pVarGlobal;
	VarInfo* m_pVarGlobal_Pointer;
    // 일반 명령은 부호 있는 16비트 거리만 더한다. 호스트와 확장 명령은 상수 0이 기준이다.
    VarInfo* ConstantOrigin() const { return m_pVarGlobal_Pointer - _pProgram->globalBias; }

	std::list< CoroutineInfo*> m_sCoroutines;

	NeoExecContextPool* m_pPool = nullptr;      // 실행 컨텍스트 풀(로드 시 주입, 실행 시 대여/반납)
	CoroutineInfo* m_pMainCtx = nullptr;           // 현재/정지된 최상위 실행의 컨텍스트. idle 이면 nullptr
	CoroutineInfo* m_pCur = nullptr;
	CoroutineInfo* m_pRegisterActive = nullptr;

	void    BindContext(CoroutineInfo* ctx);            // 컨텍스트를 활성 스택으로 바인딩
	// 컨텍스트의 모든 프레임(콜스택 + 현재 프레임 + 대기 중인 호출 창)이 소유한 참조를 정책으로 해제하고
	// 사용 구간을 0으로 채운다. 태그 없는 스택의 유일한 일괄 정리 경로다.
	void    ReleaseContextFrames(CoroutineInfo* ctx);
    // PREPARE_CALL: 호출 창 계획을 고르고 정책 복사가 이전 값을 놓는 창 슬롯을 비운다. 창에는 앞 호출
    // (피호출자 프레임)의 숫자 payload가 남아 있을 수 있고, 소유 참조는 RET·네이티브 복귀가 이미 놓았다.
    // 숫자 슬롯은 payload 복사가 덮어쓰므로 비우지 않는다. 숫자만 오가는 직접 스크립트 호출은 컴파일러가
    // 이 명령을 내지 않는다. 함수 진입의 스택 범위 검사가 이 함수의 모든 창까지 포함하므로 여기서는
    // 다시 검사하지 않는다.
    NEOS_FORCEINLINE void SelectCallPlan(int plan)
    {
        const CallStoragePlan& selected = m_pFunction->_calls[plan];
        _activePlan = &selected;
        VarInfo* window = m_pVarStackData + _iSP_VarsMax;
        assert(_iSP_VarsMax + selected.cells.Size() <= m_iVarStackSize);
        for (int i = selected.zeroFirst; i < selected.zeroEnd; ++i) window[selected.cells[i]]._int = 0;
    }
    // 프레임 진입: 소유 슬롯 구간을 0으로 채우고 함수 배치를 고른다. 숫자 슬롯은 선언이 초기화한다.
    template<bool CHECK_PROFILE>
    NEOS_FORCEINLINE void EnterFrame(int functionIndex, const SFunctionTable& fun, int base, bool profileEnabled = false)
    {
        if (fun.ownedEnd > fun.ownedBegin)
            memset(m_pVarStackData + base + fun.ownedBegin, 0, sizeof(VarInfo) * (fun.ownedEnd - fun.ownedBegin));
        SelectFunction<false>(functionIndex, fun, base);
        if (CHECK_PROFILE && profileEnabled) { ProfileRefresh(base); ProfileEntered(functionIndex); }
    }
    NEOS_FORCEINLINE void EnterFrame(int functionIndex, const SFunctionTable& fun, int base)
    {
        EnterFrame<false>(functionIndex, fun, base);
        if (m_profile) { ProfileRefresh(base); ProfileEntered(functionIndex); }
    }
    NEOS_FORCEINLINE void EnterFrame(int functionIndex, int base)
    { EnterFrame(functionIndex, _pProgram->functions[functionIndex], base); }
    // 프레임 종료: 인자와 소유 슬롯 구간만 정책으로 해제한다. 숫자 슬롯은 보지 않고, 소유 슬롯이 없는 함수는
    // 비교 한 번으로 끝난다. 해제 루프는 호출을 품고 있어 반환 핸들러에 인라인하면 루프 함수의 레지스터를
    // 잃으므로(실측: this 재적재) 루프 밖 함수에 둔다.
    NEOS_FORCEINLINE void LeaveFrame(const SFunctionTable& fun, int base)
    {
        if (fun._releaseFirst < fun._releaseCount) ReleaseFrameOwned(fun, base);
    }
    void ReleaseFrameOwned(const SFunctionTable& fun, int base);
    bool ReleaseCopiedCoroutine(const CallStoragePlan& plan, VarInfo* argument);
    // 창 슬롯을 계획의 정책으로 놓는다. 네이티브 호출이 끝난 뒤와 코루틴 복귀가 쓴다.
    // 계획의 keepMask 가 선 슬롯(Out 인자)은 놓지 않는다. 호출 뒤의 MOV 가 가져간다.
    void ReleaseCallWindow(const CallStoragePlan& plan, VarInfo* window, bool includeResult);
    // 직접 조회와 경량 메서드의 공통 정리. 소유 슬롯이 없으면 해제 함수에 들어갈 필요가 없다.
    NEOS_FORCEINLINE void FinishApiWindow(VarInfo* window, const SVMOperation& op)
    {
        if (_activePlan->zeroEnd != 0)
            ReleaseCallWindow(*_activePlan, window, (op.argFlag & NEOS_OP_CALL_NORESULT) != 0);
        _activePlan = nullptr;
    }
    // 정책 기반 소유 전달. 태그를 읽지 않고 명령·배치표가 준 정책만 쓴다.
    // 전역 슬롯은 워커 수명 동안 움직이지 않는다. 다른 할당의 포인터끼리
    // 빼지 않고 바이트 주소의 부호 없는 차이로 한 번에 범위를 검사한다.
    NEOS_FORCEINLINE bool IsGlobalSlot(const VarInfo* slot) const
    {
        return reinterpret_cast<std::uintptr_t>(slot) - reinterpret_cast<std::uintptr_t>(m_sVarGlobal.data())
            < m_sVarGlobal.size() * sizeof(VarInfo);
    }
    void AdjustGlobalOwner(const VarInfo* slot, StoragePolicy policy, int delta);
    void ReleaseByPolicy(VarInfo* slot, StoragePolicy policy);
    void CopyByPolicy(VarInfo* target, const VarInfo* source, StoragePolicy policy);
    // 복사 중 목적지의 이전 참조를 놓으면 원본 컨테이너까지 사라질 수 있으므로 먼저 관찰한다.
    NEOS_FORCEINLINE void ReadChild(CycleAllocBase& parent, VarInfo* target, const VarInfo* item, StoragePolicy policy)
    {
        GetVM()->ObserveGlobalChild(parent, item, policy);
        CopyByPolicy(target, item, policy);
    }
    NEOS_FORCEINLINE void TakeByPolicy(VarInfo* target, VarInfo* source, StoragePolicy policy)
    {
        // 원본은 소유권을 넘기고 비워진다. 같은 슬롯이면 할 일이 없다.
        if (target == source) return;
        if (policy == StoragePolicy::Vec) { CopyWide(target, source); return; }
        if (PolicyOwns(policy)) ReleaseByPolicy(target, policy);
        *target = *source;
        if (policy >= StoragePolicy::Map)
        {
            // 호출 창, 지역 반환값, 캡처 슬롯의 소유권만 옮긴다. 전역 원본은 복사한다.
            assert(!IsGlobalSlot(source));
            if (IsGlobalSlot(target)) AdjustGlobalOwner(target, policy, 1);
        }
        source->_int = 0;
    }
    template <VAR_TYPE Type, typename Container>
    void ReleaseStorageContainer(CNeoVM* vm, Container* pointer, const VarInfo* value);
    template <VAR_TYPE Type> void ReleaseKnownStorage(CNeoVM* vm, VarInfo* value);
    template <VAR_TYPE Type> void CopyKnownStorage(CNeoVM* vm, VarInfo* target, const VarInfo* source);
	void    UnwindActiveClosures();                    // return을 거치지 않는 error/cancel 정리
	void    ReleaseExecution();                        // 최상위 실행 컨텍스트를 풀로 반납
	int     RunSettle(bool retainCompletedResult = false);                                // Run() 후 완료/정지/에러 판정 (NeoExecStatus)
	void    PoisonOutOfMemory() noexcept { m_bOutOfMemoryPoisoned = true; }
	NEOS_NOINLINE bool ReportRunException();

    virtual void DebugSetListener(INeoVMDebugListener* listener) override;
    virtual void DebugSetBreakpoints(const std::vector<int>& lines) override;
    virtual void DebugSetBreakpoints(const std::vector<NeoDebugBreakpoint>& breakpoints) override;
    virtual void DebugContinue() override;
    virtual void DebugStepInto() override;
    virtual void DebugStepOver() override;
    virtual void DebugStepOut() override;
    virtual void DebugPause() override;
    virtual bool DebugIsPaused() override;
    virtual void DebugGetStackTrace(std::vector<NeoDebugStackFrame>& frames) override;
    virtual void DebugGetFrameVariables(int frameId, std::vector<NeoDebugVariable>& vars) override;
    bool DebugGetVariable(int frameId, const std::string& name, bool localsOmitted, NeoDebugVariable& value) override;
    virtual void DebugGetExecutableLocations(std::vector<NeoDebugLocation>& locations) override;

	bool	IsMainCoroutine(CoroutineInfo* p) { return (m_pMainCtx == p); }
	virtual bool	Setup(int iFunctionID, std::vector<BoundaryValue>& _args) override;
	virtual bool	Run() override;
	virtual int	ExecuteTop(int iFunctionID, std::vector<BoundaryValue>& _args) override;
	virtual int	ResumeTop(bool retainCompletedResult = false) override;
	virtual NeoExecutionState GetExecutionState() override;
	virtual bool IsOutOfMemoryPoisoned() const override { return m_bOutOfMemoryPoisoned; }
	virtual bool IsSuspended() override;
	virtual NeoHostCallBegin BeginHostCall() override;
	virtual void EndHostCall(NeoHostCallBegin begin) override;
	virtual void BeginNestedScriptCall() override;
	virtual void EndNestedScriptCall() override;
	virtual int RunHostCall(int iFunctionID, std::vector<BoundaryValue>& _args, ValueRef closureValue = nullptr, ValueRef completedResult = nullptr) override;
	virtual bool CancelExecution() override;
	virtual bool IsInterpreterRunning() const override { return m_bInRun; }

	// 옵션 조합별 복제를 피한다. 공용 모드의 기능 설정은 실행 시 인자로 전달한다.
	enum class RunMode { Fast, Controlled, Debug };
	template<RunMode MODE>
	bool	RunInternal(int iBreakingCallStack, bool timeLimited = false, bool profileEnabled = false);
	// 드문 명령의 처리. RunInternal의 switch에 없는 명령이 온다. 실행을 멈춰야 하면 true를 돌려준다.
	bool	ExecuteColdOp(const SVMOperation& OP);
#ifdef NEOCORE_ENABLE_C1
    template<int Code> bool ExecuteService(const SVMOperation& op);
    friend struct NeoCore::Jit::JitVM;
    template<int Code> static std::intptr_t CompiledService(NeoCore::Jit::JitVM* context,
        std::intptr_t pc);
#endif

	bool	StopCoroutine(bool doDead = true);
	void	DeadCoroutine(CoroutineInfo* pCI);
	void	ReleaseCoroutineExecutionRef(CoroutineInfo* context);
	void	CloseRegisteredCoroutine();

	//BoundaryValue _intA1;
	//BoundaryValue _intA2, _intA3;
	BoundaryValue _funA3;
	// testCall 결과 보관함. 자식 프레임의 반환 슬롯에서 소유권을 옮겨 호출한 네이티브가 읽는다.
	BoundaryValue m_sTestCallResult;

	// 피연산자 payload. 타입별 명령은 이것만 쓴다.
	NEOS_FORCEINLINE VarInfo* GetVarRawF1(const SVMOperation& OP)
	{
		if (OP.argFlag & NEOS_ARG_N1_LOCAL) return GetVarRaw_L(OP.n1);
		return NEOS_GLOBAL_VAR(OP.n1);
	}
	NEOS_FORCEINLINE VarInfo* GetVarRaw2(const SVMOperation& OP)
	{
		if (OP.argFlag & NEOS_ARG_N2_LOCAL) return GetVarRaw_L(OP.n2);
		return NEOS_GLOBAL_VAR(OP.n2);
	}
	NEOS_FORCEINLINE VarInfo* GetVarRaw3(const SVMOperation& OP)
	{
		if (OP.argFlag & NEOS_ARG_N3_LOCAL) return GetVarRaw_L(OP.n3);
		return NEOS_GLOBAL_VAR(OP.n3);
	}
	NEOS_FORCEINLINE VarInfo* GetVarRaw_L(short n) { return m_pVarStack_Pointer + n; }
	NEOS_FORCEINLINE VarInfo* GetVarRaw_G(short n) { return NEOS_GLOBAL_VAR(n); }
	// 피연산자 주소 묶음. 모두 지역이면 프레임 기준 하나로 계산하고, 아니면 위치 비트를 하나씩 본다.
	// 루프 상수 hoisting 뒤에는 반복 안의 명령 대부분이 지역 피연산자만 쓴다. 본문은 한 벌만 둔다.
	NEOS_FORCEINLINE void GetVarRaw12(const SVMOperation& OP, VarInfo*& first, VarInfo*& second)
	{
		if ((OP.argFlag & (NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL)) == (NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL))
		{
			VarInfo* const frame = m_pVarStack_Pointer;
			first = frame + OP.n1;
			second = frame + OP.n2;
			return;
		}
		first = GetVarRawF1(OP);
		second = GetVarRaw2(OP);
	}
	NEOS_FORCEINLINE void GetVarRaw123(const SVMOperation& OP, VarInfo*& first, VarInfo*& second, VarInfo*& third)
	{
		const unsigned all = NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL;
		if ((OP.argFlag & all) == all)
		{
			VarInfo* const frame = m_pVarStack_Pointer;
			first = frame + OP.n1;
			second = frame + OP.n2;
			third = frame + OP.n3;
			return;
		}
		first = GetVarRawF1(OP);
		second = GetVarRaw2(OP);
		third = GetVarRaw3(OP);
	}

	// 재진입은 현재 네이티브 창의 반환값과 인자 뒤에서 시작한다. 벡터는 두 칸일 수 있다.
	// 오류 정리로 창 기록이 사라졌거나 계획이 없는 경우에는 기존 상한을 유지한다.
	int NestedScriptBase() const
	{
		if (HasNativeCallWindow() && _activePlan)
			return _iSP_Vars + _activePlan->cells.Size();
		return _iSP_Vars_Max2;
	}
	NEOS_FORCEINLINE void SetStackPointer(int n) { m_pVarStack_Pointer = m_pVarStackData + n; }
	// base에서 시작하는 slots개 슬롯의 끝 위치를 검사한다.
	bool EnsureStackSlots(int base, int slots);
	bool ReserveCallSlots(int slots);
	NEOS_NOINLINE bool GrowValueStack(long long end);
public:
	NEOS_FORCEINLINE CNeoVM* GetVM() { return _pVM;  }
	NeoCoreBackend::JobFactory* jobFactory = nullptr;
	const std::atomic<bool>* jobStop = nullptr; // 워커 전용. 풀은 VM 정리가 끝날 때까지 살아 있다.
	void EnableCooperativeSleep() { m_bCooperativeSleep = true; }
	bool IsNativeScriptCallActive() const { return m_iNativeScriptCallDepth > 0; }
	bool IsSynchronousExecutionLimited() const {
		return m_iTimeout >= 0 || (m_instructionBudget != 0 && m_budgetRestrictsNested);
	}
	// Run/Call/Resume 진입 시 기록한 시작 시각을 사용한다. 같은 실행 구간에서
	// 여러 번 대기해도 제한 시간이 다시 시작되지 않는다. 명령 수 예산은 시간으로 환산하지 않는다.
	std::chrono::steady_clock::time_point SliceDeadline() const {
		return m_iTimeout < 0 ? std::chrono::steady_clock::time_point::max()
			: _preClock + std::chrono::milliseconds(m_iTimeout);
	}
	// 네이티브 호출의 결과를 저장한 뒤 다음 명령을 실행하기 전에 시간을 확인한다.
	void RequestTimeoutCheck() {
		if (m_iTimeout >= 0) m_op_process = 0;
	}
	virtual void SetInstructionBudget(uint64_t budget, bool restrictNested = true) override {
		m_instructionBudget = budget;
		m_budgetRestrictsNested = restrictNested;
	}
	virtual void SetTimeout(int iTimeout, int iCheckOpCount) override {
		m_iTimeout = iTimeout;
		m_iCheckOpCount = iCheckOpCount > 0 ? iCheckOpCount : NEO_DEFAULT_CHECKOP;
	}
private:



public:
	mRND m_sRand;

	virtual void Var_Move(ValueRef v1, ValueRef v2) override
	{
		Move(v1, v2);
	}
	void Move(ValueRef v1, ValueRef v2);
	void MoveF(VarInfo* v1, int bits);


private:

	// 숫자 저장. 컴파일러가 목적지를 숫자 슬롯으로 확정했으므로 payload만 쓴다.
	NEOS_FORCEINLINE void StoreNumberInt(VarInfo* r, NS_INT v) { r->_int = v; }
	NEOS_FORCEINLINE void StoreNumberFloat(VarInfo* r, NS_FLOAT v) { r->_float = v; }
	NEOS_FORCEINLINE void StoreNumberBool(VarInfo* r, bool v) { r->_int = 0; r->_bl = v; }
	bool CheckIntegerDivision(NS_INT dividend, NS_INT divisor);
	bool CheckIntegerDivisionOverflow(NS_INT dividend);
	bool CheckShiftCount(NS_INT count);


    bool TextOrder(VarInfo* a, VarInfo* b, bool inclusive, bool reverse = false);
	bool For(VarInfo* v1);
	// bTwoVar: foreach(var k, v in ...) 형태(컴파일러가 op argFlag 로 전달).
	// list 는 2변수 순회를 지원하지 않으므로 런타임에 여기서 에러를 낸다.
	// pKey/pValue는 선언 타입을 붙인 슬롯 뷰다. 반복자·버전 슬롯은 pKey 뒤 두 payload다.
	bool ForEach(const SVMOperation& op);
	// string/set 순회와 미지원 타입. 본문이 커서 디스패치 루프 밖으로 뺀다.
	bool ForEachRare(ForEachPath path, VarInfo* collection, VarInfo* key, bool pair);
	int Sleep(int iTimeout, const VarInfo* v1, ConvertPath path);
	template<bool CHECK_PROFILE>
	void PushScriptFrame(int functionIndex, const SFunctionTable& fun, int returnValueIndex, bool profileEnabled);
	template<bool CHECK_PROFILE>
	void CallScript(int functionIndex, int returnValueIndex, bool profileEnabled);
	void CallScript(int functionIndex, int returnValueIndex);
	void CallFunctionValue(int functionIndex, int argumentCount, int returnValueIndex = -1);
	void Call(ClosureInfo* closure, int n2, int returnValueIndex = -1);
	// 실행 중에는 프레임 슬롯이 최신이다. 호출·전환 직전에 보관함에 게시하고, 복귀하면 다시 읽는다.
	void SaveCallerClosure();
	void RestoreCallerClosure();
	void LoadClosureCaptures(ClosureInfo* closure, int stackBase);
	template<bool Publish> void SyncMutableClosureCaptures(ClosureInfo* closure, int stackBase);
	void StoreReturningClosureCaptures(ClosureInfo* closure, int stackBase, VarInfo* returnSlot);
	// 반환값 슬롯은 호출자가 가져갈 때까지 남긴다. 뷰는 안에서 만들어 반환 핸들러에 16바이트 임시를 두지 않는다.
	NEOS_NOINLINE void FinishClosureReturn(VarInfo* keepOnStack);
	void DrainCoroutineClosures(CoroutineInfo* pCI); // 중단 시 이미 게시한 closure의 실행 참조를 반납

	// 호스트 멤버가 반환한 값은 뒤따르는 MOV가 창 0번에서 가져간다.
	bool CallNative(Neo_NativeFunction func, void* pUserData, StringInfo *pStr, int n3, bool keepResult);
	// 수신자가 없는 내장 호출은 op의 세 번째 피연산자가 목적지다. 재진입한
	// 스크립트가 스택을 옮길 수 있으므로 호출 전의 목적지 포인터를 넘기지 않는다.
	bool CallApiFunction(const SVMOperation& op);
	bool CallApiMethod(const SVMOperation& op, const ValueRef& receiver);
	bool CallApiWithFrame(int index, const ValueRef* receiver, int argc, const SVMOperation& op);
	void CallBorrowedMath(const SVMOperation* copies, const SVMOperation& call);
	bool CallApiInWindow(int index, ValueRef receiver, short args, VarInfo* window);
	bool FailApiCall(int index);
	bool TryMathCall(int index, short args, VarInfo* window);
	bool TryMapLookup(int index, MapInfo& map, int args, VarInfo* window);
	static std::string ToString(ValueRef v1);
	void ConvertToIntSlow(VarInfo* dst, const StringInfo* src);
	void ConvertToFloatSlow(VarInfo* dst, const StringInfo* src);

	void SetArrayAssignError(ArrayInfo* array, ValueRef value);

public:
	// 네이티브·호스트가 보는 반환·인자 슬롯. 타입은 호출 계획(네이티브) 또는 현재 함수의 반환 타입(최상위)이 준다.
	virtual ValueRef GetReturnVar() override { return ValueRef(m_pVarStack_Pointer, ReturnSlotType()); }
	virtual ValueRef GetStackVar(int idx) override{ return GetStack (idx); }
	virtual bool ResetVarType(ValueRef p, VAR_TYPE type, int capa) override;

	// 프레임은 반환할 때 자기 소유 참조를 모두 해제하므로 쓸어낼 것이 없다. 스크래치 상한만 되돌린다.
	virtual void GC() override
	{
		_iSP_Vars_Max2 = _iSP_Vars;
	}

	NEOS_FORCEINLINE VAR_TYPE ReturnSlotType() const
	{
		if (_activePlan != nullptr) return _activePlan->types[0];
		return _functionIndex >= 0 ? _pProgram->functions[_functionIndex]._resultType : VAR_NONE;
	}
	NEOS_FORCEINLINE ValueRef GetStack(int idx)
    {
        if (_activePlan && idx >= 0 && idx < static_cast<int>(_activePlan->types.size()))
            return ValueRef(m_pVarStack_Pointer + _activePlan->cells[idx], _activePlan->types[idx]);
        return ValueRef(m_pVarStack_Pointer + idx, idx == 0 ? ReturnSlotType() : VAR_NONE);
    }
    NEOS_FORCEINLINE VarInfo* GetStackFromBase(int idx) { return m_pVarStackData + idx; }

    void WriteGlobal(ValueRef destination, ValueRef source);
	virtual ValueRef GetVar(const std::string& name) override
	{
		int idx = _pProgram->FindGlobalVar(name);
		if (!_pProgram->IsGlobalVariable(idx))
			return nullptr;
		return ValueRef(ConstantOrigin() + _pProgram->GlobalCell(idx), _pProgram->GlobalDeclaration(idx));
	}

	ValueRef testCall(int iFID, const BoundaryValue* args, int argc);
	ValueRef testCall(ValueRef function, const BoundaryValue* args, int argc);
	// testCall이 보관하는 부모(네이티브) 레지스터. 자식 Run이 끝나면 되돌린다.
	struct STestCallParent
	{
		int _code = 0;
		int _iSP_Vars = 0;
		int _iSP_VarsMax = 0;
		int _iSP_Vars_Max2 = 0;
		int _functionIndex = -1;
		const CallStoragePlan* _plan = nullptr;
	};
	bool BeginTestCall(const SFunctionTable& fun, int functionIndex, int base, const BoundaryValue* args, int argc, STestCallParent& parent);
	ValueRef FinishTestCall(const SFunctionTable& fun, int base, bool ok, const STestCallParent& parent);
	bool StartCoroutione(int argSP_Vars, int n3);
	// 호스트가 준 태그 있는 인자를 피호출자 인자 슬롯에 정책대로 넣는다. 타입이 맞지 않으면 false.
	bool StoreArgument(const SFunctionTable& fun, int base, int index, ValueRef value);

	void SetError(const char* pErrMsg);
	void RecordError(const char* message, size_t size);
	const ErrorState* LastError() const { return m_error.get(); }
	bool HasHandledError() const { return m_error && m_error->status != ErrorState::Status::Recorded; }
	// 실행 중인 네이티브의 호출 창이 아직 유효한지 본다. 콜백이 같은 워커를 다시 호출해 실패하면
	// 오류 정리가 바깥 프레임의 슬롯과 이 기록까지 비우므로 결과를 쓸 자리가 없다.
	bool HasNativeCallWindow() const
	{
		const int count = m_pCur ? m_pCur->m_sNativeFrames.size() : 0;
		return count > 0 && m_pCur->m_sNativeFrames[count - 1]._window == _iSP_Vars;
	}
	// 실행 중인 네이티브 호출이 이미 끝나기로 정해졌는지 본다. 실패한 중첩 호출은 창을 비우고,
	// 실행 전에 거부된 호출은 창을 남긴 채 실행 위치만 오류 명령(0번)으로 옮긴다.
	bool IsNativeCallEnded() const { return !HasNativeCallWindow() || CurrentOpIndex() == 0; }
	// 콜백이 실행 중인 이 워커를 잘못 호출했을 때 바깥 호출을 끝낸다. 이미 끝나기로 정해졌으면 최초 오류를 유지한다.
	void FailNativeCall(const char* message)
	{
		if (m_bInRun && !m_bOutOfMemoryPoisoned && CurrentOpIndex() != 0) SetError(message);
	}
	bool TryReportNullCollectionOperand(bool right);
	bool IsHiddenStackFrame(int opIndex, int functionId) const;
	bool IsSyntheticLocation(int opIndex, int functionId) const;
	int UserErrorOpIndex(int opIndex) const;
	NeoDebugLocation GetLastErrorLocation() const;
	bool ConfigureProfile(bool enabled, bool reset);
	NeoCore::ProfileSnapshot ReadProfile() const;
	// 함수 첫 명령의 디버그 파일 번호. 디버그 정보가 없으면 -1 이다.
	int GetFunctionDebugFile(int functionIndex) const;
	bool ProfileHostBegin(const std::string& name);
	void ProfileHostEnd();
	void SetErrorUnsupport(const char* pErrMsg, ValueRef p);
	void SetErrorFormat(const char* pErrMsg, ...);
	// 런타임 에러 테이블(NeoVMError.h) 기반. 새 코드는 이쪽을 쓴다.
	void SetError(ENeoRuntimeError e);
	template<typename... Args>
	void SetErrorFormat(int error, Args... args) { SetErrorFormat(g_sNeoRuntimeErrors[error], args...); }
	bool NullArgumentError(const char* method, const char* parameter)
	{
		SetErrorFormat(RTE_CALL_NULL_ARGUMENT, method, parameter);
		return false;
	}
	void SetErrorOperator(const char* op, ValueRef v1, ValueRef v2 = nullptr);
	// int(text)·float(text)가 거부한 문자열을 진단에 싣는다.
	void SetNumberTextError(bool outOfRange, const std::string& text, const char* target);
public:
	CNeoVMWorker(CNeoVM* pVM, u32 id);
	virtual ~CNeoVMWorker();

	// pProgram 은 호출측이 소유권 지분을 넘기지 않는다. 성공 시 워커가 AddRef 한다.
	bool Init(const NeoLoadVMParam* vparam, CNeoVMProgram* pProgram);

#include "NeoVMWorker_Handlers.inl"
#include "NeoVMWorker_Typed.inl"

	// 파괴 재진입 방지와 순환 후보 intrusive FIFO 링크. 전역/실행 컨텍스트가
	// 컨테이너를 들 수 있으므로 worker는 보수적으로 후보 가능으로 초기화한다.
	CycleState<CNeoVMWorker> _cycleState;

};


// INeoVMWorker 인라인 정의. 호출하는 모든 TU 에 정의가 보여야 한다(파일 상단 주석 참고).
#include "NeoVMWorker_Var.inl"

// NeoLib.cpp 에서도 직접 호출하는 concrete worker fast path. .cpp 전용 .inl 에 두면
// GCC/Clang 비-LTO 빌드에서 inline 정의를 찾지 못해 undefined reference가 난다.
#include "NeoVMWorker_Move.inl"
};
