#include <math.h>
#include <limits.h>
#include <stdlib.h>
#include <stdarg.h>
#include <new>
#include <thread>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include "NeoVMInternal.h"
#include "NeoVMWorker.h"
#ifdef NEOCORE_ENABLE_C1
#include "Jit/NeoC1.h"
#endif
#include "NeoArchive.h"
#include "NeoNumberFormat.h"
#include "NeoTime.h"
#include "NeoCoreIR.h"
#include "UTFString.h"

namespace NeoScript
{


void	SetCompileError(const char*	lpszString, ...);


// 네이티브 창 위에서 스크립트를 다시 실행할 때, 호출자의 캡처를 게시하고 실행 참조를
// 잠시 보관한다. 실패로 부모 프레임까지 폐기되면 슬롯에 다시 쓰지 않고 참조만 놓는다.
class CNeoVMWorker::NativeCallerClosure
{
	CNeoVMWorker& _worker;
	ClosureInfo* _closure;
	int _base = 0;
	unsigned long long _boxVersion = 0; // 게시한 직후의 보관함 판 번호
public:
	explicit NativeCallerClosure(CNeoVMWorker& worker)
		: _worker(worker), _closure(worker.m_pActiveClosure)
	{
		if (_closure == nullptr) return;
		auto& frames = worker.m_pCur->m_sNativeFrames;
		_base = frames.size() > 0 && worker._iSP_Vars == worker._iSP_VarsMax
			? frames[frames.size() - 1]._iSP_Vars : worker._iSP_Vars;
		worker.SyncMutableClosureCaptures<true>(_closure, _base);
		_boxVersion = _closure->_boxVersion;
		worker.m_pActiveClosure = nullptr;
		worker.m_pCur->_activeClosure = nullptr;
	}
	void Restore()
	{
		if (_closure == nullptr) return;
		// 콜백이 이 클로저를 다시 실행하지 않았으면 보관함은 게시한 그대로다.
		if (_closure->_boxVersion != _boxVersion)
			_worker.SyncMutableClosureCaptures<false>(_closure, _base);
		_worker.m_pActiveClosure = _closure;
		_closure = nullptr;
	}
	~NativeCallerClosure()
	{
		if (_closure == nullptr) return;
		BoundaryValue held(VAR_CLOSURE);
		held._closure = _closure;
		_worker.Var_Release(&held);
	}
};

// 네이티브 콜백이 예외로 끝나도 클로저 정리는 원래 스크립트 프레임을 읽어야 한다.
// 임시 값의 해제는 여기서 하지 않는다. 예외 경로에서는 기존 상한을 유지해 실행 정리가 맡는다.
class CNeoVMWorker::NativeFrameScope
{
	CNeoVMWorker& _worker;
	CoroutineInfo* const _context;
	ValueStack* const _stack;
	const int _sp;
	const int _max;
	const int _breaking;
	const int _function;
	const CallStoragePlan* const _plan;
	bool _restored = false;
public:
	explicit NativeFrameScope(CNeoVMWorker& worker)
		: _worker(worker), _context(worker.m_pCur), _stack(worker.m_pVarStack_Base),
		_sp(worker._iSP_Vars), _max(worker._iSP_VarsMax), _breaking(worker.m_iBreakingCallStack),
		_function(worker._functionIndex), _plan(worker._activePlan)
	{
		// 네이티브가 스크립트를 다시 부르면 이 프레임과 호출 창은 콜스택에 없다.
		// 오류 정리가 소유 슬롯을 찾도록 컨텍스트에 기록하고, 복원 때 걷어낸다.
		if (_context != nullptr)
		{
			SNativeFrame& record = _context->m_sNativeFrames.push_back();
			record._iSP_Vars = _sp;
			record._callOpIndex = worker.CurrentOpIndex() - 1;
			record._functionIndex = _function;
			record._window = _max;
			record._plan = _plan;
		}
	}
	bool IsCurrent() const
	{
		return _worker.m_pCur == _context && _worker.m_pVarStack_Base == _stack;
	}
	void Restore()
	{
		if (_restored) return;
		_restored = true;
		// 중첩 호출이 실행 컨텍스트를 폐기했다면 이전 스택과 레지스터를 되살리지 않는다.
		if (!IsCurrent()) return;
		// 오류 정리가 먼저 비웠을 수 있다.
		if (_context != nullptr && _context->m_sNativeFrames.size() > 0) _context->m_sNativeFrames.pop_back();
		_worker._iSP_Vars = _sp;
		_worker.SetStackPointer(_sp);
		_worker._iSP_VarsMax = _max;
		_worker.m_iBreakingCallStack = _breaking;
		// 중첩 스크립트 호출이 바꾼 프레임 배치와 호출 창 계획을 되돌린다.
		if (_function >= 0) _worker.SelectFunction(_function);
		else _worker._functionIndex = -1;
		_worker._activePlan = _plan;
	}
	~NativeFrameScope() { Restore(); }
};

#include "NeoVMWorker_Profile.inl"

#include "NeoVMWorker.inl"

// 벡터 세터 (native 호출 내부에서만 쓰이므로 non-inline. NeoLib.cpp 에서 링크됨)
//
void INeoVMWorker::Var_SetVec2(ValueRef d, float x, float y)
{
	StoreVector(d, 2, x, y, 0, 0);
}
void INeoVMWorker::Var_SetVec3(ValueRef d, float x, float y, float z)
{
	StoreVector(d, 3, x, y, z, 0);
}
void INeoVMWorker::Var_SetVec4(ValueRef d, float x, float y, float z, float w)
{
	StoreVector(d, 4, x, y, z, w);
}
void INeoVMWorker::Var_SetQuat(ValueRef d, float w, float x, float y, float z)
{
	StoreVector(d, 4, w, x, y, z);
}

int& GetModuleRefCount(ValueRef p)
{
	return ((CNeoVMWorker*)(p->_module))->_refCount;
}

CNeoVMWorker::CNeoVMWorker(CNeoVM* pVM, u32 id)
{
	_pVM = pVM;
	_idWorker = id;
	//SetCodeData(pVM->_pCodePtr, pVM->_iCodeLen);
	m_pVarGlobal = &m_sVarGlobal;
	m_pVarGlobal_Pointer = nullptr;

	// 실행 스택은 더 이상 워커가 소유하지 않는다. 실행 시 풀에서 컨텍스트를 대여해 바인딩한다.
	m_pCur = nullptr;
	m_pMainCtx = nullptr;
	SetVarStackBase(nullptr);
	m_pCallStack = nullptr;
	m_pClosureCallStack = nullptr;
	m_pVarStack_Pointer = nullptr;

	ClearSP();

	_funA3.SetType(VAR_FUN);
}
CNeoVMWorker::~CNeoVMWorker()
{
	if (_asyncCompletions) GetVM()->DiscardAsyncByWorker(*_asyncCompletions);

	// 정지 상태로 남은(retain 된) 최상위 실행 컨텍스트를 풀로 반납.
	if (m_pMainCtx != nullptr)
		ReleaseExecution();
	Var_Release(&m_sTestCallResult);

	if (_pProgram && m_pVarGlobal_Pointer)
	{
		for (const OwnedCell& owned : _pProgram->globalOwned)
			ReleaseByPolicy(ConstantOrigin() + owned.offset, owned.policy);
		for (int i = 0; i < _pProgram->header._iStaticVarCount; ++i)
			if (_pProgram->staticValues[i]._type == VAR_STRING)
				ReleaseByPolicy(ConstantOrigin() + i, StoragePolicy::String);
	}
	m_sVarGlobal.clear();
	m_pVarGlobal_Pointer = nullptr;

	_pCodeBegin = nullptr;
	_pCodeCurrent = nullptr;
	// 코드는 프로그램 소유. 이 워커가 마지막 참조면 여기서 해제된다.
	// (디버거에 정지한 워커가 살아있는 동안 핫 리로드된 옛 이미지가 유지되는 이유)
	if (_pProgram != nullptr)
	{
		_pProgram->Release();
		_pProgram = nullptr;
	}
}



// -1 : Error
//  0 : SlieceRun
//  1 : Continue
//  2 : Timeout - 
int CNeoVMWorker::Sleep(int iTimeout, const VarInfo* v1, ConvertPath path)
{
	int iSleepTick;
	switch (path)
	{
	case ConvertPath::Integer:
		if (v1->_int > INT32_MAX) { SetError(RTE_SLEEP_VALUE); return -1; }
		iSleepTick = v1->_int < 0 ? 0 : static_cast<int>(v1->_int);
		break;
	case ConvertPath::Real:
		if (!std::isfinite(v1->_float) || double(v1->_float) > INT32_MAX)
		{ SetError(RTE_SLEEP_VALUE); return -1; }
		iSleepTick = v1->_float < 0 ? 0 : static_cast<int>(v1->_float);
		break;
	default:
		SetError(RTE_SLEEP_VALUE);
		return -1;
	}
	if (iSleepTick < 0)
		iSleepTick = 0;

	if (iTimeout >= 0 || m_bCooperativeSleep)
	{
		m_bCooperativeSleepPending = m_bCooperativeSleep;
		_iRemainSleep = iSleepTick;
		_sleepClock = std::chrono::steady_clock::now();
		return 0;
	}

	std::this_thread::sleep_for(std::chrono::milliseconds(iSleepTick));
	return 1;
}

template<class Component>
static std::string VectorText(ValueRef value, Component emit)
{
	std::string text = "(";
	const int count = value.VectorComponentCount();
	for (int i = 0; i < count; ++i)
	{
		if (i) text += ", ";
		char component[64];
		FormatDisplayNumber(value.VectorComponent(i), component);
		text += component;
		emit(i, component);
	}
	text += ')';
	return text;
}

std::string CNeoVMWorker::ToString(ValueRef v1)
{
	char ch[256];
	switch (v1.GetType())
	{
	case VAR_INT:
	{
		char* end = ch + sizeof(ch);
		char* begin = end;
		NS_UINT magnitude = v1->_int < 0 ? NS_UINT(0) - NS_UINT(v1->_int) : NS_UINT(v1->_int);
		do { *--begin = char('0' + magnitude % 10); magnitude /= 10; } while (magnitude);
		if (v1->_int < 0) *--begin = '-';
		return std::string(begin, end);
	}
	case VAR_FLOAT:
		FormatDisplayNumber(v1->_float, ch);
		return ch;
	case VAR_BOOL:
		return v1->_bl ? "true" : "false";
	case VAR_NONE:
		return "null";
	case VAR_FUN:
		return "function";
	case VAR_VEC:
	case VAR_VEC3:
	case VAR_VEC4:
		return VectorText(v1, [](int, const char*) {});
	case VAR_STRING:
		return v1->_str->_str;
	case VAR_FP_NATIVE:
		return "native_object";
	case VAR_ARRAY:
		return "array";
	case VAR_MAP:
		return "map";
	case VAR_LIST:
		return "list";
	case VAR_SET:
		return "set";
	case VAR_COROUTINE:
		return "coroutine";
	case VAR_MODULE:
		return "module";
	case VAR_ASYNC:
		return "async";
	case VAR_CLOSURE:
		return "function";
	default:
		break;
	}
	return "null";
}
// 변환 명령의 목적지가 대입 대상 자체일 수 있다. 문자열 변환에 성공한 뒤에만 값을 쓴다.
void CNeoVMWorker::ConvertToIntSlow(VarInfo* dst, const StringInfo* src)
{
    if (!src) { SetErrorFormat(RTE_CONVERT_NULL_TEXT, "int"); return; }
	const std::string& text = src->_str;
	NS_INT value = 0;
	const NumberTextStatus status = ParseIntTextStrict(text.data(), text.size(), value);
	if (status == NumberTextStatus::Ok) dst->_int = value;
	else SetNumberTextError(status == NumberTextStatus::OutOfRange, text, "int");
}
void CNeoVMWorker::ConvertToFloatSlow(VarInfo* dst, const StringInfo* src)
{
    if (!src) { SetErrorFormat(RTE_CONVERT_NULL_TEXT, "float"); return; }
	const std::string& text = src->_str;
	NS_FLOAT value = 0;
	const NumberTextStatus status = ParseFloatTextStrict(text.c_str(), text.size(), value);
	if (status == NumberTextStatus::Ok) dst->_float = value;
	else SetNumberTextError(status == NumberTextStatus::OutOfRange, text, "float");
}
// 진단에는 문자열 앞부분만 싣는다. UTF-8 글자 중간에서 자르지 않는다.
void CNeoVMWorker::SetNumberTextError(bool outOfRange, const std::string& text, const char* target)
{
	const size_t shownLimit = 40;
	const bool cut = text.size() > shownLimit;
	const std::string shown = cut ? text.substr(0, DiagnosticPrefix(text.c_str(), shownLimit)) + "..." : text;
	SetErrorFormat(outOfRange ? RTE_CONVERT_TEXT_RANGE : RTE_CONVERT_TEXT, shown.c_str(), target);
}
bool CNeoVMWorker::Init(const NeoLoadVMParam* vparam, CNeoVMProgram* pProgram)
{
	if (pProgram == nullptr)
		return false;

	// 실행 컨텍스트 풀: 명시 주입 우선, 없으면 VM(임플) 기본 풀 상속(모듈 로드 워커 등).
	if (vparam != nullptr && vparam->execPool != nullptr)
		m_pPool = vparam->execPool;
	else
		m_pPool = GetVM()->GetExecPool();

	pProgram->AddRef();
	_pProgram = pProgram;

	// 코드는 프로그램 소유(패치 완료, 불변). 워커는 IP 만 갖는다.
	_pCodeBegin = pProgram->GetCodeBegin();
	_pCodeCurrent = _pCodeBegin;

	// 전역 슬롯 = [역순 전역 변수 | -1 예약 | static 상수]. 기준 포인터는 상수 0.
	// 전역은 음수, 작은 상수는 양수 16-bit offset으로 분기 없이 접근한다.
	// 상수 개수가 늘어도 전역 번호/한도는 바뀌지 않는다. static 은 프로그램 서술자에서
	// 이 VM 의 할당자로 실체화한다 (StringInfo 는 VM 별 풀 소유라 공유 불가).
	const int staticCount = pProgram->header._iStaticVarCount;
	const int iMaxVar = pProgram->globalCells.Size() + staticCount;
	m_sVarGlobal.clear();
	m_sVarGlobal.resize(iMaxVar);
	m_pVarGlobal_Pointer = m_sVarGlobal.data() + pProgram->globalCells.Size() + pProgram->globalBias;
	// 전역은 모두 0(숫자 0, null 참조)에서 시작한다. 상수와 0이 아닌 기본값은 LoadVM의 변수 준비 함수가 채운다.

	for (int i = 0; i < staticCount; i++)
	{
		const SStaticConst& sc = pProgram->staticValues[i];
		ValueRef vi(ConstantOrigin() + i, sc._type);
		switch (sc._type)
		{
		case VAR_INT:
			vi->_int = sc._int;
			break;
		case VAR_FLOAT:
			vi->_float = sc._float;
			break;
		case VAR_BOOL:
			vi->_bl = sc._bl;
			break;
		case VAR_STRING:
			vi->_str = GetVM()->StringIntern(sc._str);
			++vi->_str->_refCount;
			break;
		default:
			vi.ClearType();
			SetError(RTE_INVALID_VAR_TYPE);
			return false;
		}
	}

	if(vparam && vparam->NeoGlobalInterface)
	{
		vparam->NeoGlobalInterface(this, vparam->param);
	}
	return true;
}
int CNeoVMWorker::GetDebugLine(int iOPIndex)
{
	const std::vector<debug_info>& dbg = DebugData();
	if ((int)dbg.size() <= iOPIndex || iOPIndex < 0) return -1;
	return dbg[iOPIndex]._lineseq;
}
void CNeoVMWorker::FormatErrorDetail(ErrorState& error, size_t omittedFrames)
{
	char trace[DiagnosticCapacity];
	const int sourceIndex = error.sourceOpIndex >= 0 ? error.sourceOpIndex : error.opIndex;
	const int line = IsDebugInfo() ? GetDebugLine(sourceIndex) : -1;
	size_t used = line == NeoCore::DebugLineUnknown
		? AppendDiagnostic(trace, sizeof(trace), 0, "%s : IP(%d), Line(?)\nScript Call Stack:",
			error.reason.c_str(), sourceIndex)
		: AppendDiagnostic(trace, sizeof(trace), 0, "%s : IP(%d), Line(%d)\nScript Call Stack:",
			error.reason.c_str(), sourceIndex, line);

	// 완성된 줄만 남긴다. 다음 프레임이 들어가지 않으면 남은 공간에 생략 표시를 붙인다.
	static const char cut[] = "\n  ...";
	for (const NeoDebugStackFrame& frame : error.frames)
	{
		if (omittedFrames && frame.frameId == DiagnosticStackFramesPerEnd)
		{
			const size_t remaining = sizeof(trace) - used;
			const int length = std::snprintf(trace + used, remaining, "\n  ... %zu frames omitted", omittedFrames);
			if (length < 0 || static_cast<size_t>(length) >= remaining)
			{
				trace[used] = '\0';
				if (sizeof(cut) <= remaining) std::memcpy(trace + used, cut, sizeof(cut));
				break;
			}
			used += static_cast<size_t>(length);
		}

		char* row = trace + used;
		const size_t capacity = sizeof(trace) - used;
		if (capacity < sizeof("\n  #")) break;
		size_t length = AppendDiagnostic(row, capacity, 0, "\n  #%d %s : IP(%d), File(%d), Line(%d), SP(%d)",
			frame.frameId, frame.functionName.c_str(), frame.opIndex, frame.file, frame.line, frame.stackBase);
		if (frame.functionId >= 0 && frame.functionId < static_cast<int>(Functions().size()))
		{
			const SFunctionTable& fun = Functions()[frame.functionId];
			length = AppendDiagnostic(row, capacity, length, ", Args[");
			const auto names = _pProgram->debugVarNames.find(frame.functionId);
			for (int i = 0; i < fun._argsCount && length < capacity; ++i)
			{
				const char* name = nullptr;
				if (names != _pProgram->debugVarNames.end())
				{
					const auto found = names->second.find(1 + i);
					if (found != names->second.end() && !found->second.empty()) name = found->second.c_str();
				}
				if (name) length = AppendDiagnostic(row, capacity, length, "%s%s:", i ? ", " : "", name);
				else length = AppendDiagnostic(row, capacity, length, "%sarg%d:", i ? ", " : "", i + 1);
				const int offset = fun.cells[1 + i];
				const bool valid = m_pVarStack_Base && frame.stackBase >= 0 &&
					offset < static_cast<int>(m_pVarStack_Base->size()) - frame.stackBase;
				length = AppendDiagnostic(row, capacity, length, "%s", valid
					? GetDataType(ValueRef(m_pVarStackData + frame.stackBase + offset, fun.Declaration(1 + i)).GetType()).c_str()
					: "out_of_range");
			}
			length = AppendDiagnostic(row, capacity, length, "]");
		}
		if (length == capacity)
		{
			row[0] = '\0';
			if (sizeof(cut) <= capacity) std::memcpy(row, cut, sizeof(cut));
			break;
		}
		used += length;
	}
	error.detail.assign(trace);
}
bool CNeoVMWorker::CheckDebugStop(int iOPIndex)
{
    if (m_eDebugRunMode == DBG_PAUSED) return true;
    if (!IsDebugInfo() || iOPIndex < 0 || iOPIndex >= static_cast<int>(DebugData().size())) return false;
    // 람다 생성 함수와 속성 쓰기 도우미에도 오류 진단용 원본 줄 번호가 있다.
    // 중단 요청은 다음 사용자 명령까지 유지한다. 실제 람다 본문은 FUNT_ANONYMOUS라서 멈출 수 있다.
    if (m_pFunction && m_pFunction->IsCompilerGenerated()) return false;
    const debug_info& info = DebugData()[iOPIndex];
    const auto& headers = _pProgram->debugSwitchHeaders;
    const auto header = headers.find(iOPIndex);
    if (header != headers.end())
    {
        // 같은 명령에서 키워드, 선택식 순으로 멈춘다. 선택식에서 재개할 때는 키워드로 되돌아가지 않는다.
        const int depth = m_pCallStack ? static_cast<int>(m_pCallStack->size()) : 0;
        bool resumedSelector = false;
        for (const auto& skip : m_sDebugLineSkips)
            if (skip.context == m_pCur && skip.depth == depth && skip.stoppedOp == iOPIndex &&
                skip.file == info._fileseq && skip.line == info._lineseq) resumedSelector = true;
        if (!resumedSelector && CheckDebugLocation(iOPIndex, header->second)) return true;
    }
    // 후속 명령의 줄은 진단에 남기되 중단 요청은 다음 사용자 명령에서 처리한다.
    return !_pProgram->IsDebugContinuation(iOPIndex) && CheckDebugLocation(iOPIndex, info);
}

bool CNeoVMWorker::CheckDebugLocation(int iOPIndex, const debug_info& info)
{
    const int file = info._fileseq, line = info._lineseq;
    if (line <= 0) return false;
    const int depth = m_pCallStack ? static_cast<int>(m_pCallStack->size()) : 0;
    const bool sameContext = m_pCur == m_pDebugStepContext;
    if (m_bDebugPauseRequested) { StopDebug(iOPIndex, NEO_DEBUG_STOP_PAUSE, info); return true; }

    // 자식 중단점이 부모 호출 줄의 기록을 덮지 않는다. 복귀한 프레임 기록만 버린다.
    PruneDebugLineSkips(m_pCur, depth);
    bool skipBreakpoint = false;
    for (auto it = m_sDebugLineSkips.begin(); it != m_sDebugLineSkips.end(); ++it)
    {
        if (it->context != m_pCur || it->depth != depth) continue;
        const bool originalOp = iOPIndex == it->stoppedOp;
        it->stoppedOp = -1;
        const bool sameLine = file == it->file && line == it->line;
        if (sameLine && (originalOp || iOPIndex > it->lastOp))
        {
            it->lastOp = iOPIndex;
            // 같은 줄의 중단점은 다시 걸지 않되, StepOut은 아래에서 실제 복귀 여부를 판단한다.
            if (m_eDebugRunMode != DBG_STEP_OUT) return false;
            skipBreakpoint = true;
            break;
        }
        // 다른 줄이나 역방향 점프에 도달하면 다음 반복의 중단점을 다시 허용한다.
        m_sDebugLineSkips.erase(it);
        break;
    }
    // 한 단계 건너뛰기 중에도 자식 함수·코루틴의 명시적 중단점은 유효하다.
    if (!skipBreakpoint && m_iDebugBreakCount > 0 && IsDebugBreakpoint(file, line))
    { StopDebug(iOPIndex, NEO_DEBUG_STOP_BREAKPOINT, info); return true; }

    bool step = m_eDebugRunMode == DBG_STEP_INTO;
    if (m_eDebugRunMode == DBG_STEP_OVER || m_eDebugRunMode == DBG_STEP_OUT)
        step = sameContext && depth <= m_iDebugStepTargetDepth;
    if (step) { StopDebug(iOPIndex, NEO_DEBUG_STOP_STEP, info); return true; }
    return false;
}

void CNeoVMWorker::StopDebug(int iOPIndex, NeoDebugStopReason reason, const debug_info& info)
{
	// 네이티브가 자식 스크립트의 실패를 다시 전파해도 같은 예외를 두 번 알리지 않는다.
	if (reason == NEO_DEBUG_STOP_EXCEPTION && m_bDebugFaulted) return;
	m_sDebugLocation.opIndex = iOPIndex;
	m_sDebugLocation.file = info._fileseq;
	m_sDebugLocation.line = info._lineseq;
	m_sDebugLocation.callDepth = m_pCallStack ? (int)m_pCallStack->size() : 0;
	m_bDebugFaulted = (reason == NEO_DEBUG_STOP_EXCEPTION);
	m_bDebugPauseRequested = false;
	m_eDebugRunMode = DBG_PAUSED;
	if (m_pDebugListener)
	{
		// 실행 프레임은 실제 IP를 유지하고, 예외 알림 위치만 사용자 호출식으로 보고한다.
		const NeoDebugLocation reported = reason == NEO_DEBUG_STOP_EXCEPTION ? GetLastErrorLocation() : m_sDebugLocation;
		m_pDebugListener->OnNeoDebugStopped(this, reported, reason);
	}
}
void CNeoVMWorker::ClearDebugStep()
{
    m_eDebugRunMode = DBG_CONTINUE;
    m_iDebugStepTargetDepth = -1;
    m_pDebugStepContext = nullptr;
}

void CNeoVMWorker::FollowDebugResumer(CoroutineInfo* resumer)
{
    if (!resumer)
    {
        ClearDebugStep();
        return;
    }
    m_pDebugStepContext = resumer;
    m_iDebugStepTargetDepth = static_cast<int>(resumer->m_sCallStack.size());
}

void CNeoVMWorker::ResetFaultStateForNewExecution()
{
    // 마지막 문장에서 단계 실행을 요청하면 다음 정지 위치에 닿기 전에 최상위 호출이 끝날 수 있다.
    // 새 실행에만 이전 단계 정보를 지운다. 예산 소진 뒤 재개와 중첩 호출은 이 경로를 거치지 않는다.
    // 호스트가 미리 설정한 중단점과 별도의 일시 정지 요청(m_bDebugPauseRequested)은 그대로 둔다.
    ClearDebugStep();
    m_sDebugLineSkips.clear();
	m_bDebugFaulted = false;
	// 하나의 실행에서 첫 오류의 위치와 스택을 함께 보존한다. 새 실행을 시작할 때만
	// 이전 기록을 놓아 중첩 호출에서 발생한 오류가 바깥쪽 호출로 전달되게 한다.
	m_error.reset();
}
const char* g_sNeoRuntimeErrors[RTE_COUNT] =
{
#define X(name, message) message,
	VM_RUNTIME_ERROR_LIST(X)
#undef X
};

void CNeoVMWorker::SetError(const char* pErrMsg)
{
	// 중첩 콜백이 취소되면 네이티브 호출도 실패를 돌려준다. 이를 스크립트 오류로 기록하지 않는다.
	if (m_jobCancelled) { SetOpIndex(0); return; }
	RecordError(pErrMsg, std::strlen(pErrMsg));
	SetOpIndex(0); // Jump To Error
}
void CNeoVMWorker::RecordError(const char* message, size_t size)
{
	// 바깥 네이티브 호출이 다시 실패해도 가장 안쪽 원인과 위치를 보존한다.
	if (m_error) return;
	m_error.reset(new ErrorState());
	AssignDiagnosticReason(m_error->reason, message, size);
	if (_pCodeBegin != nullptr && _pCodeCurrent != nullptr)
		m_error->opIndex = CurrentOpIndex() - 1;
	m_error->sourceOpIndex = UserErrorOpIndex(m_error->opIndex);
	CaptureErrorStack(*m_error);
}
const char* CNeoVMWorker::HandleErrorDetail()
{
	// 중첩 호출의 스택이 풀린 뒤에는 이미 작성한 상세 메시지를 그대로 사용한다.
	if (!m_error)
	{
		const char* reason = g_sNeoRuntimeErrors[RTE_EXCEPTION];
		RecordError(reason, std::strlen(reason));
	}
	if (m_error->status == ErrorState::Status::Recorded) m_error->status = ErrorState::Status::Handled;
	return m_error->detail.c_str();
}
void CNeoVMWorker::CaptureErrorStack(ErrorState& error)
{
    if (!_pProgram) {
        error.detail = error.reason;
        return;
    }
    const bool inspect = DebugStopsOnError() && error.opIndex >= 0 &&
        error.opIndex < static_cast<int>(DebugData().size());
    const int callers = m_pCallStack ? static_cast<int>(m_pCallStack->size()) : 0;
    auto append = [&](int opIndex, int functionId, int stackBase) {
        NeoDebugStackFrame frame;
        frame.frameId = static_cast<int>(error.frames.size());
        frame.stackBase = stackBase;
        frame.functionId = functionId;
        frame.opIndex = opIndex;
        const auto name = _pProgram->debugFunctionNames.find(functionId);
        frame.functionName = name != _pProgram->debugFunctionNames.end() && !name->second.empty()
            ? name->second : "function#" + std::to_string(functionId);
        if (opIndex >= 0 && opIndex < static_cast<int>(DebugData().size())) {
            frame.file = DebugData()[opIndex]._fileseq;
            frame.line = DebugData()[opIndex]._lineseq;
        }
        // 중첩 호출이 실패하면 콜백의 슬롯과 네이티브 호출 창은 정리된다.
        // 최초 오류의 실제 프레임에서 값과 자식 표시를 모두 복사하고 VM 참조는 보유하지 않는다.
        if (inspect) {
            SetDebugFrameLayout(frame);
            error.variables.emplace_back();
            ReadFrameVariables(frame, error.variables.back());
        }
        error.frames.push_back(std::move(frame));
    };
    std::map<int, std::pair<int, int>> frames;
    for (int i = 0; i < callers; ++i) {
        const SCallStack& caller = (*m_pCallStack)[i];
        const int opIndex = caller.ReturnOpIndex() - 1;
        frames[caller._iSP_Vars] = std::make_pair(opIndex, caller._functionIndex);
    }
    int currentBase = _iSP_Vars;
    if (m_pCur) for (int i = 0; i < m_pCur->m_sNativeFrames.size(); ++i) {
        const SNativeFrame& caller = m_pCur->m_sNativeFrames[i];
        frames[caller._iSP_Vars] = std::make_pair(caller._callOpIndex, caller._functionIndex);
        if (caller._window == _iSP_Vars) currentBase = caller._iSP_Vars;
    }
    frames[currentBase] = std::make_pair(error.opIndex, _functionIndex);
    // 중첩 호출의 중복 슬롯을 정리한 뒤 사용자 프레임만 64개 제한에 포함한다.
    for (auto it = frames.begin(); it != frames.end(); )
    {
        if (IsHiddenStackFrame(it->second.first, it->second.second)) it = frames.erase(it);
        else ++it;
    }
    std::size_t remaining = frames.size();
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
        --remaining;
        if (error.frames.size() >= DiagnosticStackFramesPerEnd && remaining >= DiagnosticStackFramesPerEnd) {
            error.stackTruncated = true;
            continue;
        }
        append(it->second.first, it->second.second, it->first);
    }
    // 호출 창이 복원되기 전에 같은 프레임 목록에서 SP와 인자 타입까지 문자열로 보존한다.
    FormatErrorDetail(error, frames.size() - error.frames.size());
}
static NeoCore::CollectionHelper CollectionHelperAt(const CNeoVMProgram& program, int functionId)
{
	const auto it = program.debugFunctionNames.find(functionId);
	return it == program.debugFunctionNames.end() ? NeoCore::CollectionHelper::None
		: NeoCore::IdentifyCollectionHelper(it->second);
}

