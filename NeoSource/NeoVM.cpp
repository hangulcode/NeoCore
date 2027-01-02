#include <math.h>
#include <stdlib.h>
#include <limits.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include "NeoVMInternal.h"
#include "NeoVMWorker.h"
#ifdef NEOCORE_ENABLE_C1
#include "Jit/NeoC1.h"
#endif
#include "NeoArchive.h"
#include "UTFString.h"
#include "NeoStringLimits.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif


namespace NeoScript
{

// 리터럴 선언 타입과 null 뷰가 가리키는 읽기 전용 타입 셀. 각 원소는 자기 번호에 읽기 전용 비트를 더한 값이라
// ValueRef::DeclaredType이 마스크만 벗기면 그 타입이 나온다. 정적 저장이라 뷰가 프로그램 수명과 무관하게 가리킬 수 있다.
#define NEOS_TYPE_CELL(n) static_cast<VAR_TYPE>(NEOS_TYPE_READONLY | (n))
#define NEOS_TYPE_CELL8(b) NEOS_TYPE_CELL(b), NEOS_TYPE_CELL(b + 1), NEOS_TYPE_CELL(b + 2), NEOS_TYPE_CELL(b + 3), \
	NEOS_TYPE_CELL(b + 4), NEOS_TYPE_CELL(b + 5), NEOS_TYPE_CELL(b + 6), NEOS_TYPE_CELL(b + 7)
const VAR_TYPE g_typeIdentity[NEOS_TYPE_READONLY] =
{
	NEOS_TYPE_CELL8(0), NEOS_TYPE_CELL8(8), NEOS_TYPE_CELL8(16), NEOS_TYPE_CELL8(24),
	NEOS_TYPE_CELL8(32), NEOS_TYPE_CELL8(40), NEOS_TYPE_CELL8(48), NEOS_TYPE_CELL8(56),
	NEOS_TYPE_CELL8(64), NEOS_TYPE_CELL8(72), NEOS_TYPE_CELL8(80), NEOS_TYPE_CELL8(88),
	NEOS_TYPE_CELL8(96), NEOS_TYPE_CELL8(104), NEOS_TYPE_CELL8(112), NEOS_TYPE_CELL8(120),
};
#undef NEOS_TYPE_CELL8
#undef NEOS_TYPE_CELL

#ifdef _WIN32
// 이 프로세스가 더 확보할 수 있는 메모리. 시스템 전체와 작업 개체의 상한 중 가장 작은 쪽이다.
static ULONGLONG AvailableMemory()
{
#if _WIN32_WINNT >= 0x0602 && WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP | WINAPI_PARTITION_SYSTEM)
	APP_MEMORY_INFORMATION process = {};
	if (GetProcessInformation(GetCurrentProcess(), ProcessAppMemoryInfo, &process, sizeof(process)))
	{
		// 작업 개체 전체의 상한은 이미 반영된 값이다. 프로세스별 상한은 따로 빼야 한다.
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION job = {};
		if (!QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &job, sizeof(job), nullptr)
			|| !(job.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_PROCESS_MEMORY))
			return process.AvailableCommit;
		const ULONGLONG limit = job.ProcessMemoryLimit;
		return (std::min)(process.AvailableCommit, limit - (std::min)(limit, process.PrivateCommitUsage));
	}
#endif
	// 프로세스별 조회가 없는 환경에서는 시스템 전체의 여유만 확인한다.
	MEMORYSTATUSEX system = {};
	system.dwLength = sizeof(system);
	return GlobalMemoryStatusEx(&system) ? system.ullAvailPageFile : (std::numeric_limits<ULONGLONG>::max)();
}

// Windows는 스택 페이지도 처음 쓸 때 확보한다. 남은 메모리가 없으면 bad_alloc을 던지는 데 필요한 스택을
// 얻지 못해 프로세스가 끝난다. 그래서 처리할 여유가 남아 있을 때 미리 던진다.
void EnsureMemoryHeadroom(size_t bytes)
{
	constexpr ULONGLONG KB = 1024, MB = 1024 * KB;
	// Windows 힙은 작은 요청에도 한 번에 1MB 가까이 확보할 수 있어 그보다 넉넉히 남긴다.
	constexpr ULONGLONG headroom = 4 * MB;
	static thread_local size_t granted = 0; // 이 스레드가 한도에서 미리 받아 둔 양
	if (bytes <= granted)
	{
		granted -= bytes;
		return;
	}
	// 여러 워커가 같은 여유를 각자 쓰지 않도록 다음 조회까지의 한도를 함께 나눈다.
	static SRWLOCK lock = SRWLOCK_INIT;
	static ULONGLONG budget = 0;
	granted = 0;
	AcquireSRWLockExclusive(&lock);
	if (budget < bytes)
	{
		const ULONGLONG available = AvailableMemory();
		const ULONGLONG spare = available > headroom ? available - headroom : 0;
		if (spare < bytes)
		{
			budget = 0;
			ReleaseSRWLockExclusive(&lock);
			throw std::bad_alloc();
		}
		// 나머지 절반은 할당기의 부가 공간과 호스트가 쓸 몫으로 남긴다.
		budget = bytes + (std::min)((spare - bytes) / 2, 4 * MB);
	}
	budget -= bytes;
	granted = static_cast<size_t>((std::min)(budget / 16, 64 * KB));
	budget -= granted;
	ReleaseSRWLockExclusive(&lock);
}
#endif

CNeoVM* 	NeoVMSystem::CreateVM(const std::shared_ptr<IHttpTransport>& transport, size_t maxRegexPatternBytes, bool enableJit)
{
	CNeoVM* vm = new CNeoVM(enableJit);
	vm->_httpTransport = transport;
	vm->_maxRegexPatternBytes = maxRegexPatternBytes;
	return vm;
}
void		NeoVMSystem::ReleaseVM(CNeoVM* pVM)
{
	delete pVM;
}

bool	NeoVMSystem::BindNativeObject(ValueRef p, void* pUserData, Neo_NativeFunction func,
	const void* identityType, const void* identityObject, const std::shared_ptr<void>& payloadOwner)
{
	// 일반 VAR_MAP을 변환하지 않는다. VAR_FP_NATIVE를 생성한 뒤에만 바인딩한다.
	if (!identityType || p == nullptr || p.GetType() != VAR_FP_NATIVE || p->_fpNative == nullptr) return false;
	NativeObjectInfo* fp = p->_fpNative;

	fp->_pUserData = pUserData;
	fp->_identityType = identityType;
	fp->_identityObject = identityObject;
	fp->_payloadOwner = payloadOwner;
	fp->_fun = func;

	return true;
}

//}
void CNeoVM::Var_ReleaseInternal(ValueRef d)
{
	// case 순서 = VAR_TYPE 열거 순서 (리프 STRING/VEC/FP_NATIVE 먼저, 그다음 컨테이너).
	// 이 함수는 인터프리터 핫패스에 인라인된다. 어긋나면 코드 생성이 나빠져 벤치 전체가
	// 눈에 띄게 느려진다(실측 +5%). 열거를 바꾸면 여기도 반드시 같이 바꿀 것.
	switch (d.GetType())
	{
	case VAR_STRING:
		if (--d->_str->_refCount <= 0)
			FreeString(d);
		d->_str = nullptr;
		break;
	case VAR_FP_NATIVE:
		if (--d->_fpNative->_refCount <= 0)
			FreeNativeObject(d->_fpNative);
		d->_fpNative = nullptr;
		break;
	case VAR_ARRAY:
		if (--d->_array->_refCount <= 0)
			FreeArray(d->_array);
		d->_array = nullptr;
		break;
	case VAR_MAP:
		if (--d->_tbl->_refCount <= 0)
			QueueContainerForDestroy(*d);
		else if (d->_tbl->_cycleState._mayContainContainerChild)
			QueueContainerForCycleCheck(*d);
		d->_tbl = nullptr;
		break;
	case VAR_LIST:
		if (--d->_lst->_refCount <= 0)
			QueueContainerForDestroy(*d);
		else if (d->_lst->_cycleState._mayContainContainerChild)
			QueueContainerForCycleCheck(*d);
		d->_lst = nullptr;
		break;
	case VAR_SET:
		if (--d->_set->_refCount <= 0)
			QueueContainerForDestroy(*d);
		else if (d->_set->_cycleState._mayContainContainerChild)
			QueueContainerForCycleCheck(*d);
		d->_set = nullptr;
		break;
	case VAR_COROUTINE:
		if (--d->_cor->_refCount <= 0)
			QueueContainerForDestroy(*d);
		else if (d->_cor->_cycleState._mayContainContainerChild)
			QueueContainerForCycleCheck(*d);
		d->_cor = nullptr;
		break;
	case VAR_MODULE:
		if (--((CNeoVMWorker*)(d->_module))->_refCount <= 0)
			QueueContainerForDestroy(*d);
		else if (((CNeoVMWorker*)(d->_module))->_cycleState._mayContainContainerChild)
			QueueContainerForCycleCheck(*d);
		d->_module = nullptr;
		break;
	case VAR_ASYNC:
		if (--d->_async->_refCount <= 0)
			QueueContainerForDestroy(*d);
		else if (d->_async->_cycleState._mayContainContainerChild)
			QueueContainerForCycleCheck(*d);
		d->_async = nullptr;
		break;
	case VAR_CLOSURE:
		if (--d->_closure->_refCount <= 0)
			QueueContainerForDestroy(*d);
		else if (d->_closure->_cycleState._mayContainContainerChild)
			QueueContainerForCycleCheck(*d);
		d->_closure = nullptr;
		break;
	default:
		break;
	}
	d.ClearType();
}
const char* INeoVMWorker::PopString(ValueRef V)
{
	if (V.GetType() == VAR_STRING)
		return V->_str->_str.c_str();

	return nullptr;
}

static std::atomic<int> g_iNeoVMAllocStrings{ 0 };
static std::atomic<int> g_iNeoVMAllocMaps{ 0 };
static std::atomic<int> g_iNeoVMAllocLists{ 0 };
static std::atomic<int> g_iNeoVMAllocSets{ 0 };
static std::atomic<int> g_iNeoVMAllocCoroutines{ 0 };
static std::atomic<int> g_iNeoVMAllocModules{ 0 };
static std::atomic<int> g_iNeoVMAllocAsyncs{ 0 };
static std::atomic<int> g_iNeoVMAllocClosures{ 0 };
static std::atomic<int> g_iNeoVMAllocArrays{ 0 };
static std::atomic<long long> g_iNeoVMBufferBytes{ 0 };
static std::atomic<long long> g_iNeoVMPoolBytes{ 0 };       // 모든 VM 의 오브젝트 풀 합계
static std::atomic<long long> g_iNeoVMStringIdleBytes{ 0 };  // 유휴 문자열 노드가 붙든 문자 버퍼
static std::atomic<long long> g_iNeoVMExecPoolBytes{ 0 };   // 스레드별 실행 컨텍스트 풀 합계

static void PublishNeoVMAllocStatValue(std::atomic<int>& target, int& published, int current)
{
	int delta = current - published;
	if (delta != 0)
	{
		target.fetch_add(delta, std::memory_order_relaxed);
		published = current;
	}
}
static void PublishNeoVMAllocStatValue(std::atomic<long long>& target, long long& published, long long current)
{
	long long delta = current - published;
	if (delta != 0)
	{
		target.fetch_add(delta, std::memory_order_relaxed);
		published = current;
	}
}

// 실행 컨텍스트 풀(스레드별, 엔진 소유)이 자기 확보량 변화를 전역에 반영할 때 부른다.
void NeoExecPool_PublishBytes(long long delta)
{
	if (delta != 0)
		g_iNeoVMExecPoolBytes.fetch_add(delta, std::memory_order_relaxed);
}

void GetNeoVMAllocStats(SNeoVMAllocStats& outStats)
{
	outStats.strings = g_iNeoVMAllocStrings.load(std::memory_order_relaxed);
	outStats.maps = g_iNeoVMAllocMaps.load(std::memory_order_relaxed);
	outStats.lists = g_iNeoVMAllocLists.load(std::memory_order_relaxed);
	outStats.sets = g_iNeoVMAllocSets.load(std::memory_order_relaxed);
	outStats.coroutines = g_iNeoVMAllocCoroutines.load(std::memory_order_relaxed);
	outStats.modules = g_iNeoVMAllocModules.load(std::memory_order_relaxed);
	outStats.asyncs = g_iNeoVMAllocAsyncs.load(std::memory_order_relaxed);
	outStats.closures = g_iNeoVMAllocClosures.load(std::memory_order_relaxed);
	outStats.arrays = g_iNeoVMAllocArrays.load(std::memory_order_relaxed);
	outStats.bufferBytes = g_iNeoVMBufferBytes.load(std::memory_order_relaxed);
	outStats.poolBytes = g_iNeoVMPoolBytes.load(std::memory_order_relaxed)
	                   + g_iNeoVMExecPoolBytes.load(std::memory_order_relaxed);
	outStats.stringIdleBytes = g_iNeoVMStringIdleBytes.load(std::memory_order_relaxed);
}


NeoCore::CollectionStats CNeoVM::GetCollectionStats() const
{
	auto result = _collectionStats;
	result.pendingCandidates = _cycleCandidateCount;
	result.inProgress = _pass.phase != CyclePass::Idle || _readyOrphans.load() != 0;
	result.scratchBytes = _cycleWorkList.HeapBytes()
		+ _globalPaths.capacity() * sizeof(GlobalPath);
	return result;
}

// 빈 문자열의 내부 저장 공간은 표준 라이브러리와 대상 아키텍처에 따라 다르다.
static const size_t kInlineStringCapacity = std::string().capacity();

static long long StringBufferBytes(const StringInfo& value)
{
	const size_t capacity = value._str.capacity();
	return capacity > kInlineStringCapacity ? static_cast<long long>(capacity) : 0;
}

// VM별로 합산하고 다른 할당 통계와 같은 시점에 전역에 반영한다.
StringInfo* CNeoVM::ReceiveString()
{
	StringInfo* value = m_sPool_String.Receive();
	m_sAllocStats.stringIdleBytes -= StringBufferBytes(*value);
	return value;
}

void CNeoVM::ReturnString(StringInfo* value)
{
	m_sAllocStats.stringIdleBytes += StringBufferBytes(*value);
	m_sPool_String.Confer(value);
}

void CNeoVM::SetEmptyPageHoldSeconds(float sec)
{
	if (std::isnan(sec)) return;
	if (sec <= 0.0f) m_iEmptyPageHoldMs = 0;
	else if (std::isinf(sec)) m_iEmptyPageHoldMs = -1;
	else
	{
		// 기존 범위에서는 0.01f가 10ms가 되도록 float 곱셈의 반올림을 유지한다.
		// 긴 시간은 double로 환산하고 정수로 바꾸기 전에 범위를 제한한다.
		const double ms = static_cast<double>(sec) * 1000.0;
		const auto limit = (std::numeric_limits<std::int64_t>::max)();
		if (ms >= static_cast<double>(limit)) m_iEmptyPageHoldMs = limit;
		else m_iEmptyPageHoldMs = static_cast<std::int64_t>(ms <= INT_MAX ? sec * 1000.0f : ms);
	}
}

long long CNeoVM::CollectEmptyPages(bool force)
{
	// CollectGarbage의 두 번째 단계다. 첫 단계가 중단된 동안 중첩 호출이 들어오면
	// 아직 처리 중인 객체의 풀과 통계를 건드리지 않는다.
	if (_isCollectingCycles || _bDrainingDestroyQueue || _isTearingDown) return 0;
	_collectionStats.lastTrimmedBytes = 0;
	// 보유 시간은 페이지가 빈 뒤 첫 검사에서 시각을 기록한 순간부터 센다.
	//
	// 페이지 반환 비용은 "장수 예산"으로 호출당 상한이 있다.
	// force=false는 보유 시간이 지난 페이지만 예산만큼 반환한다. force=true는
	// 보유 시간과 예산을 무시하는 명시적 메모리 압박/씬 전환 경로다.
	//
	// 빈 페이지가 하나도 없으면 시계도 읽지 않고 나간다(풀 포인터 비교뿐).
	if (!force && (m_iEmptyPageHoldMs < 0 || !AnyEmptyPages()))
		return 0;

	const NeoPoolClock::time_point now = NeoPoolClock::now();
	const std::int64_t hold = force ? 0 : m_iEmptyPageHoldMs;   // force 는 보유 시간도 무시한다
	int budget = (force || m_iTrimPagesPerCall <= 0) ? INT_MAX : m_iTrimPagesPerCall;

	long long freed = 0;
	for (int i = 0; i < kTrimPoolCount && budget > 0; ++i)
		freed += (long long)CollectPoolAt((m_iTrimPoolCursor + i) % kTrimPoolCount, now, hold, budget);

	// 다음 호출은 다음 풀부터 — 앞쪽 풀이 예산을 다 먹어 뒤쪽이 굶는 것을 막는다.
	if (force == false)
		m_iTrimPoolCursor = (m_iTrimPoolCursor + 1) % kTrimPoolCount;

	if (force)
	{
		if (_pExecPool) freed += _pExecPool->Trim(now);
		TrimGlobalPaths();
		// 작은 버퍼는 재사용한다. 수집 도중에는 호스트 재진입으로도 해제하지 않는다.
		if (!_isCollectingCycles && _pass.phase == CyclePass::Idle)
			_cycleWorkList.Trim();
	}
	if (freed != 0 || force)
		PublishAllocStats();
	_collectionStats.lastTrimmedBytes = freed;
	return freed;
}

// 예산을 나눠 주고 라운드로빈 하려면 풀을 인덱스로 다뤄야 한다. 타입이 전부 달라서
// (템플릿 인자가 다르다) 공통 기반 클래스 대신 switch 로 편다 — vtable 이 안 생긴다.
size_t CNeoVM::CollectPoolAt(int idx, NeoPoolClock::time_point now, std::int64_t holdMs, int& pageBudget)
{
	switch (idx)
	{
	case 0:  return m_sPool_TableData.Collect(now, holdMs, pageBudget);
	case 1:  return m_sPool_TableInfo.Collect(now, holdMs, pageBudget);
	case 2:  return m_sPool_NativeObject.Collect(now, holdMs, pageBudget);
	case 3:  return m_sPool_SetData.Collect(now, holdMs, pageBudget);
	case 4:  return m_sPool_SetInfo.Collect(now, holdMs, pageBudget);
	case 5:  return m_sPool_ListInfo.Collect(now, holdMs, pageBudget);
	case 6:  return m_sPool_WideMapData.Collect(now, holdMs, pageBudget);
	case 7:  return m_sPool_Array.Collect(now, holdMs, pageBudget);
	case 8:  return m_sPool_Async.Collect(now, holdMs, pageBudget);
	case 9:  return m_sPool_String.Collect(now, holdMs, pageBudget, [this](const StringInfo& value) {
		m_sAllocStats.stringIdleBytes -= StringBufferBytes(value);
	});
	default: return m_sPool_Closure.Collect(now, holdMs, pageBudget);
	}
}