bool CNeoVMWorker::TryReportNullCollectionOperand(bool right)
{
	using NeoCore::CollectionHelper;
	const char* operation = nullptr;
	switch (CollectionHelperAt(*_pProgram, _functionIndex))
	{
	case CollectionHelper::ListConcat: operation = "list operator '+'"; break;
	case CollectionHelper::ListClone:
		// 이전 이미지에서는 구조체 목록을 더할 때 왼쪽 피연산자를 복제했다.
		if (m_pCallStack && m_pCallStack->size() &&
			CollectionHelperAt(*_pProgram, (*m_pCallStack)[m_pCallStack->size() - 1]._functionIndex) == CollectionHelper::ListConcat)
		{
			right = false;
			operation = "list operator '+'";
			break;
		}
		SetError("cannot call 'list.clone' on a null list");
		return true;
	case CollectionHelper::ListResize:
		SetError("cannot call 'list.resize' on a null list");
		return true;
	case CollectionHelper::MapClone:
		SetError("cannot call 'map.clone' on a null map");
		return true;
	case CollectionHelper::MapValues:
		SetError("cannot call 'map.values' on a null map");
		return true;
	default: return false;
	}
	SetErrorFormat("%s operand of %s is null", right ? "right" : "left", operation);
	return true;
}

bool CNeoVMWorker::IsHiddenStackFrame(int opIndex, int functionId) const
{
	if (functionId >= 0 && functionId < (int)Functions().size() && Functions()[functionId].IsCompilerGenerated())
		return true;
	return opIndex >= 0 && opIndex < (int)DebugData().size() && DebugData()[opIndex]._lineseq == 0;
}

// 속성 쓰기 도우미는 호출 스택에서 숨겨도 실제 실패 명령과 그 명령에 매핑된 소스 줄을 유지한다.
bool CNeoVMWorker::IsSyntheticLocation(int opIndex, int functionId) const
{
	if (!_pProgram || opIndex < 0) return false;
	if (opIndex < (int)DebugData().size()) return DebugData()[opIndex]._lineseq == 0;
	return CollectionHelperAt(*_pProgram, functionId) != NeoCore::CollectionHelper::None;
}
int CNeoVMWorker::UserErrorOpIndex(int opIndex) const
{
	if (!IsSyntheticLocation(opIndex, _functionIndex) || m_pCallStack == nullptr) return opIndex;
	for (int i = (int)m_pCallStack->size() - 1; i >= 0; --i)
	{
		const SCallStack& frame = (*m_pCallStack)[i];
		const int caller = frame.ReturnOpIndex() - 1;
		if (caller >= 0 && !IsSyntheticLocation(caller, frame._functionIndex)) return caller;
	}
	return opIndex;
}
NeoDebugLocation CNeoVMWorker::GetLastErrorLocation() const
{
	NeoDebugLocation location;
	location.opIndex = m_error ? m_error->sourceOpIndex : -1;
	if (_pProgram == nullptr || location.opIndex < 0 || location.opIndex >= (int)DebugData().size())
		return location;
	const debug_info& info = DebugData()[location.opIndex];
	location.file = info._fileseq;
	location.line = info._lineseq;
	return location;
}
void CNeoVMWorker::SetError(ENeoRuntimeError e)
{
	SetError(g_sNeoRuntimeErrors[e]);
}
// 연산자 에러 전용. 피연산자 타입까지 붙여 "invalid operator '+' for 'string' and 'map'" 형태로 만든다.
void CNeoVMWorker::SetErrorOperator(const char* op, ValueRef v1, ValueRef v2)
{
	char operands[256];
	if (v2 == nullptr)
		snprintf(operands, sizeof(operands), "'%s'", GetDataType(v1.GetType()).c_str());
	else
		snprintf(operands, sizeof(operands), "'%s' and '%s'",
			GetDataType(v1.GetType()).c_str(), GetDataType(v2.GetType()).c_str());
	SetErrorFormat(RTE_INVALID_OPERATOR, op, operands);
}
void CNeoVMWorker::SetErrorUnsupport(const char* pErrMsg, ValueRef p)
{
	SetErrorFormat(pErrMsg, GetDataType(p.GetType()).c_str());
}
void CNeoVMWorker::SetErrorFormat(const char* fmt, ...)
{
	char buffer[DiagnosticCapacity];
	va_list ap;
	va_start(ap, fmt);
	const int written = vsnprintf(buffer, sizeof(buffer), fmt, ap);
	va_end(ap);
	if (written < 0) { SetError(RTE_EXCEPTION); return; }
	if (static_cast<size_t>(written) >= sizeof(buffer))
	{
		const size_t cut = DiagnosticPrefix(buffer, sizeof(buffer) - sizeof("..."));
		std::memcpy(buffer + cut, "...", sizeof("..."));
	}
	SetError(buffer);
}

// ─── 실행 컨텍스트(풀) 기반 최상위 실행/재개 ──────────────────────────────
// 새 프레임과 가장 넓은 호출 창을 한 번에 확보한다. 최대 슬롯 수는 기존과 같다.
// 이 경로에서만 배열이 이동할 수 있다. 이전 슬롯 주소를 보관한 채 진입하지 않는다.
// end는 마지막으로 쓸 슬롯의 다음 위치다.
bool CNeoVMWorker::GrowValueStack(long long end)
{
	const int limit = m_pPool->_varStackSize;
	if (end > limit)
	{
		SetError(RTE_CALL_STACK_OVERFLOW);
		return false;
	}
	const long long target = (std::max)(end, 2LL * m_iVarStackSize);
	m_pVarStack_Base->GrowSlots(static_cast<int>((std::min)(target, static_cast<long long>(limit))));
	SetVarStackBase(m_pVarStack_Base);
	SetStackPointer(_iSP_Vars);
	return true;
}

void CNeoVMWorker::BindContext(CoroutineInfo* ctx)
{
	m_pCur = ctx;
	SetVarStackBase(&ctx->m_sVarStack);
	m_pCallStack = &ctx->m_sCallStack;
	m_pClosureCallStack = &ctx->m_sClosureCallStack;
	SetStackPointer(0);
}

// 컨텍스트의 모든 프레임이 소유한 참조를 정책으로 해제하고 사용 구간을 0으로 채운다.
// 실행 중인 컨텍스트는 호출자가 먼저 _info를 저장해야 한다(ReleaseExecution, StopCoroutine).
void CNeoVMWorker::ReleaseContextFrames(CoroutineInfo* ctx)
{
	if (ctx == nullptr) return;
	ForEachContextFrameSlot(ctx, [this](VarInfo* slot, StoragePolicy policy)
	{
		ReleaseByPolicy(slot, policy);
	}, _pProgram);
	int usedMax = ctx->_info._iSP_Vars_Max2;
	if (usedMax < ctx->_info._iSP_Vars + 1) usedMax = ctx->_info._iSP_Vars + 1;
	if (usedMax > (int)ctx->m_sVarStack.size()) usedMax = (int)ctx->m_sVarStack.size();
	if (usedMax > 0) memset(ctx->m_sVarStack.data(), 0, sizeof(VarInfo) * usedMax);
	ctx->_info._functionIndex = -1;
	ctx->_info._activePlan = nullptr;
	// 프레임 기록은 더 이상 유효한 슬롯을 가리키지 않는다.
	ctx->m_sCallStack.clear();
	ctx->m_sNativeFrames.clear();
}

// resume/status의 첫 인자가 호출자 슬롯의 단순 복사이고 그 슬롯이 아직 같은 코루틴을
// 소유하면 호출 창의 사본만 사라진다. 실행 중 스택이 옮겨지거나 원본 전역이 바뀔 수
// 있으므로 복귀한 프레임에서 다시 확인한다. 기존에 등록된 순환 후보는 취소하지 않는다.
bool CNeoVMWorker::ReleaseCopiedCoroutine(const CallStoragePlan& plan, VarInfo* argument)
{
    const int count = static_cast<int>(plan.types.size()) - 1;
    if (!argument->_cor || count < 1 || !m_pFunction || !_pCodeCurrent ||
        CurrentOpIndex() - m_pFunction->_entryOp <= count ||
        _pCodeCurrent[-1].op != NOP_NATIVECALL || _pCodeCurrent[-1].n2 != count) return false;
    const SVMOperation& copy = _pCodeCurrent[-1 - count];
    if (copy.op != NOP_MOV || (copy.argFlag & (NEOS_ARG_N1_LOCAL | NEOS_OP_MODIFIER)) != NEOS_ARG_N1_LOCAL ||
        (copy.argFlag & NEOS_OP_SUB_MASK) != static_cast<unsigned>(StoragePolicy::Coroutine) ||
        copy.n1 != argument - m_pVarStack_Pointer ||
        ((copy.argFlag & NEOS_ARG_N2_LOCAL) && copy.n2 >= m_pFunction->frameCells) ||
        GetVarRaw2(copy)->_cor != argument->_cor) return false;

    assert(argument->_cor->_refCount >= 2);
    --argument->_cor->_refCount;
    argument->_int = 0;
    return true;
}

void CNeoVMWorker::ReleaseCallWindow(const CallStoragePlan& plan, VarInfo* window, bool includeResult)
{
	const u32 keepMask = plan.keepMask;
	// 다음 호출은 인자를 덮어쓰고 소유 슬롯만 미리 비운다. 숫자 슬롯은 정리할 필요가 없다.
	for (int i = includeResult ? plan.zeroFirst : (std::max)(1, plan.zeroFirst); i < plan.zeroEnd; ++i)
	{
		if (keepMask != 0 && i >= 1 && i <= 32 && (keepMask & (1u << (i - 1)))) continue;
		const StoragePolicy policy = static_cast<StoragePolicy>(plan.policies[i]);
		if (policy == StoragePolicy::Coroutine && i == 1 && ReleaseCopiedCoroutine(plan, window + plan.cells[i])) continue;
		if (PolicyOwns(policy)) ReleaseByPolicy(window + plan.cells[i], policy);
	}
}

// 로더가 실제 오프셋으로 모은 소유 슬롯만 해제한다. 이미 넘긴 참조의 payload는 0이다.
NEOS_NOINLINE void CNeoVMWorker::ReleaseFrameOwned(const SFunctionTable& fun, int base)
{
	VarInfo* slots = m_pVarStackData + base;
	for (const OwnedCell& owned : fun.ownedCells)
	{
		VarInfo* slot = slots + owned.offset;
		if (slot->_int != 0) ReleaseByPolicy(slot, owned.policy);
	}
}

// 별칭도 전역 슬롯 하나당 한 번 센다. 정수로 인코딩한 일반 함수는 소유 대상이 아니다.
void CNeoVMWorker::AdjustGlobalOwner(const VarInfo* slot, StoragePolicy policy, int delta)
{
	CycleAllocBase* owner = CycleTarget(slot, policy);
	if (!owner) return;
	owner->_globalOwners += delta;
	if (owner->_globalOwners == (delta > 0 ? 1 : 0))
	{
		GetVM()->GlobalOwnerChanged(*owner);
		if (delta > 0 && policy == StoragePolicy::List && slot->_lst->_layout.record && !slot->_lst->_layout.acyclic)
			GetVM()->ObserveRecordFields(*slot->_lst);
	}
	assert(owner->_globalOwners >= 0 && owner->_globalOwners <= owner->_refCount);
}

void CNeoVMWorker::WriteGlobal(ValueRef destination, ValueRef source)
{
	assert(IsGlobalSlot(destination.Data()));
	const StoragePolicy policy = PolicyOfType(destination.DeclaredType());
	AdjustGlobalOwner(destination.Data(), policy, -1);
	GetVM()->Move(destination, source);
	AdjustGlobalOwner(destination.Data(), policy, 1);
}

void CNeoVMWorker::ReleaseByPolicy(VarInfo* slot, StoragePolicy policy)
{
	CNeoVM* vm = GetVM();
	switch (policy)
	{
	case StoragePolicy::Payload:
	case StoragePolicy::Boxed: return;
	case StoragePolicy::String: ReleaseKnownStorage<VAR_STRING>(vm, slot); return;
	case StoragePolicy::Vec: return;
	case StoragePolicy::Native: ReleaseKnownStorage<VAR_FP_NATIVE>(vm, slot); return;
	case StoragePolicy::Array: ReleaseKnownStorage<VAR_ARRAY>(vm, slot); return;
	case StoragePolicy::Map: ReleaseKnownStorage<VAR_MAP>(vm, slot); return;
	case StoragePolicy::List: ReleaseKnownStorage<VAR_LIST>(vm, slot); return;
	case StoragePolicy::Set: ReleaseKnownStorage<VAR_SET>(vm, slot); return;
	case StoragePolicy::Coroutine: ReleaseKnownStorage<VAR_COROUTINE>(vm, slot); return;
	case StoragePolicy::Async: ReleaseKnownStorage<VAR_ASYNC>(vm, slot); return;
	case StoragePolicy::Module: Var_Release(ValueRef(slot, VAR_MODULE)); return;
	case StoragePolicy::Callable:
		if (IsGlobalSlot(slot)) AdjustGlobalOwner(slot, policy, -1);
		if (CallableClosure(slot) != nullptr) Var_Release(ValueRef(slot, VAR_CLOSURE));
		slot->_int = 0;
		return;
	}
}

void CNeoVMWorker::CopyByPolicy(VarInfo* target, const VarInfo* source, StoragePolicy policy)
{
	CNeoVM* vm = GetVM();
	VarInfo* from = const_cast<VarInfo*>(source);
	switch (policy)
	{
	case StoragePolicy::Payload:
	case StoragePolicy::Boxed: *target = *source; return;
	case StoragePolicy::String: CopyKnownStorage<VAR_STRING>(vm, target, source); return;
	case StoragePolicy::Vec: CopyWide(target, source); return;
	case StoragePolicy::Native: CopyKnownStorage<VAR_FP_NATIVE>(vm, target, source); return;
	case StoragePolicy::Array: CopyKnownStorage<VAR_ARRAY>(vm, target, source); return;
	case StoragePolicy::Map: CopyKnownStorage<VAR_MAP>(vm, target, source); return;
	case StoragePolicy::List: CopyKnownStorage<VAR_LIST>(vm, target, source); return;
	case StoragePolicy::Set: CopyKnownStorage<VAR_SET>(vm, target, source); return;
	case StoragePolicy::Coroutine: CopyKnownStorage<VAR_COROUTINE>(vm, target, source); return;
	case StoragePolicy::Async: CopyKnownStorage<VAR_ASYNC>(vm, target, source); return;
	case StoragePolicy::Module: Move(ValueRef(target, VAR_MODULE), ValueRef(from, VAR_MODULE)); return;
	case StoragePolicy::Callable:
	{
		// 새 참조를 먼저 잡아 자기 대입과 별칭을 안전하게 처리한다.
		const VarInfo copy = *source;
		ClosureInfo* closure = CallableClosure(&copy);
		if (closure != nullptr) ++closure->_refCount;
		ReleaseByPolicy(target, StoragePolicy::Callable);
		*target = copy;
		if (IsGlobalSlot(target)) AdjustGlobalOwner(target, policy, 1);
		return;
	}
	}
}