long long CNeoVM::PoolBytes() const
{
	return (long long)m_sPool_TableData.ReservedBytes()
	     + (long long)m_sPool_TableInfo.ReservedBytes()
	     + (long long)m_sPool_NativeObject.ReservedBytes()
	     + (long long)m_sPool_SetData.ReservedBytes()
	     + (long long)m_sPool_SetInfo.ReservedBytes()
	     + (long long)m_sPool_ListInfo.ReservedBytes()
	     + (long long)m_sPool_WideMapData.ReservedBytes()
	     + (long long)m_sPool_Array.ReservedBytes()
	     + (long long)m_sPool_Async.ReservedBytes()
	     + (long long)m_sPool_String.ReservedBytes()
	     + (long long)m_sPool_Closure.ReservedBytes();
	// _pExecPool 은 스레드별 공유(엔진 소유)라 여기서 세면 VM 수만큼 중복된다 → 자기가 직접 publish.
}

void CNeoVM::PublishAllocStats()
{
	m_sAllocStats.poolBytes = PoolBytes();
	PublishNeoVMAllocStatValue(g_iNeoVMPoolBytes, m_sPublishedAllocStats.poolBytes, m_sAllocStats.poolBytes);
	PublishNeoVMAllocStatValue(g_iNeoVMStringIdleBytes, m_sPublishedAllocStats.stringIdleBytes, m_sAllocStats.stringIdleBytes);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocStrings, m_sPublishedAllocStats.strings, m_sAllocStats.strings);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocMaps, m_sPublishedAllocStats.maps, m_sAllocStats.maps);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocLists, m_sPublishedAllocStats.lists, m_sAllocStats.lists);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocSets, m_sPublishedAllocStats.sets, m_sAllocStats.sets);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocCoroutines, m_sPublishedAllocStats.coroutines, m_sAllocStats.coroutines);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocModules, m_sPublishedAllocStats.modules, m_sAllocStats.modules);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocAsyncs, m_sPublishedAllocStats.asyncs, m_sAllocStats.asyncs);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocClosures, m_sPublishedAllocStats.closures, m_sAllocStats.closures);
	PublishNeoVMAllocStatValue(g_iNeoVMAllocArrays, m_sPublishedAllocStats.arrays, m_sAllocStats.arrays);
	PublishNeoVMAllocStatValue(g_iNeoVMBufferBytes, m_sPublishedAllocStats.bufferBytes, m_sAllocStats.bufferBytes);
}

NeoExecContextPool* NeoExecContextPool_Create(int varStackSize)
{
	return new NeoExecContextPool(varStackSize);
}
void NeoExecContextPool_Destroy(NeoExecContextPool* pool)
{
	delete pool;
}

// 살아있는 객체 추적용 intrusive 이중연결 리스트 헬퍼 (List/Map/Set 공용).
// _liveNext/_livePrev 필드를 가진 타입이면 동작한다.
template<typename T>
static NEOS_FORCEINLINE void LiveList_Insert(T*& head, T* p)
{
	p->_livePrev = nullptr;
	p->_liveNext = head;
	if (head) head->_livePrev = p;
	head = p;
}
template<typename T>
static NEOS_FORCEINLINE void LiveList_Remove(T*& head, T* p)
{
	if (p->_livePrev) p->_livePrev->_liveNext = p->_liveNext;
	else             head = p->_liveNext;
	if (p->_liveNext) p->_liveNext->_livePrev = p->_livePrev;
}

// 순환 후보는 객체 자신이 FIFO 노드다. _cyclePrev == owner 는 큐에 없다는 표식이다.
template<typename T>
static NEOS_FORCEINLINE bool CycleList_Append(T*& head, T*& tail, T* p)
{
	CycleState<T>& state = p->_cycleState;
	if (state.IsQueued(p))
		return false;

	state._cyclePrev = tail;
	state._cycleNext = nullptr;
	if (tail) tail->_cycleState._cycleNext = p;
	else      head = p;
	tail = p;
	return true;
}
template<typename T>
static NEOS_FORCEINLINE bool CycleList_Remove(T*& head, T*& tail, T* p)
{
	CycleState<T>& state = p->_cycleState;
	if (state.IsQueued(p) == false)
		return false;

	T* prev = state._cyclePrev;
	T* next = state._cycleNext;
	if (prev) prev->_cycleState._cycleNext = next;
	else      head = next;
	if (next) next->_cycleState._cyclePrev = prev;
	else      tail = prev;
	state._cycleNext = nullptr;
	state._cyclePrev = p;
	return true;
}
// 중단 중 참조가 줄어 이미 재등록된 루트는 개수를 늘리지 않고 앞으로 옮긴다.
template<typename T>
static bool CycleList_RestoreFront(T*& head, T*& tail, T* p)
{
	const bool queued = CycleList_Remove(head, tail, p);
	p->_cycleState._cyclePrev = nullptr;
	p->_cycleState._cycleNext = head;
	if (head) head->_cycleState._cyclePrev = p;
	else      tail = p;
	head = p;
	return !queued;
}
template<typename T>
static NEOS_FORCEINLINE T* CycleList_PopFront(T*& head, T*& tail)
{
	T* p = head;
	if (p)
		CycleList_Remove(head, tail, p);
	return p;
}

void CNeoVM::Var_SetStringA(ValueRef d, const std::string& str)
{
	// Allocate first: str may alias the old value, and failure must preserve it.
	StringInfo* value = StringAlloc(str);
	++value->_refCount;
	if (d.IsAllocType())
		Var_Release(d);
	d.SetType(VAR_STRING);
	d->_str = value;
}
// 잘못된 UTF-8도 한 바이트씩 세어 sub와 find의 기존 위치 규칙을 유지한다.
// 이 경우 글자 수와 바이트 수가 같아도 codepoint에서 ASCII로 읽어서는 안 된다.
void StringInfo::MeasureText()
{
	int count = 0;
	bool valid = true;
	const u8* bytes = reinterpret_cast<const u8*>(_str.data());
	const int length = static_cast<int>(_str.size());
	for (int offset = 0; offset < length; ++count)
	{
		u32 point;
		if (!DecodeUTF8CodePoint(bytes, length, offset, point))
		{
			valid = false;
			++offset;
		}
	}
	_StringLen = count;
	_validUtf8 = valid;
}

// 글자 번호와 바이트 위치 중 먼저 도착한 쪽에서 멈춘다. find가 바이트 검색 뒤
// 글자 번호를 구할 때도 시작 위치까지 읽은 부분을 다시 디코딩하지 않는다.
void StringInfo::AdvanceTo(int index, int byte)
{
	const u8* bytes = reinterpret_cast<const u8*>(_str.data());
	const int length = static_cast<int>(_str.size());
	while (_cursorIndex < index && _cursorByte < byte)
	{
		u32 point;
		if (!DecodeUTF8CodePoint(bytes, length, _cursorByte, point)) ++_cursorByte;
		++_cursorIndex;
	}
}

int StringInfo::ByteOffset(int index)
{
	assert(index >= 0 && index <= _StringLen);
	const int length = static_cast<int>(_str.size());
	if (length == _StringLen) return index;
	// 유효한 UTF-8은 시작·커서·끝 중 가까운 곳에서 출발한다. 역방향은 연속 바이트를
	// 건너뛴다. 손상된 입력은 앞에서 한 바이트씩 처리한 결과와 같도록 전진만 허용한다.
	if (index < _cursorIndex && (!_validUtf8 || index < _cursorIndex - index))
		_cursorIndex = _cursorByte = 0;
	else if (_validUtf8 && _StringLen - index < index - _cursorIndex)
	{
		_cursorIndex = _StringLen;
		_cursorByte = length;
	}
	while (_cursorIndex > index)
	{
		do { --_cursorByte; } while ((static_cast<u8>(_str[_cursorByte]) & 0xC0) == 0x80);
		--_cursorIndex;
	}
	if (_cursorIndex < index) AdvanceTo(index, length);
	return _cursorByte;
}

int StringInfo::CodePointAt(int index)
{
	if (index < 0 || index >= _StringLen) return -1;
	// 손상된 바이트를 이미 지나온 커서는 유효한 접두부를 보장하지 않는다.
	if (!_validUtf8) return utf_string::CodePointAt(_str, index);
	const int length = static_cast<int>(_str.size());
	if (length == _StringLen) return static_cast<u8>(_str[index]);
	int offset = ByteOffset(index);
	u32 point;
	if (!DecodeUTF8CodePoint(reinterpret_cast<const u8*>(_str.data()), length, offset, point)) return -1;
	// 다음 글자의 시작을 기억하면 순차 호출에서 방금 읽은 문자를 다시 해석하지 않는다.
	_cursorIndex = index + 1;
	_cursorByte = offset;
	return static_cast<int>(point);
}

int StringInfo::Find(const std::string& needle, NS_INT start)
{
	if (start > _StringLen) return -1;
	const int index = start < 0 ? 0 : static_cast<int>(start);
	if (needle.empty()) return index;
	const size_t found = _str.find(needle, ByteOffset(index));
	if (found == std::string::npos) return -1;
	if (_str.size() == static_cast<size_t>(_StringLen)) return static_cast<int>(found);
	AdvanceTo(_StringLen, static_cast<int>(found));
	return _cursorIndex;
}

StringInfo* CNeoVM::StringConcatAlloc(const char* left, size_t leftSize, int leftChars,
	const char* right, size_t rightSize, int rightChars, bool validUtf8)
{
	const int chars = CheckedConcatChars(leftSize, leftChars, right, rightSize, rightChars);
	// 입력을 복사한 임시 문자열 없이 최종 저장소를 채운다. 목적지는 완성 뒤에 해제하여
	// 자기 자신과의 연결 및 할당 실패에서도 원래 값과 입력의 수명을 보존한다.
	StringInfo* value = ReceiveString();
	value->_interned = false;
	value->_refCount = 0;
	try
	{
		if (leftSize + rightSize > value->_str.capacity()) EnsureMemoryHeadroom(leftSize + rightSize);
		value->_str.reserve(leftSize + rightSize);
		value->_str.assign(left, leftSize);
		value->_str.append(right, rightSize);
	}
	catch (...)
	{
		// 큰 버퍼가 준비된 뒤 다음 할당이 실패해도 유휴 풀에 그 버퍼를 남기지 않는다.
		std::string().swap(value->_str);
		ReturnString(value);
		throw;
	}
	value->ResetText(chars, validUtf8);
	++m_sAllocStats.strings;
	++_objectStats.strings.created;
	return value;
}
void CNeoVM::Var_SetTable(ValueRef d, MapInfo* p)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_MAP);
	d->_tbl = p;
	++d->_tbl->_refCount;
}


// 구조체만 필드까지 복사하고 구조체 안의 일반 컬렉션은 원본과 공유한다.
// 중첩 구조체의 깊이가 C++ 호출 스택을 늘리지 않도록 부모 위치를 보관한다.
static bool CloneListStorage(CNeoVM& vm, ValueRef output, ListInfo* source)
{
	struct Frame { ListInfo* from; ListInfo* to; int next; };
	auto start = [&vm](ValueRef slot, ListInfo* from) -> Frame {
		BoundaryValue allocated(VAR_LIST);
		allocated._lst = vm.ListAlloc(from->GetCount(), from->_layout);
		vm.Move(slot, &allocated);
		ListInfo* to = allocated._lst;
		if (to->_plainRecord)
			std::memcpy(to->_Bucket, from->_Bucket, sizeof(VarInfo) * to->_layout.record->cells);
		return Frame{from, to, to->_plainRecord ? from->GetCount() : 0};
	};
	Frame current = start(output, source);
	std::vector<Frame> parents;
	for (;;)
	{
		if (current.next == current.from->GetCount())
		{
			if (parents.empty()) return true;
			current = parents.back();
			parents.pop_back();
			continue;
		}
		const int i = current.next++;
		ValueRef value = current.from->At(i);
		if (value.GetType() == VAR_LIST && value->_lst->_layout.record)
		{
			current.to->MarkContainerChild();
			parents.push_back(current);
			current = start(current.to->At(i), value->_lst);
		}
		else if (!current.to->SetValue(i, value)) return false;
	}
}

// 호출자가 입력을 보유한다. 새 컨테이너는 원소를 채우기 전에 출력에 연결해 실패 시에도 해제한다.
bool CNeoVM::CloneCollection(ValueRef output, ValueRef input)
{
	BoundaryValue allocated(input.GetType());
	switch (input.GetType())
	{
	case VAR_ARRAY:
	{
		ArrayInfo* source = input->_array;
		BoundaryValue initial;
		switch (source->_elementType)
		{
		case NeoArrayElementType::Bool: initial = BoundaryValue(VAR_BOOL); initial._bl = source->_initialBool; break;
		case NeoArrayElementType::Int: initial = BoundaryValue(VAR_INT); initial._int = source->_initialInt; break;
		case NeoArrayElementType::Float: initial = BoundaryValue(VAR_FLOAT); initial._float = source->_initialFloat; break;
		case NeoArrayElementType::Vector2:
		case NeoArrayElementType::Vector3:
		case NeoArrayElementType::Vector4:
		case NeoArrayElementType::Quaternion: initial = BoundaryValue(ValueRef(source->_initialVector, source->VectorType())); break;
		case NeoArrayElementType::Int32: initial = BoundaryValue(VAR_INT); initial._int = source->_initialInt; break;
		case NeoArrayElementType::Float32: initial = BoundaryValue(VAR_FLOAT); initial._float = source->_initialFloat; break;
		}
		ArrayInfo* dest = ArrayAlloc(source->_elementType, source->_count, initial);
		if (dest == nullptr) return false;
		allocated._array = dest;
		Move(output, &allocated);
		if (source->VectorDimension() != 0)
		{
			for (int i = 0; i < source->_count; ++i) dest->AssignValue(i, source->VectorAt(i));
		}
		else if (source->_count != 0) memcpy(dest->_data, source->_data, dest->BufferBytes());
		break;
	}
	case VAR_MAP:
	{
		MapInfo* source = input->_tbl;
		MapInfo* dest = allocated._tbl = TableAlloc(0, source->_layout);
		Move(output, &allocated);
		dest->Reserve(source->GetCount());
		for (CollectionIterator it = source->FirstNode(); it._pTableNode; source->NextNode(it))
		{
			MapData* data = it._pTableNode->data;
			ValueRef slot = dest->Insert(source->Key(data));
			if (slot == nullptr) return false;
			ValueRef value = source->Value(data);
			if (value.IsContainerType()) dest->MarkContainerChild();
			if (value.GetType() == VAR_LIST && value->_lst->_layout.record)
			{
				if (!CloneListStorage(*this, slot, value->_lst)) return false;
			}
			else Move(slot, value);
		}
		break;
	}
	case VAR_LIST:
		return CloneListStorage(*this, output, input->_lst);
	case VAR_SET:
	{
		SetInfo* source = input->_set;
		SetInfo* dest = allocated._set = SetAlloc(source->_element);
		Move(output, &allocated);
		dest->Reserve(source->GetCount());
		for (CollectionIterator it = source->FirstNode(); it._pSetNode; source->NextNode(it))
			if (!dest->Insert(source->Key(it._pSetNode->data))) return false;
		break;
	}
	default: return false;
	}
	return true;
}

CNeoVMWorker* CNeoVM::WorkerAlloc()
{
	while (true)
	{
		if (++_dwLastIDVMWorker == 0)
			_dwLastIDVMWorker = 1;

		if (_sVMWorkers.end() == _sVMWorkers.find(_dwLastIDVMWorker))
		{
			break;
		}
	}

	std::unique_ptr<CNeoVMWorker> worker(new CNeoVMWorker(this, _dwLastIDVMWorker));
	CNeoVMWorker* p = worker.get();
	_sVMWorkers.emplace(_dwLastIDVMWorker, p);
	p->_refCount = 0;
	p->_cycleState.Init(p);
	p->_cycleState._mayContainContainerChild = true;
	++m_sAllocStats.modules;
	++_objectStats.modules.created;

	return worker.release();
}
void CNeoVM::FreeWorker(CNeoVMWorker *d)
{
	if (d == nullptr || d->_cycleState._destroying)
		return;
	auto it = _sVMWorkers.find(d->GetWorkerID());
	if (it == _sVMWorkers.end())
		return;

	d->_cycleState._destroying = true;
	CancelCycleCandidate(VAR_MODULE, d);
	_sVMWorkers.erase(it);
	--m_sAllocStats.modules;
	++_objectStats.modules.destroyed;
	delete d;
}
void FrameProgramRelease::operator()(CNeoVMProgram* program) const
{
	program->Release();
}

CoroutineInfo* CNeoVM::CoroutineAlloc()
{
	// 코루틴 컨텍스트도 default 실행 컨텍스트와 동일한 공유 풀에서 대여한다.
	CoroutineInfo* p = _pExecPool->Acquire();
	p->_function.ClearType();
	p->_activeClosure = nullptr;
	LiveList_Insert(_sCoroutineHead, p);
	++m_sAllocStats.coroutines;
	++_objectStats.coroutines.created;
	return p;
}
void CNeoVM::FreeCoroutine(ValueRef d)
{
	CoroutineInfo* pCI = d->_cor;
	CancelCycleCandidate(VAR_COROUTINE, pCI);
	if (pCI->_cycleState._destroying)
		return;
	pCI->_cycleState._destroying = true;
	LiveList_Remove(_sCoroutineHead, pCI);
	ForgetGlobalPath(*pCI);
	--m_sAllocStats.coroutines;
	++_objectStats.coroutines.destroyed;
	// 공유 풀로 반납하기 전에 컨텍스트의 스택 참조를 정리한다.
	// 완료(DeadCoroutine)를 거친 코루틴은 _iSP_Vars_Max2 가 0 이라 무해하지만,
	// yield 된 채 버려진 코루틴은 live ref 가 남아있어 정리하지 않으면 다른 VM 재사용 시 손상된다.
	// 저장된 프레임 배치(콜스택·네이티브 기록·현재 프레임·호출 창)로 소유 슬롯을 찾아 해제하고
	// 사용 구간을 비운다. 태그가 없으므로 슬롯을 훑어서는 참조를 찾을 수 없다.
	ForEachContextFrameSlot(pCI, [this](VarInfo* slot, StoragePolicy policy) { Var_Release(ValueRef(slot, OwnedStorageType(policy))); });
	{
		int n = pCI->_info._iSP_Vars_Max2;
		ValueStack& s = pCI->m_sVarStack;
		if (n > (int)s.size()) n = (int)s.size();
		if (n > 0) memset(s.data(), 0, sizeof(VarInfo) * n);
	}
	pCI->m_sCallStack.clear();
	pCI->m_sNativeFrames.clear();
	// coroutine이 일반 함수 안에서 yield하면 부모 closure의 실행 참조는 여기로
	// 옮겨진다. 풀 반납 전 반드시 풀어야 다음 Acquire의 clear()가 소유권을 잃지 않는다.
	for (int i = 0; i < (int)pCI->m_sClosureCallStack.size(); ++i)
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
	Var_Release(&pCI->_function);
	if (pCI->_activeClosure)
	{
		BoundaryValue active(VAR_CLOSURE);
		active._closure = pCI->_activeClosure;
		pCI->_activeClosure = nullptr;
		Var_Release(&active);
	}
	pCI->_info.ClearSP();
	pCI->m_sAsyncResumeCodePtrs.clear();
	_pExecPool->Release(pCI);
}

StringInfo* CNeoVM::StringAlloc(const std::string& str)
{
	CheckRuntimeStringSize(str.size());
	// 일반 문자열은 임시 문자열 루프를 위해 인터너와 해시 계산을 건너뛴다.
	// 해시가 필요해지면 VMString::GetHash()가 그때 한 번 채운다.
	StringInfo* p = ReceiveString();
	p->_interned = false;
	p->_refCount = 0;

	try
	{
		if (str.size() > p->_str.capacity()) EnsureMemoryHeadroom(str.size());
		p->_str = str;
	}
	catch (...)
	{
		ReturnString(p);
		throw;
	}
	p->ResetText();

	++m_sAllocStats.strings;
	++_objectStats.strings.created;
	return p;
}

StringInfo* CNeoVM::StringIntern(const std::string& str)
{
	CheckRuntimeStringSize(str.size());
	const u32 hash = GetHashCode(str);
	if (StringInfo* existing = FindInternedString(str, hash))
		return existing;

	// 전역 문자열을 만들기 전에 공간을 확보한다. 실패하면 기존 인스턴스의 인터너도 그대로다.
	if (m_sStringIntern.empty()
		|| (m_sStringInternCount + 1) * 4 > (int)m_sStringIntern.size() * 3)
	{
		RehashStringIntern(m_sStringIntern.empty() ? 64 : (int)m_sStringIntern.size() << 1);
	}

	StringInfo* p = StringAlloc(str);
	p->_hash = hash;
	p->_interned = true;
	InsertInternedString(p);
	return p;
}

// 맵과 세트는 내용 해시의 하위 비트 순서로 키를 내보내고 해제한다.
// 그 순서대로 넣거나 지워도 한쪽에 몰리지 않게 인터닝 표의 시작 위치만 따로 섞는다.
static u32 InternSlot(u32 hash, u32 mask)
{
	const u32 mixed = hash * 0x9e3779b9u;
	return (mixed ^ (mixed >> 16)) & mask;
}

StringInfo* CNeoVM::FindInternedString(const std::string& str, u32 hash) const
{
	if (m_sStringIntern.empty())
		return nullptr;

	const u32 mask = static_cast<u32>(m_sStringIntern.size() - 1);
	for (u32 index = InternSlot(hash, mask); ; index = (index + 1) & mask)
	{
		StringInfo* candidate = m_sStringIntern[index];
		if (candidate == nullptr)
			return nullptr;
		if (candidate->_hash == hash && candidate->_str == str)
			return candidate;
	}
}

StringInfo* CNeoVM::StringFind(const std::string& str) const
{
	return FindInternedString(str, GetHashCode(str));
}

StringInfo* CNeoVM::StringFind(StringInfo* pString) const
{
	return pString ? FindInternedString(pString->_str, pString->GetHash()) : nullptr;
}

StringInfo* FindCanonicalString(CNeoVM* pVM, StringInfo* pString)
{
	return pVM ? pVM->StringFind(pString) : nullptr;
}

void CNeoVM::RehashStringIntern(int capacity)
{
	if (capacity < 64)
		capacity = 64;

	int powerOfTwo = 1;
	while (powerOfTwo < capacity)
		powerOfTwo <<= 1;

	EnsureMemoryHeadroom(sizeof(StringInfo*) * powerOfTwo);
	std::vector<StringInfo*> oldSlots(powerOfTwo, nullptr);
	oldSlots.swap(m_sStringIntern);
	m_sStringInternCount = 0;

	for (StringInfo* p : oldSlots)
		if (p) InsertInternedString(p);
}

void CNeoVM::InsertInternedString(StringInfo* p)
{
	const u32 mask = static_cast<u32>(m_sStringIntern.size() - 1);
	u32 index = InternSlot(p->_hash, mask);
	while (m_sStringIntern[index] != nullptr)
		index = (index + 1) & mask;
	m_sStringIntern[index] = p;
	++m_sStringInternCount;
}

void CNeoVM::RemoveInternedString(StringInfo* p)
{
	if (m_sStringIntern.empty())
		return;

	const u32 mask = static_cast<u32>(m_sStringIntern.size() - 1);
	u32 index = InternSlot(p->_hash, mask);
	while (m_sStringIntern[index] != p)
	{
		if (m_sStringIntern[index] == nullptr)
			return;
		index = (index + 1) & mask;
	}

	// 빈칸을 지나야 찾을 수 있는 항목만 앞으로 옮긴다. 마스크로 순환 거리를
	// 비교하므로 배열 끝을 넘는 구간도 첫 빈 슬롯까지 한 번만 훑는다.
	u32 hole = index;
	for (u32 cursor = (hole + 1) & mask; m_sStringIntern[cursor] != nullptr; cursor = (cursor + 1) & mask)
	{
		StringInfo* candidate = m_sStringIntern[cursor];
		const u32 home = InternSlot(candidate->_hash, mask);
		if (((hole - home) & mask) < ((cursor - home) & mask))
		{
			m_sStringIntern[hole] = candidate;
			hole = cursor;
		}
	}
	m_sStringIntern[hole] = nullptr;
	--m_sStringInternCount;

	int desiredCapacity = 64;
	while (m_sStringInternCount * 4 > desiredCapacity * 3)
		desiredCapacity <<= 1;
	if (desiredCapacity < (int)m_sStringIntern.size() / 2)
	{
		// 소멸 중 축소가 실패해도 원래 버킷은 유효하다.
		try { RehashStringIntern(desiredCapacity); }
		catch (const std::bad_alloc&) {}
	}
}
// 이 용량 이상이면 반납 시 문자 버퍼를 즉시 놓아준다(미만이면 재사용을 위해 유지).
// 풀은 노드를 재사용하므로 버퍼를 남겨두면 재할당을 아낀다. 다만 상한이 없으면
// 한 번 큰 문자열을 담았던 노드가 그 용량을 영원히 붙든다 — 맵 로딩처럼 대량 생성 후
// 전량 소멸하는 구간에서 이게 그대로 남는다. 상한을 두면 총 유지량이
// (유휴 노드 수 x 이 값) 미만으로 묶인다.
// MSVC x64 는 15자까지 SSO(힙 미사용)라, 이 값은 그보다 충분히 커야 의미가 있다.
static const size_t kStringReleaseCapacity = 32;

void CNeoVM::FreeString(ValueRef d)
{
	StringInfo* p = d->_str;
	if (p->_interned)
		RemoveInternedString(p);

	--m_sAllocStats.strings;
	++_objectStats.strings.destroyed;
	std::string& str = p->_str;
	const size_t capa = str.capacity();
	if (capa >= kStringReleaseCapacity)
	{
		// shrink_to_fit 은 표준상 비구속 요청이라 확정적으로 놓아주려면 swap 을 쓴다.
		std::string().swap(str);
	}
	ReturnString(p);
}
void ArrayInfo::ReadVector(int index, ValueRef out)
{
    // 목적지가 배열의 마지막 참조일 수 있으므로 먼저 원소를 보존한다.
    const BoundaryValue copy(VectorAt(index));
    if (out.IsAllocType()) _pVM->Var_Release(out);
    *out = copy;
}

ArrayInfo* CNeoVM::ArrayAlloc(NeoArrayElementType elementType, int count, const BoundaryValue& initialValue)
{
	if (count < 0)
		return nullptr;

	ArrayInfo* array = m_sPool_Array.Receive();
	array->_pVM = this;
	array->_refCount = 0;
	array->_liveNext = nullptr;
	array->_livePrev = nullptr;
	try
	{
		if (array->Allocate(elementType, count) == false)
		{
			m_sPool_Array.Confer(array);
			return nullptr;
		}
	}
	catch (const std::bad_alloc&)
	{
		m_sPool_Array.Confer(array);
		throw;
	}
	array->SetInitialValue(initialValue);

	if (count > 0)
	{
		switch (elementType)
		{
		case NeoArrayElementType::Bool:
			memset(array->BoolBits(), initialValue._bl ? 0xFF : 0x00, array->BufferBytes());
			break;
		case NeoArrayElementType::Int:
			std::fill_n(array->IntData(), count, initialValue._int);
			break;
		case NeoArrayElementType::Float:
			std::fill_n(array->FloatData(), count, initialValue._float);
			break;
		case NeoArrayElementType::Vector2:
		case NeoArrayElementType::Vector3:
		case NeoArrayElementType::Vector4:
		case NeoArrayElementType::Quaternion:
			array->SetInitialRange(0, count);
			break;
		case NeoArrayElementType::Int32:
		case NeoArrayElementType::Float32:
			array->SetInitialRange(0, count);
			break;
		}
	}

	LiveList_Insert(_sArrayHead, array);
	++m_sAllocStats.arrays;
	++_objectStats.arrays.created;
	m_sAllocStats.bufferBytes += (long long)array->BufferBytes();
	return array;
}
bool CNeoVM::ArrayResize(ArrayInfo* array, int count)
{
	const long long oldBytes = (long long)array->BufferBytes();
	const bool changed = array->Resize(count);
	m_sAllocStats.bufferBytes += (long long)array->BufferBytes() - oldBytes;
	return changed;
}
void CNeoVM::ArrayReserve(ArrayInfo* array, int capacity)
{
	const long long oldBytes = (long long)array->BufferBytes();
	array->Reserve(capacity);
	m_sAllocStats.bufferBytes += (long long)array->BufferBytes() - oldBytes;
}
void CNeoVM::FreeArray(ArrayInfo* array)
{
	if (array == nullptr)
		return;
	LiveList_Remove(_sArrayHead, array);
	m_sAllocStats.bufferBytes -= (long long)array->BufferBytes();
	array->Free();
	m_sPool_Array.Confer(array);
	--m_sAllocStats.arrays;
	++_objectStats.arrays.destroyed;
}
MapInfo* CNeoVM::TableAlloc(int cnt, MapLayout layout)
{
    if (!layout.Fixed() || IsWideVector(layout.key)) throw std::logic_error("fixed map layout required");
	MapInfo* pTable = new (m_sPool_TableInfo.Receive()) MapInfo;
	pTable->_layout = layout;
	pTable->_pVM = this;
	pTable->ResetGlobalOwners();
	pTable->_refCount = 0;
	pTable->_cycleState.Init(pTable);
	pTable->_itemCount = 0;
	pTable->_mutationVersion = 0;
	pTable->_HashBase = 0;
	pTable->_BucketCapa = 0;
	pTable->_lastFree = -1;
	pTable->_Bucket = nullptr;

	try
	{
		if (cnt > 0) pTable->Reserve(cnt);
	}
	catch (...)
	{
		pTable->Free();
		m_sPool_TableInfo.Confer(pTable);
		throw;
	}
	LiveList_Insert(_sTableHead, pTable);
	++m_sAllocStats.maps;
	++_objectStats.maps.created;
	return pTable;
}
void CNeoVM::FreeTable(MapInfo* tbl)
{
	CancelCycleCandidate(VAR_MAP, tbl);
	if (tbl->_cycleState._destroying)
		return;
	tbl->_cycleState._destroying = true;
	ForgetGlobalPath(*tbl);
	LiveList_Remove(_sTableHead, tbl);
	tbl->Free();

	//delete tbl;
	m_sPool_TableInfo.Confer(tbl);
	--m_sAllocStats.maps;
	++_objectStats.maps.destroyed;
}
NativeObjectInfo* CNeoVM::NativeObjectAlloc()
{
	NativeObjectInfo* fp = m_sPool_NativeObject.Receive();
	fp->_refCount = 0;
	fp->_fun = nullptr;
	fp->_pUserData = nullptr;
	fp->_identityType = nullptr;
	fp->_identityObject = nullptr;
	++_objectStats.nativeFunctions.created;
	return fp;
}
void CNeoVM::FreeNativeObject(NativeObjectInfo* fp)
{
	fp->_fun = nullptr;
	fp->_pUserData = nullptr;
	fp->_identityType = nullptr;
	fp->_identityObject = nullptr;
	fp->_payloadOwner.reset();
	m_sPool_NativeObject.Confer(fp);
	++_objectStats.nativeFunctions.destroyed;
}

static NeoCore::ObjectCounts& ListCounts(NeoCore::ObjectStats& stats, const ListInfo* list)
{
	if (list->_plainRecord) return stats.plainRecords;
	if (list->_layout.role == ListRole::Record) return stats.ownedRecords;
	if (list->IsCell()) return stats.cells;
	return stats.lists;
}

ListInfo* CNeoVM::ListAlloc(int cnt, const ListLayout& layout)
{
    if (layout.record ? layout.record->fields.size() != static_cast<size_t>(cnt) : layout.element == VAR_NONE)
        throw std::logic_error("fixed list layout required");
	ListInfo* pList = new (m_sPool_ListInfo.Receive()) ListInfo;
	pList->_pVM = this;
	pList->ResetGlobalOwners();
	pList->_refCount = 0;
	pList->_cycleState.Init(pList);
	pList->_mutationVersion = 0;
	pList->_layout = layout;
	pList->InitInlineBucket();

	try
	{
		if (pList->_layout.record) pList->InitRecord();
		else if (cnt > 0) pList->Resize(cnt);
	}
	catch (...)
	{
		pList->~ListInfo();
		m_sPool_ListInfo.Confer(pList);
		throw;
	}
	LiveList_Insert(_sListHead, pList);
	++m_sAllocStats.lists;
	++ListCounts(_objectStats, pList).created;
	return pList;
}
void CNeoVM::FreeList(ListInfo* lst)
{
	CancelCycleCandidate(VAR_LIST, lst);
	if (lst->_cycleState._destroying)
		return;
	lst->_cycleState._destroying = true;
	ForgetGlobalPath(*lst);
	LiveList_Remove(_sListHead, lst);
	lst->Free();

	++ListCounts(_objectStats, lst).destroyed;
	lst->~ListInfo();
	m_sPool_ListInfo.Confer(lst);
	--m_sAllocStats.lists;
}
SetInfo* CNeoVM::SetAlloc(VAR_TYPE element)
{
    // 언어가 허용하는 원소는 int(열거형 포함)와 string뿐이다. 해시 조회도 두 타입만 처리한다.
    if (element != VAR_INT && element != VAR_STRING) throw std::logic_error("set elements must be int or string");
	SetInfo* pSet = new (m_sPool_SetInfo.Receive()) SetInfo;
	pSet->_element = element;
	pSet->_elementPolicy = PolicyOfType(element);
	pSet->_pVM = this;
	pSet->_refCount = 0;
	pSet->_cycleState.Init(pSet);
	pSet->_itemCount = 0;
	pSet->_mutationVersion = 0;
	pSet->_HashBase = 0;
	pSet->_BucketCapa = 0;
	pSet->_lastFree = -1;
	pSet->_Bucket = nullptr;

	LiveList_Insert(_sSetHead, pSet);
	++m_sAllocStats.sets;
	++_objectStats.sets.created;
	return pSet;
}
void CNeoVM::FreeSet(SetInfo* set)
{
	CancelCycleCandidate(VAR_SET, set);
	if (set->_cycleState._destroying)
		return;
	set->_cycleState._destroying = true;
	LiveList_Remove(_sSetHead, set);
	set->Free();

	//delete tbl;
	m_sPool_SetInfo.Confer(set);
	--m_sAllocStats.sets;
	++_objectStats.sets.destroyed;
}
// 용량이 임계값 이상이면 버퍼를 확정 해제한다(문자열 풀과 같은 규칙).
static NEOS_FORCEINLINE void ReleaseIfLarge(std::string& s)
{
	if (s.capacity() >= kStringReleaseCapacity)
		std::string().swap(s);
	else
		s.clear();
}

AsyncInfo* CNeoVM::AsyncAlloc()
{
	AsyncInfo* p = m_sPool_Async.Receive();
	p->_refCount = 0;
	p->ResetGlobalOwners();
	p->_cycleState.Init(p);
	p->_nextCompleted = nullptr;
	p->_state = ASYNC_READY;
	// 풀에서 재사용된 노드는 이전 요청의 값을 그대로 들고 있다. 특히 _headers 는
	// async_add_header 가 push_back 만 하므로, 안 비우면 이전 요청 헤더가 그대로 따라간다.
	// (요청마다 반드시 새로 채워지는 _type/_deadline/_fun_index 는 호출부가 덮어쓴다)
	p->_headers.clear();
	p->_request.clear();
	p->_body.clear();
	p->_resultValue.clear();
	p->_success = false;
	p->_statusCode = 0;
	p->_callback.ClearType();
	++m_sAllocStats.asyncs;
	++_objectStats.asyncs.created;
	return p;
}
void CNeoVM::FreeAsync(ValueRef d)
{
	AsyncInfo* p = d->_async;
	CancelCycleCandidate(VAR_ASYNC, p);
	if (p->_cycleState._destroying)
		return;
	p->_cycleState._destroying = true;
	ForgetGlobalPath(*p);
	--m_sAllocStats.asyncs;
	++_objectStats.asyncs.destroyed;
	// AsyncInfo의 문자열 멤버에는 HTTP 본문까지 담긴다.
	// (_resultValue 는 응답 전문이라 MB 단위도 가능). 문자열 풀과 같은 규칙으로 놓아준다.
	ReleaseIfLarge(p->_request);
	ReleaseIfLarge(p->_body);
	ReleaseIfLarge(p->_resultValue);
	// 헤더는 요청마다 새로 쌓이고 재사용 이득이 없다 — 배열째 돌려준다.
	std::vector< std::pair<std::string, std::string> >().swap(p->_headers);
	Var_Release(&p->_callback);
	m_sPool_Async.Confer(p);
}

ClosureInfo* CNeoVM::ClosureAlloc(int functionIndex, const std::shared_ptr<const ClosureCaptureLayout>& layout)
{
	ClosureInfo* closure = m_sPool_Closure.Receive();
	closure->_pVM = this;
	closure->_funIndex = functionIndex;
	closure->_ownerWorkerId = 0;
	closure->ResetGlobalOwners();
	closure->_refCount = 0;
	closure->_cycleState.Init(closure);
	closure->_captures.clear();
	closure->_captureLayout = layout;
	try
	{
		const size_t cells = layout->cells.Size();
		if (cells > closure->_captures.capacity()) EnsureMemoryHeadroom(sizeof(VarInfo) * cells);
		closure->_captures.resize(cells);
	}
	catch (...)
	{
		closure->_captureLayout.reset();
		m_sPool_Closure.Confer(closure);
		throw;
	}
	closure->_cycleState._mayContainContainerChild = layout->mayContainContainer;
	LiveList_Insert(_sClosureHead, closure);
	++m_sAllocStats.closures;
	++_objectStats.closures.created;
	return closure;
}

void CNeoVM::FreeClosure(ClosureInfo* closure)
{
	if (closure == nullptr)
		return;
	CancelCycleCandidate(VAR_CLOSURE, closure);
	if (closure->_cycleState._destroying)
		return;
	closure->_cycleState._destroying = true;
	ForgetGlobalPath(*closure);
	LiveList_Remove(_sClosureHead, closure);
	for (size_t i = 0; i < closure->CaptureCount(); ++i)
		Var_Release(closure->OwnedCapture(i));
	closure->ClearCaptures();
	closure->_pVM = nullptr;
	m_sPool_Closure.Confer(closure);
	--m_sAllocStats.closures;
	++_objectStats.closures.destroyed;
}