// 태그 있는 경계 값은 GC 큐에 넣을 때만 만든다. 일반 참조 증감은 고정 타입 포인터로 끝낸다.
template <VAR_TYPE Type, typename Container>
NEOS_FORCEINLINE void CNeoVMWorker::ReleaseStorageContainer(CNeoVM* vm, Container* pointer, const VarInfo* value)
{
    if (!pointer) return;
    const bool global = IsGlobalSlot(value);
    if (global) AdjustGlobalOwner(value, PolicyOfType(Type), -1);
    if (--pointer->_refCount <= 0) vm->QueueContainerForDestroy(BoundaryFromSlot(value, Type));
    else if (pointer->_cycleState._mayContainContainerChild)
    {
        // 같은 복사 경로가 구조체 필드, 목록 원소, 캡처와 공유 셀도 덮어쓴다.
        // 분할 탐색이 센 간선을 유지해도 되는 것은 전역과 현재 실행 스택의 슬롯뿐이다.
        // 스택은 확장되거나 코루틴 전환으로 바뀔 수 있으므로 현재 범위를 사용한다.
        const bool stack = m_pVarStackData &&
            reinterpret_cast<std::uintptr_t>(value) - reinterpret_cast<std::uintptr_t>(m_pVarStackData)
                < static_cast<size_t>(m_iVarStackSize) * sizeof(VarInfo);
        const auto from = global || stack ? CNeoVM::ReleaseSource::WorkerSlot : CNeoVM::ReleaseSource::Unknown;
        vm->QueueContainerForCycleCheck(BoundaryFromSlot(value, Type), from);
    }
}

template <VAR_TYPE Type>
NEOS_FORCEINLINE void CNeoVMWorker::ReleaseKnownStorage(CNeoVM* vm, VarInfo* value)
{
    // Type은 템플릿 상수다. Release 빌드에서는 해당 타입의 해제 코드만 남는다.
    switch (Type)
    {
    case VAR_STRING: if (value->_str && --value->_str->_refCount <= 0) vm->FreeString(ValueRef(value, Type)); break;
    case VAR_FP_NATIVE: if (value->_fpNative && --value->_fpNative->_refCount <= 0) vm->FreeNativeObject(value->_fpNative); break;
    case VAR_ARRAY: if (value->_array && --value->_array->_refCount <= 0) vm->FreeArray(value->_array); break;
    case VAR_MAP: ReleaseStorageContainer<Type>(vm, value->_tbl, value); break;
    case VAR_LIST: ReleaseStorageContainer<Type>(vm, value->_lst, value); break;
    case VAR_SET: ReleaseStorageContainer<Type>(vm, value->_set, value); break;
    case VAR_COROUTINE: ReleaseStorageContainer<Type>(vm, value->_cor, value); break;
    case VAR_ASYNC: ReleaseStorageContainer<Type>(vm, value->_async, value); break;
    default: assert(false); return;
    }
    value->_int = 0;
}

template <VAR_TYPE Type>
NEOS_FORCEINLINE void CNeoVMWorker::CopyKnownStorage(CNeoVM* vm, VarInfo* target, const VarInfo* source)
{
    // 먼저 새 참조를 보관하므로 자기 대입과 같은 객체를 가리키는 별칭도 안전하다.
    const VarInfo copy = *source;
    switch (Type)
    {
    case VAR_STRING: if (copy._str) ++copy._str->_refCount; break;
    case VAR_FP_NATIVE: if (copy._fpNative) ++copy._fpNative->_refCount; break;
    case VAR_ARRAY: if (copy._array) ++copy._array->_refCount; break;
    case VAR_MAP: if (copy._tbl) ++copy._tbl->_refCount; break;
    case VAR_LIST: if (copy._lst) ++copy._lst->_refCount; break;
    case VAR_SET: if (copy._set) ++copy._set->_refCount; break;
    case VAR_COROUTINE: if (copy._cor) ++copy._cor->_refCount; break;
    case VAR_ASYNC: if (copy._async) ++copy._async->_refCount; break;
    default: assert(false); return;
    }
    ReleaseKnownStorage<Type>(vm, target);
    *target = copy;
    if (Type >= VAR_MAP && IsGlobalSlot(target)) AdjustGlobalOwner(target, PolicyOfType(Type), 1);
}

// 호스트가 준 태그 있는 값을 피호출자의 인자 슬롯에 넣는다. 선언 타입과 다른 값은 거부한다.
bool CNeoVMWorker::StoreArgument(const SFunctionTable& fun, int base, int index, ValueRef value)
{
	VarInfo* slot = (m_pVarStackData + (base + fun.cells[1 + index]));
	const VAR_TYPE declared = fun.Declaration(1 + index);
	const VAR_TYPE actual = value ? value.GetType() : VAR_NONE;
	if (declared == VAR_NONE)
	{
		// 타입이 정해지지 않은 한 슬롯에는 두 슬롯 벡터나 소유권 관리가 필요한 참조를 넣을 수 없다.
		if (IsWideVector(actual) || IsOwnedType(actual)) return false;
		if (value) *slot = *value.Data(); else slot->_int = 0;
		return true;
	}
	ValueRef target(slot, declared);
	switch (declared)
	{
	case VAR_INT:
		if (actual == VAR_INT) slot->_int = value->_int;
		else if (actual == VAR_FLOAT) slot->_int = NeoFloatToInt(value->_float);
		else return false;
		return true;
	case VAR_FLOAT:
		if (actual == VAR_FLOAT) slot->_float = value->_float;
		else if (actual == VAR_INT) slot->_float = static_cast<NS_FLOAT>(value->_int);
		else return false;
		return true;
	case VAR_BOOL:
		if (actual != VAR_BOOL) return false;
		slot->_int = 0; slot->_bl = value->_bl;
		return true;
	default:
		break;
	}
	// 참조·벡터·함수값: null 또는 같은 타입만 받는다. 함수 슬롯은 이름 함수와 클로저를 모두 받는다.
	const bool callable = declared == ValueRef::CallableStorageType() && (actual == VAR_FUN || actual == VAR_CLOSURE);
	const bool objectId = declared == ValueRef::ObjectIdStorageType() && actual == VAR_INT;
	if (actual != VAR_NONE && actual != declared && !callable && !objectId) return false;
	Move(target, value);
	return true;
}

void CNeoVMWorker::DrainCoroutineClosures(CoroutineInfo* pCI)
{
	if (pCI == nullptr)
		return;

	// 스택 값을 보관함으로 되쓰지 않고, yield/일반 호출이 보유한 실행 참조만
	// 각각 한 번 반납한다.
	if (pCI->_activeClosure != nullptr)
	{
		BoundaryValue active(VAR_CLOSURE);
		active._closure = pCI->_activeClosure;
		pCI->_activeClosure = nullptr;
		Var_Release(&active);
	}
	for (int i = (int)pCI->m_sClosureCallStack.size() - 1; i >= 0; --i)
	{
		SClosureCallState& state = pCI->m_sClosureCallStack[i];
		if (state._closure == nullptr)
			continue;
		BoundaryValue active(VAR_CLOSURE);
		active._closure = state._closure;
		state._closure = nullptr;
		Var_Release(&active);
	}
	pCI->m_sClosureCallStack.clear();
}

void CNeoVMWorker::UnwindActiveClosures()
{
	if (m_pVarStack_Base == nullptr) return;
	if (m_pActiveClosure != nullptr)
		FinishClosureReturn(nullptr);
	// 대기 중인 호출자는 이미 최신 값을 게시했다. 현재 프레임의 변경을 덮어쓰지 않는다.
	DrainCoroutineClosures(m_pCur);
	// 캡처를 보관함으로 돌린 뒤, 아직 남은 모든 프레임의 소유 슬롯을 정책으로 해제한다.
	// 콜스택을 지우면 프레임 배치를 다시 찾을 수 없으므로 반드시 그 전에 한다.
	if (m_pCur != nullptr)
	{
		m_pCur->_info = *(CoroutineBase*)this;
		ReleaseContextFrames(m_pCur);
		_functionIndex = -1;
		_activePlan = nullptr;
	}
	if (m_pCallStack != nullptr)
		m_pCallStack->clear();
	if (m_pCur != nullptr)
		m_pCur->m_sAsyncResumeCodePtrs.clear();
}

// 최상위 실행 종료: 메인 컨텍스트를 풀로 반납한다.
// (코루틴 컨텍스트는 각자의 BoundaryValue 가 GC/스택 해제될 때 FreeCoroutine 으로 반납된다.)
void CNeoVMWorker::ReleaseExecution()
{
    m_sDebugLineSkips.clear();
	// 오류나 취소로 종료할 때도 실행 참조는 모든 프레임을 비운 다음 반납한다.
	if (m_pCur != nullptr) m_pCur->_info = *(CoroutineBase*)this;
	CoroutineInfo* activeCoroutine = (m_pCur != m_pMainCtx) ? m_pCur : nullptr;

	// cancel/강제 정리는 RET를 밟지 않으므로, 아직 프레임에 남은 closure 참조와
	// 캡처 슬롯을 실행 컨텍스트 반납 전에 정리한다.
	UnwindActiveClosures();
	for (CoroutineInfo* pCI : m_sCoroutines)
		if (pCI != m_pCur)
			DrainCoroutineClosures(pCI);
	if (activeCoroutine != nullptr) DeadCoroutine(activeCoroutine);
	for (CoroutineInfo* context : m_sCoroutines)
		if (context != m_pMainCtx && context != activeCoroutine) DeadCoroutine(context);
	if (m_pMainCtx != nullptr && m_pPool != nullptr)
	{
		// 정상 완료 시 m_pCur == m_pMainCtx 이며 레지스터는 위에서 _info 로 저장됐다.
		// 남은 프레임(최상위 반환 슬롯 포함)을 정책으로 해제하고 사용 구간을 비운다.
		ReleaseContextFrames(m_pMainCtx);
		m_pMainCtx->m_sCallStack.clear();
		m_pPool->Release(m_pMainCtx);
	}
	if (activeCoroutine != nullptr) ReleaseCoroutineExecutionRef(activeCoroutine);
	for (CoroutineInfo* context : m_sCoroutines)
		if (context != m_pMainCtx) ReleaseCoroutineExecutionRef(context);
	m_pCur = nullptr;
	m_pMainCtx = nullptr;
	m_pRegisterActive = nullptr;
	m_sCoroutines.clear();
	ClearSP();
	m_bWaitingHttp = false;
	m_bCooperativeSleepPending = false;
	_iRemainSleep = 0;
	m_bSliceExpired = false;
	SetVarStackBase(nullptr);
	m_pCallStack = nullptr;
	m_pClosureCallStack = nullptr;
	m_pVarStack_Pointer = nullptr;
}

// Run() 후 완료/정지/오류를 판정한다. 완료된 반환값 보유 요청이 없으면 컨텍스트를 반납한다.
int CNeoVMWorker::RunSettle(bool retainCompletedResult)
{
	m_bTopExec = true;
	bool ok = Run();
	m_bTopExec = false;
	int status;
	if (ok == false)
	{
		ReleaseExecution();
		status = m_jobCancelled ? NEOEXEC_CANCELLED : NEOEXEC_ERROR;
	}
	// 정지(retain) 조건: sleep, HTTP 대기, debugger pause, 또는 시간 제한 슬라이스.
	else if (IsSuspended())
	{
		status = NEOEXEC_SUSPENDED;
	}
	else
	{
		if (!retainCompletedResult) ReleaseExecution();
		status = NEOEXEC_COMPLETED;
	}
	return status;
}

// 최상위 실행: 풀에서 컨텍스트를 대여해 iFID 를 처음부터 실행.
int CNeoVMWorker::ExecuteTop(int iFunctionID, std::vector<BoundaryValue>& _args)
{
	try
	{
		if (m_bOutOfMemoryPoisoned)
			return NEOEXEC_ERROR;
		if (m_pPool == nullptr)
			return NEOEXEC_ERROR;
		if (m_pMainCtx != nullptr)
			return NEOEXEC_ERROR;   // 이미 정지된 실행이 있음 → ResumeTop 을 써야 함

		m_pMainCtx = m_pPool->Acquire();
		BindContext(m_pMainCtx);
		m_pRegisterActive = nullptr;
		m_sCoroutines.clear();
		ResetFaultStateForNewExecution();
		_iSP_Vars = 0;
		_iSP_VarsMax = 0;
		_iSP_Vars_Max2 = 0;
		m_bCooperativeSleepPending = false;
		_iRemainSleep = 0;
		m_bSliceExpired = false;
		_isInitialized = true;

		if (Setup(iFunctionID, _args) == false)
		{
			ReleaseExecution();
			GetVM()->PublishAllocStats();
			return NEOEXEC_ERROR;
		}
		int status = RunSettle();
		GetVM()->PublishAllocStats();
		return status;
	}
	catch (const std::bad_alloc&)
	{
		// Acquire/Setup은 Run()의 보호 범위보다 앞에 있으므로 여기서도 잡는다.
		if (m_pMainCtx != nullptr)
			ReleaseExecution();
		PoisonOutOfMemory();
		GetVM()->PublishAllocStats();
		return NEOEXEC_ERROR;
	}
}

// 정지된 최상위 실행을 이어서 재개 (retain 된 컨텍스트/레지스터로 계속).
int CNeoVMWorker::ResumeTop(bool retainCompletedResult)
{
	if (m_bInRun) return NEOEXEC_ERROR;
	try
	{
		if (m_bOutOfMemoryPoisoned)
			return NEOEXEC_ERROR;
		if (m_pMainCtx == nullptr)
			return NEOEXEC_COMPLETED;   // 정지 상태 아님
		int status = RunSettle(retainCompletedResult);
		GetVM()->PublishAllocStats();
		return status;
	}
	catch (const std::bad_alloc&)
	{
		if (m_pMainCtx != nullptr)
			ReleaseExecution();
		PoisonOutOfMemory();
		GetVM()->PublishAllocStats();
		return NEOEXEC_ERROR;
	}
}

NeoExecutionState CNeoVMWorker::GetExecutionState()
{
	if (m_pMainCtx == nullptr)
		return NeoExecutionState::Idle;
	if (m_eDebugRunMode == DBG_PAUSED)
		return NeoExecutionState::SuspendedDebugger;
	if (m_bCooperativeSleepPending || _iRemainSleep > 0)
		return NeoExecutionState::SuspendedSleep;
	if (m_bWaitingHttp)
		return NeoExecutionState::SuspendedHttp;
	if (m_bSliceExpired)
		return NeoExecutionState::SuspendedSlice;
	return NeoExecutionState::Running;
}

bool CNeoVMWorker::IsSuspended()
{
	NeoExecutionState state = GetExecutionState();
	return state == NeoExecutionState::SuspendedSleep ||
		state == NeoExecutionState::SuspendedHttp ||
		state == NeoExecutionState::SuspendedDebugger ||
		state == NeoExecutionState::SuspendedSlice;
}

// 호스트 Invocation용 컨텍스트 대여.
NeoHostCallBegin CNeoVMWorker::BeginHostCall()
{
	if (m_bOutOfMemoryPoisoned)
		return NeoHostCallBegin::OutOfMemory;
	if (m_pMainCtx != nullptr)
	{
		switch (GetExecutionState())
		{
		case NeoExecutionState::Running:
			return NeoHostCallBegin::Nested;
		case NeoExecutionState::SuspendedSleep:
		case NeoExecutionState::SuspendedHttp:
		case NeoExecutionState::SuspendedDebugger:
		case NeoExecutionState::SuspendedSlice:
			return NeoHostCallBegin::Suspended;
		default:
			return NeoHostCallBegin::InvalidState;
		}
	}
	if (m_pPool == nullptr)
		return NeoHostCallBegin::NoPool;

	try
	{
		m_pMainCtx = m_pPool->Acquire();
	}
	catch (const std::bad_alloc&)
	{
		PoisonOutOfMemory();
		// Script -> native -> Script 재진입 중이면 이 예외를 최외곽 Run까지
		// 전파해야 바깥 스크립트가 이후 opcode를 계속 실행하지 않는다.
		if (m_bInRun)
			throw;
		return NeoHostCallBegin::OutOfMemory;
	}
	BindContext(m_pMainCtx);
	m_pRegisterActive = nullptr;
	m_sCoroutines.clear();
	ResetFaultStateForNewExecution();
	_iSP_Vars = 0;
	_iSP_VarsMax = 0;
	_iSP_Vars_Max2 = 0;
	m_bCooperativeSleepPending = false;
	_iRemainSleep = 0;
	m_bSliceExpired = false;
	_isInitialized = true;
	return NeoHostCallBegin::Acquired;
}
void CNeoVMWorker::EndHostCall(NeoHostCallBegin begin)
{
	if (begin != NeoHostCallBegin::Acquired)
		return;
	// An error can also be reported as a debugger pause.  It is inspect-only:
	// never retain the failed execution context for a later F5/F10/F11 resume.
	if (m_bDebugFaulted || m_jobCancelled)
	{
		ReleaseExecution();
	}
	else if (IsSuspended())
	{
		GetVM()->PublishAllocStats();
		return;   // 호출이 정지(sleep/브레이크)됐으면 컨텍스트 retain
	}
	else
	{
		ReleaseExecution();
	}
	GetVM()->PublishAllocStats();
}

// 정지/바인딩된 실행을 버린다. 전역 변수(m_sVarGlobal)는 워커 소유라 그대로 살아있고,
// 실행 컨텍스트(스택/코루틴/IP)만 풀로 반납해 idle 로 되돌린다.
// 인터프리터 실행 중에는 지금 밟고 있는 스택을 반납하게 되므로 거부한다.
bool CNeoVMWorker::CancelExecution()
{
	if (m_bInRun)
		return false;
	if (m_pMainCtx == nullptr)
		return true;   // 이미 idle
	ReleaseExecution();           // 컨텍스트 반납 + ClearSP + _iRemainSleep=0
	m_eDebugRunMode = DBG_CONTINUE;
	m_bDebugPauseRequested = false;
	m_bDebugFaulted = false;
	m_error.reset();
	_isInitialized = false;
	return true;
}

// 호스트를 거쳐 Call, Run, Resume으로 다시 들어오면 워커와 런타임이 달라도
// 이전 실행의 네이티브 프레임은 같은 스레드에 남는다. 최초 실행 외에 64회까지
// 허용한다. VM 내부의 일반 함수 호출은 실행 루프를 벗어나지 않으므로 세지 않는다.
static thread_local unsigned activeRuns = 0;

static bool CheckReentryDepth(CNeoVMWorker& worker)
{
	constexpr unsigned maxReentries = 64;
	if (activeRuns <= maxReentries)
		return true;
	worker.SetError(RTE_CALL_STACK_OVERFLOW);
	return false;
}

void CNeoVMWorker::BeginNestedScriptCall()
{
	++m_iNativeScriptCallDepth;
}

void CNeoVMWorker::EndNestedScriptCall()
{
	--m_iNativeScriptCallDepth;
}

int CNeoVMWorker::RunHostCall(int iFunctionID, std::vector<BoundaryValue>& _args, ValueRef closureValue, ValueRef completedResult)
{
	// BeginHostCall이 실행 컨텍스트를 확보한 뒤에만 이 경로로 진입한다. ExecuteTop은
	// 완료 시 컨텍스트를 즉시 반납하므로, 반환 슬롯을 읽어야 하는 Invocation에는 맞지 않는다.
	bool debugSuppressed = false;
	try
	{
		if (m_bOutOfMemoryPoisoned)
			return NEOEXEC_ERROR;
		if (m_pMainCtx == nullptr)
			return NEOEXEC_ERROR;

		// Script A -> native API -> Script B는 동일한 코드 버퍼를 공유한다.
		// Script B가 정상 반환하면 Script A의 다음 opcode부터 계속 실행해야 한다.
		const bool isNestedScriptCall = (m_iNativeScriptCallDepth > 0);
		if (isNestedScriptCall && IsSynchronousExecutionLimited())
		{
			SetErrorFormat(RTE_NESTED_NOT_ALLOWED, "limited execution");
			return NEOEXEC_ERROR;
		}
		const int returnOpIndex = isNestedScriptCall ? CurrentOpIndex() : 0;
		const int nativeBase = _iSP_Vars;
		const int nativeMax = _iSP_VarsMax;
		const int nativeHighWater = _iSP_Vars_Max2;
		// 정리용 상한은 복귀할 때 되돌린다. 자식 시작 위치는 현재 네이티브 창으로 정한다.
		const int nativeFunction = _functionIndex;
		const CallStoragePlan* nativePlan = _activePlan;
		// Validate before detaching the parent or touching its stack frame.
		if (closureValue != nullptr && (closureValue.GetType() != VAR_CLOSURE ||
			closureValue->_closure == nullptr || closureValue->_closure->_funIndex != iFunctionID ||
			closureValue->_closure->_ownerWorkerId != GetWorkerID() ||
			iFunctionID < 0 || iFunctionID >= (int)Functions().size() ||
			closureValue->_closure->CaptureCount() != Functions()[iFunctionID]._captures.size()))
			return NEOEXEC_ERROR;
		// Setup이 명령 위치와 프레임을 바꾸기 전에 호출한 문장에서 오류를 기록한다.
		if (isNestedScriptCall && !CheckReentryDepth(*this))
			return NEOEXEC_ERROR;
		NativeCallerClosure caller(*this);
		if (Setup(iFunctionID, _args) == false)
		{
			_iSP_Vars = nativeBase;
			_iSP_VarsMax = nativeMax;
			_iSP_Vars_Max2 = nativeHighWater;
			SetStackPointer(nativeBase);
			if (nativeFunction >= 0) SelectFunction(nativeFunction);
			_activePlan = nativePlan;
			caller.Restore();
			return NEOEXEC_ERROR;
		}
		if (closureValue != nullptr)
		{
			ClosureInfo* closure = closureValue->_closure;
			LoadClosureCaptures(closure, _iSP_Vars);
			++closure->_refCount; // 실행 프레임이 closure를 잡는다; RET/ERROR에서 반납.
			m_pActiveClosure = closure;
		}

		// 중첩 호출은 sleep/yield와 시간 제한 정지를 이미 거부한다. 여기서 디버거
		// 정지도 막아야 부모 native 프레임으로 돌아온 뒤에 자식 closure만 남은
		// suspended 컨텍스트가 생기지 않는다.
		if (isNestedScriptCall)
		{
			++m_iDebugSuppressCount;
			debugSuppressed = true;
		}
		const bool ok = Run();
		if (debugSuppressed)
		{
			--m_iDebugSuppressCount;
			debugSuppressed = false;
		}
		if (ok && isNestedScriptCall)
		{
			// 자식 프레임은 RET가 정리했고 결과만 반환 슬롯에 남았다. 복사한 뒤 슬롯을 비운다.
			if (completedResult) Move(completedResult, GetReturnVar());
			ReleaseByPolicy(m_pVarStack_Pointer, Functions()[iFunctionID].resultPolicy);
			m_pVarStack_Pointer->_int = 0;
			_iSP_Vars = nativeBase;
			_iSP_VarsMax = nativeMax;
			_iSP_Vars_Max2 = nativeHighWater;
			SetStackPointer(nativeBase);
			if (nativeFunction >= 0) SelectFunction(nativeFunction);
			_activePlan = nativePlan;
			SetOpIndex(returnOpIndex);
		}
		// sleep/debugger로 정지한 closure는 실행 컨텍스트와 함께 active 환경도
		// 보존해야 ResumeTop의 RET/ERROR가 변경분을 동기화하고 실행 보유분을 반납한다.
		const bool suspended = IsSuspended();
		if (ok == false)
		{
			// 오류 opcode와 달리 C++ 예외는 자식 클로저가 아직 활성 상태일 수 있다.
			// 호스트가 임시 슬롯을 정리하기 전에 현재 자식 프레임에서 캡처를 보존한다.
			UnwindActiveClosures();
			SetOpIndex(0);
		}
		else if (!suspended)
		{
			caller.Restore();
		}
		GetVM()->PublishAllocStats();
		if (ok == false)
			return m_jobCancelled ? NEOEXEC_CANCELLED : NEOEXEC_ERROR;
		return suspended ? NEOEXEC_SUSPENDED : NEOEXEC_COMPLETED;
	}
	catch (const std::bad_alloc&)
	{
		if (debugSuppressed)
			--m_iDebugSuppressCount;
		PoisonOutOfMemory();
		// 중첩 스크립트 호출의 OOM은 호출한 native 함수만 실패시키는 것으로
		// 끝내면 바깥 인터프리터가 손상 가능 상태에서 계속 돈다.
		if (m_bInRun)
			throw;
		GetVM()->PublishAllocStats();
		return NEOEXEC_ERROR;
	}
}