static void* GetContainerObject(BoundaryValue value)
{
	switch (value.GetType())
	{
	case VAR_MAP:       return value._tbl;
	case VAR_LIST:      return value._lst;
	case VAR_SET:       return value._set;
	case VAR_COROUTINE: return value._cor;
	case VAR_MODULE:    return value._module;
	case VAR_ASYNC:     return value._async;
	case VAR_CLOSURE:   return value._closure;
	default:             return nullptr;
	}
}

bool CNeoVM::EnsureGlobalPathSlot(CycleAllocBase& object)
{
	if (object._globalPathSlot) return true;
	if (_freeGlobalPath)
	{
		object._globalPathSlot = _freeGlobalPath;
		auto& path = _globalPaths[_freeGlobalPath - 1];
		_freeGlobalPath = path.parent;
		path.parent = 0;
		path.parentGeneration = path.generation;
	}
	else
	{
		// 경로 표는 최적화다. 공간이 없으면 평소처럼 순환 후보를 검사한다.
		if (_globalPaths.size() >= UINT32_MAX || _globalPaths.size() == _globalPaths.max_size()) return false;
		try { _globalPaths.emplace_back(); }
		catch (const std::bad_alloc&) { return false; }
		object._globalPathSlot = static_cast<std::uint32_t>(_globalPaths.size());
	}
	++_activeGlobalPaths;
	return true;
}

void CNeoVM::ConfirmGlobalPath(GlobalPath& path)
{
	// 실패한 경로는 끊어진 링크까지 모두 표시한다. 이 슬롯을 거쳐 실패한 자손이
	// 있을 때만 실패 번호를 바꾼다. 다른 가지의 성공 기록과 확인 중인 조상은 유지한다.
	if (path.wasParent && path.checked == _brokenPathRevision)
	{
		if (++_brokenPathRevision > (UINT32_MAX >> 1))
		{
			for (auto& entry : _globalPaths)
				if (entry.checked >= GlobalPath::Broken) entry.checked = 0;
			_brokenPathRevision = GlobalPath::Broken;
		}
	}
	path.checked = _pathRevision;
}

void CNeoVM::ExtendVerifiedPath() const
{
	// 조회 경로가 한 칸 오를 때 보존한 경로는 두 칸 오른다. 같은 줄기에서
	// 조회가 몇 칸 앞서 출발해도 전역까지 가지 않고 따라잡을 수 있다.
	// 두 칸은 한 번에 더 확인할 양일 뿐이며 검사할 수 있는 깊이에는 제한이 없다.
	for (int i = 0; i < 2 && _verifiedAncestor; ++i)
	{
		const auto& known = _globalPaths[_verifiedAncestor - 1];
		_verifiedAncestor = 0;
		if (!known.parent) break;
		const auto& parent = _globalPaths[known.parent - 1];
		if (parent.generation != known.parentGeneration || !parent.parentGeneration ||
			parent.checked == _pathRevision) break;
		parent.checked = _pathRevision;
		_verifiedAncestor = known.parent;
	}
}

bool CNeoVM::ValidateGlobalPath(std::uint32_t slot) const
{
	// 직접 전역이나 이번에 확인한 조상까지 올라간다. 해제된 부모의 슬롯은
	// 세대가 달라진다. 깊은 트리에서도 호출 스택이나 별도 작업 목록을 쓰지 않는다.
	std::uint32_t current = slot;
	std::uint32_t result = _pathRevision;
	while (current)
	{
		const auto& path = _globalPaths[current - 1];
		if (path.checked == _pathRevision) break;
		if (path.checked == _brokenPathRevision)
		{
			result = _brokenPathRevision;
			break;
		}
		if (_verifiedAncestor)
		{
			ExtendVerifiedPath();
			if (path.checked == _pathRevision) break;
		}
		if (path.parent && _globalPaths[path.parent - 1].generation != path.parentGeneration)
		{
			// 재사용된 부모 슬롯은 건드리지 않고 끊어진 링크를 가진 자식까지만 표시한다.
			result = _brokenPathRevision;
			path.checked = result;
			break;
		}
		current = path.parent;
	}
	// 성공과 실패 모두 같은 조상을 공유하는 다른 후보가 재사용한다.
	while (slot != current)
	{
		const auto& path = _globalPaths[slot - 1];
		path.checked = result;
		slot = path.parent;
	}
	return result == _pathRevision;
}

// 구조체를 통째로 대입하면 필드 쓰기 명령은 복사본이 전역에 연결되기 전에 끝난다.
// 고정 배치의 참조 필드만 확인한다. 목록 원소, 맵 항목, 중첩 구조체로 내려가지 않는다.
void CNeoVM::ObserveRecordFields(ListInfo& record, CycleAllocBase* container)
{
	for (int index : record._layout.record->cycleFields)
	{
		const auto item = record.At(index);
		if (!item->_int) continue;
		// 목록이나 맵의 행은 실제로 이어 줄 자식이 있을 때만 경로 슬롯을 배정한다.
		// 모든 참조 필드가 null인 행 수만큼 경로 표가 커지는 것을 막는다.
		if (container)
		{
			if (container == &record) return;
			if (!HasGlobalPath(record))
			{
				LinkGlobalChild(*container, &record, 0);
				if (!HasGlobalPath(record)) return;
			}
			container = nullptr;
		}
		ObserveGlobalChild(record, item.Data(), PolicyOfType(item.DeclaredType()), record.GlobalField(item.Data()));
	}
}

void CNeoVM::LinkGlobalChild(CycleAllocBase& parent, CycleChild target, unsigned field)
{
	// 유효한 경로를 다른 부모로 옮기는 경우는 새 부모가 직접 전역이거나 자식이
	// 말단일 때로 제한한다. 두 경우 모두 새 부모가 자식 아래에 있을 수 없다.
	auto& child = *target.object;
	if (!HasGlobalPath(parent) || !EnsureGlobalPathSlot(parent) || !EnsureGlobalPathSlot(child)) return;
	auto& path = _globalPaths[child._globalPathSlot - 1];
	path.parent = parent._globalPathSlot;
	auto& source = _globalPaths[path.parent - 1];
	source.wasParent = 1;
	path.parentGeneration = source.generation;
	ConfirmGlobalPath(path);
	target.flags->_globalParentField = field;
}

void CNeoVM::ForgetGlobalPath(CycleAllocBase& object)
{
	const auto slot = object._globalPathSlot;
	if (!slot) return;
	object._globalPathSlot = 0;
	--_activeGlobalPaths;
	auto& path = _globalPaths[slot - 1];
	// 부모 슬롯의 세대가 바뀌었다면 그때 이미 이 가지를 지나는 경로가 모두 끊겼다.
	// 안쪽 객체를 해제하면서 다시 무효화하면 살아 있는 조상의 검사 결과까지 잃는다.
	// 직접 전역은 부모가 없으므로 마지막 소유자를 잃을 때 기존처럼 자식 경로를 끊는다.
	if (path.wasParent && (!path.parent || _globalPaths[path.parent - 1].generation == path.parentGeneration))
	{
		_verifiedAncestor = 0;
		const auto previousRevision = _pathRevision;
		if (++_pathRevision == GlobalPath::Broken)
		{
			for (auto& entry : _globalPaths)
				if (entry.checked < GlobalPath::Broken) entry.checked = 0;
			_pathRevision = 1;
		}
		else if (path.parent)
		{
			// 기록한 경로에는 순환이 없으므로 자식을 떼어도 부모의 경로는 유효하다.
			auto& parent = _globalPaths[path.parent - 1];
			if (parent.checked == previousRevision)
			{
				parent.checked = _pathRevision;
				_verifiedAncestor = path.parent;
			}
		}
	}
	// 검사 결과를 유지한 경우에도 재사용할 슬롯의 부모 이력은 반드시 지운다.
	path.wasParent = 0;
	path.parentGeneration = 0;
	path.checked = 0;
	// 세대가 한 바퀴 돈 슬롯은 다시 배정하지 않는다.
	if (++path.generation)
	{
		path.parent = _freeGlobalPath;
		_freeGlobalPath = slot;
	}
}

void CNeoVM::TrimGlobalPaths()
{
	if (_globalPaths.empty() || _globalPaths.back().parentGeneration) return;
	// 살아 있는 객체의 번호는 바꾸지 않는다. 아직 재검사하지 않은 간선이
	// 가리키는 빈 슬롯도 남겨 두어 같은 번호로 새 슬롯이 생겨도 세대가 섞이지 않게 한다.
	size_t keep = 0;
	if (_activeGlobalPaths)
	{
		for (size_t i = 0; i < _globalPaths.size(); ++i)
		{
			const auto& path = _globalPaths[i];
			if (path.parentGeneration)
				keep = std::max(std::max(keep, i + 1), static_cast<size_t>(path.parent));
		}
	}
	if (keep == _globalPaths.size()) return;
	try { std::vector<GlobalPath>(_globalPaths.begin(), _globalPaths.begin() + keep).swap(_globalPaths); }
	catch (const std::bad_alloc&) { return; }

	// 남은 구간 안에서만 빈 슬롯을 다시 연결한다. 세대를 소진한 슬롯은 제외한다.
	_freeGlobalPath = 0;
	for (size_t i = keep; i; --i)
	{
		auto& path = _globalPaths[i - 1];
		if (path.parentGeneration || !path.generation) continue;
		path.parent = _freeGlobalPath;
		_freeGlobalPath = static_cast<std::uint32_t>(i);
	}
}

// 전역에서 도달하는 객체를 제외하면 그 객체에서 나온 간선은 외부 참조로 남는다.
bool CNeoVM::NeedsCycleScan(VAR_TYPE type, void* object) const
{
	switch (type)
	{
	case VAR_MAP: {
		const auto* map = static_cast<MapInfo*>(object);
		return !map->_layout.acyclic && NeedsCycleScan(map);
	}
	case VAR_LIST: {
		const auto* list = static_cast<ListInfo*>(object);
		return !list->_layout.acyclic && NeedsCycleScan(list);
	}
	case VAR_SET:       return static_cast<SetInfo*>(object)->_cycleState._mayContainContainerChild;
	case VAR_COROUTINE: return NeedsCycleScan(static_cast<CoroutineInfo*>(object));
	case VAR_ASYNC:     return NeedsCycleScan(static_cast<AsyncInfo*>(object));
	case VAR_CLOSURE:   return NeedsCycleScan(static_cast<ClosureInfo*>(object));
	default:             return false;
	}
}

static bool& GetCycleCollectingFlag(VAR_TYPE type, void* object)
{
	static bool invalid = false;
	switch (type)
	{
	case VAR_MAP:       return ((MapInfo*)object)->_cycleState._cycleCollecting;
	case VAR_LIST:      return ((ListInfo*)object)->_cycleState._cycleCollecting;
	case VAR_SET:       return ((SetInfo*)object)->_cycleState._cycleCollecting;
	case VAR_COROUTINE: return ((CoroutineInfo*)object)->_cycleState._cycleCollecting;
	case VAR_MODULE:    return ((CNeoVMWorker*)object)->_cycleState._cycleCollecting;
	case VAR_ASYNC:     return ((AsyncInfo*)object)->_cycleState._cycleCollecting;
	case VAR_CLOSURE:   return ((ClosureInfo*)object)->_cycleState._cycleCollecting;
	default:             return invalid;
	}
}

enum CycleColor : u8
{
	CYCLE_COLOR_NONE = 0,
	CYCLE_COLOR_GRAY = 1,
	CYCLE_COLOR_WHITE = 2,
	CYCLE_COLOR_BLACK = 3,
	CYCLE_COLOR_STATE_MASK = 0x3f,
	CYCLE_COLOR_RECHECK = 0x40,
	CYCLE_COLOR_NATIVE_ROOT = 0x80,
};

static u8& GetCycleColor(VAR_TYPE type, void* object)
{
	static u8 invalid = CYCLE_COLOR_NONE;
	switch (type)
	{
	case VAR_MAP:       return ((MapInfo*)object)->_cycleState._cycleColor;
	case VAR_LIST:      return ((ListInfo*)object)->_cycleState._cycleColor;
	case VAR_SET:       return ((SetInfo*)object)->_cycleState._cycleColor;
	case VAR_COROUTINE: return ((CoroutineInfo*)object)->_cycleState._cycleColor;
	case VAR_MODULE:    return ((CNeoVMWorker*)object)->_cycleState._cycleColor;
	case VAR_ASYNC:     return ((AsyncInfo*)object)->_cycleState._cycleColor;
	case VAR_CLOSURE:   return ((ClosureInfo*)object)->_cycleState._cycleColor;
	default:             return invalid;
	}
}

static int& GetCycleScratchRefCount(VAR_TYPE type, void* object)
{
	static int invalid = 0;
	switch (type)
	{
	case VAR_MAP:       return ((MapInfo*)object)->_cycleState._cycleScratchRefCount;
	case VAR_LIST:      return ((ListInfo*)object)->_cycleState._cycleScratchRefCount;
	case VAR_SET:       return ((SetInfo*)object)->_cycleState._cycleScratchRefCount;
	case VAR_COROUTINE: return ((CoroutineInfo*)object)->_cycleState._cycleScratchRefCount;
	case VAR_MODULE:    return ((CNeoVMWorker*)object)->_cycleState._cycleScratchRefCount;
	case VAR_ASYNC:     return ((AsyncInfo*)object)->_cycleState._cycleScratchRefCount;
	case VAR_CLOSURE:   return ((ClosureInfo*)object)->_cycleState._cycleScratchRefCount;
	default:             return invalid;
	}
}

static NEOS_FORCEINLINE u8 GetCycleColorState(VAR_TYPE type, void* object)
{
	return GetCycleColor(type, object) & CYCLE_COLOR_STATE_MASK;
}

static NEOS_FORCEINLINE void SetCycleColorState(VAR_TYPE type, void* object, u8 state)
{
	u8& color = GetCycleColor(type, object);
	color = (color & (CYCLE_COLOR_NATIVE_ROOT | CYCLE_COLOR_RECHECK)) | state;
}

// native root가 잡은 자식은 refcount 그래프 밖의 사용처를 하나 가진다. 따라서
// 수집 그래프에 native root의 자식을 전개하지 않아도, 그 자식이 다른 경로에서
// 발견되면 scratch RC가 양수로 남아 black 처리된다.
static NEOS_FORCEINLINE bool IsCycleNativeRoot(VAR_TYPE type, void* object)
{
	if (type == VAR_MODULE)
		return true;
	if (type == VAR_ASYNC)
	{
		const AsyncInfo* p = static_cast<AsyncInfo*>(object);
		// 완료 상태는 wait() 재호출에도 유지한다. 큐 소유권이 끝나면 네이티브 루트도 해제한다.
		return p->_state != ASYNC_READY && p->_LockReferance.GetType() == VAR_ASYNC;
	}
	return type == VAR_COROUTINE
		&& (GetCycleColor(type, object) & CYCLE_COLOR_NATIVE_ROOT) != 0;
}

static int& GetContainerRefCountRef(VAR_TYPE type, void* object)
{
	static int invalid = 0;
	switch (type)
	{
	case VAR_MAP:       return ((MapInfo*)object)->_refCount;
	case VAR_LIST:      return ((ListInfo*)object)->_refCount;
	case VAR_SET:       return ((SetInfo*)object)->_refCount;
	case VAR_COROUTINE: return ((CoroutineInfo*)object)->_refCount;
	case VAR_MODULE:    return ((CNeoVMWorker*)object)->_refCount;
	case VAR_ASYNC:     return ((AsyncInfo*)object)->_refCount;
	case VAR_CLOSURE:   return ((ClosureInfo*)object)->_refCount;
	default:             return invalid;
	}
}

static int GetContainerRefCount(VAR_TYPE type, void* object)
{
	return GetContainerRefCountRef(type, object);
}

static BoundaryValue MakeContainerVar(VAR_TYPE type, void* object)
{
	BoundaryValue value(type);
	switch (type)
	{
	case VAR_MAP:       value._tbl = (MapInfo*)object; break;
	case VAR_LIST:      value._lst = (ListInfo*)object; break;
	case VAR_SET:       value._set = (SetInfo*)object; break;
	case VAR_COROUTINE: value._cor = (CoroutineInfo*)object; break;
	case VAR_MODULE:    value._module = (CNeoVMWorker*)object; break;
	case VAR_ASYNC:     value._async = (AsyncInfo*)object; break;
	case VAR_CLOSURE:   value._closure = (ClosureInfo*)object; break;
	default: break;
	}
	return value;
}

// 후보 링크를 파괴 스택으로 넘겨 해제 중에는 스택 확장 할당이 필요 없다.
template<typename T>
static void LinkDestroy(T* p, const BoundaryValue& next)
{
	p->_cycleState._destroyNext = GetContainerObject(next);
	p->_cycleState._destroyNextType = next.GetType();
}

template<typename T>
static bool PushDestroy(T* p, const BoundaryValue& head)
{
	auto& state = p->_cycleState;
	if (state._destroying) return false;
	assert(!state.IsQueued(p));
	state._destroying = true;
	LinkDestroy(p, head);
	return true;
}

template<typename T>
static BoundaryValue PopDestroy(T* p)
{
	auto& state = p->_cycleState;
	BoundaryValue next = MakeContainerVar(state._destroyNextType, state._destroyNext);
	state._cycleNext = nullptr;
	state._cycleScratchRefCount = 0;
	state._destroying = false;
	return next;
}

struct VMFlagScope
{
	bool& flag;
	explicit VMFlagScope(bool& f) : flag(f) { flag = true; }
	~VMFlagScope() { flag = false; }
};

static BoundaryValue TakeDestroyHead(BoundaryValue& head)
{
	BoundaryValue next = head;
	switch (next.GetType())
	{
	case VAR_MAP:       head = PopDestroy(next._tbl); break;
	case VAR_LIST:      head = PopDestroy(next._lst); break;
	case VAR_SET:       head = PopDestroy(next._set); break;
	case VAR_COROUTINE: head = PopDestroy(next._cor); break;
	case VAR_MODULE:    head = PopDestroy((CNeoVMWorker*)next._module); break;
	case VAR_ASYNC:     head = PopDestroy(next._async); break;
	case VAR_CLOSURE:   head = PopDestroy(next._closure); break;
	default: assert(false); break;
	}
	return next;
}

void CNeoVM::DestroyOne(BoundaryValue next)
{
	++_collectionStats.destroyed;
	switch (next.GetType())
	{
	case VAR_MAP:       FreeTable(next._tbl); break;
	case VAR_LIST:      FreeList(next._lst); break;
	case VAR_SET:       FreeSet(next._set); break;
	case VAR_COROUTINE: FreeCoroutine(&next); break;
	case VAR_MODULE:    FreeWorker((CNeoVMWorker*)next._module); break;
	case VAR_ASYNC:     FreeAsync(&next); break;
	case VAR_CLOSURE:   FreeClosure(next._closure); break;
	default: assert(false); return;
	}
}

// 큐에서 꺼내도 분할 해제가 끝날 때까지 같은 종류의 대기 수에 포함한다.
static NeoCore::ObjectCounts& DeferredCounts(NeoCore::ObjectStats& stats, const BoundaryValue& value)
{
	switch (value.GetType())
	{
	case VAR_MAP:     return stats.maps;
	case VAR_LIST:    return ListCounts(stats, value._lst);
	case VAR_SET:     return stats.sets;
	case VAR_CLOSURE: return stats.closures;
	default: assert(false); return stats.lists;
	}
}

// 등록 시점의 예상 작업량과 실제 해제 루프가 같은 슬롯 수를 사용해야 한다.
static size_t ReleaseSlots(const BoundaryValue& owner)
{
	switch (owner.GetType())
	{
	case VAR_MAP: return owner._tbl->_itemCount ? owner._tbl->_BucketCapa : 0;
	case VAR_LIST:
	{
		const ListInfo* list = owner._lst;
		const RecordLayout* record = list->_layout.record.get();
		return record ? record->owned.size() : list->PlainElements() ? 0 : list->_itemCount;
	}
	case VAR_SET: return owner._set->_itemCount ? owner._set->_BucketCapa : 0;
	case VAR_CLOSURE: return owner._closure->CaptureCount();
	default: assert(false); return 0;
	}
}

void CNeoVM::QueueContainerForDestroy(const BoundaryValue& value)
{
	// 소유 참조가 없는 구조체는 자식 해제나 순환 탐색이 필요 없다. 외부 버킷을 쓰더라도
	// 기존 동기 파괴 경로에서 반환한다. 이미 파괴 중이면 같은 호출의 스택에서 처리한다.
	// 워커, 코루틴, 비동기 객체도 외부 수명 전환과 맞물리므로 지연하지 않는다.
	const VAR_TYPE type = value.GetType();
	const bool defer = !_isTearingDown && (_deferDestruction || Sweeping()) &&
		(type == VAR_MAP || (type == VAR_LIST && !value._lst->_plainRecord) ||
		 type == VAR_SET || type == VAR_CLOSURE);
	if (_bDrainingDestroyQueue || defer)
	{
		const BoundaryValue head = defer ? BoundaryValue() : _destroyHead;
		CancelCycleCandidate(value.GetType(), GetContainerObject(value));
		bool pushed = false;
		switch (value.GetType())
		{
		case VAR_MAP:       pushed = PushDestroy(value._tbl, head); break;
		case VAR_LIST:      pushed = PushDestroy(value._lst, head); break;
		case VAR_SET:       pushed = PushDestroy(value._set, head); break;
		case VAR_COROUTINE: pushed = PushDestroy(value._cor, head); break;
		case VAR_MODULE:    pushed = PushDestroy((CNeoVMWorker*)value._module, head); break;
		case VAR_ASYNC:     pushed = PushDestroy(value._async, head); break;
		case VAR_CLOSURE:   pushed = PushDestroy(value._closure, head); break;
		default: return;
		}
		// 후보를 먼저 분리해야 같은 링크를 다음 파괴 대상에 안전하게 쓸 수 있다.
		if (!pushed) return;
		if (!defer)
		{
			_destroyHead = value;
			return;
		}
		// 새 노드의 다음 링크는 비어 있다. 이전 꼬리가 가리키는 타입만 선택한다.
		switch (_deferredTail.GetType())
		{
		case VAR_NONE:    _deferredHead = value; break;
		case VAR_MAP:     LinkDestroy(_deferredTail._tbl, value); break;
		case VAR_LIST:    LinkDestroy(_deferredTail._lst, value); break;
		case VAR_SET:     LinkDestroy(_deferredTail._set, value); break;
		case VAR_CLOSURE: LinkDestroy(_deferredTail._closure, value); break;
		default: assert(false); return;
		}
		_deferredTail = value;
		_pendingUnits += 1ULL + ReleaseSlots(value);
		++_collectionStats.pendingDestruction;
		++DeferredCounts(_objectStats, value).pendingDestruction;
		return;
	}
	VMFlagScope draining(_bDrainingDestroyQueue);
	BoundaryValue next = value;
	for (;;)
	{
		DestroyOne(next);
		if (_destroyHead.GetType() == VAR_NONE) break;
		next = TakeDestroyHead(_destroyHead);
	}
}

// Cycle collector의 gray/black 단계에서만 쓴다. 그래프를 별도 노드/children
// 벡터로 복제하지 않고 실제 컨테이너의 소유 간선을 직접 방문한다.
template<typename Visitor>
void CNeoVM::VisitCycleContainerChildren(BoundaryValue source, size_t& work, Visitor visitor)
{
	// 도중에 벡터가 커져도 작업 객체의 주소는 보관하지 않는다.
	const size_t first = _pass.slot;
	auto take = [&](size_t count)
	{
		assert(first <= count);
		const size_t n = std::min(work, count - first);
		work -= n;
		_collectionStats.slots += n;
		_pass.slot = first + n < count ? first + n : 0;
		return first + n;
	};
	auto visitSlot = [&](ValueRef slot)
	{
		if (slot.IsContainerType())
		{
			BoundaryValue value(slot);
			visitor(value.GetType(), GetContainerObject(value));
		}
	};
	switch (source.GetType())
	{
	case VAR_MAP:
	{
		MapInfo* map = source._tbl;
		if (!map->_itemCount) break;
		const bool keys = ValueRef::MayStoreContainer(map->_layout.key);
		const bool values = ValueRef::MayStoreContainer(map->_layout.value);
		if (!keys && !values) break;
		const size_t end = take(map->_BucketCapa);
		for (size_t i = first; i < end; ++i)
		{
			MapNode& node = map->_Bucket[i];
			if (IsMapNodeUsed(node) && node.data)
			{
				if (keys) visitSlot(map->Key(node.data));
				if (values) visitSlot(map->Value(node.data));
			}
		}
		break;
	}
	case VAR_LIST:
	{
		ListInfo* list = source._lst;
		const auto* record = list->_layout.record.get();
		const size_t end = take(record ? record->cycleFields.size() : list->_itemCount);
		if (record)
		{
			for (size_t i = first; i < end; ++i) visitSlot(list->At(record->cycleFields[i]));
		}
		else if (list->_layout.element == VAR_LIST)
		{
			// 구조체 목록과 중첩 목록의 원소는 태그 없는 리스트 포인터다.
			for (size_t i = first; i < end; ++i)
				if (ListInfo* child = list->DataAt(static_cast<int>(i))->_lst) visitor(VAR_LIST, child);
		}
		else if (ValueRef::MayStoreContainer(list->_layout.element))
			for (size_t i = first; i < end; ++i) visitSlot(list->At(static_cast<int>(i)));
		break;
	}
	case VAR_SET:
	{
		SetInfo* set = source._set;
		if (!set->_itemCount || !ValueRef::MayStoreContainer(set->_element)) break;
		const size_t end = take(set->_BucketCapa);
		for (size_t i = first; i < end; ++i)
		{
			SetNode& node = set->_Bucket[i];
			if (IsSetNodeUsed(node) && node.data) visitSlot(set->Key(node.data));
		}
		break;
	}
	case VAR_COROUTINE:
	{
		CoroutineInfo* coroutine = source._cor;
		// 네이티브 그래프는 끝까지 읽되 다음 루트를 고를 때 이 슬롯도 예산에 반영한다.
		const size_t slots = 2 + coroutine->m_sClosureCallStack.size();
		_collectionStats.slots += slots;
		work -= slots;
		ForEachContextFrameSlot(coroutine, [&](VarInfo* slot, StoragePolicy policy)
		{
			++_collectionStats.slots;
			--work;
			BoundaryValue value(ValueRef(slot, OwnedStorageType(policy)));
			if (value.IsContainerType()) visitor(value.GetType(), GetContainerObject(value));
		});
		BoundaryValue function = coroutine->_function;
		if (function.IsContainerType()) visitor(function.GetType(), GetContainerObject(function));
		if (coroutine->_activeClosure) visitor(VAR_CLOSURE, coroutine->_activeClosure);
		for (int i = 0; i < (int)coroutine->m_sClosureCallStack.size(); ++i)
		{
			const SClosureCallState& state = coroutine->m_sClosureCallStack[i];
			if (state._closure) visitor(VAR_CLOSURE, state._closure);
		}
		break;
	}
	case VAR_MODULE:
	{
		CNeoVMWorker* worker = (CNeoVMWorker*)source._module;
		for (const OwnedCell& owned : worker->_pProgram->globalOwned)
        {
            BoundaryValue value(ValueRef(worker->ConstantOrigin() + owned.offset, OwnedStorageType(owned.policy)));
			if (value.IsContainerType()) visitor(value.GetType(), GetContainerObject(value));
		}
		break;
	}
	case VAR_ASYNC:
	{
		_collectionStats.slots += 2;
		work -= 2;
		BoundaryValue value = source._async->_LockReferance;
		if (value.IsContainerType()) visitor(value.GetType(), GetContainerObject(value));
		value = source._async->_callback;
		if (value.IsContainerType()) visitor(value.GetType(), GetContainerObject(value));
		break;
	}
	case VAR_CLOSURE:
	{
		const size_t end = take(source._closure->CaptureCount());
		for (size_t i = first; i < end; ++i)
        {
            BoundaryValue value(source._closure->OwnedCapture(i));
            if (value.IsContainerType()) visitor(value.GetType(), GetContainerObject(value));
        }
		break;
	}
	default:
		break;
	}
}

void CNeoVM::QueueContainerForCycleCheck(const BoundaryValue& source, ReleaseSource from)
{
	// VM 소멸은 참조 그래프의 생존성을 판단하는 단계가 아니다. 아래의 live
	// registry 강제 해제가 최종 소유자이므로, 정리 중 새 약한 티켓을 만들면
	// 이를 다시 꺼내 delete할 기회가 없어 누수가 된다.
	if (_isTearingDown)
		return;

	BoundaryValue value = source;
	if (value.IsContainerType() == false)
		return;

	void* object = GetContainerObject(value);
	if (object == nullptr)
		return;

	const VAR_TYPE type = value.GetType();
	// 이번에 이미 죽은 것으로 판정한 그룹 안의 간선은 끊는 동안 보유 참조가
	// 남아 있다. 이 감소로 다시 후보를 만들면 다음 프레임에 죽은 객체를 방문한다.
	if (Sweeping() && GetCycleCollectingFlag(type, object)) return;
	// 첫 탐색 중에는 아직 방문하지 않은 객체도 표시한다. 전역 경로를 믿고 건너뛴 간선은
	// 집계에 없으므로, 그 경로가 끊긴 뒤 방문하면 죽은 순환이 살아 있는 것처럼 보인다.
	if (!_isCollectingCycles && _pass.phase != CyclePass::Idle && !Sweeping() &&
		(GetCycleColorState(type, object) || _pass.phase == CyclePass::Gray))
	{
		// 실행 슬롯은 분할 탐색이 센 내부 간선이 아니다. 출처를 모르는 감소도
		// 아직 센 간선이 없다면 이전 집계는 유효하다. 마지막 해제는 별도로 취소한다.
		const int incoming = GetCycleColorState(type, object) ? GetCycleScratchRefCount(type, object) : 0;
		if (incoming && from != ReleaseSource::WorkerSlot)
			AbortCyclePass();
		else
			// 방문 후 추가된 간선은 집계에 없을 수 있다. 생존 판정 뒤에도 다음 검사 후보로 남긴다.
			GetCycleColor(type, object) |= CYCLE_COLOR_RECHECK;
	}
	// Module은 VM worker registry가 raw 포인터로 수명 전체를 소유한다. 순환
	// 수집기가 회수할 대상이 아니며, FreeWorker가 유일한 정리 경로다.
	if (type == VAR_MODULE)
		return;
	if (!NeedsCycleScan(type, object))
		return;
	bool appended = false;
	switch (type)
	{
	case VAR_MAP:       appended = CycleList_Append(_sCycleMapHead, _sCycleMapTail, (MapInfo*)object); break;
	case VAR_LIST:      appended = CycleList_Append(_sCycleListHead, _sCycleListTail, (ListInfo*)object); break;
	case VAR_SET:       appended = CycleList_Append(_sCycleSetHead, _sCycleSetTail, (SetInfo*)object); break;
	case VAR_COROUTINE: appended = CycleList_Append(_sCycleCoroutineHead, _sCycleCoroutineTail, (CoroutineInfo*)object); break;
	case VAR_ASYNC:     appended = CycleList_Append(_sCycleAsyncHead, _sCycleAsyncTail, (AsyncInfo*)object); break;
	case VAR_CLOSURE:   appended = CycleList_Append(_sCycleClosureHead, _sCycleClosureTail, (ClosureInfo*)object); break;
	default:             break;
	}
	if (appended)
		++_cycleCandidateCount;
}

void CNeoVM::CancelCycleCandidate(VAR_TYPE type, void* object)
{
	if (object == nullptr)
		return;

	if (!_isCollectingCycles && _pass.phase != CyclePass::Idle && !Sweeping() && GetCycleColorState(type, object))
		AbortCyclePass();
	bool removed = false;
	switch (type)
	{
	case VAR_MAP:       removed = CycleList_Remove(_sCycleMapHead, _sCycleMapTail, (MapInfo*)object); break;
	case VAR_LIST:      removed = CycleList_Remove(_sCycleListHead, _sCycleListTail, (ListInfo*)object); break;
	case VAR_SET:       removed = CycleList_Remove(_sCycleSetHead, _sCycleSetTail, (SetInfo*)object); break;
	case VAR_COROUTINE: removed = CycleList_Remove(_sCycleCoroutineHead, _sCycleCoroutineTail, (CoroutineInfo*)object); break;
	case VAR_MODULE:    removed = CycleList_Remove(_sCycleModuleHead, _sCycleModuleTail, (CNeoVMWorker*)object); break;
	case VAR_ASYNC:     removed = CycleList_Remove(_sCycleAsyncHead, _sCycleAsyncTail, (AsyncInfo*)object); break;
	case VAR_CLOSURE:   removed = CycleList_Remove(_sCycleClosureHead, _sCycleClosureTail, (ClosureInfo*)object); break;
	default:             break;
	}
	if (removed && _cycleCandidateCount != 0)
		--_cycleCandidateCount;
}

// 작은 묶음으로 재시도할 때도 처음 꺼냈던 타입부터 순회한다.
enum { CycleMap, CycleList, CycleSet, CycleModule, CycleClosure, CycleQueueCount };

bool CNeoVM::PopCycleCandidate(VAR_TYPE& type, void*& object, CycleRoots roots)
{
	if (!_cycleCandidateCount) return false;

	// 일반 후보를 모으다가 코루틴이나 요청 때문에 중단하지 않는다. 두 그룹의
	// 순서를 따로 기억해야 작업량이 한 단위여도 특정 타입이 계속 밀리지 않는다.
	if (roots != CycleRoots::Native)
	{
		for (int checked = 0; checked < CycleQueueCount; ++checked)
		{
			const int queue = _cycleQueueRoundRobin;
			_cycleQueueRoundRobin = (queue + 1) % CycleQueueCount;
			switch (queue)
			{
			case CycleMap:     type = VAR_MAP; object = CycleList_PopFront(_sCycleMapHead, _sCycleMapTail); break;
			case CycleList:    type = VAR_LIST; object = CycleList_PopFront(_sCycleListHead, _sCycleListTail); break;
			case CycleSet:     type = VAR_SET; object = CycleList_PopFront(_sCycleSetHead, _sCycleSetTail); break;
			case CycleModule:  type = VAR_MODULE; object = CycleList_PopFront(_sCycleModuleHead, _sCycleModuleTail); break;
			case CycleClosure: type = VAR_CLOSURE; object = CycleList_PopFront(_sCycleClosureHead, _sCycleClosureTail); break;
			}
			if (object) { --_cycleCandidateCount; return true; }
		}
	}
	if (roots == CycleRoots::Ordinary) return false;
	if (_sCycleCoroutineHead && (!_preferAsyncRoot || !_sCycleAsyncHead))
	{
		type = VAR_COROUTINE;
		object = CycleList_PopFront(_sCycleCoroutineHead, _sCycleCoroutineTail);
		_preferAsyncRoot = true;
	}
	else if (_sCycleAsyncHead)
	{
		type = VAR_ASYNC;
		object = CycleList_PopFront(_sCycleAsyncHead, _sCycleAsyncTail);
		_preferAsyncRoot = false;
	}
	else return false;
	--_cycleCandidateCount;
	return true;
}

void CNeoVM::ClearCycleCandidates()
{
	VAR_TYPE type = VAR_NONE;
	void* object = nullptr;
	while (PopCycleCandidate(type, object, CycleRoots::All))
	{
	}
}

void CNeoVM::CycleWorkList::Grow()
{
	const size_t next = capacity + capacity / 2;
	if (next > SIZE_MAX / sizeof(BoundaryValue)) throw std::bad_alloc();
	EnsureMemoryHeadroom(next * sizeof(BoundaryValue));
	std::unique_ptr<BoundaryValue[]> storage(new BoundaryValue[next]);
	// 목록은 약한 참조와 회수 대상의 임시 기록만 옮긴다. 참조 수를 바꾸지 않는다.
	std::copy_n(begin(), count, storage.get());
	heap.swap(storage);
	capacity = next;
}
// 멈춘 탐색은 약한 포인터만 가진다. 집계한 간선이 사라지거나 객체가 해제되기
// 전에 취소하여 풀 재사용과 이전 내부 간선 수가 다음 호출에 섞이지 않게 한다.
void CNeoVM::AbortCyclePass(bool retrySmaller, const BoundaryValue* popped)
{
	const size_t roots = _pass.roots;
	_pass = CyclePass();
	++_collectionStats.restarts;
	for (const auto& value : _cycleWorkList)
	{
		void* p = GetContainerObject(value);
		GetCycleColor(value.GetType(), p) = CYCLE_COLOR_NONE;
		GetCycleScratchRefCount(value.GetType(), p) = 0;
	}
	if (retrySmaller)
	{
		// 뒤에 붙이면 매번 같은 루트들이 실패한 묶음에만 들어갈 수 있다.
		// 마지막에 꺼냈으나 아직 목록에 넣지 못한 루트부터 역순으로 복원한다.
		auto restore = [&](const BoundaryValue& value)
		{
			const auto type = value.GetType();
			if (!NeedsCycleScan(type, GetContainerObject(value))) return;
			bool added;
			switch (type)
			{
			case VAR_MAP:
				_cycleQueueRoundRobin = CycleMap;
				added = CycleList_RestoreFront(_sCycleMapHead, _sCycleMapTail, value._tbl);
				break;
			case VAR_LIST:
				_cycleQueueRoundRobin = CycleList;
				added = CycleList_RestoreFront(_sCycleListHead, _sCycleListTail, value._lst);
				break;
			case VAR_SET:
				_cycleQueueRoundRobin = CycleSet;
				added = CycleList_RestoreFront(_sCycleSetHead, _sCycleSetTail, value._set);
				break;
			case VAR_COROUTINE:
				_preferAsyncRoot = false;
				added = CycleList_RestoreFront(_sCycleCoroutineHead, _sCycleCoroutineTail, value._cor);
				break;
			case VAR_ASYNC:
				_preferAsyncRoot = true;
				added = CycleList_RestoreFront(_sCycleAsyncHead, _sCycleAsyncTail, value._async);
				break;
			case VAR_CLOSURE:
				_cycleQueueRoundRobin = CycleClosure;
				added = CycleList_RestoreFront(_sCycleClosureHead, _sCycleClosureTail, value._closure);
				break;
			default: return;
			}
			if (added) ++_cycleCandidateCount;
		};
		if (popped) restore(*popped);
		for (size_t i = roots; i; --i) restore(_cycleWorkList[i - 1]);
	}
	else
	{
		// 단일 루트도 공간이 부족하거나 탐색 자체가 무효화되면 다른 후보에 차례를 넘긴다.
		for (size_t i = 0; i < roots; ++i) QueueContainerForCycleCheck(_cycleWorkList[i]);
		if (popped) QueueContainerForCycleCheck(*popped);
	}
	_cycleWorkList.clear();
}