bool	CNeoVMWorker::Setup(int iFunctionID, std::vector<BoundaryValue>& _args)
{
	if (m_bOutOfMemoryPoisoned)
		return false;
	if (iFunctionID < 0 || iFunctionID >= (int)Functions().size())
		return false;

	const SFunctionTable& fun = Functions()[iFunctionID];
	int iArgs = (int)_args.size();
	if (iArgs != fun._argsCount)
		return false;
	// 네이티브 재진입은 인자 창 위에서 시작한다. 확장이 실패해도 정리 경로가
	// 부모 프레임을 가리키도록 위치 변경은 확보에 성공한 다음에 한다.
	const int base = m_iNativeScriptCallDepth > 0 ? NestedScriptBase() : _iSP_Vars;
	if (!EnsureStackSlots(base, fun._stackSlotCount))
		return false;
	_iSP_Vars = base;
	// 호스트 진입 프레임은 깨끗한 구간에서 시작한다. 인자 슬롯도 비운 뒤 채운다.
	memset((m_pVarStackData + (_iSP_Vars)), 0, sizeof(VarInfo) * fun.frameCells);
	EnterFrame(iFunctionID, _iSP_Vars);
	_activePlan = nullptr;

	SetOpIndex(fun._entryOp);

//	_iSP_Vars = 0;// _header._iStaticVarCount;
	SetStackPointer(_iSP_Vars);
	_iSP_VarsMax = _iSP_Vars + fun.frameCells;
	if (_iSP_Vars_Max2 < _iSP_Vars + fun._stackSlotCount)
		_iSP_Vars_Max2 = _iSP_Vars + fun._stackSlotCount;

	for (int iCur = 0; iCur < iArgs; iCur++)
		if (!StoreArgument(fun, _iSP_Vars, iCur, &_args[iCur]))
		{
			LeaveFrame(fun, _iSP_Vars);
			SetError(RTE_CALL_ARG_TYPE);
			return false;
		}

	return true;
}

void CNeoVMWorker::DebugSetListener(INeoVMDebugListener* listener)
{
	m_pDebugListener = listener;
}
void CNeoVMWorker::ClearDebugBreakpoints()
{
	m_sDebugBreakLineBits.clear();
	m_sDebugBreakLocationBits.clear();
	m_iDebugBreakCount = 0;
}
void CNeoVMWorker::SetDebugBreakLineBit(std::vector<u8>& bits, int line)
{
	if (line <= 0)
		return;
	size_t byteIndex = (size_t)line >> 3;
	u8 mask = (u8)(1 << (line & 7));
	if (bits.size() <= byteIndex)
		bits.resize(byteIndex + 1, 0);
	if ((bits[byteIndex] & mask) == 0)
	{
		bits[byteIndex] |= mask;
		++m_iDebugBreakCount;
	}
}
bool CNeoVMWorker::IsDebugBreakLineBit(const std::vector<u8>& bits, int line) const
{
	if (line <= 0)
		return false;
	size_t byteIndex = (size_t)line >> 3;
	if (byteIndex >= bits.size())
		return false;
	u8 mask = (u8)(1 << (line & 7));
	return (bits[byteIndex] & mask) != 0;
}
bool CNeoVMWorker::IsDebugBreakpoint(int file, int line) const
{
	if (IsDebugBreakLineBit(m_sDebugBreakLineBits, line))
		return true;
	if (file < 0 || file >= (int)m_sDebugBreakLocationBits.size())
		return false;
	return IsDebugBreakLineBit(m_sDebugBreakLocationBits[file], line);
}
void CNeoVMWorker::DebugSetBreakpoints(const std::vector<int>& lines)
{
	ClearDebugBreakpoints();
	for (int line : lines)
	{
		SetDebugBreakLineBit(m_sDebugBreakLineBits, line);
	}
}
void CNeoVMWorker::DebugSetBreakpoints(const std::vector<NeoDebugBreakpoint>& breakpoints)
{
	ClearDebugBreakpoints();
	for (const NeoDebugBreakpoint& bp : breakpoints)
	{
		// 줄을 적지 못한 구간은 한 값(DebugLineUnknown)을 나눠 쓴다. 그 값에는 중단점을 걸지 않는다.
		if (bp.line <= 0 || bp.line >= NeoCore::DebugLineUnknown)
			continue;
		if (bp.file < 0)
		{
			SetDebugBreakLineBit(m_sDebugBreakLineBits, bp.line);
			continue;
		}
		if ((int)m_sDebugBreakLocationBits.size() <= bp.file)
			m_sDebugBreakLocationBits.resize((size_t)bp.file + 1);
		SetDebugBreakLineBit(m_sDebugBreakLocationBits[bp.file], bp.line);
	}
}
void CNeoVMWorker::DebugGetExecutableLocations(std::vector<NeoDebugLocation>& locations)
{
	locations.clear();
	if (IsDebugInfo() == false)
		return;

	std::set<u32> uniqueLocations;
	const std::vector<debug_info>& dbg = DebugData();
	auto append = [&](int i, const debug_info& info) {
		if (info._lineseq <= 0 || info._lineseq == NeoCore::DebugLineUnknown)
			return;
		u32 key = (((u32)info._fileseq) << 16) | (u32)info._lineseq;
		if (uniqueLocations.insert(key).second)
		{
			NeoDebugLocation location;
			location.opIndex = i;
			location.file = info._fileseq;
			location.line = info._lineseq;
			locations.push_back(location);
		}
	};
	const auto& headers = _pProgram->debugSwitchHeaders;
	auto header = headers.begin();
	// 코드 순서로 함수 구간을 순회한다. 내부 함수에만 있는 줄은 제외하되 같은 줄의 사용자 명령은 남긴다.
	// 건너뛴 구간의 switch 위치도 함께 넘겨 다음 사용자 함수의 선택식 중단점을 놓치지 않는다.
	for (int id : _pProgram->FunctionIdsInCodeOrder())
	{
		const SFunctionTable& fun = Functions()[id];
		if (fun.IsCompilerGenerated()) continue;
		while (header != headers.end() && header->first < fun._entryOp) ++header;
		const int end = (std::min)(fun._endOp, static_cast<int>(dbg.size()));
		for (int i = fun._entryOp; i < end; ++i)
		{
			if (header != headers.end() && header->first == i)
			{
				append(i, header->second);
				++header;
			}
			if (!_pProgram->IsDebugContinuation(i)) append(i, dbg[i]);
		}
	}
}
void CNeoVMWorker::PruneDebugLineSkips(CoroutineInfo* context, int maxDepth)
{
    for (auto it = m_sDebugLineSkips.begin(); it != m_sDebugLineSkips.end(); )
    {
        if (it->context == context && it->depth > maxDepth) it = m_sDebugLineSkips.erase(it);
        else ++it;
    }
}
void CNeoVMWorker::PrepareDebugResume(EDebugRunMode mode)
{
    // 오류 정지를 지우거나 디버거를 분리하면 복사해 둔 변수 트리도 함께 놓는다.
    if (m_bDebugFaulted && m_error) m_error->variables.clear();
    m_bDebugPauseRequested = false;
    m_eDebugRunMode = mode;
    const int depth = m_sDebugLocation.callDepth;
    PruneDebugLineSkips(m_pCur, depth - 1);
    m_sDebugLineSkips.push_back({m_pCur, depth, m_sDebugLocation.file,
        m_sDebugLocation.line, m_sDebugLocation.opIndex, m_sDebugLocation.opIndex});
    m_pDebugStepContext = m_pCur;
    // Step Out은 한 프레임 위에서 멈춘다. 깊이 0에서는 아직 어느 재개자로 복귀할지 알 수 없다.
    m_iDebugStepTargetDepth = mode == DBG_STEP_OUT ? depth - 1 : depth;
}
void CNeoVMWorker::DebugContinue() { PrepareDebugResume(DBG_CONTINUE); }
void CNeoVMWorker::DebugStepInto() { PrepareDebugResume(DBG_STEP_INTO); }
void CNeoVMWorker::DebugStepOver() { PrepareDebugResume(DBG_STEP_OVER); }
void CNeoVMWorker::DebugStepOut() { PrepareDebugResume(DBG_STEP_OUT); }

void CNeoVMWorker::DebugPause()
{
	m_bDebugPauseRequested = true;
}
bool CNeoVMWorker::DebugIsPaused()
{
	return GetExecutionState() == NeoExecutionState::SuspendedDebugger;
}
static const int NEO_DEBUG_MAX_NODES = 1024;
static const int NEO_DEBUG_MAX_COLLECTION_DEPTH = 4;
static const int NEO_DEBUG_MAX_COLLECTION_ITEMS = 64;

struct NeoDebugSnapshotBudget
{
    explicit NeoDebugSnapshotBudget(const CNeoVMProgram& owner) : program(owner) {}
    const CNeoVMProgram& program;
    int nodes = NEO_DEBUG_MAX_NODES;
    // 이름은 선언을 찾는 키다. 값과 맵 키를 잘라도 변수와 캡처 이름은 보존한다.
    size_t bytes = 64 * 1024;
    bool shortNodes = false, shortText = false;

    // 원소 64개 제한과 프레임의 남은 칸 부족을 구분한다. 후자에만 다른 변수의 여유분을 배분한다.
    void FinishChildren(NeoDebugVariable& out, std::size_t count, const char* unit = " items")
    {
        if (out.children.size() >= count) return;
        if (out.children.size() < NEO_DEBUG_MAX_COLLECTION_ITEMS) shortNodes = true;
        NeoDebugVariable more;
        more.name = "...";
        more.type = "omitted";
        more.value = std::to_string(count - out.children.size()) + " more" + unit;
        out.children.push_back(std::move(more));
    }
    // 더 얕은 경로에서는 이전에 깊이 제한으로 보이지 않던 자식을 펼칠 수 있다.
    std::unordered_map<const void*, int> expandedDepth;
    // 자식 트리를 그대로 써도 별칭은 원래 순서로 확인해야 한다. 앞쪽 목록이 더
    // 펼쳐지면 뒤쪽에서 처음 보였던 값이 이미 펼친 값으로 바뀔 수 있다.
    struct Visit
    {
        const void* identity;
        int depth, previous;
        bool expand;
        bool Shared() const { return previous >= 0 && previous <= depth; }
    };
    std::vector<Visit> visits;
    bool VisitValue(const void* identity, int depth, bool expand)
    {
        const auto it = expandedDepth.find(identity);
        const Visit visit{identity, depth, it == expandedDepth.end() ? -1 : it->second, expand};
        visits.push_back(visit);
        if (visit.Shared()) return true;
        if (expand) expandedDepth[identity] = depth;
        return false;
    }
    void RestoreDepths(std::size_t start)
    {
        while (visits.size() > start)
        {
            const Visit visit = visits.back();
            visits.pop_back();
            if (!visit.expand || visit.Shared()) continue;
            if (visit.previous < 0) expandedDepth.erase(visit.identity);
            else expandedDepth[visit.identity] = visit.previous;
        }
    }
    bool ReplayVisits(const std::vector<Visit>& saved, std::size_t begin, std::size_t end)
    {
        const auto start = visits.size();
        for (; begin < end; ++begin)
        {
            const Visit& visit = saved[begin];
            if (VisitValue(visit.identity, visit.depth, visit.expand) == visit.Shared()) continue;
            RestoreDepths(start);
            return false;
        }
        return true;
    }
    // 캡처 순번은 슬롯 번호와 다르다. 이미지 로더가 복원한 함수별 지역 슬롯에서 이름을 찾는다.
    std::string CaptureName(int function, std::size_t index, std::size_t& symbolId)
    {
        const auto names = program.debugVarNames.find(function);
        if (names != program.debugVarNames.end() && function >= 0 && static_cast<std::size_t>(function) < program.functions.size())
        {
            const auto& captures = program.functions[function]._captures;
            if (index < captures.size())
            {
                const auto name = names->second.find(captures[index].second);
                if (name != names->second.end())
                {
                    if (program.debugSourceVariables)
                    {
                        const auto& symbols = program.debugSourceVariables->names;
                        const auto found = symbols.find(name->second);
                        if (found != symbols.end()) symbolId = found->second.id;
                    }
                    return name->second;
                }
            }
        }
        return "capture[" + std::to_string(index) + "]";
    }
    std::string Text(const std::string& value, bool* truncated = nullptr)
    {
        if (bytes < std::min<size_t>(value.size(), 4096)) shortText = true;
        const size_t count = utf_string::UTF8PrefixBytes(value, std::min<size_t>(bytes, 4096));
        bytes -= count;
        std::string text(value.data(), count);
        if (truncated) *truncated = count < value.size();
        if (count < value.size()) text += "...";
        return text;
    }
};
// 일반 문자열 변환 경로에서는 디버거용 자식을 만들지 않는다.
static void NeoDebugVector(ValueRef value, NeoDebugVariable& out, NeoDebugSnapshotBudget& budget, bool expand)
{
    const int count = value.VectorComponentCount();
    out.type = "Vector" + std::to_string(count);
    const bool components = expand && budget.nodes >= count;
    if (expand && !components) budget.shortNodes = true;
    if (components)
    {
        out.children.resize(count);
        budget.nodes -= count;
    }
    out.value = VectorText(value, [&](int i, const char* text) {
        if (!components) return;
        NeoDebugVariable& component = out.children[i];
        component.name = "xyzw"[i];
        component.type = "float";
        component.value = text;
    });
}

// 별칭과 깊이를 검사하기 전에 저장 셀을 벗긴다. 원소 하나인 사용자 리스트는 그대로 둔다.
static ValueRef NeoDebugValue(ValueRef raw)
{
    return raw && raw.GetType() == VAR_LIST && raw->_lst && raw->_lst->IsCell()
        ? raw->_lst->GetValue(0) : raw;
}

static void NeoDebugFormatNamedValues(std::vector<NeoDebugVariable>& vars, const std::vector<ValueRef>& values,
    NeoDebugSnapshotBudget& budget, int depth);

static void NeoDebugFormatValue(ValueRef raw, NeoDebugVariable& out, NeoDebugSnapshotBudget& budget,
    int collectionDepth = 0, bool capture = false)
{
    if (!raw || budget.nodes <= 0)
    {
        if (raw) budget.shortNodes = true;
        out.type = "unavailable";
        out.value = "<snapshot limit>";
        return;
    }
    ValueRef pVar = NeoDebugValue(raw);
    --budget.nodes;
    const bool canExpand = collectionDepth < NEO_DEBUG_MAX_COLLECTION_DEPTH;
    bool shared = false;
    if (pVar.GetType() == VAR_LIST || pVar.GetType() == VAR_MAP || pVar.GetType() == VAR_SET ||
        pVar.GetType() == VAR_ARRAY || pVar.GetType() == VAR_CLOSURE)
    {
        const void* identity = pVar.GetType() == VAR_LIST ? static_cast<void*>(pVar->_lst) :
            pVar.GetType() == VAR_MAP ? static_cast<void*>(pVar->_tbl) :
            pVar.GetType() == VAR_SET ? static_cast<void*>(pVar->_set) :
            pVar.GetType() == VAR_ARRAY ? static_cast<void*>(pVar->_array) : static_cast<void*>(pVar->_closure);
        shared = budget.VisitValue(identity, collectionDepth, canExpand && budget.nodes > 0);
    }
    const bool expand = canExpand && !shared;
	char buf[128];
	switch (pVar.GetType())
	{
	case VAR_INT:
		out.type = "int";
		snprintf(buf, sizeof(buf), "%lld", (long long)pVar->_int);
		out.value = buf;
		break;
	case VAR_FLOAT:
		out.type = "float";
		FormatDisplayNumber(pVar->_float, buf);
		out.value = buf;
		break;
	case VAR_BOOL:
		out.type = "bool";
		out.value = pVar->_bl ? "true" : "false";
		break;
	case VAR_NONE:
		out.type = "none";
		out.value = "none";
		break;
	case VAR_FUN:
		out.type = "function";
		snprintf(buf, sizeof(buf), "#%d", pVar.FunctionIndex());
		out.value = buf;
		break;
	case VAR_ITERATOR:
		out.type = "iterator";
		out.value = "iterator";
		break;
	case VAR_VEC:
	case VAR_VEC3:
	case VAR_VEC4:
		// 캡처 벡터의 성분은 재귀 탐색이 없는 숫자다. 깊이 한도에서도 노드 예산 안에서 표시한다.
		NeoDebugVector(pVar, out, budget, expand || capture);
		break;
	case VAR_STRING:
		out.type = "string";
		out.value = pVar->_str ? budget.Text(pVar->_str->_str) : "";
		break;
	case VAR_FP_NATIVE:
		out.type = "native_object";
		out.value = "native_object";
		break;
	case VAR_ARRAY:
	{
		ArrayInfo* array = pVar->_array;
		const int count = array ? array->_count : 0;
		out.type = "array";
		snprintf(buf, sizeof(buf), "array<%s>(%d)", array ? GetArrayElementTypeName(array->_elementType) : "?", count);
		out.value = buf;
		if (array != nullptr && expand)
		{
			const int childCount = count < NEO_DEBUG_MAX_COLLECTION_ITEMS ? count : NEO_DEBUG_MAX_COLLECTION_ITEMS;
			out.children.reserve(std::min(childCount, budget.nodes) + (count > childCount ? 1 : 0));
			for (int i = 0; i < childCount && budget.nodes > 0; ++i)
			{
				NeoDebugVariable child;
				child.name = "[" + std::to_string(i) + "]";
				--budget.nodes;
				switch (array->_elementType)
				{
				case NeoArrayElementType::Bool:
					child.type = "bool";
					child.value = array->GetBool(i) ? "true" : "false";
					break;
				case NeoArrayElementType::Int:
					child.type = "int";
					child.value = std::to_string(array->IntData()[i]);
					break;
				case NeoArrayElementType::Float:
					child.type = "float";
					FormatDisplayNumber(array->FloatData()[i], buf);
					child.value = buf;
					break;
				case NeoArrayElementType::Vector2:
				case NeoArrayElementType::Vector3:
				case NeoArrayElementType::Vector4:
					NeoDebugVector(array->VectorAt(i), child, budget, collectionDepth + 1 < NEO_DEBUG_MAX_COLLECTION_DEPTH);
					break;
				case NeoArrayElementType::Int32:
					child.type = "int";
					child.value = std::to_string(array->Int32Data()[i]);
					break;
				case NeoArrayElementType::Float32:
					child.type = "float";
					FormatDisplayNumber(array->Float32Data()[i], buf);
					child.value = buf;
					break;
				}
				out.children.push_back(std::move(child));
			}
			budget.FinishChildren(out, count);
		}
		break;
	}
	case VAR_MAP:
		out.type = "map";
		{
			MapInfo* map = pVar->_tbl;
			const int count = map ? map->GetCount() : 0;
			snprintf(buf, sizeof(buf), "map(%d)", count);
			if (map != nullptr && expand)
			{
				const int childCount = count < NEO_DEBUG_MAX_COLLECTION_ITEMS ? count : NEO_DEBUG_MAX_COLLECTION_ITEMS;
				out.children.reserve(std::min(childCount, budget.nodes) + (count > childCount ? 1 : 0));
				CollectionIterator iterator = map->FirstNode();
				for (int i = 0; i < childCount && budget.nodes > 0 && iterator._pTableNode != nullptr; ++i)
				{
					MapNode* node = iterator._pTableNode;
					NeoDebugVariable child;
					if (map->Key(node->data).GetType() == VAR_STRING && node->data->key._str != nullptr)
					{
						bool truncated = false;
						child.name = "[" + NeoCore::QuotedLiteral(budget.Text(node->data->key._str->_str, &truncated)) + "]";
						// 잘린 키끼리 또는 실제 "..." 키와 겹치지 않도록 순번은 따옴표 밖에 붙인다.
						if (truncated) child.name += " #" + std::to_string(i + 1);
					}
					else
					{
						NeoDebugVariable key;
						NeoDebugFormatValue(map->Key(node->data), key, budget, collectionDepth + 1);
						child.name = "[" + key.value + "]";
					}
					NeoDebugFormatValue(map->Value(node->data), child, budget, collectionDepth + 1);
					out.children.push_back(std::move(child));
					map->NextNode(iterator);
				}
				budget.FinishChildren(out, count);
			}
		}
		out.value = buf;
		break;
	case VAR_LIST:
	case VAR_SET:
		{
			const bool isSet = pVar.GetType() == VAR_SET;
			SetInfo* set = isSet ? pVar->_set : nullptr;
			ListInfo* list = isSet ? nullptr : pVar->_lst;
			const int count = set ? set->GetCount() : list ? list->GetCount() : 0;
			out.type = isSet ? "set" : "list";
			snprintf(buf, sizeof(buf), "%s(%d)", out.type.c_str(), count);
			if (count && expand && list && list->_layout.record)
			{
				// 구조체 필드는 선언 순서를 유지한다. 이름은 나중에 선언 타입에서 복원한다.
				const int fields = std::min(count, std::min(NEO_DEBUG_MAX_COLLECTION_ITEMS, budget.nodes));
				std::vector<ValueRef> values;
				values.reserve(fields);
				out.children.resize(fields);
				for (int i = 0; i < fields; ++i)
				{
					out.children[i].name = "[" + std::to_string(i) + "]";
					values.push_back(list->GetValue(i));
				}
				NeoDebugFormatNamedValues(out.children, values, budget, collectionDepth + 1);
				budget.FinishChildren(out, count);
			}
			else if (count && expand)
			{
				const int childCount = count < NEO_DEBUG_MAX_COLLECTION_ITEMS ? count : NEO_DEBUG_MAX_COLLECTION_ITEMS;
				out.children.reserve(std::min(childCount, budget.nodes) + (count > childCount ? 1 : 0));
				CollectionIterator iterator{};
				if (set) iterator = set->FirstNode();
				for (int i = 0; i < childCount && budget.nodes > 0; ++i)
				{
					if (set && !iterator._pSetNode) break;
					ValueRef pChildValue = set ? set->Key(iterator._pSetNode->data) : list->GetValue(i);
					if (set) set->NextNode(iterator);
					if (pChildValue == nullptr)
						continue;

					NeoDebugVariable child;
					child.name = "[" + std::to_string(i) + "]";
					NeoDebugFormatValue(pChildValue, child, budget, collectionDepth + 1);
					out.children.push_back(std::move(child));
				}
				budget.FinishChildren(out, count);
			}
		}
		out.value = buf;
		break;
	case VAR_COROUTINE:
		out.type = "coroutine";
		out.value = "coroutine";
		break;
	case VAR_MODULE:
		out.type = "module";
		out.value = "module";
		break;
	case VAR_ASYNC:
		out.type = "async";
		out.value = "async";
		break;
	case VAR_CLOSURE:
		out.type = "function";
		if (pVar->_closure == nullptr)
		{
			out.value = "invalid closure";
			break;
		}
		snprintf(buf, sizeof(buf), "#%d", pVar->_closure->_funIndex);
		out.value = buf;
		if (expand)
		{
			const size_t captureCount = pVar->_closure->CaptureCount();
			const int childCount = (int)std::min<size_t>(captureCount, NEO_DEBUG_MAX_COLLECTION_ITEMS);
			out.children.reserve(std::min(childCount, budget.nodes) + (captureCount > (size_t)childCount ? 1 : 0));
			for (int i = 0; i < childCount && budget.nodes > 0; ++i)
			{
				NeoDebugVariable child;
				child.name = budget.CaptureName(pVar->_closure->_funIndex, i, child.symbolId);
				NeoDebugFormatValue(pVar->_closure->DebugCapture(i), child, budget, collectionDepth + 1, true);
				out.children.push_back(std::move(child));
			}
			budget.FinishChildren(out, captureCount, " captures");
		}
		break;
	default:
		out.type = "unknown";
		out.value = "unknown";
		break;
	}
    if (shared) out.value += " [shared]";
}
void CNeoVMWorker::DebugGetStackTrace(std::vector<NeoDebugStackFrame>& frames)
{
	frames.clear();
	if (m_bDebugFaulted && m_error && !m_error->frames.empty())
	{
		frames = m_error->frames;
		return;
	}

	// 내부 프레임은 64개 한도와 표시 번호에서 함께 제외한다. 실제 슬롯 기준점은
	// 그대로 두어 재귀 호출에서도 지역 변수와 Watch가 선택한 프레임을 읽게 한다.
	const auto append = [&](int opIndex, int functionId, int stackBase, bool stopped)
	{
		if (IsHiddenStackFrame(opIndex, functionId)) return;
		NeoDebugStackFrame frame;
		frame.frameId = static_cast<int>(frames.size());
		frame.opIndex = opIndex;
		frame.functionId = functionId;
		frame.stackBase = stackBase;
		const auto name = _pProgram->debugFunctionNames.find(functionId);
		if (name != _pProgram->debugFunctionNames.end()) frame.functionName = name->second;
		if (stopped)
		{
			frame.file = m_sDebugLocation.file;
			frame.line = m_sDebugLocation.line;
		}
		else if (opIndex >= 0 && opIndex < static_cast<int>(DebugData().size()))
		{
			frame.file = DebugData()[opIndex]._fileseq;
			frame.line = DebugData()[opIndex]._lineseq;
		}
		SetDebugFrameLayout(frame);
		frames.push_back(std::move(frame));
	};

	const bool paused = DebugIsPaused();
	const int current = (std::max)(0, paused ? m_sDebugLocation.opIndex : CurrentOpIndex());
	append(current, _pProgram->FunctionIndexAt(current), _iSP_Vars, paused);
	if (!m_pCallStack) return;
	for (int i = static_cast<int>(m_pCallStack->size()) - 1; i >= 0 && frames.size() < 64; --i)
	{
		const SCallStack& caller = (*m_pCallStack)[i];
		append(caller.ReturnOpIndex() - 1, caller._functionIndex, caller._iSP_Vars, false);
	}
}
void CNeoVMWorker::SetDebugFrameLayout(NeoDebugStackFrame& frame)
{
	if (frame.functionId < 0 || frame.functionId >= (int)Functions().size()) return;
	const SFunctionTable& fun = Functions()[frame.functionId];
	frame.argsCount = fun._argsCount;
	frame.localCount = fun._localVarCount;
	frame.tempCount = fun._localTempMax;
}
void CNeoVMWorker::DebugGetFrameVariables(int frameId, std::vector<NeoDebugVariable>& vars)
{
	vars.clear();
	if (m_bDebugFaulted && m_error && !m_error->frames.empty())
	{
		if (frameId >= 0 && frameId < (int)m_error->variables.size())
			vars = m_error->variables[frameId];
		return;
	}
	if (m_pVarStack_Base == nullptr) return;

	std::vector<NeoDebugStackFrame> frames;
	DebugGetStackTrace(frames);
	if (frameId < 0 || frameId >= (int)frames.size())
		return;

	ReadFrameVariables(frames[frameId], vars);
}
// 지역 스냅샷에 없는 이름만 이 경로에 들어온다. 예외가 난 실행은 이미 스택이
// 풀렸고 호스트가 전역을 바꿀 수 있으므로 현재 값을 예외 당시의 값으로 내보내지 않는다.
bool CNeoVMWorker::DebugGetVariable(int frameId, const std::string& name, bool localsOmitted, NeoDebugVariable& out)
{
    if (m_bDebugFaulted || !DebugIsPaused() || !_pProgram->debugSourceVariables || frameId < 0) return false;
    std::vector<NeoDebugStackFrame> frames;
    DebugGetStackTrace(frames);
    if (static_cast<std::size_t>(frameId) >= frames.size()) return false;
    const auto& frame = frames[frameId];
    if (localsOmitted)
    {
        // 표시 한도 밖의 지역 선언도 동명의 전역을 가린다. 요청한 한 값만 다시 구성한다.
        std::vector<NeoDebugVariable> local;
        ReadFrameVariables(frame, local, &name);
        if (!local.empty()) { out = std::move(local.front()); return true; }
    }
    const auto& modules = _pProgram->debugSourceVariables->modules;
    if (frame.line <= 0 || frame.file < 0 || static_cast<std::size_t>(frame.file) >= modules.size()) return false;
    const auto& module = modules[frame.file];
    const auto found = module.find(name);
    if (found == module.end()) return false;

    // 전역 한 개의 자식과 문자열은 지역 변수 목록과 독립된 한도 안에서만 복사한다.
    const int slot = found->second.slot;
    NeoDebugSnapshotBudget budget(*_pProgram);
    out.name = name;
    out.symbolId = found->second.id;
    out.stackIndex = slot;
    out.scope = NeoCore::DebugVariableScope::Global;
    NeoDebugFormatValue(ValueRef(ConstantOrigin() + _pProgram->GlobalCell(slot),
        _pProgram->GlobalDeclaration(slot)), out, budget);
    return true;
}

// 스냅샷을 만드는 동안에만 원본 슬롯을 참조한다. 예외로 프레임을 해제하기 전에
// 모든 값과 자식을 복사하며 저장된 스냅샷에는 VM 포인터가 남지 않는다.
static void NeoDebugFormatNamedValues(std::vector<NeoDebugVariable>& vars, const std::vector<ValueRef>& values,
    NeoDebugSnapshotBudget& budget, int depth)
{
    struct Expansion
    {
        std::size_t index;
        int nodes;
        std::size_t bytes;
        bool shortNodes, shortText;
        std::size_t visitEnd;
    };
    std::vector<Expansion> pending;
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        const VAR_TYPE type = NeoDebugValue(values[i]).GetType();
        if (type == VAR_LIST || type == VAR_MAP || type == VAR_SET || type == VAR_ARRAY ||
            type == VAR_CLOSURE || type == VAR_VEC || type == VAR_VEC3 || type == VAR_VEC4)
            pending.push_back({i, 0, 0, false, false, 0});
        else NeoDebugFormatValue(values[i], vars[i], budget, depth);
    }
    if (pending.empty()) return;
    if (pending.size() == 1)
    {
        const auto i = pending.front().index;
        NeoDebugFormatValue(values[i], vars[i], budget, depth);
        return;
    }

    // 처음에는 같은 몫을 준다. 다음부터는 자리가 부족한 항목끼리만 여유분을 나눈다.
    const auto start = budget.visits.size();
    const bool shortNodes = budget.shortNodes, shortText = budget.shortText;
    int nodes = budget.nodes;
    std::size_t bytes = budget.bytes;
    const auto expand = [&](Expansion& entry, int nodeLimit, std::size_t byteLimit) {
        budget.nodes = nodeLimit;
        budget.bytes = byteLimit;
        budget.shortNodes = budget.shortText = false;
        auto& var = vars[entry.index];
        var.children.clear();
        NeoDebugFormatValue(values[entry.index], var, budget, depth);
        entry.nodes = nodeLimit - budget.nodes;
        entry.bytes = byteLimit - budget.bytes;
        entry.shortNodes = budget.shortNodes;
        entry.shortText = budget.shortText;
    };
    const int nodeShare = nodes / static_cast<int>(pending.size());
    const auto byteShare = bytes / pending.size();
    for (auto& entry : pending)
    {
        expand(entry, nodeShare, byteShare);
        nodes -= entry.nodes;
        bytes -= entry.bytes;
        entry.visitEnd = budget.visits.size() - start;
    }

    int leastNodes = nodes + 1;
    auto leastBytes = bytes + 1;
    std::vector<NeoDebugSnapshotBudget::Visit> saved;
    for (;;)
    {
        int needNodes = 0, needText = 0;
        for (const auto& entry : pending)
        {
            if (entry.shortNodes) ++needNodes;
            if (entry.shortText) ++needText;
        }
        budget.nodes = nodes;
        budget.bytes = bytes;
        budget.shortNodes = shortNodes || needNodes != 0;
        budget.shortText = shortText || needText != 0;
        if ((!nodes || !needNodes) && (!bytes || !needText)) break;
        // 벡터 성분이나 UTF-8 문자 하나도 담지 못할 수 있다. 두 한도 중 하나라도
        // 이전보다 많이 쓰게 된 경우에만 다음 재분배를 진행한다.
        if (nodes >= leastNodes && bytes >= leastBytes) break;
        leastNodes = std::min(leastNodes, nodes);
        leastBytes = std::min(leastBytes, bytes);

        // 완료된 항목을 사용량만큼의 한도로 다시 나누면 안쪽 필드가 잘릴 수 있다.
        // 새 공간을 받거나 별칭 판정이 달라진 항목만 다시 펼친다.
        saved.assign(budget.visits.begin() + start, budget.visits.end());
        budget.RestoreDepths(start);
        std::size_t begin = 0;
        int freeNodes = nodes;
        auto freeBytes = bytes;
        for (auto& entry : pending)
        {
            const int extraNodes = entry.shortNodes ? freeNodes / needNodes : 0;
            const auto extraBytes = entry.shortText ? freeBytes / needText : 0;
            if (entry.shortNodes) --needNodes;
            if (entry.shortText) --needText;
            freeNodes -= extraNodes;
            freeBytes -= extraBytes;
            if (extraNodes || extraBytes || !budget.ReplayVisits(saved, begin, entry.visitEnd))
            {
                nodes += entry.nodes;
                bytes += entry.bytes;
                expand(entry, entry.nodes + extraNodes, entry.bytes + extraBytes);
                nodes -= entry.nodes;
                bytes -= entry.bytes;
            }
            begin = entry.visitEnd;
            entry.visitEnd = budget.visits.size() - start;
        }
    }
}

void CNeoVMWorker::ReadFrameVariables(const NeoDebugStackFrame& frame, std::vector<NeoDebugVariable>& vars,
    const std::string* requested)
{
    if (m_pVarStack_Base == nullptr) return;
    NeoDebugSnapshotBudget budget(*_pProgram);
    const DebugSourceVariables* source = _pProgram->debugSourceVariables.get();
    const int total = 1 + frame.argsCount + frame.localCount + frame.tempCount;
    const SFunctionTable* layout = frame.functionId >= 0 && frame.functionId < (int)Functions().size()
        ? &Functions()[frame.functionId] : nullptr;
    const auto names = _pProgram->debugVarNames.find(frame.functionId);
    const auto scopes = _pProgram->debugLocalScopes.find(frame.functionId);
    std::vector<ValueRef> values;
    std::unordered_set<std::string> visible;
    std::unordered_set<std::string> boxedArgs;
    std::size_t omitted = 0;

    // 캡처된 인자는 입력 슬롯과 별개인 지역 셀에 저장된다. 내부 입력은 숨기되 인자 분류는 보존한다.
    if (source && names != _pProgram->debugVarNames.end())
    {
        for (const auto& item : names->second)
        {
            if (item.first > frame.argsCount) break;
            const auto& name = item.second;
            if (name.size() > 6 && name.compare(name.size() - 6, 6, "$input") == 0)
                boxedArgs.insert(name.substr(0, name.size() - 6));
        }
    }

    auto append = [&](int slot, const std::string& name) {
        if (slot < 0 && !_pProgram->IsGlobalVariable(slot)) return;
        if (slot >= total) return;
        const int index = slot < 0 ? slot : frame.stackBase + (layout ? layout->cells[slot] : slot);
        if (slot >= 0 && (index < 0 || index >= (int)m_pVarStack_Base->size())) return;
        std::size_t symbolId = 0;
        if (source)
        {
            const auto symbol = source->names.find(name);
            if (symbol == source->names.end()) return;
            if (requested && (*requested != symbol->second.name || !values.empty())) return;
            if (!visible.insert(symbol->second.name).second) return;
            symbolId = symbol->second.id;
        }
        if (values.size() == NEO_DEBUG_MAX_NODES) { ++omitted; return; }
        ValueRef value = slot < 0
            ? ValueRef(ConstantOrigin() + _pProgram->GlobalCell(slot), _pProgram->GlobalDeclaration(slot))
            : ValueRef(m_pVarStackData + index, layout ? layout->Declaration(slot) : VAR_NONE);
        if (slot == 0 && value.GetType() == VAR_NONE) return;
        NeoDebugVariable var;
        var.stackIndex = index;
        var.name = name;
        var.symbolId = symbolId;
        // 전역 코드의 블록 변수는 전역 저장 칸을 쓰지만 유효 범위는 지역 선언과 같다.
        if ((slot > 0 && slot <= frame.argsCount) || boxedArgs.count(name))
            var.scope = NeoCore::DebugVariableScope::Argument;
        else var.scope = NeoCore::DebugVariableScope::Local;
        vars.push_back(std::move(var));
        values.push_back(value);
    };

    if (!source) append(0, "return");
    if (scopes != _pProgram->debugLocalScopes.end())
    {
        // 안쪽 선언부터 기록한다. 정지한 프레임은 현재 명령, 호출자는 호출 명령을 사용한다.
        const int op = frame.opIndex - layout->_entryOp;
        for (const DebugLocalScope& scope : scopes->second)
            if (scope.beginOp <= op && op < scope.endOp) append(scope.slot, scope.name);
    }
    else if (names != _pProgram->debugVarNames.end())
    {
        for (const auto& name : names->second)
            if (name.first > 0) append(name.first, name.second);
    }
    else if (!source)
    {
        for (int slot = 1; slot < total; ++slot)
        {
            if (slot <= frame.argsCount) append(slot, "arg" + std::to_string(slot));
            else if (slot <= frame.argsCount + frame.localCount) append(slot, "local" + std::to_string(slot - frame.argsCount));
            else append(slot, "temp" + std::to_string(slot - frame.argsCount - frame.localCount));
        }
    }
    if (omitted)
    {
        // 정확히 1,024개면 모두 보인다. 초과한 경우에만 마지막 칸을 생략 안내로 바꾼다.
        ++omitted;
        values.pop_back();
        NeoDebugVariable& more = vars.back();
        more.name = "...";
        more.type = "omitted";
        more.value = std::to_string(omitted) + " more variables";
        more.stackIndex = -1;
        more.symbolId = 0;
        more.scope = NeoCore::DebugVariableScope::Child;
        --budget.nodes;
    }
    NeoDebugFormatNamedValues(vars, values, budget, 0);
}
NEOS_NOINLINE bool CNeoVMWorker::ReportRunException()
{
	try
	{
		try { throw; }
		catch (const std::length_error& error) { SetError(error.what()); }
		catch (...) { SetError(RTE_EXCEPTION); }
		HandleErrorDetail();
		const int opIndex = m_error->opIndex;
		if (DebugStopsOnError() && opIndex >= 0 && opIndex < (int)DebugData().size())
			StopDebug(opIndex, NEO_DEBUG_STOP_EXCEPTION, DebugData()[opIndex]);
		return false;
	}
	catch (const std::bad_alloc&)
	{
		// 일반 예외의 상세 메시지를 만드는 도중에도 OOM이 날 수 있다.
		PoisonOutOfMemory();
		return true;
	}
}

bool	CNeoVMWorker::Run()
{
	if (m_bOutOfMemoryPoisoned)
		return false;
	// 다른 인스턴스의 Call, Run, Resume 등 모든 진입 경로에서 최종 확인한다.
	if (!CheckReentryDepth(*this))
		return false;
	bool b = true;
	const bool nestedRun = m_bInRun;
	ProfileRunScope profileScope(*this);
	const bool previousSliceExpired = m_bSliceExpired;
	if (!nestedRun)
		m_bSliceExpired = false;
	struct SliceStateGuard
	{
		bool* flag;
		bool restore;
		bool previous;
		~SliceStateGuard() { if (restore) *flag = previous; }
	} sliceStateGuard{ &m_bSliceExpired, nestedRun, previousSliceExpired };
	// 인터프리터 진입 표시(중첩 Run 대비 저장/복원). CancelExecution 이 이걸 보고 거부한다.
	struct InRunGuard
	{
		bool* p; bool prev;
		// 일시 정지나 오류로 반환해도 스레드의 깊이와 이 워커의 실행 상태를 함께 복원한다.
		InRunGuard(bool* f) : p(f), prev(*f) { ++activeRuns; *f = true; }
		~InRunGuard() { *p = prev; --activeRuns; }
	} inRunGuard(&m_bInRun);
	try
	{
		bool debugActive = (m_iDebugSuppressCount == 0) &&
			(m_iNativeScriptCallDepth == 0) &&
			(m_iDebugBreakCount > 0 ||
			 m_eDebugRunMode != DBG_CONTINUE ||
			 m_bDebugPauseRequested);
		// 최상위 실행/재개는 완전 완료(depth 0)까지. 이 플래그는 최외곽 Run 에만 적용되어야 하므로
		// 즉시 소비(reset)한다 → 실행 중 발생하는 중첩(C++→스크립트) Run 은 현재 깊이에서 복귀.
		bool topExec = m_bTopExec;
		m_bTopExec = false;
		int breakingCallStack = (topExec || debugActive) ? 0 : (int)m_pCallStack->size();
		const bool timeLimited = m_iTimeout >= 0 || (m_instructionBudget != 0 && !nestedRun);
		const bool profileEnabled = IsProfilingEnabled();
		// 실행 본문은 아래 세 벌만 만든다. 세 기능의 ON/OFF 조합을 템플릿 인자로 늘리지 않는다.
		// 1. Fast: 모두 OFF. 명령별 디버그·시간 제한 검사와 직접 호출·반환의 프로파일 검사를 제거한다.
		// 2. Controlled: 디버그 OFF이며 프로파일·시간 제한·작업 풀 종료 신호 중 하나를 사용한다. 각각
		//    독립 설정이다. 워커는 타임슬라이스 정지 없이 같은 주기 검사에서 종료 신호만 읽을 수 있다.
		// 3. Debug: 디버그 ON. 중단점·스텝을 검사하며 프로파일·시간 제한은 전달받은 설정에만 따른다.
		// 공용 루프에서는 필요한 조건 분기를 감수하여 큰 opcode switch의 중복을 줄인다. 설정은
		// 진입마다 한 번 읽으며 중첩 호출·재개도 이 선택을 거친다. 중첩 호출의 예산 규칙도 유지한다.
		// SetProfiling은 실행·중단 중 변경을 거부한다. 꺼도 수집기 객체는 남으므로 포인터가 아닌
		// enabled를 읽는다. 수집기가 오류로 스스로 꺼질 수 있어 ProfileRefresh/Entered의 내부 검사는 유지한다.
		if (debugActive)
			b = RunInternal<RunMode::Debug>(breakingCallStack, timeLimited, profileEnabled);
		else if (timeLimited || profileEnabled || jobStop)
			b = RunInternal<RunMode::Controlled>(breakingCallStack, timeLimited, profileEnabled);
		else
			b = RunInternal<RunMode::Fast>(breakingCallStack);
		// handle_ERROR reports the source location to the debugger, but the VM result
		// must remain an error so RunSettle releases this failed execution context.
	}
	catch (...)
	{
		// 정상 실행 경로에는 기준 버전과 같이 하나의 예외 경계만 남긴다. OOM 판별과
		// 오류 detail 생성은 catch funclet/콜드 함수로 밀어 opcode 코드 배치를 보존한다.
		bool outOfMemory = false;
		try
		{
			throw;
		}
		catch (const std::bad_alloc&)
		{
			outOfMemory = true;
		}
		catch (...)
		{
		}

		if (outOfMemory)
		{
			// OOM 직후에는 stack trace/detail 문자열을 만들지 않는다. 그 자체가 다시
			// bad_alloc을 던져 프로세스를 종료시킬 수 있기 때문이다.
			PoisonOutOfMemory();
			if (nestedRun)
				throw;
			return false;
		}

		if (ReportRunException() && nestedRun)
			throw std::bad_alloc();
		return false;
	}
	return b;
}
// request가 없으면 현재 인스턴스에서 이미 끝난 요청만 처리하는 async_poll이다.
bool CNeoVMWorker::BeginAsyncDispatch(AsyncInfo* request)
{
	if (!_asyncCompletions) return false;
	if (!m_pCur || CurrentOpIndex() < 2)
	{
		SetError(RTE_ASYNC_NO_CONTEXT);
		return false;
	}

	AsyncResumeInfo resume;
	// 진행 중인 요청은 큐가 보유한다. 대기 명령 진입 직전에 슬라이스가 끝나더라도
	// 다음 Resume에서 바로 최신 상태를 보도록 최초 판정도 그 명령에서 한다.
	if (request && request->_state == ASYNC_PENDING)
		resume.waiting = request;
	else
	{
		GetVM()->PrepareHttpBatch(*_asyncCompletions, request, resume);
		// 소비 순번은 이 워커만 바꾼다. 빈 poll은 스택과 복귀 명령이 필요 없다.
		if (_asyncCompletions->consumed == resume.through)
			return resume.returnValue;
	}

	// 콜백 중 다시 wait나 poll을 호출할 수 있어 실행 컨텍스트마다 복귀 기록을 쌓는다.
	// wait의 반환 창은 콜백 실행 중 이동할 수 있다. void인 poll에는 복원할 값이 없다.
	resume.opIndex = CurrentOpIndex();
	if (request) resume.returnSlot = _iSP_Vars;
	m_pCur->m_sAsyncResumeCodePtrs.push_back() = resume;
	SetOpIndex(1);
	return resume.returnValue;
}
// 자주 쓰는 읽기와 결과를 버리는 쓰기는 전용 명령을 유지한다. 생성과 값 반환 쓰기는 루프 밖에서 원소형을 고른다.
#define NEOCORE_ARRAY_ACCESS_DISPATCH(NAME, ELEMENT) \
        case NOP_ARRAY_##NAME##_GET: TypedArrayGet<NeoArrayElementType::ELEMENT>(OP); break;