static u32 TraversalVersion(const BoundaryValue& value)
{
	switch (value.GetType())
	{
	case VAR_MAP:  return value._tbl->_mutationVersion;
	case VAR_LIST: return value._lst->_mutationVersion;
	case VAR_SET:  return value._set->_mutationVersion;
	default: return 0;
	}
}

int CNeoVM::CollectUnreachableCycleCandidates(size_t rootBudget, size_t& work, CycleRoots roots)
{
	// 버킷 재배치나 정렬로 중단 지점이 무효화되면 처음부터 다시 센다.
	if (_pass.entered && TraversalVersion(_cycleWorkList[_pass.cursor]) != _pass.version)
		AbortCyclePass();
	auto isActiveCoroutine = [this](const CoroutineInfo* coroutine) -> bool
	{
		// Reset이나 인스턴스 해제 후에도 순환 참조로 코루틴만 남을 수 있다.
		const auto owner = _sVMWorkers.find(coroutine->_ownerWorkerId);
		if (owner == _sVMWorkers.end()) return false;
		const CNeoVMWorker* worker = owner->second;
		if (worker->m_pCur == coroutine || worker->m_pMainCtx == coroutine ||
			worker->m_pRegisterActive == coroutine)
			return true;
		for (const CoroutineInfo* parent : worker->m_sCoroutines)
			if (parent == coroutine) return true;
		return false;
	};
retry_batch:
	bool activeCoroutineRootsMarked = false;
	auto setActiveCoroutineNativeRoot = [this](bool enabled)
	{
		auto setRoot = [enabled](CoroutineInfo* coroutine)
		{
			if (coroutine == nullptr)
				return;
			u8& color = GetCycleColor(VAR_COROUTINE, coroutine);
			if (enabled)
				color |= CYCLE_COLOR_NATIVE_ROOT;
			else
				color = (u8)(color & ~CYCLE_COLOR_NATIVE_ROOT);
		};

		for (const auto& pair : _sVMWorkers)
		{
			CNeoVMWorker* worker = pair.second;
			setRoot(worker->m_pMainCtx);
			setRoot(worker->m_pCur);
			setRoot(worker->m_pRegisterActive);
			for (CoroutineInfo* scheduled : worker->m_sCoroutines)
				setRoot(scheduled);
		}
	};

	// Gray 단계는 후보 루트 전체의 closure를 한 번만 만든다. color가 NONE인
	// 객체만 worklist에 넣으므로 타입+포인터 side table이 필요 없다.
	auto markGray = [&](VAR_TYPE type, void* object)
	{
		if (object == nullptr || GetCycleColorState(type, object) != CYCLE_COLOR_NONE)
			return;
		// 먼저 등록해야 아래에서 표시한 비트를 정상 종료와 AbortCyclePass 모두 지운다.
		_cycleWorkList.push_back(MakeContainerVar(type, object));
		if (type == VAR_COROUTINE && !activeCoroutineRootsMarked)
		{
			if (roots == CycleRoots::Native)
			{
				// 프레임 수집은 후보를 하나씩 처리하므로 해당 코루틴의 소유 워커만 확인한다.
				if (isActiveCoroutine(static_cast<CoroutineInfo*>(object)))
					GetCycleColor(type, object) |= CYCLE_COLOR_NATIVE_ROOT;
			}
			else
			{
				// 강제 수집은 모든 후보를 묶어 처리하므로 기존처럼 한 번에 표시한다.
				setActiveCoroutineNativeRoot(true);
				activeCoroutineRootsMarked = true;
			}
		}
		SetCycleColorState(type, object, CYCLE_COLOR_GRAY);
		GetCycleScratchRefCount(type, object) = 0;
	};

	// 분할 탐색은 네이티브 객체에서 멈춘다. 그 객체가 루트인 탐색만 동기 실행한다.
	const bool sliced = roots == CycleRoots::Ordinary;
	int processed = 0;
	size_t touchedCount = 0, whiteBegin = 0, whiteEnd = 0;
	BoundaryValue popped;
	auto rollback = [&](bool retrySmaller)
	{
		if (activeCoroutineRootsMarked) setActiveCoroutineNativeRoot(false);
		AbortCyclePass(retrySmaller, popped.IsContainerType() ? std::addressof(popped) : nullptr);
	};
	try
	{
		if (_pass.phase == CyclePass::Idle)
		{
			_cycleWorkList.clear();
			_pass.phase = CyclePass::Gray;
			while (_cycleCandidateCount && static_cast<size_t>(processed) < rootBudget && work)
			{
				VAR_TYPE type = VAR_NONE;
				void* object = nullptr;
				if (!PopCycleCandidate(type, object, roots)) break;
				++processed;
				--work;
				// 후보 등록 뒤 전역이 소유할 수도 있다. 건너뛴 후보는 취소 시 복원할 루트가 아니다.
				if (!NeedsCycleScan(type, object)) continue;
				popped = MakeContainerVar(type, object);
				markGray(type, object);
				popped.ClearType();
				++_pass.roots;
			}
		}

		// 첫 탐색은 내부 참조 수를 세고 두 번째는 외부에서 닿는 객체를 표시한다.
		// 두 탐색이 같은 필드 선택 규칙과 슬롯 커서를 써야 선별된 간선을 잃지 않는다.
		// entered는 객체 방문만으로 예산을 다 쓴 경우에도 다음에 첫 슬롯부터 읽게 한다.
		auto walk = [&](bool gray) -> bool
		{
			while (_pass.cursor < _cycleWorkList.size())
			{
				BoundaryValue source = _cycleWorkList[_pass.cursor];
				if (!_pass.entered)
				{
					if (!work) return false;
					--work;
					if (gray) ++_collectionStats.objects;
					if (IsCycleNativeRoot(source.GetType(), GetContainerObject(source)))
					{
						++_pass.cursor;
						continue;
					}
					_pass.entered = true;
					_pass.version = TraversalVersion(source);
				}
				if (!work) return false;
				VisitCycleContainerChildren(source, work, [&](VAR_TYPE type, void* object)
				{
					if (!object) return;
					if (gray)
					{
						// 분할 탐색 도중 전역에 대입된 기존 회색 객체는 이미 센 간선을 유지한다.
						const bool unseen = GetCycleColorState(type, object) == CYCLE_COLOR_NONE;
						if (unseen && !NeedsCycleScan(type, object)) return;
						if (sliced && (type == VAR_COROUTINE || type == VAR_ASYNC))
						{
							// 이 객체에서 돌아오는 간선은 외부 참조로 남겨 둔다. 양쪽을
							// 잇는 순환은 이 객체를 루트로 다시 검사할 때 함께 회수한다.
							QueueContainerForCycleCheck(MakeContainerVar(type, object));
							return;
						}
						if (unseen) markGray(type, object);
						// 한 객체를 여러 번 가리키면 간선 수만큼 센다.
						++GetCycleScratchRefCount(type, object);
					}
					else if (GetCycleColorState(type, object) == CYCLE_COLOR_GRAY)
					{
						SetCycleColorState(type, object, CYCLE_COLOR_BLACK);
						_cycleWorkList.push_back(MakeContainerVar(type, object));
					}
				});
				if (_pass.slot)
				{
					_pass.version = TraversalVersion(source);
					if (!work) return false;
					continue;
				}
				_pass.entered = false;
				++_pass.cursor;
			}
			return true;
		};

		if (_pass.phase == CyclePass::Gray)
		{
			if (!walk(true)) return processed;
			_pass.touched = _cycleWorkList.size();
			_pass.cursor = 0;
			_pass.phase = CyclePass::Seeds;
		}
		touchedCount = _pass.touched;
		if (_pass.phase == CyclePass::Seeds)
		{
			while (_pass.cursor < touchedCount)
			{
				if (!work) return processed;
				--work;
				BoundaryValue value = _cycleWorkList[_pass.cursor++];
				const VAR_TYPE type = value.GetType();
				void* object = GetContainerObject(value);
				if (IsCycleNativeRoot(type, object) ||
					GetCycleScratchRefCount(type, object) != GetContainerRefCount(type, object))
				{
					SetCycleColorState(type, object, CYCLE_COLOR_BLACK);
					_cycleWorkList.push_back(value);
				}
			}
			_pass.phase = CyclePass::Black;
		}
		if (!walk(false)) return processed;

		// 마지막 판정과 보유는 한 호출에서 한다. 중단 중 외부 참조가 늘었으면
		// 실제 참조 수가 내부 간선 수와 달라지므로 판정을 폐기한다.
		whiteBegin = _cycleWorkList.size();
		for (size_t i = 0; i < touchedCount; ++i)
		{
			BoundaryValue value = _cycleWorkList[i];
			const VAR_TYPE type = value.GetType();
			void* object = GetContainerObject(value);
			if (GetCycleColorState(type, object) != CYCLE_COLOR_GRAY) continue;
			if (GetCycleScratchRefCount(type, object) != GetContainerRefCount(type, object))
			{
				if (activeCoroutineRootsMarked) setActiveCoroutineNativeRoot(false);
				AbortCyclePass();
				return processed;
			}
			SetCycleColorState(type, object, CYCLE_COLOR_WHITE);
			_cycleWorkList.push_back(value);
		}
		whiteEnd = _cycleWorkList.size();
	}
	catch (const std::bad_alloc&)
	{
		// 중단된 탐색은 현재 큐가 비었어도 이미 선택한 루트가 있다.
		const size_t attempted = _pass.roots + (popped.IsContainerType() ? 1 : 0);
		rollback(attempted > 1);
		// 단일 연결 그래프를 더 나눌 수 없으면 불완전한 상태로 회수하지 않는다.
		if (attempted <= 1) throw;
		// 분류 도중에는 작업 목록만 확장한다. 이미 소비한 작업량은 돌려주지 않는다.
		rootBudget = std::min(attempted / 2, _cycleWorkList.capacity / 2);
		_graphPolicy.retryLimit = rootBudget;
		_graphPolicy.retryBatches = 16;
		if (work) goto retry_batch;
		return 0;
	}
	catch (...)
	{
		rollback(false);
		throw;
	}

	// 여러 프레임에 걸친 탐색도 분류가 끝날 때 한 번만 센다. 네이티브 단독 탐색은
	// 메모리 여유와 관계없이 루트를 하나씩 꺼내므로 작은 묶음의 복구 횟수에서 뺀다.
	if (_graphPolicy.retryBatches && _pass.roots && roots != CycleRoots::Native)
		--_graphPolicy.retryBatches;
	_pass = CyclePass();
	_collectionStats.unreachable += whiteEnd - whiteBegin;
	// White 전체를 먼저 hold한다. 이 뒤에 내부 간선을 지우는 동안에는 어느 white도
	// pool로 반납되지 않는다.
	for (size_t i = whiteBegin; i < whiteEnd; ++i)
	{
		BoundaryValue value = _cycleWorkList[i];
		void* object = GetContainerObject(value);
		CancelCycleCandidate(value.GetType(), object);
		GetCycleCollectingFlag(value.GetType(), object) = true;
		++GetContainerRefCountRef(value.GetType(), object);
	}

	// 이후 release 과정에서 black 객체가 먼저 죽을 수 있으므로, 살아 있는 모든
	// touched 객체의 임시 상태를 hold를 푸는 것보다 먼저 지운다.
	if (activeCoroutineRootsMarked)
		setActiveCoroutineNativeRoot(false);
	for (size_t i = 0; i < touchedCount; ++i)
	{
		BoundaryValue value = _cycleWorkList[i];
		void* object = GetContainerObject(value);
		// 전개를 끝낸 생존 객체는 다음 감소 때 다시 등록한다. 네이티브 루트는
		// 소유권 전환이 별도이므로 기존 큐를 유지한다. white 간선 해제보다 먼저 처리한다.
		const VAR_TYPE type = value.GetType();
		if (type != VAR_COROUTINE && type != VAR_ASYNC &&
			!(GetCycleColor(type, object) & CYCLE_COLOR_RECHECK) && GetCycleColorState(type, object) == CYCLE_COLOR_BLACK)
			CancelCycleCandidate(type, object);
		GetCycleColor(value.GetType(), object) = CYCLE_COLOR_NONE;
		GetCycleScratchRefCount(value.GetType(), object) = 0;
	}

	if (whiteBegin != whiteEnd)
	{
		_pass.phase = CyclePass::Edges;
		_pass.cursor = whiteBegin;
		_pass.whiteBegin = whiteBegin;
		FinishSweep(work);
	}
	return processed;
}

// 순환 그룹과 지연 파괴가 같은 슬롯 해제 경로를 쓴다. 버킷을 반납하거나
// 슬롯을 비운 뒤에만 커서를 옮긴다. 마지막 Free*는 빈 저장소만 반납한다.
bool CNeoVM::ReleaseSlice(BoundaryValue owner, size_t& cursor, size_t& work)
{
	auto endOfSlice = [&](size_t count)
	{
		const size_t n = std::min(work, count - cursor);
		work -= n;
		return cursor + n;
	};
	switch (owner.GetType())
	{
	case VAR_MAP:
	{
		MapInfo* map = owner._tbl;
		if (!cursor) ForgetGlobalPath(*map);
		const size_t count = ReleaseSlots(owner);
		const size_t end = endOfSlice(count);
		for (; cursor < end; ++cursor)
		{
			MapNode& node = map->_Bucket[cursor];
			if (!node.data) continue;
			map->FreeNodeData(node.data);
			map->ClearNode(node);
		}
		if (cursor < count) return false;
		map->_itemCount = 0;
		break;
	}
	case VAR_LIST:
	{
		ListInfo* list = owner._lst;
		if (!cursor) ForgetGlobalPath(*list);
		const RecordLayout* record = list->_layout.record.get();
		const size_t count = ReleaseSlots(owner);
		const size_t end = endOfSlice(count);
		for (; cursor < end; ++cursor)
			Var_Release(list->At(record ? record->owned[cursor] : static_cast<int>(cursor)));
		if (cursor < count) return false;
		list->_itemCount = 0;
		list->_layout.record.reset();
		break;
	}
	case VAR_SET:
	{
		SetInfo* set = owner._set;
		const size_t count = ReleaseSlots(owner);
		const size_t end = endOfSlice(count);
		for (; cursor < end; ++cursor)
		{
			SetNode& node = set->_Bucket[cursor];
			if (!node.data) continue;
			set->FreeNodeData(node.data);
			set->ClearNode(node);
		}
		if (cursor < count) return false;
		set->_itemCount = 0;
		break;
	}
	case VAR_COROUTINE:
	{
		// 저장된 실행 창과 클로저 스택은 한 단위로 정리한다. 네이티브 루트를
		// 만난 탐색은 예산을 풀어 이 경로가 프레임 경계에서 중단되지 않게 한다.
		CoroutineInfo* coroutine = owner._cor;
		ForEachContextFrameSlot(coroutine, [&](VarInfo* slot, StoragePolicy policy)
		{
			BoundaryValue value(ValueRef(slot, OwnedStorageType(policy)));
			Var_Release(&value);
			slot->_int = 0;
		});
		Var_Release(&coroutine->_function);
		if (coroutine->_activeClosure)
		{
			BoundaryValue active(VAR_CLOSURE);
			active._closure = coroutine->_activeClosure;
			Var_Release(&active);
			coroutine->_activeClosure = nullptr;
		}
		for (int i = 0; i < (int)coroutine->m_sClosureCallStack.size(); ++i)
		{
			SClosureCallState& state = coroutine->m_sClosureCallStack[i];
			if (state._closure == nullptr)
				continue;
			BoundaryValue active(VAR_CLOSURE);
			active._closure = state._closure;
			Var_Release(&active);
			state._closure = nullptr;
		}
		coroutine->m_sClosureCallStack.clear();
		break;
	}
	case VAR_ASYNC:
		FinishAsync(owner._async);
		break;
	case VAR_CLOSURE:
	{
		ClosureInfo* closure = owner._closure;
		const size_t count = ReleaseSlots(owner);
		const size_t end = endOfSlice(count);
		for (; cursor < end; ++cursor) Var_Release(closure->OwnedCapture(cursor));
		if (cursor < count) return false;
		closure->ClearCaptures();
		break;
	}
	default: assert(false); break;
	}
	cursor = 0;
	return true;
}

// 모든 내부 간선을 끊을 때까지 임시 참조를 유지한다. 다음 프레임에 다시
// 들어와도 이미 처리한 객체는 처음부터 방문하지 않는다.
void CNeoVM::FinishSweep(size_t& work)
{
	if (_pass.phase == CyclePass::Edges)
	{
		while (_pass.cursor < _cycleWorkList.size())
		{
			if (!work || !ReleaseSlice(_cycleWorkList[_pass.cursor], _pass.slot, work)) return;
			if (work) --work;
			++_pass.cursor;
		}
		_pass.cursor = _pass.whiteBegin;
		_pass.phase = CyclePass::Holds;
	}
	while (_pass.cursor < _cycleWorkList.size())
	{
		if (!work) return;
		--work;
		BoundaryValue value = _cycleWorkList[_pass.cursor++];
		void* object = GetContainerObject(value);
		GetCycleCollectingFlag(value.GetType(), object) = false;
		if (--GetContainerRefCountRef(value.GetType(), object) <= 0)
			DestroyOne(value);
		else
			QueueContainerForCycleCheck(value);
	}
	_pass = CyclePass();
	_cycleWorkList.clear();
}

// 부모를 처리하는 도중에 자식이나 다른 호스트 값이 큐에 추가될 수 있다.
// 중단한 부모는 큐 밖에 따로 두므로 새 항목이 그 부모의 커서를 물려받지 않는다.
// pendingDestruction은 현재 처리 중인 부모까지 포함하며 실제 반환 직전에만 줄인다.
std::uint64_t CNeoVM::DrainDeferred(size_t& work)
{
	const size_t before = work;
	// 마지막 슬롯이 예산의 끝과 일치해도 부모는 같은 호출에서 마무리한다.
	bool completedAtBoundary = false;
	while (work && _collectionStats.pendingDestruction)
	{
		if (_deferredOwner.GetType() == VAR_NONE)
		{
			_deferredOwner = TakeDestroyHead(_deferredHead);
			// 마지막 부모가 자식을 놓기 전에 빈 큐로 바꿔야 자식이 새 머리가 된다.
			if (_deferredHead.GetType() == VAR_NONE) _deferredTail.ClearType();
		}
		if (!ReleaseSlice(_deferredOwner, _deferredSlot, work)) break;
		if (work) --work;
		else completedAtBoundary = true;
		BoundaryValue value = _deferredOwner;
		_deferredOwner.ClearType();
		--_collectionStats.pendingDestruction;
		--DeferredCounts(_objectStats, value).pendingDestruction;
		DestroyOne(value);
	}
	const std::uint64_t used = std::uint64_t(before - work) + completedAtBoundary;
	assert(_pendingUnits >= used);
	_pendingUnits -= used;
	assert((_pendingUnits == 0) == (_collectionStats.pendingDestruction == 0));
	return used;
}

// 연속된 두 번의 정체에는 빨리 반응한다. 간헐적인 갱신은 생성이 없는 프레임까지
// 포함한 16회 평균으로 흡수한다. 강제 회수는 추세에 포함하지 않는다.
void CNeoVM::ReleasePolicy::Observe(std::uint64_t pending, std::uint64_t processed)
{
	// 통계의 32비트 단위로 표현할 수 있는 범위까지 키운다. 두 배 연산은 더하기 전에 남은 폭을 검사한다.
	const std::uint32_t maxBudget = UINT32_MAX;
	const std::uint64_t total = pending + processed;
	const auto incoming = total > previous ? total - previous : 0;
	previous = pending;
	sum -= arrivals[index];
	arrivals[index] = static_cast<std::uint32_t>(std::min<std::uint64_t>(maxBudget, incoming));
	sum += arrivals[index];
	// 대기 중인데 탐색에 막힌 프레임은 유입에만 넣는다. 대기열이 비어 있었던
	// 프레임도 해제 기회이므로 간헐적으로만 갱신하는 호스트의 여유를 반영한다.
	const bool canRelease = processed || !pending;
	opportunities -= available[index];
	available[index] = canRelease;
	opportunities += canRelease;
	index = (index + 1) % History;
	if (samples < History) ++samples;
	if (!canRelease) return;

	// 이번 기회가 이미 분모에 들어 있다. 기회당 평균 유입량에 20%를 더해 올림한다.
	const unsigned divisor = opportunities * 5;
	const auto target = static_cast<std::uint32_t>(std::min<std::uint64_t>(maxBudget,
		std::max<std::uint64_t>(256, (sum * 6 + divisor - 1) / divisor)));
	const bool growing = pending && pending >= lastServed;
	lastServed = pending;
	pressure = growing ? pressure + 1 : 0;
	// 생성과 휴지 프레임이 번갈아 오면 연속 증가 없이도 잔량이 쌓일 수 있다.
	// 네 번 처리하고도 줄지 않은 경우를 함께 확인한다.
	bool stalled = false;
	if (!pending || ++window == 4)
	{
		stalled = windowStart && pending >= windowStart;
		windowStart = pending;
		window = 0;
	}
	if (pressure >= 2 || stalled)
	{
		if (budget == ceiling) ceiling += std::min(ceiling, maxBudget - ceiling);
		budget += std::min(budget, ceiling - budget);
		pressure = 0;
		windowStart = pending;
		window = 0;
	}
	else if (target > budget && (growing || !pending))
		budget += std::min(budget, std::min(ceiling, target) - budget);
	else if (!pending && samples == History && target < budget)
	{
		budget = std::max(target, budget - budget / 10);
		if (ceiling > 65536 && budget <= ceiling / 2) ceiling = ceiling / 2 + ceiling % 2;
	}
}

// 올림 나눗셈과 배증은 32비트에서도 넘치지 않아야 한다. SIZE_MAX는 강제 회수용이다.
static size_t CeilUnits(size_t value, size_t divisor)
{
	return value / divisor + (value % divisor != 0);
}

size_t CNeoVM::GraphPolicy::RootLimit(size_t pending) const
{
	// 적체량만으로 묶음을 정하면 일정한 유입을 따라잡기까지 수십 프레임이 걸린다.
	// 최근 유입량에 지연 파괴와 같은 20%의 여유를 두고, 기존 적체도 함께 고려한다.
	const size_t target = arrivals + std::min(SIZE_MAX - arrivals, CeilUnits(arrivals, 5));
	return std::max(target, std::max<size_t>(16, CeilUnits(pending, 50)));
}

void CNeoVM::GraphPolicy::Observe(size_t before, size_t pending, size_t spent, bool interrupted,
	bool skippedForRelease)
{
	// 중단된 탐색이 이미 가져간 루트도 잔량에 포함한다. 취소로 다시 큐에 들어간
	// 같은 후보를 새 유입으로 세지 않는다. 쉬는 프레임의 유입량은 0이다.
	const size_t incoming = before > previous ? before - previous : 0;
	previous = pending;

	// 해제 때문에 순환 후보를 기다리게 한 호출의 유입량은 다음 탐색 차례에 함께 반영한다.
	// 매번 잔량을 갱신해야 기다리는 후보를 두 번 세지 않는다.
	const size_t sample = incoming + std::min(deferredArrivals, SIZE_MAX - incoming);
	if (skippedForRelease)
		deferredArrivals = sample;
	else
	{
		deferredArrivals = 0;
		if (sample > arrivals) arrivals += CeilUnits(sample - arrivals, 16);
		else arrivals -= CeilUnits(arrivals - sample, 16);
	}

	// 탐색이 끊기거나 예산을 다 쓴 채 후보가 남으면 다음 기회에 더 많이 처리한다.
	// 완료 직후에도 여유가 적으면 유지한다. 다른 큐를 처리한 호출은 정체로 보지 않는다.
	if (spent && ((interrupted && retryLimit == SIZE_MAX) || (spent == budget && pending)))
		budget += std::min(budget, SIZE_MAX - 1 - budget);
	else if (!pending && !interrupted && budget > 1024 && spent <= budget - CeilUnits(budget, 5))
		budget = std::max<size_t>(1024, budget - budget / 10);
}