#define NEOCORE_SCALAR_LOAD(OWNER, INDEX, TYPE, BOOLEAN) \
        case NOP_##OWNER##_##TYPE##_LOAD: { VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c); ScalarContainerLoad<INDEX, BOOLEAN>(a, b, c); } break;
#ifdef NEOCORE_ENABLE_C1
#define NEOCORE_AFTER_STORE(INDEX, BOOLEAN) if (INDEX == 2 && !BOOLEAN && MODE == RunMode::Fast && jitEnabled && _pCodeCurrent->op != NOP_MAP_STR_NUMBER_STORE) tryC1(true);
#else
#define NEOCORE_AFTER_STORE(INDEX, BOOLEAN)
#endif
#define NEOCORE_SCALAR_STORE(OWNER, INDEX, TYPE, BOOLEAN) \
        case NOP_##OWNER##_##TYPE##_STORE: { VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c); ScalarContainerStore<INDEX, BOOLEAN>(a, b, c, OP); NEOCORE_AFTER_STORE(INDEX, BOOLEAN) } break;
#define NEOCORE_SCALAR_ACCUMULATE_DISPATCH(OWNER, INDEX, TYPE, TAG) \
        case NOP_##OWNER##_##TYPE##_LOAD_ADD: { VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c); ScalarContainerLoadAdd<INDEX, TAG>(a, b, c); } break;
#define NEOCORE_SCALAR_OWNER_DISPATCH(OWNER, INDEX, SUFFIX) \
        NEOCORE_SCALAR_LOAD(OWNER, INDEX, NUMBER, false) \
        NEOCORE_SCALAR_STORE(OWNER, INDEX, NUMBER, false) \
        NEOCORE_SCALAR_LOAD(OWNER, INDEX, BOOL, true) \
        NEOCORE_SCALAR_STORE(OWNER, INDEX, BOOL, true) \
        NEOCORE_SCALAR_ACCUMULATE_DISPATCH(OWNER, INDEX, I64, VAR_INT) \
        NEOCORE_SCALAR_ACCUMULATE_DISPATCH(OWNER, INDEX, F64, VAR_FLOAT)
#define NEOCORE_SCALAR_ARRAY_STORE(TYPE, ELEMENT) \
        case NOP_ARRAY_##TYPE##_STORE: { VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c); ScalarArrayStore<NeoArrayElementType::ELEMENT>(a, b, c); } break;
// int·float·bool 배열의 읽기는 루프 안에서 끝낸다. 값을 돌려주는 SET과 나머지 원소 형식은 루프 밖 함수를 쓴다.
#define NEOCORE_SCALAR_ARRAY_ACCESS(NAME, ELEMENT) \
		case NOP_ARRAY_##NAME##_GET: { VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c); ScalarArrayLoad<NeoArrayElementType::ELEMENT>(a, b, c); } break;

// 드문 명령의 처리. 디스패치 루프를 작게 유지하려고 루프 밖에 둔다. 실행을 멈춰야 하면 true를 돌려준다.
// 뜨거운 명령의 목록은 벤치·스모크의 동적 계측과 게임 스크립트의 정적 빈도로 정했다(RunInternal 참조).
NEOS_NOINLINE bool CNeoVMWorker::ExecuteColdOp(const SVMOperation& OP)
{
	switch (OP.op)
	{
	case NOP_LOADK:
    case NOP_LOADG:         handle_LOADK_cold(OP); break;
    case NOP_STOREG:
        CopyByPolicy(ConstantOrigin() + OP.n23, GetVarRawF1(OP), static_cast<StoragePolicy>(OP.argFlag & NEOS_OP_SUB_MASK));
        break;
	case NOP_LOG_NOT:       handle_LOG_NOT_cold(OP); break;
	case NOP_COMPARE:       handle_COMPARE(OP); break;
	case NOP_JMP_COMPARE:   handle_JMP_COMPARE(OP); break;
	case NOP_SWITCH:        handle_SWITCH(OP); break;
	case NOP_TOINT:         handle_TOINT(OP); break;
	case NOP_TOINT_L:       handle_TOINT_L(OP); break;
	case NOP_TOFLOAT:       handle_TOFLOAT(OP); break;
	case NOP_SLEEP:         return handle_SLEEP(OP);
	case NOP_FMOV1:         handle_FMOV1(OP); break;
	case NOP_PTRCALL:       handle_PTRCALL(OP); break;
	case NOP_CLT_ALLOC:     handle_CLT_ALLOC(OP); break;
	case NOP_CLT_READ:      handle_CLT_READ(OP); break;
	case NOP_CLT_MOV:       handle_CLT_MOV(OP); break;
	case NOP_YIELD:         return handle_YIELD(OP);
	case NOP_IDLE:          return handle_IDLE(OP);
	case NOP_JMP_RANGE:
		// OR는 바깥쪽 비교의 부정, AND는 안쪽 비교의 부정으로 점프한다. NaN일 때도 원식을 따른다.
		if (OP.Code() == OP_JMP_RANGE_INSIDE ? IsRangeInside<true>(OP) : !IsRangeInside(OP))
			SetComparisonJump(OP.n1);
		break;
	case NOP_V2: DispatchVector<2>(OP); break;
	case NOP_V3: DispatchVector<3>(OP); break;
	case NOP_V4: DispatchVector<4>(OP); break;
	case NOP_CELL_NEW: TypedCellNew(OP); break;
	case NOP_CELL_GET: TypedCellGet(OP); break;
	case NOP_CELL_SET: TypedCellSet(OP); break;
	case NOP_ARRAY_NEW: DispatchArray<true>(OP); break;
	case NOP_ARRAY_SET: DispatchArray<false>(OP); break;
	default:
		SetError(RTE_UNKNOWN_OP);
		break;
	}
	return false;
}

template<CNeoVMWorker::RunMode MODE>
bool	CNeoVMWorker::RunInternal(int iBreakingCallStack, bool timeLimited, bool profileEnabled)
{
	if (false == _isInitialized)
		return false;
	const std::atomic<bool>* const stop = MODE != RunMode::Fast ? jobStop : nullptr;
	if (stop && stop->load(std::memory_order_relaxed))
	{
		m_jobCancelled = true;
		return false;
	}

	m_bCooperativeSleepPending = false;
	if (_iRemainSleep > 0)
	{
		auto now = std::chrono::steady_clock::now();
		const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - _sleepClock);
		_iRemainSleep = TimeLibrary::RemainingSleepMilliseconds(_iRemainSleep, elapsed);
		if (_iRemainSleep > 0)
		{
			// 소비한 정수 밀리초만큼만 기준을 전진시킨다. now 로 덮으면 1ms 미만 잔여가
			// 매번 버려져서, 1ms 보다 자주 호출하면 sleep 이 영원히 안 끝난다.
			if (elapsed.count() > 0) _sleepClock += elapsed;
			return true;
		}
	}

	m_iBreakingCallStack = iBreakingCallStack;

	//SCallStack callStack;
//	int iTemp;
//	char chMsg[256];

	m_op_process = m_iCheckOpCount;
#ifdef NEOCORE_ENABLE_C1
    // 함수 시작과 VM 처리 후 컴파일러가 허용한 위치에서만 진입한다.
    // 재귀 호출에서 같은 미지원 함수를 매번 조회하지 않는다. 실행 구간마다 초기화한다.
    int skippedJit = -1;
    int checkedBase = -1;
    int baseLimit = 0;
    bool directBase = false;
    // 첫 비교가 참이면 인자를 그대로 반환하는 순수 정수 재귀의 종료 경로만 생략한다.
    const auto returnArgument = [&](const SVMOperation& call) {
        if (_functionIndex != checkedBase)
        {
            checkedBase = _functionIndex;
            directBase = false;
            const auto& fun = *m_pFunction;
            if (fun._endOp - fun._entryOp < 3 || fun._argsCount != 1 || !fun._captures.empty() ||
                !fun.ownedCells.empty() || !fun._calls.empty() || fun.resultPolicy != StoragePolicy::Payload ||
                fun.frameCells + 1 >= fun._stackSlotCount) return false;
            const auto& test = _pProgram->code[fun._entryOp];
            const auto& ret = _pProgram->code[fun._entryOp+1];
            if (test.op != NOP_RT_JMP_I64_LT_IMM || !(test.argFlag & NEOS_OP_COMPARE_INVERT) ||
                !(test.argFlag & NEOS_ARG_N2_LOCAL) || test.n2 != 1 || test.n1 != 1 ||
                ret.op != NOP_RETURN_L || ret.n1 != 1) return false;
            directBase = true;
            baseLimit = test.n3;
        }
        if (!directBase || m_pActiveClosure || _activePlan) return false;
        const NS_INT arg = m_pVarStackData[_iSP_VarsMax+1]._int;
        if (arg >= baseLimit) return false;
        if (ReserveCallSlots(m_pFunction->_stackSlotCount)) GetVarRaw_L(call.n1)->_int = arg;
        return true;
    };
    const auto tryC1 = [this, &skippedJit](bool resume) {
        if (jitEnabled && _functionIndex != skippedJit && _functionIndex > 0 && m_pFunction && !IsErrorTrap() &&
            (resume || CurrentOpIndex() == m_pFunction->_entryOp) && !_pProgram->IsDebugInfo() &&
            !m_pActiveClosure && !m_iNativeScriptCallDepth)
        {
            const int pc = NeoCore::Jit::Execute(*_pProgram, _functionIndex, CurrentOpIndex(), m_pVarStack_Pointer, m_pVarGlobal_Pointer);
            if (pc >= 0) SetOpIndex(pc);
            else if (!resume) skippedJit = _functionIndex;
        }
    };
    if (MODE == RunMode::Fast) tryC1(false);