static std::uint64_t SteadyMicros()
{
	return std::chrono::duration_cast<std::chrono::microseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

int CNeoVM::CollectCycles(bool force)
{
	if (_isTearingDown || _isCollectingCycles || _bDrainingDestroyQueue) return 0;
	if (force)
	{
		const int result = CollectStep(true, SIZE_MAX, nullptr);
		_releasePolicy = ReleasePolicy();
		_graphPolicy = GraphPolicy();
		_emergencyRoots = 0;
		_emergencyUnits = 0;
		_pressure = SamplePressure();
		return result;
	}
	NeoCore::FrameCollectionStats frame;
	return CollectAdaptive(frame, 0, nullptr);
}

NeoCore::FrameCollectionStats CNeoVM::CollectForFrame(std::uint32_t availableMicros, MicroClock clock)
{
	NeoCore::FrameCollectionStats frame;
	if (!_isTearingDown && !_isCollectingCycles && !_bDrainingDestroyQueue)
		CollectAdaptive(frame, availableMicros, clock);
	return frame;
}

int CNeoVM::CollectAdaptive(NeoCore::FrameCollectionStats& frame, std::uint32_t availableMicros, MicroClock clock)
{
	frame.budget = _releasePolicy.budget;
	const size_t waiting = _cycleCandidateCount + _pass.roots;
	const size_t before = waiting + std::min(_emergencyRoots, SIZE_MAX - waiting);
	const auto restarts = _collectionStats.restarts;
	size_t spent = 0;
	const int result = CollectStep(false, _graphPolicy.budget, &frame, availableMicros,
		clock ? clock : SteadyMicros, &spent);
	const bool skippedForRelease = frame.processedUnits && waiting && _cycleCandidateCount;
	_graphPolicy.Observe(before, _cycleCandidateCount + _pass.roots, spent,
		_pass.phase != CyclePass::Idle || _collectionStats.restarts != restarts, skippedForRelease);
	frame.pendingUnits = _pendingUnits;
	_releasePolicy.Observe(_pendingUnits, frame.processedUnits + _emergencyUnits);
	_emergencyRoots = 0;
	_emergencyUnits = 0;
	frame.nextBudget = _releasePolicy.budget;
	frame.ceiling = _releasePolicy.ceiling;
	// 해제 차례에 쌓인 후보만으로 탐색이 밀렸다고 판단하지 않는다. 반대로 긴 탐색이
	// 해제를 막는 동안에도 해제 대기량이 다음 처리량을 넘어서 계속 쌓이면 대응한다.
	auto current = SamplePressure();
	if (!spent) current.growing &= ~CollectionPressure::Graph;
	current.armed = current.growing & _pressure.growing;
	_pressure = current;
	return result;
}

CNeoVM::CollectionPressure CNeoVM::SamplePressure() const
{
	CollectionPressure sample;
	// 프로세스 전체 풀 용량 대신 이 VM에서 아직 반환하지 않은 객체를 센다.
	// 풀에서 꺼내 재사용한 것도 포함하고 같은 수만큼 해제한 경우는 제외한다.
	const auto& live = m_sAllocStats;
	sample.objects = std::uint64_t(live.lists) + live.maps + live.sets + live.closures +
		live.coroutines + live.asyncs + live.arrays + live.strings;
	sample.roots = _cycleCandidateCount + _pass.roots;
	sample.deferred = _pendingUnits;
	if (sample.objects > _pressure.objects)
	{
		// 중단된 탐색이 잡고 있는 루트는 순증 비교에만 포함한다. 이미 꺼낸 루트가
		// 다음 묶음의 처리량까지 차지하는 것으로 계산하면 정상적인 재개도 과부하로 보인다.
		if (sample.roots > _pressure.roots && _cycleCandidateCount > _graphPolicy.RootLimit(_cycleCandidateCount))
			sample.growing |= CollectionPressure::Graph;
		if (sample.deferred > _pressure.deferred && sample.deferred > _releasePolicy.budget)
			sample.growing |= CollectionPressure::Deferred;
	}
	return sample;
}

// 실행 중인 명령이나 네이티브 재진입 사이에는 수집하지 않는다. 두 번 연속
// 일반 회수 능력을 넘긴 같은 큐가 다음 실행에서도 더 쌓인 경우만 한도 없이 비운다.
// 호출 횟수가 많은 프레임에도 다음 일반 회수 전에는 다시 발동하지 않는다.
void CNeoVM::CollectAtSafePoint() noexcept
{
	if (!_pressure.armed || _isTearingDown || _isCollectingCycles || _bDrainingDestroyQueue) return;
	const auto current = SamplePressure();
	if (!(current.growing & _pressure.armed)) return;
	_pressure.armed = 0;
	try
	{
		CollectStep(true, SIZE_MAX, nullptr);
		CollectEmptyPages(true);
		++_collectionStats.emergencyCollections;
		// 긴급 회수 직후에 일반 회수가 와도 이번 프레임을 유입이 없었던 것으로
		// 오해하지 않는다. 유입을 과소평가하면 같은 부하에서 긴급 회수를 반복한다.
		_emergencyRoots = current.roots;
		_emergencyUnits = current.deferred;
		_pressure = SamplePressure();
	}
	catch (const std::bad_alloc&) {}
	catch (const std::length_error&) {}
	// 탐색 버퍼를 늘리지 못한 경우 취소 경로가 후보를 복구한다. 이미 완료된
	// 스크립트의 반환값은 보존하고 나머지는 다음 일반 회수에서 다시 시도한다.
}

int CNeoVM::CollectStep(bool force, size_t work, NeoCore::FrameCollectionStats* frame,
	std::uint32_t availableMicros, MicroClock clock, size_t* graphSpent)
{
	const bool timed = frame && availableMicros && _collectionStats.pendingDestruction;
	const auto start = timed ? clock() : 0;
	const bool graphWork = _cycleCandidateCount || _pass.phase != CyclePass::Idle ||
		_collectionStats.pendingDestruction;
	// 완료 요청을 놓으면 중단된 탐색의 약한 참조가 무효화될 수 있다.
	// 일반 해제와 같은 방식으로 탐색을 취소할 수 있도록 수집 플래그를 켜기 전에 처리한다.
	size_t discarded = 0;
	// 응답이 없는 전송 뒤에서 소유자를 잃은 요청도 수집 기회에 기한이 지나면 정리한다.
	if (_httpThread.joinable())
	{
		std::lock_guard<std::mutex> lock(_httpMutex);
		ExpireQueuedHttp(HttpQueue::Clock::now(), work);
	}
	if (_readyOrphans.load())
	{
		// 예산이 1인 경우에도 완성된 요청과 기존 수집 작업이 번갈아 진행한다.
		if (force || !graphWork || work > 1 || _preferOrphans)
			discarded = DiscardOrphanedAsync(work == SIZE_MAX || !graphWork ? work : (work + 1) / 2);
		_preferOrphans = !discarded;
		work -= discarded;
	}
	if (!work || (!_cycleCandidateCount && _pass.phase == CyclePass::Idle && !_collectionStats.pendingDestruction))
	{
		if (discarded) PublishAllocStats();
		return discarded ? 1 : 0;
	}
	VMFlagScope collectingScope(_isCollectingCycles);
	int processedTotal = 0;
	do
	{
		// 이번 호출의 예산을 평가할 때까지 제한을 남겨 할당 재시도만으로 예산을 늘리지 않는다.
		// 작은 묶음 횟수가 0이 되면 일반 수집은 같은 호출에서도 정상 크기를 선택한다.
		if (_graphPolicy.retryLimit != SIZE_MAX && !_graphPolicy.retryBatches)
			_graphPolicy.retryLimit = SIZE_MAX;

		// 중단된 탐색이 들고 있는 약한 포인터는 파괴 대기열의 자식일 수 있다.
		// 탐색을 마칠 때까지 그 대기열을 건드리지 않는다. 새 작업끼리는 차례를
		// 교대하고, force만 다른 작업이나 새로 생긴 후보까지 같은 호출에서 비운다.
		const size_t before = work;
		if (Sweeping())
		{
			FinishSweep(work);
			if (graphSpent) *graphSpent = before - work;
		}
		else if (_pass.phase == CyclePass::Idle && _collectionStats.pendingDestruction &&
			(!_cycleCandidateCount || !_preferGraph))
		{
			_preferGraph = true;
			if (frame) work = frame->budget - std::min<size_t>(discarded, frame->budget / 2);
			const auto used = DrainDeferred(work);
			if (frame) frame->processedUnits = used;
			// 기본 작업을 포함한 실제 경과 시간으로 판단한다. 시간이 남아도 기본량만큼만
			// 더 하고, 작은 묶음마다 다시 확인한다. 중간에 순환 탐색으로 넘어가지 않는다.
			while (timed && _pendingUnits && frame->extraUnits < frame->budget &&
				clock() - start < availableMicros)
			{
				size_t batch = std::min<size_t>(256, frame->budget - frame->extraUnits);
				const auto extra = DrainDeferred(batch);
				// 마지막 슬롯과 부모 해제를 함께 세면 한 단위가 더 들어갈 수 있다.
				frame->extraUnits += static_cast<std::uint32_t>(
					std::min<std::uint64_t>(extra, UINT32_MAX - frame->extraUnits));
				frame->processedUnits += extra;
			}
		}
		else
		{
			_preferGraph = false;
			const size_t total = _cycleCandidateCount;
			const size_t budget = force ? total : _graphPolicy.RootLimit(total);
			int processed = 0;
			// 공간이 부족할 때만 여러 묶음으로 나눈다. 일반 수집의 루트 수와 작업량
			// 한도는 그대로 유지하되 작은 배열 때문에 매번 몇 개만 처리하고 끝내지 않는다.
			auto collectOrdinary = [&]()
			{
				do
				{
					// 작은 묶음이 충분히 성공했으면 남은 루트를 정상 크기로 처리한다.
					const unsigned retriesBefore = _graphPolicy.retryBatches;
					const size_t limit = retriesBefore ?
						std::min(budget - processed, _graphPolicy.retryLimit) : budget - processed;
					const int batch = CollectUnreachableCycleCandidates(limit, work, CycleRoots::Ordinary);
					// 이전 프레임에서 꺼낸 마지막 묶음을 마치면 새로 선택한 루트 수는 0이다.
					const bool finishedLastRetry = retriesBefore == 1 && _graphPolicy.retryBatches == 0;
					if (!batch && !finishedLastRetry) break;
					processed += batch;
				} while (_graphPolicy.retryLimit != SIZE_MAX && work && _cycleCandidateCount &&
					_pass.phase == CyclePass::Idle && static_cast<size_t>(processed) < budget);
			};
			const bool ordinary = _sCycleMapHead || _sCycleListHead || _sCycleSetHead || _sCycleModuleHead || _sCycleClosureHead;
			if (force)
				processed = CollectUnreachableCycleCandidates(std::min(budget, _graphPolicy.retryLimit), work, CycleRoots::All);
			else if (_pass.phase == CyclePass::Idle && (_sCycleCoroutineHead || _sCycleAsyncHead) &&
				(_preferNativeRoots || !ordinary))
			{
				_preferNativeRoots = false;
				// 네이티브 그래프 하나는 중간에 멈출 수 없다. 끝난 뒤 사용량을 빼고,
				// 남은 예산이 있을 때만 다음 후보를 시작해 큰 그래프 여러 개를 한꺼번에 걷지 않는다.
				while (work && static_cast<size_t>(processed) < budget && (_sCycleCoroutineHead || _sCycleAsyncHead))
				{
					size_t remaining = SIZE_MAX;
					processed += CollectUnreachableCycleCandidates(1, remaining, CycleRoots::Native);
					work -= std::min(work, SIZE_MAX - remaining);
				}
				// 네이티브 후보를 모두 검사한 뒤 두 예산이 남으면 일반 탐색을 시작한다.
				// 네이티브 순환을 정리하면서 일반 후보도 사라질 수 있어 현재 큐를 다시 본다.
				const size_t selected = static_cast<size_t>(processed);
				if (work && selected < budget && _cycleCandidateCount && _pass.phase == CyclePass::Idle)
					collectOrdinary();
			}
			else
			{
				_preferNativeRoots = true;
				collectOrdinary();
			}
			if (graphSpent) *graphSpent = before - work;
			_collectionStats.candidates += processed;
			processedTotal += processed;
		}
	} while (force && (_cycleCandidateCount || _pass.phase != CyclePass::Idle ||
		_collectionStats.pendingDestruction));

	if (!_cycleCandidateCount && _pass.phase == CyclePass::Idle) _graphPolicy.retryBatches = 0;
	if (_pass.phase == CyclePass::Idle || Sweeping()) PublishAllocStats();
	// 내부 검사에서는 새 후보를 꺼내지 않고 중단된 작업만 이어간 경우도 진행으로 센다.
	return processedTotal ? processedTotal : 1;
}

void HttpQueue::Push(AsyncInfo* request)
{
	auto pos = fifo_.insert(fifo_.end(), request);
	if (request->_deadline == (Time::max)()) return;
	try { request->_timer = timers_.emplace(request->_deadline, pos); }
	catch (...) { fifo_.erase(pos); throw; }
}

AsyncInfo* HttpQueue::Pop()
{
	AsyncInfo* request = fifo_.front();
	if (request->_deadline != (Time::max)()) timers_.erase(request->_timer);
	fifo_.pop_front();
	return request;
}

AsyncInfo* HttpQueue::PopExpired(Time now)
{
	auto first = timers_.begin();
	if (first == timers_.end() || first->first > now) return nullptr;
	auto pos = first->second;
	AsyncInfo* request = *pos;
	timers_.erase(first);
	fifo_.erase(pos);
	return request;
}

// 완료와 만료는 같은 잠금 아래 한 번만 공개한다. 콜백과 참조 해제는 VM 스레드의 몫이다.
void CNeoVM::PublishHttp(AsyncInfo* p, ASYNC_STATE state)
{
	const auto destination = std::move(p->_destination);
	if (destination->detached)
	{
		_orphanCompletions.Push(p);
		++_readyOrphans;
	}
	else destination->Push(p);
	p->_state = state;
}

void CNeoVM::ExpireQueuedHttp(HttpQueue::Time now, size_t limit)
{
	while (limit)
	{
		AsyncInfo* p = _httpQueue.PopExpired(now);
		if (!p) break;
		PublishHttp(p, ASYNC_EXPIRED);
		--limit;
	}
}

// 호스트는 밀리초 단위만 받는다. 남은 시간이 양수면 올림하여 0을 무제한으로
// 해석하는 전송기에 넘기지 않는다. 이미 만료된 요청에는 Send를 호출하지 않는다.
static int RemainingHttpMs(HttpQueue::Time deadline)
{
	if (deadline == (HttpQueue::Time::max)()) return -1;
	const auto left = deadline - HttpQueue::Clock::now();
	if (left <= HttpQueue::Clock::duration::zero()) return 0;
	const auto whole = std::chrono::duration_cast<std::chrono::milliseconds>(left);
	return static_cast<int>(whole.count() + (whole < left));
}

void CNeoVM::ThreadFunction()
{
	for (;;)
	{
		AsyncInfo* p;
		{
			std::unique_lock<std::mutex> lock(_httpMutex);
			_httpWork.wait(lock, [this] { return _httpStopping || !_httpQueue.Empty(); });
			if (_httpStopping) return;
			ExpireQueuedHttp(HttpQueue::Clock::now());
			if (_httpQueue.Empty()) continue;
			p = _httpQueue.Pop();
		}

		ASYNC_STATE state = ASYNC_COMPLETED;
		try
		{
			if (!_httpTransport)
				throw std::runtime_error("HTTP transport is not configured");
			HttpRequest request;
			request.method = p->_type == ASYNC_GET ? "GET" : "POST";
			request.url = p->_request;
			request.body = p->_body;
			request.headers = p->_headers;
			if (p->_type == ASYNC_POST_JSON)
				request.headers.push_back(std::make_pair("Content-Type", "application/json"));
			{
				// 송신 등록과 종료 취소를 직렬화하되 호스트 호출 중에는 잠금을 잡지 않는다.
				std::lock_guard<std::mutex> lock(_httpMutex);
				if (!_httpStopping)
				{
					_httpCancellation = std::make_shared<std::atomic<bool> >(false);
					request.cancellation = _httpCancellation;
				}
			}
			request.timeoutMs = RemainingHttpMs(p->_deadline);
			if (!request.timeoutMs) state = ASYNC_EXPIRED;
			else if (request.cancellation)
			{
				HttpResponse response = _httpTransport->Send(request);
				p->_success = response.success;
				p->_statusCode = response.statusCode;
				p->_resultValue = response.success ? std::move(response.body) : std::move(response.error);
			}
		}
		catch (const std::exception& e)
		{
			p->_success = false;
			p->_resultValue = e.what();
		}
		catch (...)
		{
			p->_success = false;
			p->_resultValue = "HTTP transport failed";
		}
		std::lock_guard<std::mutex> lock(_httpMutex);
		_httpCancellation.reset();
		ExpireQueuedHttp(HttpQueue::Clock::now());
		PublishHttp(p, state);
	}
}

void AsyncCompletionQueue::Push(AsyncInfo* request)
{
	assert(!request->_nextCompleted);
	++published;
	if (tail) tail->_nextCompleted = request;
	else head = request;
	tail = request;
}

AsyncInfo* AsyncCompletionQueue::Pop()
{
	AsyncInfo* request = head;
	if (!request) return nullptr;
	++consumed;
	head = request->_nextCompleted;
	if (!head) tail = nullptr;
	request->_nextCompleted = nullptr;
	return request;
}

void CNeoVM::AddHttp_Request(CNeoVMWorker* owner, AsyncInfo* p, int timeoutMs)
{
	const auto now = HttpQueue::Clock::now();
	p->_deadline = timeoutMs == -1 ? (HttpQueue::Time::max)() : now + std::chrono::milliseconds(timeoutMs);
	try
	{
		if (!owner->_asyncCompletions)
			owner->_asyncCompletions = std::make_shared<AsyncCompletionQueue>();
		p->_destination = owner->_asyncCompletions;
		p->_state = ASYNC_PENDING;
		std::lock_guard<std::mutex> lock(_httpMutex);
		ExpireQueuedHttp(now);
		if (!timeoutMs)
		{
			PublishHttp(p, ASYNC_EXPIRED);
			return;
		}
		if (!_httpThread.joinable())
			_httpThread = std::thread(&CNeoVM::ThreadFunction, this);
		_httpQueue.Push(p);
		_httpWork.notify_one();
	}
	catch (...)
	{
		// 제출되지 않은 요청은 전송 스레드가 완료할 수 없으므로 여기서 보유 참조를 되돌린다.
		p->_destination.reset();
		p->_state = ASYNC_READY;
		FinishAsync(p);
		throw;
	}
}

// 응답을 기다리며 실행 스레드를 재우지 않는다. 대기 결과와 이번에 실행할
// 콜백의 마지막 순번을 같은 잠금 아래 확정해야, 만료 직후의 응답이 이번
// wait의 false와 함께 전달되지 않는다. 실제 콜백은 잠금을 놓은 뒤 실행한다.
void CNeoVM::PrepareHttpBatch(AsyncCompletionQueue& queue, AsyncInfo* request, AsyncResumeInfo& resume)
{
	if (_readyOrphans.load()) DiscardOrphanedAsync(SIZE_MAX);
	std::lock_guard<std::mutex> lock(_httpMutex);
	const auto now = HttpQueue::Clock::now();
	ExpireQueuedHttp(now);
	const ASYNC_STATE state = request ? request->_state.load() : ASYNC_READY;
	// 전송 중인 요청은 기한이 지나도 취소하지 않는다. 늦은 결과는 다음 호출이 처리한다.
	resume.waiting = request && state == ASYNC_PENDING && now < request->_deadline ? request : nullptr;
	resume.returnValue = state == ASYNC_COMPLETED;
	resume.through = queue.published;
}

void CNeoVM::FinishAsync(AsyncInfo* p)
{
	// 콜백이 자기 요청을 캡처할 수 있다. 큐의 참조를 유지한 채 역참조부터 끊는다.
	Var_Release(&p->_callback);
	// 마지막 참조 해제 중 풀로 반납될 수 있으므로 요청 내부 슬롯을 통해 해제하지 않는다.
	BoundaryValue hold = p->_LockReferance;
	p->_LockReferance.ClearType();
	Var_Release(&hold);
}

size_t CNeoVM::DiscardOrphanedAsync(size_t limit)
{
	const size_t count = (std::min)(limit, _readyOrphans.load());
	for (size_t i = 0; i < count; ++i)
	{
		AsyncInfo* p;
		{
			std::lock_guard<std::mutex> lock(_httpMutex);
			p = _orphanCompletions.Pop();
			--_readyOrphans;
		}
		FinishAsync(p);
	}
	return count;
}

void CNeoVM::DiscardAsyncByWorker(AsyncCompletionQueue& queue)
{
	{
		std::lock_guard<std::mutex> lock(_httpMutex);
		queue.detached = true;
	}
	// 분리 후 도착하는 완료 건은 고아 큐로 간다. 참조 해제는 잠금 밖에서 한다.
	while (AsyncInfo* p = queue.Pop())
		FinishAsync(p);
}

AsyncInfo* CNeoVM::Pop_AsyncInfo(AsyncCompletionQueue& queue, std::uint64_t through)
{
	std::lock_guard<std::mutex> lock(_httpMutex);
	return queue.consumed < through ? queue.Pop() : nullptr;
}

CNeoVM::CNeoVM(bool enableJit) : jitEnabled(enableJit)
{
	// 워커가 늘어나는 과정에서 rehash(전체 재해싱) 스파이크가 프레임에 걸리지 않게
	// 버킷을 미리 잡아둔다. 부족하면 그때부터 평소대로 확장된다.
	_sVMWorkers.reserve(4096);

	for (int i = 0; i < NDF_MAX; i++)
	{
		m_sDefaultValue[i].ClearType();
		switch (i)
		{
		case NDF_NULL: Var_SetStringA(&m_sDefaultValue[i], "null"); break;
		case NDF_INT: Var_SetStringA(&m_sDefaultValue[i], "int"); break;
		case NDF_FLOAT: Var_SetStringA(&m_sDefaultValue[i], "float"); break;
		case NDF_BOOL: Var_SetStringA(&m_sDefaultValue[i], "bool"); break;
		case NDF_STRING: Var_SetStringA(&m_sDefaultValue[i], "string"); break;
		case NDF_TABLE: Var_SetStringA(&m_sDefaultValue[i], "map"); break;
		case NDF_LIST: Var_SetStringA(&m_sDefaultValue[i], "list"); break;
		case NDF_SET: Var_SetStringA(&m_sDefaultValue[i], "set"); break;
		case NDF_ARRAY: Var_SetStringA(&m_sDefaultValue[i], "array"); break;
		case NDF_COROUTINE: Var_SetStringA(&m_sDefaultValue[i], "coroutine"); break;
		case NDF_FUNCTION: Var_SetStringA(&m_sDefaultValue[i], "function"); break;
		case NDF_MODULE: Var_SetStringA(&m_sDefaultValue[i], "module"); break;
		case NDF_ASYNC: Var_SetStringA(&m_sDefaultValue[i], "asynchronous"); break;

		case NDF_TRUE: Var_SetStringA(&m_sDefaultValue[i], "true"); break;
		case NDF_FALSE: Var_SetStringA(&m_sDefaultValue[i], "false"); break;

		case NDF_SUSPENDED: Var_SetStringA(&m_sDefaultValue[i], "suspended"); break;
		case NDF_RUNNING: Var_SetStringA(&m_sDefaultValue[i], "running"); break;
		case NDF_DEAD: Var_SetStringA(&m_sDefaultValue[i], "dead"); break;
		case NDF_NORMAL: Var_SetStringA(&m_sDefaultValue[i], "normal"); break;
		case NDF_VEC2: Var_SetStringA(&m_sDefaultValue[i], "Vector2"); break;
		case NDF_VEC3: Var_SetStringA(&m_sDefaultValue[i], "Vector3"); break;
		case NDF_VEC4: Var_SetStringA(&m_sDefaultValue[i], "Vector4"); break;
		case NDF_QUAT: Var_SetStringA(&m_sDefaultValue[i], "Quaternion"); break;
		default:
			throw std::logic_error(g_sNeoRuntimeErrors[RTE_DEFAULT_VALUE]);
		}
	}
//	InitLib();
}

CNeoVM::~CNeoVM()
{
	// 이후의 Var_Release 는 VM 종료를 위한 부수 정리일 뿐이다. refcount가
	// 남았다는 이유로 순환 후보를 만들지 말고, 아래 live registry sweep으로
	// 모든 컨테이너를 강제 제거한다.
	_isTearingDown = true;
	if (_httpThread.joinable())
	{
		{
			std::lock_guard<std::mutex> lock(_httpMutex);
			_httpStopping = true;
			if (_httpCancellation) _httpCancellation->store(true);
		}
		_httpWork.notify_one();
		_httpThread.join();
		// 전송하지 않은 요청도 완료 큐와 같은 순서로 VM 스레드에서 정리한다.
		while (!_httpQueue.Empty())
		{
			AsyncInfo* p = _httpQueue.Pop();
			p->_destination.reset();
			_orphanCompletions.Push(p);
			++_readyOrphans;
		}
	}
	// 비동기 작업이 멈춘 후, 소유 워커와 풀은 아직 살아 있을 때 정리한다.
	// 탐색 중이면 약한 목록을 버릴 수 있지만, 내부 간선을 일부 지운 그룹은
	// 원상 복구할 수 없다. 남은 간선과 보유 참조를 반드시 순서대로 정리한다.
	size_t unlimited = SIZE_MAX;
	if (Sweeping()) FinishSweep(unlimited);
	else if (_pass.phase != CyclePass::Idle) AbortCyclePass();
	DrainDeferred(unlimited);
	// 후보는 객체 자신이 들고 있는 intrusive 링크다. 실제 객체를 정리하기 전에
	// 모두 unlink해 뒤따르는 Free*가 이미 비워진 큐를 다시 건드리지 않게 한다.
	ClearCycleCandidates();
	DiscardOrphanedAsync(unlimited);
	while (_sVMWorkers.empty() == false)
		FreeWorker(_sVMWorkers.begin()->second);

	for (int i = 0; i < NDF_MAX; i++)
		Var_Release(&m_sDefaultValue[i]);

	// 상호 참조를 끊을 때 다른 코루틴이 먼저 풀로 돌아가지 않게 모두 보유한다.
	// 프레임이 가리키는 컨테이너와 클로저는 아래에서 강제로 해제하기 전에 여기서 분리한다.
	for (auto* p = _sCoroutineHead; p; p = p->_liveNext) ++p->_refCount;
	for (auto* p = _sCoroutineHead; p; p = p->_liveNext)
	{
		size_t cursor = 0;
		ReleaseSlice(MakeContainerVar(VAR_COROUTINE, p), cursor, unlimited);
	}

	// 살아남은 컨테이너/array/closure의 내부 저장소를 해제 (intrusive live 리스트 순회).
	// String 은 CNVMInstPool 소멸자가 std::str 을 정리하므로 별도 처리 없음.
	// Free* 는 먼저 파괴 표식을 세우고 live 리스트에서 뺀다. 내부 항목의
	// Var_Release 가 같은 객체로 되돌아와도 재진입하지 않는다.
	while (_sClosureHead || _sTableHead || _sListHead || _sSetHead || _sArrayHead)
	{
		if (_sClosureHead)
		{
			FreeClosure(_sClosureHead);
			continue;
		}
		if (_sTableHead)
		{
			FreeTable(_sTableHead);
			continue;
		}
		if (_sListHead)
		{
			FreeList(_sListHead);
			continue;
		}
		if (_sSetHead)
		{
			FreeSet(_sSetHead);
			continue;
		}
		FreeArray(_sArrayHead);
	}

	// 컨테이너에서 코루틴으로 향하는 참조까지 분리했다. VM이 보유한 슬롯만 풀에 반납한다.
	while (_sCoroutineHead)
	{
		BoundaryValue coroutine = MakeContainerVar(VAR_COROUTINE, _sCoroutineHead);
		FreeCoroutine(&coroutine);
	}

	// _isTearingDown guard 때문에 보통 비어 있다. 종료 경로가 확장돼도 객체가
	// 남긴 intrusive 링크를 풀기 위해 한 번 더 비운다.
	ClearCycleCandidates();

	PublishAllocStats();
	// 풀 페이지는 곧 멤버 소멸자가 free 한다. 지금 빼두지 않으면 이 VM 몫이 전역 집계에 영원히 남는다.
	PublishNeoVMAllocStatValue(g_iNeoVMPoolBytes, m_sPublishedAllocStats.poolBytes, 0);
	// 유휴 문자열 버퍼도 같은 이유로 빼야 한다. 전역은 델타 누적이라, 죽는 VM 이 자기 몫을
	// 0 으로 되돌리지 않으면 되돌릴 기회가 영영 없다(기준선인 m_sPublishedAllocStats 가 같이 사라진다).
	PublishNeoVMAllocStatValue(g_iNeoVMStringIdleBytes, m_sPublishedAllocStats.stringIdleBytes, 0);
}

bool CNeoVM::PrepareJit(CNeoVMProgram* pProgram, std::string* loadError)
{
#ifdef NEOCORE_ENABLE_C1
	// 전역 초기화와 호스트 바인딩 전에 전체 프로그램의 코드 발행을 마친다.
	if (jitEnabled)
	{
		if (jitFailed.load(std::memory_order_relaxed))
		{
			if (loadError) *loadError = "JIT unavailable after compilation failure";
			return false;
		}
		if (!NeoCore::Jit::PrepareProgram(*pProgram, loadError))
		{
			jitFailed = true;
			return false;
		}
	}
#else
	(void)pProgram;
	(void)loadError;
#endif
	return true;
}

INeoVMWorker* CNeoVM::LoadVM(const NeoLoadVMParam* vparam, CNeoVMProgram* pProgram, bool init, std::string* loadError)
{
	if (pProgram == nullptr)
	{
		if (loadError) *loadError = g_sNeoRuntimeErrors[RTE_PROGRAM_REQUIRED];
		return nullptr;
	}
	if (vparam != nullptr && vparam->execPool != nullptr)
		_pExecPool = vparam->execPool;   // 이후 모듈 로드 워커들이 상속할 수 있도록 VM 에 보관
	if (_pExecPool == nullptr)
	{
		if (loadError) *loadError = g_sNeoRuntimeErrors[RTE_EXEC_POOL_REQUIRED];
		return nullptr;
	}

	if (!PrepareJit(pProgram, loadError)) return nullptr;
	CNeoVMWorker* pWorker = WorkerAlloc();
	try
	{
		// 생성과 Reset은 전역 변수 초기화(FUNT_INIT)가 중단 없이 완료되어야만 성공한다.
		// init은 그 뒤에 전역 코드(0번 함수)도 실행할지 결정한다. NeoCore는 이 코드를 Run 또는 첫 Call까지 미룬다.
		std::vector<BoundaryValue> args;
		if (!pWorker->Init(vparam, pProgram) ||
			(pProgram->globalInitializer >= 0 &&
			 pWorker->ExecuteTop(pProgram->globalInitializer, args) != NEOEXEC_COMPLETED) ||
			(init && pWorker->ExecuteTop(0, args) == NEOEXEC_ERROR))
		{
			// 실패 시 워커와 인스턴스가 모두 사라지므로 호출자에게 직접 오류를 돌려준다.
			if (loadError)
			{
				if (pWorker->IsOutOfMemoryPoisoned()) *loadError = "out of memory";
				else if (const auto* error = pWorker->LastError())
					*loadError = error->Message();
			}
			ReleaseWorker(pWorker);
			return nullptr;
		}
	}
	catch (...)
	{
		// 바인딩 훅도 예외를 던질 수 있다. 이미 만든 전역과 실행 컨텍스트를 함께 정리한다.
		ReleaseWorker(pWorker);
		throw;
	}
	PublishAllocStats();
	return pWorker;
}
bool CNeoVM::ReleaseWorker(INeoVMWorker* worker)
{
	CNeoVMWorker* pWorker = static_cast<CNeoVMWorker*>(worker);
	if (pWorker == nullptr)
		return false;
	auto it = _sVMWorkers.find(pWorker->GetWorkerID());
	if (it == _sVMWorkers.end() || it->second != pWorker)
		return false;
	FreeWorker(pWorker);
	PublishAllocStats();
	return true;
}


};