#endif
	// Fast는 인자를 공용 반환 함수로 넘길 때도 false로 확정해 불필요한 레지스터 유지를 막는다.
	const bool collectProfile = MODE != RunMode::Fast && profileEnabled;
	const bool checkLimits = MODE != RunMode::Fast && timeLimited;
	const bool countInstructions = checkLimits && m_instructionBudget != 0 && m_iNativeScriptCallDepth == 0;
	uint64_t remainingInstructions = m_instructionBudget;
	if (checkLimits && m_iTimeout >= 0)
		_preClock = std::chrono::steady_clock::now();

	while (true)
	{
		if (checkLimits || stop)
		{
			// 마지막 허용 명령이 실패해도 오류 처리를 다음 슬라이스로 미루지 않는다.
			if (countInstructions && remainingInstructions == 0 && !IsErrorTrap())
			{
				m_bSliceExpired = true;
				break;
			}
			// 디버거 정지로 반환하면 이 지역 계수는 버려지므로 여기서 미리 줄여도 결과가 같다.
			if (countInstructions && remainingInstructions != 0) --remainingInstructions;
			if ((m_iTimeout >= 0 || stop) && --m_op_process <= 0)
			{
				m_op_process = m_iCheckOpCount;
				if (stop && stop->load(std::memory_order_relaxed))
				{
					m_jobCancelled = true;
					return false;
				}
				if (m_iTimeout >= 0)
				{
					auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - _preClock).count();
					if (elapsed >= m_iTimeout || elapsed < 0)
					{
						m_bSliceExpired = true;
						break;
					}
				}
			}
		}

		if (MODE == RunMode::Debug)
		{
			int iOPIndex = CurrentOpIndex();
			if (CheckDebugStop(iOPIndex))
				// 동기 콜백의 예외 정지는 바깥 루프에서도 재개할 수 없는 실패다.
				return !m_bDebugFaulted;
		}

		const SVMOperation& OP = *GetOP();
		// 쌍·묶음 명령이 뒤의 명령을 공용 본문(call_local, loop_test 등)으로 넘길 때 쓰는 포인터.
		const SVMOperation* pairedOp;
		// 뜨거운 명령만 이 switch에 둔다. 드문 명령은 ExecuteColdOp으로 보내 루프를 작게 유지한다.
		// 루프가 크면 컴파일러가 레지스터를 잃고 꼬리를 합쳐 뜨거운 명령마다 점프가 하나씩 늘었다(실측).
		switch (OP.op)
		{
		case NOP_MOV:           handle_MOV(OP); break;
		case NOP_VAR_CLEAR:     handle_VAR_CLEAR(OP); break;
		case NOP_JMP:           SetCodeIncPtr(OP.n1); break;
		// 조건은 컴파일러가 bool로 확정했다. payload만 읽는다.
		case NOP_JMP_FALSE:     if (!GetVarRaw2(OP)->_bl) SetCodeIncPtr(OP.n1); break;
		case NOP_JMP_TRUE:      if (GetVarRaw2(OP)->_bl) SetCodeIncPtr(OP.n1); break;
		// 단독 JMP_FOR와 묶음 명령이 같은 반복 검사를 쓴다. 단독 명령은 하위 연산 분기를 거치지 않는다.
		case NOP_JMP_FOR:       pairedOp = &OP; goto loop_test;
		case NOP_JMP_FOREACH:
			if (ForEach(OP)) SetCodeIncPtr(OP.n1);
			break;
		case NOP_STR_ADD:       handle_STR_ADD(OP); break;
		case NOP_TOSTRING:      handle_TOSTRING(OP); break;
		case NOP_CALL:          handle_CALL<MODE != RunMode::Fast>(OP, collectProfile);
#ifdef NEOCORE_ENABLE_C1
            if (MODE == RunMode::Fast) tryC1(false);
#endif
            break;
		// 호출 본문은 한 벌만 둔다. 쌍 명령(MOVL_CALL_L)이 둘째 명령 포인터로 여기에 합류한다.
		case NOP_CALL_L:        pairedOp = &OP;
		call_local:
#ifdef NEOCORE_ENABLE_C1
            if (MODE == RunMode::Fast && jitEnabled && pairedOp->n23 == _functionIndex &&
                skippedJit == _functionIndex && returnArgument(*pairedOp)) break;
#endif
            handle_CALL_L<MODE != RunMode::Fast>(*pairedOp, collectProfile);
#ifdef NEOCORE_ENABLE_C1
            if (MODE == RunMode::Fast) tryC1(false);
#endif
            break;
		case NOP_NATIVECALL:
        case NOP_APICALL:
        {
#ifdef NEOCORE_ENABLE_C1
            const auto* context = m_pCur;
            const auto* next = _pCodeCurrent;
#endif
            if (OP.op == NOP_NATIVECALL) handle_NATIVECALL(OP);
            else handle_APICALL(OP);
#ifdef NEOCORE_ENABLE_C1
            if (MODE == RunMode::Fast && jitEnabled && context == m_pCur && next == _pCodeCurrent &&
                !m_bSliceExpired && !_activePlan) tryC1(true);
#endif
            break;
        }
		case NOP_RETURN:
			if (handle_RETURN<MODE != RunMode::Fast>(OP, collectProfile)) return true;
#ifdef NEOCORE_ENABLE_C1
            if (MODE == RunMode::Fast) tryC1(true);
#endif
			break;
		case NOP_RETURN_L:
			if (handle_RETURN_L<MODE != RunMode::Fast>(OP, collectProfile)) return true;
#ifdef NEOCORE_ENABLE_C1
            if (MODE == RunMode::Fast) tryC1(true);
#endif
			break;
		// 타입이 확정된 컨테이너 원소 접근과 맵 조회.
		NEOCORE_SCALAR_ARRAY_ACCESS(BOOL, Bool)
		NEOCORE_SCALAR_ARRAY_ACCESS(I64, Int)
		NEOCORE_SCALAR_ARRAY_ACCESS(F64, Float)
		NEOCORE_ARRAY_ACCESS_DISPATCH(V2, Vector2)
		NEOCORE_ARRAY_ACCESS_DISPATCH(V3, Vector3)
		NEOCORE_ARRAY_ACCESS_DISPATCH(V4, Vector4)
		NEOCORE_ARRAY_ACCESS_DISPATCH(I32, Int32)
		NEOCORE_ARRAY_ACCESS_DISPATCH(F32, Float32)
		case NOP_MAP_I64_READ: TypedMapRead<false>(OP); break;
		case NOP_MAP_STRING_READ: TypedMapRead<true>(OP); break;
		case NOP_ROW_LOAD: ScalarRowAccess<NOP_ROW_LOAD>(OP); break;
		case NOP_ROW_STORE: ScalarRowAccess<NOP_ROW_STORE>(OP); break;
		case NOP_ROW_UPDATE: ScalarRowAccess<NOP_ROW_UPDATE>(OP); break;
		case NOP_ROW_BOOL: ScalarRowAccess<NOP_ROW_BOOL>(OP); break;
		case NOP_ROW_LIST: NumericRowListAccess(OP); break;
		NEOCORE_SCALAR_OWNERS(NEOCORE_SCALAR_OWNER_DISPATCH)
		NEOCORE_SCALAR_ARRAY_STORE(I64, Int)
		NEOCORE_SCALAR_ARRAY_STORE(F64, Float)
		NEOCORE_SCALAR_ARRAY_STORE(BOOL, Bool)
		NEOCORE_SCALAR_ARRAY_STORE(I32, Int32)
		NEOCORE_SCALAR_ARRAY_STORE(F32, Float32)
		case NOP_PREPARE_CALL:
			if (MODE == RunMode::Fast && OP.n2)
			{
				if (OP.n3 < 0)
				{
					// 입력은 호출자가 계속 소유한다. 창을 열지 않고 뒤의 호출까지 소비한다.
					const SVMOperation* copies = _pCodeCurrent;
					_pCodeCurrent += OP.n2 + 1;
					CallBorrowedMath(copies, copies[OP.n2]);
#ifdef NEOCORE_ENABLE_C1
                    tryC1(true);
#endif
					break;
				}
				// 창의 소유 참조는 앞 호출이 이미 놓았다. 덮어쓸 인자는 비우거나 해제하지 않는다.
				_activePlan = &m_pFunction->_calls[OP.TableIndex()];
				VarInfo* window = m_pVarStackData + _iSP_VarsMax;
				window[0]._int = 0;
				VarInfo* target = window + _activePlan->cells[1];
				const SVMOperation* copies = _pCodeCurrent;
				_pCodeCurrent += OP.n2;
				if (OP.argFlag)
				{
					// 앞의 연속 구간만 묶는다. 나머지는 각각 한 슬롯짜리 지역값이다.
					std::memcpy(static_cast<void*>(target), GetVarRaw_L(copies[0].n2), OP.n3 * sizeof(VarInfo));
					target += OP.n3;
					for (int i = OP.argFlag; i < OP.n2; ++i) *target++ = *GetVarRaw_L(copies[i].n2);
					break;
				}
				unsigned vectors = OP.n3;
				for (int i = 1; i <= OP.n2; ++i, vectors >>= 1)
				{
					const VarInfo* source = GetVarRaw2(copies[i - 1]);
					if (vectors & 1) { CopyWide(target, source); target += 2; }
					else *target++ = *source;
				}
			}
			else SelectCallPlan(OP.TableIndex());
			break;
		// 로드가 펼친 런타임 opcode. 세부 연산이 템플릿 인자라 switch 한 번으로 끝난다.
#define NEOCORE_RT_CASE_ARITH(T, N, S) \
		case NOP_RT_##T##_##N: T##ArithmeticRT<ArithmeticOp::S, false>(OP); break; \
		case NOP_RT_##T##_##N##2: T##ArithmeticRT<ArithmeticOp::S, true>(OP); break;
		NEOCORE_RUNTIME_I64_ARITH(NEOCORE_RT_CASE_ARITH)
		NEOCORE_RUNTIME_F64_ARITH(NEOCORE_RT_CASE_ARITH)
#undef NEOCORE_RT_CASE_ARITH
		case NOP_RT_I64_NEG: I64ArithmeticRT<ArithmeticOp::Neg, false>(OP); break;
		case NOP_RT_F64_NEG: F64ArithmeticRT<ArithmeticOp::Neg, false>(OP); break;
		case NOP_RT_I64_TO_F64: { VarInfo *d, *s; GetVarRaw12(OP, d, s); StoreNumberFloat(d, static_cast<NS_FLOAT>(s->_int)); } break;
		case NOP_RT_F64_TO_I64: { VarInfo *d, *s; GetVarRaw12(OP, d, s); StoreNumberInt(d, NeoFloatToInt(s->_float)); } break;
#define NEOCORE_RT_CASE_COMPARE(T, N, S) \
		case NOP_RT_##T##_##N: T##CompareRT<ComparisonOp::S>(OP); break; \
		case NOP_RT_JMP_##T##_##N: T##JumpCompareRT<ComparisonOp::S>(OP); break;
		NEOCORE_RUNTIME_COMPARE(NEOCORE_RT_CASE_COMPARE)
#undef NEOCORE_RT_CASE_COMPARE
		// 타입이 확정된 범위 점프는 오류가 없어 점프 자체만 한다.
		case NOP_RT_JMP_I64_RANGE_INSIDE: if (IsRangeInsideRT<false, true>(OP)) SetCodeIncPtr(OP.n1); break;
		case NOP_RT_JMP_I64_RANGE_OUTSIDE: if (!IsRangeInsideRT<false, false>(OP)) SetCodeIncPtr(OP.n1); break;
		case NOP_RT_JMP_F64_RANGE_INSIDE: if (IsRangeInsideRT<true, true>(OP)) SetCodeIncPtr(OP.n1); break;
		case NOP_RT_JMP_F64_RANGE_OUTSIDE: if (!IsRangeInsideRT<true, false>(OP)) SetCodeIncPtr(OP.n1); break;
#define NEOCORE_RT_CASE_IMM(T, N, S) case NOP_RT_##T##_##N##_IMM: T##ArithmeticImmRT<ArithmeticOp::S>(OP); break;
		NEOCORE_RUNTIME_I64_IMM_ARITH(NEOCORE_RT_CASE_IMM)
#undef NEOCORE_RT_CASE_IMM
#define NEOCORE_RT_CASE_JMP_IMM(T, N, S) case NOP_RT_JMP_##T##_##N##_IMM: T##JumpCompareImmRT<ComparisonOp::S>(OP); break;
		NEOCORE_RUNTIME_COMPARE_BASE(NEOCORE_RT_CASE_JMP_IMM, I64)
#undef NEOCORE_RT_CASE_JMP_IMM
		// 로드가 고른 지역 전용 복사·즉값 저장. 프레임 기준 하나로 쓴다.
		case NOP_RT_MOV_PAYLOAD_L: m_pVarStack_Pointer[OP.n1]._int = m_pVarStack_Pointer[OP.n2]._int; break;
		case NOP_RT_MOVI_L:     m_pVarStack_Pointer[OP.n1]._int = OP.n23; break;
		case NOP_RT_MOVF_L:     MoveF(m_pVarStack_Pointer + OP.n1, OP.n23); break;
		case NOP_RT_MOV_PAYLOAD_GL: m_pVarStack_Pointer[OP.n1]._int = m_pVarGlobal_Pointer[OP.n2]._int; break;
		// 점프 거리의 기준은 점프 명령 다음, 반복 몸체 거리의 기준은 JMP_FOR 다음이다.
		// 쌍·묶음은 이미 종류를 알기 때문에 해당 레이블로 곧바로 합류한다.
		case NOP_RT_TO_FOR:
			switch (static_cast<ToForOp>(OP.argFlag & NEOS_OP_SUB_MASK))
			{
			case ToForOp::Jump:
				pairedOp = _pCodeCurrent + OP.n1;
				_pCodeCurrent = pairedOp + 1;
			loop_test:
				// 현재 점검 명령 다음이 상대 점프 기준이다. 방금 쓴 명령 포인터를 다시 읽지 않는다.
				if (For(GetVarRaw_L(pairedOp->n2))) _pCodeCurrent = pairedOp + 1 + pairedOp->n1;
				break;
			// 대상이 JMP_FOR인 조건 점프(로드가 확인). 점프했으면 그 자리의 반복 점검을 디스패치 없이 이어서 한다.
			// 떨어졌으면(코드 위치가 그대로면) 아무것도 더 하지 않는다. 거리 0인 점프는 떨어진 것과 같은 자리다.
			// 배열이나 구조체 행을 읽은 쌍도 비교 명령 포인터로 합류한다.
			case ToForOp::I64Eq: pairedOp = &OP;
			jump_i64_eq_to_for:
			{
				const SVMOperation* const fallthrough = _pCodeCurrent;
				I64JumpCompareRT<ComparisonOp::Equal>(*pairedOp);
				if (_pCodeCurrent == fallthrough) break;
				pairedOp = GetOP();
				goto loop_test;
			}
			case ToForOp::F64Lt:
			{
				const SVMOperation* const fallthrough = _pCodeCurrent;
				F64JumpCompareRT<ComparisonOp::Less>(OP);
				if (_pCodeCurrent == fallthrough) break;
				pairedOp = GetOP();
				goto loop_test;
			}
			default: assert(false); return false;
			}
			break;
		// 로드가 묶은 쌍 명령(NEOCORE_RUNTIME_PAIRS). 첫 명령을 실행한 뒤 바로 뒤의 둘째 명령을 디스패치 없이
		// 원래 의미로 실행한다. 둘째의 opcode 바이트는 보지 않는다(다음 쌍의 첫 명령일 수 있다).
		case NOP_RT_PAIR:
			switch (static_cast<PairOp>(OP.argFlag & NEOS_OP_SUB_MASK))
			{
			case PairOp::MOVL_MOVL:
			{
				m_pVarStack_Pointer[OP.n1]._int = m_pVarStack_Pointer[OP.n2]._int;
				const SVMOperation& next = *GetOP();
				m_pVarStack_Pointer[next.n1]._int = m_pVarStack_Pointer[next.n2]._int;
				break;
			}
			case PairOp::MOVL_CALL_L:
				m_pVarStack_Pointer[OP.n1]._int = m_pVarStack_Pointer[OP.n2]._int;
				pairedOp = GetOP();
				goto call_local;
			case PairOp::MOVG_MOVG:
			{
				m_pVarStack_Pointer[OP.n1]._int = m_pVarGlobal_Pointer[OP.n2]._int;
				const SVMOperation& next = *GetOP();
				m_pVarStack_Pointer[next.n1]._int = m_pVarGlobal_Pointer[next.n2]._int;
				break;
			}
			case PairOp::MOVI_L_JMP_I64_LT:
				m_pVarStack_Pointer[OP.n1]._int = OP.n23;
				I64JumpCompareRT<ComparisonOp::Less>(*GetOP());
				break;
			case PairOp::MOVI_L_MOVI_L:
			{
				m_pVarStack_Pointer[OP.n1]._int = OP.n23;
				const SVMOperation& next = *GetOP();
				m_pVarStack_Pointer[next.n1]._int = next.n23;
				break;
			}
			case PairOp::I64_MUL_IMM_ADD:
				I64ArithmeticImmRT<ArithmeticOp::Mul>(OP);
				I64ArithmeticRT<ArithmeticOp::Add, false>(*GetOP());
				break;
			case PairOp::F64_SUB_F64_SUB:
				F64ArithmeticRT<ArithmeticOp::Sub, false>(OP);
				F64ArithmeticRT<ArithmeticOp::Sub, false>(*GetOP());
				break;
			// 첫 명령이 스칼라 배열 접근인 쌍(IsPairGuardedFirst). 배열이 null이거나 색인이 범위를 벗어나면 첫 명령이
			// 오류 트랩을 세우므로 둘째를 실행하지 않고 끝낸다.
			// int 배열 쓰기와 반복 점검. 묶음(I64_MUL_IMM_ADD_ARRAY_I64_STORE_JMP_FOR)이 쓰기 명령 포인터로 합류한다.
			case PairOp::ARRAY_I64_STORE_JMP_FOR: pairedOp = &OP;
			array_i64_store_loop:
			{
				VarInfo *a, *b, *c; GetVarRaw123(*pairedOp, a, b, c);
				if (!ScalarArrayStore<NeoArrayElementType::Int>(a, b, c)) break;
				pairedOp = GetOP();
				goto loop_test;
			}
			case PairOp::ARRAY_I64_GET_JMP_I64_EQ_TO_FOR:
			{
				VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c);
				if (!ScalarArrayLoad<NeoArrayElementType::Int>(a, b, c)) break;
				pairedOp = GetOP();
				goto jump_i64_eq_to_for;
			}
			case PairOp::ARRAY_F64_GET_CALL_L:
			{
				VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c);
				if (!ScalarArrayLoad<NeoArrayElementType::Float>(a, b, c)) break;
				pairedOp = GetOP();
				goto call_local;
			}
			case PairOp::F64_MUL_F64_ADD:
				// 중간 곱은 원래 슬롯에 저장한다. 명령 예산이나 디버거가 있으면 한 명령씩 진행한다.
				F64ArithmeticRT<ArithmeticOp::Mul, false>(OP);
				if (MODE == RunMode::Fast) F64ArithmeticRT<ArithmeticOp::Add, false>(*GetOP());
				break;
			case PairOp::F64_DOT3:
			{
				if (MODE != RunMode::Fast) { F64ArithmeticRT<ArithmeticOp::Mul, false>(OP); break; }
				// 곱과 합을 원래 순서대로 모두 기록한다. 앞의 결과를 뒤의 피연산자가 읽을 수 있다.
				VarInfo* const frame = m_pVarStack_Pointer;
				const VarInfo* const rhs = (OP.argFlag & NEOS_ARG_N3_LOCAL) ? frame : m_pVarGlobal_Pointer;
				const SVMOperation* p = &OP;
				_pCodeCurrent += 4;
				FloatStep<ArithmeticOp::Mul>(frame + p[0].n1, frame[p[0].n2]._float, rhs[p[0].n3]._float);
				FloatStep<ArithmeticOp::Mul>(frame + p[1].n1, frame[p[1].n2]._float, rhs[p[1].n3]._float);
				FloatStep<ArithmeticOp::Add>(frame + p[2].n1, frame[p[2].n2]._float, frame[p[2].n3]._float);
				FloatStep<ArithmeticOp::Mul>(frame + p[3].n1, frame[p[3].n2]._float, rhs[p[3].n3]._float);
				FloatStep<ArithmeticOp::Add>(frame + p[4].n1, frame[p[4].n2]._float, frame[p[4].n3]._float);
				break;
			}
			default: assert(false); return false;
			}
			break;
		// 배열 읽기에 실패하면 다음 명령을 소비하지 않아 오류 위치와 트랩을 보존한다.
		case NOP_RT_PAIR_ARRAY_F64_GET_ARRAY_F64_GET:
		{
			VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c);
			if (!ScalarArrayLoad<NeoArrayElementType::Float>(a, b, c)) break;
			GetVarRaw123(*GetOP(), a, b, c);
			ScalarArrayLoad<NeoArrayElementType::Float>(a, b, c);
			break;
		}
		case NOP_RT_PAIR_ARRAY_BOOL_GET_JMP_FALSE:
		{
			VarInfo *a, *b, *c; GetVarRaw123(OP, a, b, c);
			if (!ScalarArrayLoad<NeoArrayElementType::Bool>(a, b, c)) break;
			const SVMOperation& next = *GetOP();
			if (!GetVarRaw2(next)->_bl) SetCodeIncPtr(next.n1);
			break;
		}
		// 첫 번째 행 읽기가 실패하면 GetOP()를 부르지 않아 오류 트랩과 오류 위치를 보존한다.
		case NOP_RT_PAIR_ROW_LOAD_JMP_I64_EQ_TO_FOR:
			if (!ScalarRowAccess<NOP_ROW_LOAD>(OP)) break;
			pairedOp = GetOP();
			goto jump_i64_eq_to_for;
		case NOP_RT_PAIR_ROW_LOAD_CALL_L:
			if (!ScalarRowAccess<NOP_ROW_LOAD>(OP)) break;
			pairedOp = GetOP();
			goto call_local;
		case NOP_RT_PAIR_ROW_LOAD_SAME_ROW:
		{
			// 첫 필드를 기록한 뒤에만 둘째로 진행해 범위 오류 위치를 지킨다.
			ListInfo* row = ResolveScalarRow(OP);
			if (!ScalarRowField<NOP_ROW_LOAD>(row, OP)) break;
			ScalarRowField<NOP_ROW_LOAD>(row, *GetOP());
			break;
		}
		case NOP_RT_PAIR_ROW_LOAD_ROW_LOAD:
			if (!ScalarRowAccess<NOP_ROW_LOAD>(OP)) break;
			ScalarRowAccess<NOP_ROW_LOAD>(*GetOP());
			break;
		case NOP_RT_PAIR_ROW_BOOL_LOAD_JMP_FALSE:
		{
			if (!ScalarRowAccess<NOP_ROW_BOOL>(OP)) break;
			const SVMOperation& next = *GetOP();
			if (!GetVarRaw2(next)->_bl) SetCodeIncPtr(next.n1);
			break;
		}
		// 로드가 묶은 묶음 명령(NEOCORE_RUNTIME_CHAINS). 세 개나 네 개의 명령을 차례로 원래 의미로 실행한다.
		case NOP_RT_CHAIN_I64_ADD_ADD2_JMP_FOR:
			I64ArithmeticRT<ArithmeticOp::Add, false>(OP);
			I64ArithmeticRT<ArithmeticOp::Add, true>(*GetOP());
			pairedOp = GetOP();
			goto loop_test;
		case NOP_RT_CHAIN_F64_MUL_DIV_ADD:
			F64ArithmeticRT<ArithmeticOp::Mul, false>(OP);
			F64ArithmeticRT<ArithmeticOp::Div, false>(*GetOP());
			F64ArithmeticRT<ArithmeticOp::Add, false>(*GetOP());
			break;
		case NOP_RT_CHAIN_MOVI_L_MOVG_JMP_I64_LT:
		{
			m_pVarStack_Pointer[OP.n1]._int = OP.n23;
			const SVMOperation& next = *GetOP();
			m_pVarStack_Pointer[next.n1]._int = m_pVarGlobal_Pointer[next.n2]._int;
			I64JumpCompareRT<ComparisonOp::Less>(*GetOP());
			break;
		}
		case NOP_RT_CHAIN_I64_MUL_IMM_ADD_ARRAY_I64_STORE_JMP_FOR:
			I64ArithmeticImmRT<ArithmeticOp::Mul>(OP);
			I64ArithmeticRT<ArithmeticOp::Add, false>(*GetOP());
			pairedOp = GetOP();
			goto array_i64_store_loop;
		case NOP_ERROR:
			handle_ERROR(OP);
			return false;
		default:
			if (ExecuteColdOp(OP)) return true;
#ifdef NEOCORE_ENABLE_C1
            if (MODE == RunMode::Fast && (OP.op == NOP_ARRAY_NEW || OP.op == NOP_CLT_READ || OP.op == NOP_V2)) tryC1(true);
#endif
			break;
		}
	}
	return true;
}

#undef NEOCORE_ARRAY_ACCESS_DISPATCH
#undef NEOCORE_SCALAR_ARRAY_ACCESS
#undef NEOCORE_SCALAR_ARRAY_STORE
#undef NEOCORE_SCALAR_LOAD
#undef NEOCORE_AFTER_STORE
#undef NEOCORE_SCALAR_STORE
#undef NEOCORE_SCALAR_ACCUMULATE_DISPATCH
#undef NEOCORE_SCALAR_OWNER_DISPATCH

void	CNeoVMWorker::DeadCoroutine(CoroutineInfo* pCI)
{
	if (pCI == nullptr)
		return;
    if (!m_sDebugLineSkips.empty()) PruneDebugLineSkips(pCI, -1);
	DrainCoroutineClosures(pCI);
	pCI->_state = COROUTINE_STATE_DEAD;
	// 저장된 프레임 배치로 소유 슬롯을 해제하고 사용 구간을 비운다.
	ReleaseContextFrames(pCI);
	pCI->_frameProgram.reset();

	pCI->_info.ClearSP();
	pCI->m_sAsyncResumeCodePtrs.clear();
}

void CNeoVMWorker::ReleaseCoroutineExecutionRef(CoroutineInfo* context)
{
	assert(context != nullptr && context != m_pMainCtx && context->_refCount > 0);
	BoundaryValue held(VAR_COROUTINE);
	held._cor = context;
	Var_Release(&held);
}

void CNeoVMWorker::CloseRegisteredCoroutine()
{
	CoroutineInfo* target = m_pRegisterActive;
	m_pRegisterActive = nullptr;
	switch (target->_state)
	{
	case COROUTINE_STATE_SUSPENDED:
		DeadCoroutine(target);
		break;
	case COROUTINE_STATE_RUNNING:
		if (m_pCur != target) SetError(RTE_COROUTINE_INVALID);
		else StopCoroutine(true);
		break;
	case COROUTINE_STATE_DEAD:
		break;
	case COROUTINE_STATE_NORMAL:
		// 대기 중인 조상만 빼고 자식은 계속 실행한다. 자식은 자체 실행 참조를 갖는다.
		for (auto it = m_sCoroutines.begin(); it != m_sCoroutines.end(); ++it)
		{
			if (*it != target) continue;
			const auto resumer = m_sCoroutines.erase(it);
			// 대기 중에 닫히면 StopCoroutine을 거치지 않는다. 목록 앞에는 아직 실행할 자손이
			// 남아 있을 수 있으므로, 지운 항목 바로 뒤에 있는 호출자에게만 단계 실행을 넘긴다.
			if (m_pDebugStepContext == target &&
				(m_eDebugRunMode == DBG_STEP_OVER || m_eDebugRunMode == DBG_STEP_OUT))
				FollowDebugResumer(resumer != m_sCoroutines.end() ? *resumer : nullptr);
			DeadCoroutine(target);
			ReleaseCoroutineExecutionRef(target);
			return;
		}
		SetError(RTE_COROUTINE_INVALID);
		break;
	}
}

bool CNeoVMWorker::StopCoroutine(bool doDead)
{
	if (m_pCur == nullptr || (doDead && IsMainCoroutine(m_pCur)))
	{
		SetError("cannot close the main coroutine");
		return false;
	}
	CoroutineBase* pThis = (CoroutineBase*)this;
	if (m_pActiveClosure) SyncMutableClosureCaptures<true>(m_pActiveClosure, _iSP_Vars);
	m_pCur->_info = *pThis;
	m_pCur->_activeClosure = m_pActiveClosure;
	m_pActiveClosure = nullptr;
	if (doDead)
		DeadCoroutine(m_pCur);
	else
		m_pCur->_state = COROUTINE_STATE_SUSPENDED;

	if (m_sCoroutines.empty() == true)
	{
		return false;
	}
	else
	{
		CoroutineInfo* stopped = m_pCur;
		if (m_sCoroutines.front()->_state != COROUTINE_STATE_NORMAL)
		{
			SetError(RTE_COROUTINE_STATE);
			return false;
		}
		m_pCur = m_sCoroutines.front();
		m_sCoroutines.pop_front();
		m_pCur->_state = COROUTINE_STATE_RUNNING;
		SetVarStackBase(&m_pCur->m_sVarStack);
		m_pCallStack = &m_pCur->m_sCallStack;
		m_pClosureCallStack = &m_pCur->m_sClosureCallStack;
		m_pActiveClosure = m_pCur->_activeClosure;

		*pThis = m_pCur->_info;
		if (m_pActiveClosure) SyncMutableClosureCaptures<false>(m_pActiveClosure, _iSP_Vars);
		SetStackPointer(_iSP_Vars);
		RestoreFrameTables();
		// 대기 중인 부모가 닫혔을 수 있으므로 실제 복귀한 컨텍스트와 호출 깊이를 함께 사용한다.
		// Step Over는 종료할 때만, 진입 함수에서 요청한 Step Out은 yield할 때도 재개자를 따라간다.
		// 중첩 함수의 Step Out은 yield로 끝나지 않으므로 원래 코루틴에서 함수가 반환될 때까지 기다린다.
		if (m_pDebugStepContext == stopped &&
			((m_eDebugRunMode == DBG_STEP_OVER && doDead) ||
			 (m_eDebugRunMode == DBG_STEP_OUT && m_iDebugStepTargetDepth < 0)))
			FollowDebugResumer(m_pCur);
		// 원래 재개자의 창이 아직 이 코루틴을 잡고 있으면 실행 참조만 먼저 뺀다.
		// 실제 소유자 검사는 바로 아래에서 창을 놓을 때 한 번만 한다. 부모가 닫혀
		// 다른 조상으로 복귀한 경우에는 실행 참조가 마지막일 수도 있다.
		if (_activePlan && _activePlan->policies.size() > 1 &&
			static_cast<StoragePolicy>(_activePlan->policies[1]) == StoragePolicy::Coroutine &&
			GetStackFromBase(_iSP_VarsMax + _activePlan->cells[1])->_cor == stopped)
		{
			assert(stopped->_refCount >= 2);
			--stopped->_refCount;
		}
		else ReleaseCoroutineExecutionRef(stopped);
		if (_activePlan != nullptr)
		{
			ReleaseCallWindow(*_activePlan, GetStackFromBase(_iSP_VarsMax), false);
			_activePlan = nullptr;
		}
	}
	return true;
}

bool CNeoVMWorker::StartCoroutione(int argSP_Vars, int n3)
{
	if (m_pRegisterActive && m_pRegisterActive->_function.GetType() == VAR_CLOSURE &&
		(m_pRegisterActive->_function._closure == nullptr ||
		m_pRegisterActive->_function._closure->_ownerWorkerId != GetWorkerID()))
	{
		SetError(RTE_CALL_INVALID);
		return false;
	}
	CoroutineBase* pThis = (CoroutineBase*)this;
	if (m_pCur)
	{
		// Back up
		if (m_pActiveClosure) SyncMutableClosureCaptures<true>(m_pActiveClosure, _iSP_Vars);
		m_pCur->_info = *pThis;
		m_pCur->_activeClosure = m_pActiveClosure;
		//m_pCur->_info._iSP_Vars = sp;// _iSP_Vars;
		m_pCur->_state = COROUTINE_STATE_NORMAL;
		m_sCoroutines.push_front(m_pCur);
		CoroutineInfo* pPre = m_pCur;

		m_pCur = m_pRegisterActive;
		// 실행 중이거나 자식을 기다리는 각 코루틴을 부모의 호출 창과 독립적으로 보유한다.
		++m_pCur->_refCount;
		// 중단된 코루틴이 지연 파괴 대기열에서 워커보다 오래 살아남을 수 있다.
		if (!m_pCur->_frameProgram)
		{
			_pProgram->AddRef();
			m_pCur->_frameProgram.reset(_pProgram);
		}
		m_pCur->_state = COROUTINE_STATE_RUNNING;
		m_pCur->_sub_state = COROUTINE_SUB_NORMAL;
		SetVarStackBase(&m_pCur->m_sVarStack);
		m_pCallStack = &m_pCur->m_sCallStack;
		m_pClosureCallStack = &m_pCur->m_sClosureCallStack;
		m_pActiveClosure = m_pCur->_activeClosure;

		if (m_pCur->_info._pCodeCurrent == nullptr) // first run
		{
            // yield 뒤 마지막 참조가 사라지면 복귀 없이 컨텍스트가 회수된다. 같은 주소에
            // 새로 만든 코루틴은 이전 코루틴의 단계 실행이나 같은 줄 건너뛰기를 이어받지 않는다.
            if ((m_eDebugRunMode == DBG_STEP_OVER || m_eDebugRunMode == DBG_STEP_OUT) &&
                m_pDebugStepContext == m_pCur)
                ClearDebugStep();
            if (!m_sDebugLineSkips.empty()) PruneDebugLineSkips(m_pCur, -1);
			// 아직 레지스터에는 부모 프레임 위치가 남아 있다. 첫 확장이나 할당 실패
			// 시 자식의 빈 스택을 부모의 배치로 읽지 않도록 먼저 초기화한다.
			ClearSP();
			SetStackPointer(0);
			int iResumeParamCount = n3 - 1;
			const SFunctionTable& fun = Functions()[m_pCur->_fun_index];
			if (!EnsureStackSlots(0, fun._stackSlotCount))
				return false;
			// 새 컨텍스트의 프레임 구간을 비우고 배치를 고른다. 인자는 부모의 호출 창에서 복사한다.
			// 부모 창은 부모가 다시 실행될 때 놓는다(StopCoroutine).
			memset(&m_pCur->m_sVarStack[0], 0, sizeof(VarInfo) * fun.frameCells);
			EnterFrame(m_pCur->_fun_index, 0);
			_activePlan = nullptr;
			const CallStoragePlan* resumePlan = pPre->_info._activePlan;
			const int count = (std::min)(static_cast<int>(fun._argsCount), iResumeParamCount);
			if (count > 0 && (!resumePlan || count + 2 > static_cast<int>(resumePlan->policies.size())))
				return false;
			for (int i = 0; i < count; ++i)
				CopyByPolicy(&m_pCur->m_sVarStack[fun.cells[1 + i]],
					&pPre->m_sVarStack[argSP_Vars + resumePlan->cells[i + 2]],
					static_cast<StoragePolicy>(resumePlan->policies[i + 2]));
			SetOpIndex(fun._entryOp);
			_iSP_VarsMax = fun.frameCells;
			_iSP_Vars_Max2 = fun._stackSlotCount;
			if (m_pCur->_function.GetType() == VAR_CLOSURE)
			{
				ClosureInfo* closure = m_pCur->_function._closure;
				if (closure == nullptr || closure->_funIndex != m_pCur->_fun_index ||
					closure->CaptureCount() != fun._captures.size())
					return false;
				LoadClosureCaptures(closure, _iSP_Vars);
				++closure->_refCount;
				m_pActiveClosure = closure;
				m_pCur->_activeClosure = closure;
			}
			m_pCur->_info._pCodeCurrent = _pCodeCurrent;
		}
		else
		{
			*pThis = m_pCur->_info;
			if (m_pActiveClosure) SyncMutableClosureCaptures<false>(m_pActiveClosure, _iSP_Vars);
			RestoreFrameTables();
			SetStackPointer(_iSP_Vars);
		}
	}
	m_pRegisterActive = nullptr;
	return true;
}


// 네이티브 안에서 스크립트 함수를 동기 호출한다. 자식 프레임은 현재 네이티브 창 바로 위에 두어
// 네이티브가 아직 읽는 창 인자를 덮지 않는다. 결과는 워커 보관함으로 옮겨 돌려준다.
ValueRef CNeoVMWorker::testCall(int iFID, const BoundaryValue* args, int argc)
{
	if (_isInitialized == false)
		return nullptr;

	const SFunctionTable& fun = Functions()[iFID];
	if (argc != fun._argsCount || !CheckReentryDepth(*this))
		return nullptr;
	const int base = NestedScriptBase();
	if (!EnsureStackSlots(base, fun._stackSlotCount))
		return nullptr;
	NativeCallerClosure caller(*this);
	STestCallParent parent;
	bool ok = BeginTestCall(fun, iFID, base, args, argc, parent);
	if (ok)
	{
		++m_iDebugSuppressCount;
		ok = Run();
		--m_iDebugSuppressCount;
	}
	ValueRef result = FinishTestCall(fun, base, ok, parent);
	if (ok) caller.Restore();
	return result;
}

ValueRef CNeoVMWorker::testCall(ValueRef function, const BoundaryValue* args, int argc)
{
	if (function == nullptr)
		return nullptr;
	if (function.GetType() == VAR_FUN)
		return testCall(function.FunctionIndex(), args, argc);
	if (function.GetType() != VAR_CLOSURE || function->_closure == nullptr ||
		_isInitialized == false)
		return nullptr;

	ClosureInfo* closure = function->_closure;
	if (closure->_ownerWorkerId != GetWorkerID())
	{
		SetError(RTE_CALL_INVALID);
		return nullptr;
	}
	if (closure->_funIndex < 0 || closure->_funIndex >= (int)Functions().size())
		return nullptr;
	const SFunctionTable& fun = Functions()[closure->_funIndex];
	const int base = NestedScriptBase();
	if (argc != fun._argsCount || closure->CaptureCount() != fun._captures.size() ||
		!CheckReentryDepth(*this) || !EnsureStackSlots(base, fun._stackSlotCount))
		return nullptr;
	NativeCallerClosure caller(*this);
	STestCallParent parent;
	bool ok = BeginTestCall(fun, closure->_funIndex, base, args, argc, parent);
	if (ok)
	{
		LoadClosureCaptures(closure, base);
		++closure->_refCount; // RET/ERROR가 Sync 후 반납한다.
		m_pActiveClosure = closure;
		++m_iDebugSuppressCount;
		ok = Run();
		--m_iDebugSuppressCount;
	}
	ValueRef result = FinishTestCall(fun, base, ok, parent);
	if (ok) caller.Restore();
	return result;
}

// 부모 레지스터는 호출별 보관함에 둔다. 자식의 중첩 testCall이 바깥 호출의 복원 상태를 덮지 않는다.
bool CNeoVMWorker::BeginTestCall(const SFunctionTable& fun, int functionIndex, int base, const BoundaryValue* args, int argc, STestCallParent& parent)
{
	parent._code = CurrentOpIndex();
	parent._iSP_Vars = _iSP_Vars;
	parent._iSP_VarsMax = _iSP_VarsMax;
	parent._iSP_Vars_Max2 = _iSP_Vars_Max2;
	parent._functionIndex = _functionIndex;
	parent._plan = _activePlan;

	SetOpIndex(fun._entryOp);
	_iSP_Vars = base;
	SetStackPointer(_iSP_Vars);
	memset((m_pVarStackData + (base)), 0, sizeof(VarInfo) * fun.frameCells);
	EnterFrame(functionIndex, base);
	_activePlan = nullptr;
	_iSP_VarsMax = base + fun.frameCells;
	if (_iSP_Vars_Max2 < base + fun._stackSlotCount)
		_iSP_Vars_Max2 = base + fun._stackSlotCount;
	for (int i = 0; i < argc; ++i)
		if (!StoreArgument(fun, base, i, &args[i]))
		{
			SetError(RTE_CALL_ARG_TYPE);
			return false;
		}
	return true;
}

ValueRef CNeoVMWorker::FinishTestCall(const SFunctionTable& fun, int base, bool ok, const STestCallParent& parent)
{
	// 예외로 남은 자식 클로저를 부모 프레임 복원 전에 동기화하고 실행 참조를 반납한다.
	if (!ok) UnwindActiveClosures();
	// 결과 슬롯은 자식 프레임의 것이다. 소유권을 보관함으로 옮기고 슬롯을 비운다.
	Var_Release(&m_sTestCallResult);
	if (ok)
	{
		VarInfo* slot = (m_pVarStackData + (base));
		m_sTestCallResult = BoundaryFromSlot(slot, fun._resultType);
		slot->_int = 0;
	}
	// 실패한 자식 호출의 오류 트랩은 호스트가 실패를 삼켜도 유지한다.
	SetOpIndex(ok ? parent._code : 0);
	_iSP_Vars = parent._iSP_Vars;
	_iSP_VarsMax = parent._iSP_VarsMax;
	_iSP_Vars_Max2 = parent._iSP_Vars_Max2;
	SetStackPointer(_iSP_Vars);
	_functionIndex = parent._functionIndex;
	RestoreFrameTables();
	_activePlan = parent._plan;
	_isInitialized = true;
	return ok ? ValueRef(&m_sTestCallResult) : ValueRef(nullptr);
}

void CNeoVMWorker::CallFunctionValue(int functionIndex, int argumentCount, int returnValueIndex)
{
	if (functionIndex < 0 || functionIndex >= (int)Functions().size())
	{
		SetError(RTE_CALL_INVALID);
		return;
	}
	if (argumentCount != Functions()[functionIndex]._argsCount)
	{
		SetError(RTE_CALL_ARG_COUNT);
		return;
	}
	CallScript(functionIndex, returnValueIndex);
}

void CNeoVMWorker::Call(ClosureInfo* closure, int n2, int returnValueIndex)
{
	if (closure == nullptr || closure->_ownerWorkerId != GetWorkerID() || closure->_funIndex < 0 ||
		closure->_funIndex >= (int)Functions().size())
	{
		SetError(RTE_CALL_INVALID);
		return;
	}
	const SFunctionTable& fun = Functions()[closure->_funIndex];
	if (n2 != fun._argsCount)
	{
		SetError(RTE_CALL_ARG_COUNT);
		return;
	}
	if (closure->CaptureCount() != fun._captures.size())
	{
		SetError(RTE_CALL_INVALID);
		return;
	}
	if (!ReserveCallSlots(fun._stackSlotCount))
		return;

	PushScriptFrame<true>(closure->_funIndex, fun, returnValueIndex, m_profile != nullptr);
	LoadClosureCaptures(closure, _iSP_Vars);

	// 호출 중 콜백 값이 컨테이너에서 제거돼도 현재 실행 프레임은 살아 있어야 한다.
	++closure->_refCount;
	m_pActiveClosure = closure;
	(void)n2; // 호출 인자는 기존 Call과 동일하게 부모 프레임의 arg 슬롯에 이미 배치돼 있다.
}

// 중첩 호출과 코루틴 전환 동안 부모 슬롯은 살아 있다. 다시 바인딩할 수 있는 캡처만
// 보관함에 게시하고 복귀할 때 읽는다. 첫 진입과 최종 반환은 모든 캡처의 소유권을 처리한다.
template<bool Publish>
void CNeoVMWorker::SyncMutableClosureCaptures(ClosureInfo* closure, int stackBase)
{
	const SFunctionTable& fun = Functions()[closure->_funIndex];
	const ClosureCaptureLayout& layout = *fun._captureLayout;
	const size_t count = layout.mutableSlots.size();
	if (count == 0) return;
	// 게시는 보관함을 바꾼다. 먼저 대기하던 다른 프레임이 복귀할 때 다시 읽도록 판 번호를 올린다.
	if (Publish) ++closure->_boxVersion;
	const ClosureCaptureLayout::MutableSlot* const slots = layout.mutableSlots.data();
	VarInfo* const frame = m_pVarStackData + stackBase;
	VarInfo* const box = closure->_captures.data();
	// int·float·bool 은 참조 수도 null 표현도 없다. 타입 검사 없이 payload 만 옮긴다.
	const size_t plainCount = layout.plainCount;
	for (size_t i = 0; i < plainCount; ++i)
	{
		if (Publish) box[layout.cells[slots[i].capture]] = frame[fun.cells[slots[i].slot]];
		else frame[fun.cells[slots[i].slot]] = box[layout.cells[slots[i].capture]];
	}
	for (size_t i = plainCount; i < count; ++i)
	{
		const ClosureCaptureLayout::MutableSlot entry = slots[i];
		const u16 index = entry.capture;
		VarInfo* local = frame + fun.cells[entry.slot];
		VarInfo* saved = box + layout.cells[index];
		CopyByPolicy(Publish ? saved : local, Publish ? local : saved, layout.policies[index]);
	}
}

void CNeoVMWorker::SaveCallerClosure()
{
	SClosureCallState& state = m_pClosureCallStack->push_back();
	state._closure = m_pActiveClosure;
	state._iSP_Vars = _iSP_Vars;
	SyncMutableClosureCaptures<true>(state._closure, _iSP_Vars);
	state._boxVersion = state._closure->_boxVersion;
	m_pActiveClosure = nullptr;
	m_pCur->_activeClosure = nullptr;
}

void CNeoVMWorker::RestoreCallerClosure()
{
	SClosureCallState& state = m_pClosureCallStack->pop_back();
	// 호출하는 동안 같은 클로저가 다시 실행되지 않았으면 보관함은 호출 전에 게시한 값 그대로이고
	// 대기하던 프레임의 슬롯도 그대로다. 번호가 달라졌을 때만 다시 읽는다.
	if (state._closure->_boxVersion != state._boxVersion)
		SyncMutableClosureCaptures<false>(state._closure, state._iSP_Vars);
	m_pActiveClosure = state._closure;
	m_pCur->_activeClosure = m_pActiveClosure;
}

void CNeoVMWorker::LoadClosureCaptures(ClosureInfo* closure, int stackBase)
{
	const SFunctionTable& fun = Functions()[closure->_funIndex];
	for (size_t i = 0; i < fun._captures.size(); ++i)
	{
		const int slot = fun._captures[i].second;
		CopyByPolicy(m_pVarStackData + stackBase + fun.cells[slot], closure->Capture(i), fun._captureLayout->policies[i]);
	}
}

NEOS_NOINLINE void CNeoVMWorker::FinishClosureReturn(VarInfo* keepOnStack)
{
	// closure 반환만 여기로 온다. 반환값 슬롯은 caller가 Move할 때까지 남겨 두고,
	// 나머지 캡처 슬롯은 보관함으로 되돌려 실행 보유 참조도 함께 반납한다.
	ClosureInfo* closure = m_pActiveClosure;
	if (closure == nullptr)
		return;
	StoreReturningClosureCaptures(closure, _iSP_Vars, keepOnStack);
	if (m_pCur && m_pCur->_activeClosure == closure)
		m_pCur->_activeClosure = nullptr;
	m_pActiveClosure = nullptr;
	BoundaryValue active(VAR_CLOSURE);
	active._closure = closure;
	Var_Release(&active);
}

void CNeoVMWorker::StoreReturningClosureCaptures(ClosureInfo* closure, int stackBase, VarInfo* returnSlot)
{
	if (closure == nullptr || closure->_funIndex < 0 ||
		closure->_funIndex >= (int)Functions().size())
		return;
	ValueStack* varStack = m_pVarStack_Base;
	if (varStack == nullptr || stackBase < 0)
		return;
	const SFunctionTable& fun = Functions()[closure->_funIndex];
	if (closure->CaptureCount() != fun._captures.size())
		return;
	for (size_t i = 0; i < fun._captures.size(); ++i)
	{
		const int sourceIndex = stackBase + fun.cells[fun._captures[i].second];
		if (sourceIndex < 0 || sourceIndex >= (int)varStack->size())
			return;
	}
	for (size_t i = 0; i < fun._captures.size(); ++i)
	{
		VarInfo* source = &(*varStack)[stackBase + fun.cells[fun._captures[i].second]];
		const auto policy = fun._captureLayout->policies[i];
		// 반환값 원본은 호출자가 읽을 때까지 보존하고, 나머지 슬롯의 소유권은 보관함에 넘긴다.
		if (source == returnSlot) CopyByPolicy(closure->Capture(i), source, policy);
		else TakeByPolicy(closure->Capture(i), source, policy);
	}
	// 끝난 활성화가 보관함을 갱신했다. 대기 중인 같은 클로저의 프레임이 복귀할 때 이 값을 읽는다.
	++closure->_boxVersion;
}

bool CNeoVMWorker::CallNative(Neo_NativeFunction func, void* pUserData, StringInfo* pStr, int n3, bool keepResult)
{
	if (func == nullptr)
	{
		SetErrorFormat(RTE_CALL_NAMED, pStr ? pStr->_str.c_str() : "<unknown>");
		return false;
	}
	if (!ReserveCallSlots(1 + n3))
		return false;
	NativeFrameScope frame(*this);
	const CallStoragePlan* plan = _activePlan;
	CoroutineInfo* context = m_pCur;
	_iSP_Vars = _iSP_VarsMax;
	SetStackPointer(_iSP_Vars);

	bool nativeResult = (func)(this, pUserData, pStr, n3);
	if (!frame.IsCurrent())
		return false;
	if (nativeResult == false)
	{
		frame.Restore();
		if (HasHandledError())
			SetOpIndex(0);
		else
			SetErrorFormat(RTE_CALL_NAMED, pStr ? pStr->_str.c_str() : "<unknown>");
		return false;
	}
	// 호스트 멤버의 결과는 호출 창의 0번에 남는다. 재진입 후 현재 주소를 사용한다.
	const int argSP_Vars = _iSP_Vars;
	frame.Restore();
	if (m_pRegisterActive != nullptr)
	{
		switch(m_pRegisterActive->_sub_state)
		{
			case COROUTINE_SUB_START:
				return StartCoroutione(argSP_Vars, n3);
			case COROUTINE_SUB_CLOSE:
				CloseRegisteredCoroutine();
				break;
			default:
				SetError(RTE_COROUTINE_INVALID);
				break;
		}
	}
	// 컨텍스트가 바뀌었으면 창은 저장된 계획으로 그 컨텍스트가 놓는다.
	if (m_pCur == context && plan != nullptr)
	{
		ReleaseCallWindow(*plan, GetStackFromBase(argSP_Vars), !keepResult);
		_activePlan = nullptr;
	}
	return true;
}
bool CNeoVMWorker::CallApi(int index, const ValueRef* receiver, int n3, const SVMOperation& op)
{
	const bool keepResult = !(op.argFlag & NEOS_OP_CALL_NORESULT);
	// 실패나 재진입이 없는 수학 함수는 네이티브 복원 프레임 없이 같은 본체를 실행한다.
	if (!receiver && _activePlan && keepResult && TryMathCall(index, static_cast<short>(n3), m_pVarStackData + _iSP_VarsMax))
	{
		VarInfo* window = m_pVarStackData + _iSP_VarsMax;
		VarInfo* pRet = GetVarRaw3(op);
		// 수학 함수의 인자와 결과는 모두 값이다. 두 슬롯인 결과도 한 번에 복사한다.
		if (static_cast<StoragePolicy>(_activePlan->policies[0]) == StoragePolicy::Vec) CopyWide(pRet, window);
		else *pRet = *window;
		_activePlan = nullptr;
		return true;
	}
	// 수신자 타입은 컴파일러가 서명으로 확정했다. 실행 중에는 null 만 검사한다.
	if (receiver && receiver->GetType() == VAR_NONE)
	{
		const std::string name = CNeoVM::ApiName(index);
		// 생성 도우미의 내부 호출보다 스크립트에서 사용한 메서드와 연산자를 우선한다.
		if ((name == "list.len" || name == "list.clone") && TryReportNullCollectionOperand(false)) return false;
		SetErrorFormat("cannot call '%s' on a null %s", name.c_str(), name.substr(0, name.find('.')).c_str());
		return false;
	}
	NativeFrameScope frame(*this);
	const CallStoragePlan* plan = _activePlan;
	CoroutineInfo* context = m_pCur;
	_iSP_Vars = _iSP_VarsMax;
	SetStackPointer(_iSP_Vars);

	bool nativeResult = CNeoVM::CallApi(index, this, receiver ? *receiver : ValueRef(nullptr), (short)n3);
	if (!frame.IsCurrent())
		return false;
	if (nativeResult == false)
	{
		frame.Restore();
		if (HasHandledError())
			SetOpIndex(0);
		else
			SetErrorFormat(RTE_CALL_NAMED, CNeoVM::ApiName(index));
		return false;
	}
	// 재진입으로 값 스택이 이동했을 수 있다. 호출자 프레임 복원 후 명령의
	// 지역·전역 구분과 오프셋으로 목적지를 다시 구한다. 메서드 결과는 창에 남긴다.
	const int argSP_Vars = _iSP_Vars;
	frame.Restore();
	if (!receiver && keepResult)
		TakeByPolicy(GetVarRaw3(op), GetStackFromBase(argSP_Vars),
			plan != nullptr ? static_cast<StoragePolicy>(plan->policies[0]) : StoragePolicy::Boxed);
	if (m_pRegisterActive != nullptr)
	{
		switch(m_pRegisterActive->_sub_state)
		{
			case COROUTINE_SUB_START:
				return StartCoroutione(argSP_Vars, n3);
			case COROUTINE_SUB_CLOSE:
				CloseRegisteredCoroutine();
				break;
			default:
				SetError(RTE_COROUTINE_INVALID);
				break;
		}
	}
	// 컨텍스트가 바뀌었으면 창은 저장된 계획으로 그 컨텍스트가 놓는다. Out 인자의 슬롯은 뒤따르는 MOV 가 가져간다.
	if (m_pCur == context && plan != nullptr)
	{
		ReleaseCallWindow(*plan, GetStackFromBase(argSP_Vars), !keepResult);
		_activePlan = nullptr;
	}
	return true;
}
void CNeoVMWorker::SetArrayAssignError(ArrayInfo* array, ValueRef value)
{
	if (array->Int32OutOfRange(value)) SetError("int32 array value out of range");
	else SetErrorFormat(RTE_ARRAY_VALUE_TYPE, GetDataType(value.GetType()).c_str(), GetArrayElementTypeName(array->_elementType));
}

std::string GetDataType(VAR_TYPE t)
{
	switch (t)
	{
	case VAR_INT:
		return "int";
	case VAR_FLOAT:
		return "float";
	case VAR_BOOL:
		return "bool";
	case VAR_NONE:
		return "null";
	case VAR_FUN:
		return "fun";
	case VAR_ITERATOR:
		return "iterator";
	case VAR_VEC:
	case VAR_VEC3:
	case VAR_VEC4:
		// 진단에서는 저장 방식과 성분 수에 관계없이 벡터의 공통 이름을 쓴다.
		return "vector";
	case VAR_STRING:
		return "string";
	case VAR_FP_NATIVE:
		return "native_object";
	case VAR_ARRAY:
		return "array";
	case VAR_MAP:
		return "map";
	case VAR_LIST:
		return "list";
	case VAR_SET:
		return "set";
	case VAR_COROUTINE:
		return "coroutine";
	case VAR_MODULE:
		return "module";
	case VAR_ASYNC:
		return "async";
	case VAR_CLOSURE:
		return "fun";
	default:
		break;
	}
	return "unknown";
}

};
