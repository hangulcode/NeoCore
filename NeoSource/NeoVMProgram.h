#pragma once

#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include "NeoVMInternal.h"

namespace NeoCore { class TypeRegistry; namespace Jit { class C1State; } }

namespace NeoScript
{

class CNArchive;

// -1을 제외한 65,535칸을 공유한다. 한쪽이 기본 몫을 못 채운 경우에만 경계를 옮긴다.
inline int DirectConstantSlots(int constants, int globalCells)
{
    const int half = 32768;
    const int remaining = 65535 - globalCells;
    if (constants > half && remaining > half) return (std::min)(constants, remaining);
    if (constants < half && remaining < half) return (std::max)(constants, remaining);
    return half;
}

inline int DecodeDirectSlot(int operand, int directConstants)
{
    const int bits = static_cast<u16>(operand);
    return bits < directConstants ? bits : bits - 65536;
}

struct SNeoVMHeader
{
	u32		_dwFileType;
	u32		_dwNeoVersion;

	int		_iFunctionCount;
	int		_iStaticVarCount;
	int		_iGlobalVarCount;
	int		_iExportVarCount;

	u32		_iMainFunctionOffset;
	u32		_iCodeSize;
	int		m_iDebugCount;
	u32		m_iDebugOffset;

	u32		_dwFlag;
};

#define NEO_HEADER_FLAG_DEBUG				0x00000001
#define NEO_HEADER_FLAG_SINGLE_PRECISION	0x00000002


enum FUNCTION_TYPE : u8
{
	FUNT_NORMAL = 0,
	FUNT_EXPORT,
	FUNT_ANONYMOUS,
	FUNT_INTERNAL, // 컴파일러가 생성한 도우미. 사용자 람다 본문은 FUNT_ANONYMOUS다.
	FUNT_INIT,     // 인스턴스 생성과 Reset 전용. 0번 최상위 함수와 별개다.
};

// 컴파일러가 정한 저장 계약. typeId는 정확한 언어 타입, kind는 실행 시 저장·정리 방식이다.
enum class SlotKind : u8
{
    Boxed, Int, Float, Bool, String, Vector2, Vector3, Vector4,
    Native, Array, Map, List, Set, Coroutine, Async, ObjectId, Function, Iterator
};
static_assert(static_cast<unsigned>(SlotKind::ObjectId) <= NEOS_OP_SUB_MASK, "Fixed copies must fit the sub-operation");
struct SlotType
{
    u32 typeId = 0;
    SlotKind kind = SlotKind::Boxed;
    bool IsNumber() const { return kind >= SlotKind::Int && kind <= SlotKind::Bool; }
};
SlotType CoreStorageType(const NeoCore::TypeRegistry& types, u32 id);
struct SlotLayout
{
    u32 typeId = 0;
    int slot = 0;
    SlotKind kind = SlotKind::Boxed;
    bool IsNumber() const { return kind >= SlotKind::Int && kind <= SlotKind::Bool; }
};
inline const SlotLayout* FindSlotLayout(const std::vector<SlotLayout>& layout, int slot)
{
    std::size_t first = 0, last = layout.size();
    while (first < last)
    {
        const std::size_t middle = first + (last - first) / 2;
        if (layout[middle].slot < slot) first = middle + 1;
        else last = middle;
    }
    return first < layout.size() && layout[first].slot == slot ? &layout[first] : nullptr;
}
inline SlotKind FindSlotKind(const std::vector<SlotLayout>& layout, int slot)
{
    const SlotLayout* entry = FindSlotLayout(layout, slot);
    return entry ? entry->kind : SlotKind::Boxed;
}

// 독립 바이트코드에는 전체 언어 타입표가 없다. 행 명령이 쓰는 목록 타입마다 앞 64개 필드의
// 저장형만 2비트씩 기록한다. 0은 범위 밖 또는 전용 명령으로 접근할 수 없는 필드다.
static const u32 CollectionLayoutsMagic = 0x54594c43; // CLYT
enum class ImageCollection : u8 { Sequence, Record, Map, Array, Set };
static const u32 RowLayoutsMagic = 0x53574f52; // ROWS
// 두 첨자는 프레임 배치 후의 실제 슬롯이다. 포인터나 실행 중의 원소 주소를 캐시하지 않는다.
static const u32 RowListMagic = 0x54534c52; // RLST
struct RowListAccess
{
    u32 listType;
    short row;
    short item;
    u8 field;
    u8 flags;
};

struct RowBinding
{
    int pc;
    u32 listType;
    u8 field;
};

struct ScalarRowLayout
{
    u32 listType = 0;
    std::array<u8, (ROW_NUMBER_MASK + 1) / 4> fields{};
    SlotKind Field(unsigned index) const
    { return static_cast<SlotKind>((fields[index / 4] >> (2 * (index % 4))) & 3); }
    bool Describe(const NeoCore::TypeRegistry& types, u32 id);
};
inline VAR_TYPE StorageValueType(SlotKind kind)
{
    static const VAR_TYPE types[] = { VAR_NONE, VAR_INT, VAR_FLOAT, VAR_BOOL, VAR_STRING,
        VAR_VEC, VAR_VEC3, VAR_VEC4, VAR_FP_NATIVE, VAR_ARRAY, VAR_MAP, VAR_LIST,
        VAR_SET, VAR_COROUTINE, VAR_ASYNC };
    return kind == SlotKind::ObjectId ? ValueRef::ObjectIdStorageType() :
        kind == SlotKind::Function ? ValueRef::CallableStorageType() :
        kind == SlotKind::Iterator ? VAR_ITERATOR : types[static_cast<unsigned>(kind)];
}

inline StoragePolicy PolicyOf(SlotKind kind)
{
    switch (kind)
    {
    case SlotKind::Boxed: return StoragePolicy::Boxed;
    case SlotKind::Int: case SlotKind::Float: case SlotKind::Bool: case SlotKind::Vector2:
    case SlotKind::ObjectId: case SlotKind::Iterator: return StoragePolicy::Payload;
    case SlotKind::String: return StoragePolicy::String;
    case SlotKind::Vector3: case SlotKind::Vector4: return StoragePolicy::Vec;
    case SlotKind::Native: return StoragePolicy::Native;
    case SlotKind::Array: return StoragePolicy::Array;
    case SlotKind::Map: return StoragePolicy::Map;
    case SlotKind::List: return StoragePolicy::List;
    case SlotKind::Set: return StoragePolicy::Set;
    case SlotKind::Coroutine: return StoragePolicy::Coroutine;
    case SlotKind::Async: return StoragePolicy::Async;
    case SlotKind::Function: return StoragePolicy::Callable;
    }
    return StoragePolicy::Boxed;
}
// 정책이 참조 카운트를 소유하는가. 숫자·벡터·Boxed는 해제 대상이 아니다.
inline bool PolicyOwns(StoragePolicy policy)
{ return policy != StoragePolicy::Payload && policy != StoragePolicy::Vec && policy != StoragePolicy::Boxed; }
inline const char* StoragePolicyName(StoragePolicy policy)
{
    switch (policy)
    {
    case StoragePolicy::Payload: return "payload";
    case StoragePolicy::String: return "string";
    case StoragePolicy::Vec: return "vec";
    case StoragePolicy::Native: return "native";
    case StoragePolicy::Array: return "array";
    case StoragePolicy::Map: return "map";
    case StoragePolicy::List: return "list";
    case StoragePolicy::Set: return "set";
    case StoragePolicy::Coroutine: return "coroutine";
    case StoragePolicy::Async: return "async";
    case StoragePolicy::Module: return "module";
    case StoragePolicy::Callable: return "callable";
    case StoragePolicy::Boxed: return "boxed";
    }
    return "?";
}
// 함수 슬롯 정보 바이트: 하위 4비트 정책, 비트 4 임시 슬롯.
static const u8 SLOT_INFO_POLICY_MASK = 0x0f;
static const u8 SLOT_INFO_TEMPORARY = 0x10;
inline StoragePolicy SlotInfoPolicy(u8 info) { return static_cast<StoragePolicy>(info & SLOT_INFO_POLICY_MASK); }

struct CallStoragePlan
{
    CellLayout cells;
    std::vector<VAR_TYPE> types; // [0] 반환값, [1..] 순서가 확정된 인자
    std::vector<u8> policies;    // types와 같은 순서의 복사·해제 정책
    // PREPARE_CALL이 0으로 채우는 창 구간. 정책이 payload가 아닌 첫 슬롯부터 마지막 슬롯 다음까지다.
    // 로드 시 계산하며, 숫자만 오가는 창은 빈 구간이다.
    int zeroFirst = 0;
    int zeroEnd = 0;
    // Out 인자의 비트(0번 비트가 첫 인자). 호출이 끝나도 이 슬롯은 놓지 않고 뒤따르는 MOV 가 소유권째 가져간다.
    u32 keepMask = 0;
};

// 값 슬롯과 별개인 수명 계획. 참조를 소유할 수 있는 위치만 기록한다.
struct OwnedCell
{
    int offset;
    StoragePolicy policy;
};

// 호출·반환이 읽는 멤버를 앞에 모은다. 벡터 뒤에 두면 캐시 라인을 하나 더 건드린다.
struct SFunctionTable
{
	int					_entryOp;
	short				_argsCount;
	short				_localTempMax;
	int					_localVarCount;
	int					_localAddCount; // No Save (로드 시 계산)
	int					_stackSlotCount; // 로드 시 계산한 쓰기 범위. 다음 호출의 인자 슬롯까지 포함한다.
	FUNCTION_TYPE		_funType;
    bool IsCompilerGenerated() const { return _funType == FUNT_INTERNAL || _funType == FUNT_INIT; }
    VAR_TYPE _resultType = VAR_NONE;
    // 소유 슬롯은 인자 뒤에 연속으로 놓인다. 반환 정리는 [_releaseFirst, _releaseCount)만 돈다.
    // _releaseFirst는 첫 참조 슬롯이고, 없으면 _releaseCount와 같다.
    int _ownedCount = 0;
    int _releaseCount = 1;
    int _releaseFirst = 1;
    unsigned inlineBase = 0; // 이 함수의 인라인 명령 구간 시작
    int _endOp = 0; // 다음 함수의 첫 명령 또는 코드 끝. 이미지에는 시작 위치만 저장한다.
    CellLayout cells;
    int frameCells = 0;
    int ownedBegin = 0;
    int ownedEnd = 0;
    StoragePolicy resultPolicy = StoragePolicy::Boxed;
	// 익명 함수 생성 시 부모 프레임에서 복사할 슬롯과, 호출 프레임에서
	// 값을 받을 숨은 지역 슬롯. 캡처가 없으면 빈 벡터라 기존 함수 호출은
	// 추가 비용이 없다.
	std::vector<std::pair<short, short>> _captures;
    std::shared_ptr<const ClosureCaptureLayout> _captureLayout;
    // 검증 후 일반 실행에는 외부에서 전달받는 인자 선언만 남긴다.
    std::vector<SlotLayout> _storage;
    std::vector<OwnedCell> ownedCells;
    VAR_TYPE Declaration(int slot) const
    {
        if (!slot) return _resultType;
        if (slot < 0 || slot >= _localAddCount) return VAR_NONE;
        return StorageValueType(FindSlotKind(_storage, static_cast<short>(slot)));
    }
    std::vector<CallStoragePlan> _calls;
};

// static(상수) 슬롯 1개. BoundaryValue 가 아니라 원시 값으로 들고 있는다.
// VAR_STRING 의 StringInfo 는 CNeoVM 별 풀에서 나오고 같은 풀로 반납되어야 하므로,
// VM 경계를 넘어 공유되는 Program 이 소유하면 안 된다. 워커가 자기 VM 할당자로 실체화한다.
struct SStaticConst
{
	VAR_TYPE	_type = VAR_NONE;
	NS_INT			_int = 0;
	NS_FLOAT	_float = 0;
	bool		_bl = false;
	std::string	_str;   // VAR_STRING 전용
};

// switch/case 테이블. SStaticConst 와 같은 이유로 Program 전용 원시 표현을 쓴다.
// (VM pool / StringInfo / Var_Release / 스크립트 Map API 에 의존하지 않음)
// key 는 컴파일 타임 상수이고 strict type 비교한다.
// float 는 정확 비교가 불안정해서 case key 로 허용하지 않는다(컴파일 에러).
struct ProgramSwitchKey
{
	VAR_TYPE	_type = VAR_NONE;   // VAR_INT / VAR_STRING
	NS_INT			_int = 0;
	bool		_bl = false;
	std::string	_str;               // VAR_STRING 전용 (UTF-8 바이트 그대로)
};

struct ProgramSwitchEntry
{
	ProgramSwitchKey	key;
	int					jumpOffset = 0;  // op 단위 relative (NOP_SWITCH 다음 op 기준)
	int					next = -1;       // 같은 버킷의 다음 엔트리. -1 = 끝
};

// 읽기 전용 해시 테이블. Program 과 수명이 같고 여러 VM/워커가 공유한다.
struct ProgramSwitchTable
{
	std::vector<int>				buckets;   // hash & mask → entry index (-1 = 빈 버킷)
	std::vector<ProgramSwitchEntry>	entries;
	int								defaultOffset = 0;

	void Build();                             // entries 로부터 buckets 구성
	int  Find(const VarInfo* pKey, SwitchPath path) const;           // 매칭 실패/지원 외 타입이면 defaultOffset
};

// 소스와 디버그 이미지 모두 연결 시 한 번만 구성한다. 원본 이름이 같으면 안쪽 선언이 우선한다.
struct DebugSourceVariables
{
    struct Symbol
    {
        std::string name;
        std::size_t id;
    };
    struct Global
    {
        int slot;
        std::size_t id;
    };
    std::unordered_map<std::string, Symbol> names;
    std::vector<std::unordered_map<std::string, Global>> modules;
};

const u32 DebugContinuationsMagic = 0x544e4344; // DCNT
const u32 DebugSwitchHeadersMagic = 0x48575344; // DSWH
// 함수 첫 명령을 기준으로 한 [beginOp, endOp) 구간에서만 이 선언을 볼 수 있다.
const u32 DebugGlobalDeclarationsMagic = 0x444c4744; // DGLD
// 한 슬롯을 범위가 겹치지 않는 여러 선언이 나눠 쓸 수 있으므로 이름은 슬롯이 아니라 범위마다 둔다.
const u32 DebugLocalScopesMagic = 0x5043534c; // LSCP
struct DebugLocalScope
{
    DebugLocalScope() = default;
    DebugLocalScope(int slot, int beginOp, int endOp, int depth, const std::string& name)
        : slot(slot), beginOp(beginOp), endOp(endOp), depth(depth), name(name) {}

#if defined(_MSC_VER) && _ITERATOR_DEBUG_LEVEL != 0
    // MSVC의 반복자 검사 모드에서는 noexcept인 문자열 이동 생성자도 추적용 메모리를 할당한다.
    // 벡터가 커질 때 기존 범위는 복사해야 그 할당 실패가 terminate 대신 컴파일러로 전달된다.
    DebugLocalScope(const DebugLocalScope&) = default;
    DebugLocalScope& operator=(const DebugLocalScope&) = default;
#endif

    int slot;
    int beginOp;
    int endOp;
    int depth;
    std::string name;
};

// NOP_JMP_RANGE의 lower/upper operand. Program은 여러 VM이 공유되므로
// BoundaryValue/포인터가 아니라 슬롯 번호와 descriptor flag만 보관한다.
// 순수 수학 네이티브의 계산 함수를 인자 수와 무관하게 담는 포인터 형식. 쓸 때 원래 형식으로 되돌려 부른다.

struct ProgramRangeJump
{
	short	lower = 0;
	short	upper = 0;
	u8		flags = 0;
};

// 융합 계획은 명령·슬롯 번호만 보관한다. 워커의 값이나 포인터는 공유하지 않는다.
struct CollectionLayout
{
    ListLayout list;
    u32 recordType = 0;
    MapLayout map;
    VAR_TYPE setElement = VAR_NONE;
    bool isArray = false;
    NeoArrayElementType arrayElement = NeoArrayElementType::Bool;
};
CollectionLayout DescribeCollection(const NeoCore::TypeRegistry& types, u32 typeId, std::vector<u8>* cycleTypes = nullptr);

struct CollectionAllocation
{
    int count;
    u32 typeId;
    const CollectionLayout* layout;
};

// 컴파일된 스크립트 이미지.
// Create() 에서 1회 파싱 + 1회 코드 패치되고 이후 완전 불변이다.
// 여러 CNeoVMWorker / 여러 CNeoVM / 여러 스레드가 refcount 로 공유한다.
class CNeoVMProgram
{
	std::atomic<int> _refCount{ 1 };

	CNeoVMProgram() {}
	~CNeoVMProgram();
	CNeoVMProgram(const CNeoVMProgram&) = delete;
	CNeoVMProgram& operator=(const CNeoVMProgram&) = delete;

	bool Load(CNArchive& ar, std::string* err);
    // 함수 ID 순서와 코드 배치 순서는 다를 수 있다. 로드와 디버거가 이 순서를 공유한다.
    std::vector<int> functionOrder;
    bool PrepareFunctionCode(SFunctionTable& fun, std::string* err);
    void ReadDebugLocalScopes(CNArchive& ar);
    struct Relocations;
    bool VerifyCode(const std::vector<std::vector<u8>>& policies, std::string* err);
    bool VerifyFunction(const SFunctionTable& fun, const std::vector<u8>& policies, Relocations& patches, std::string* err);
    bool PrepareCells(const std::vector<std::vector<u8>>& policies, std::string* err);
	// 내장 API 호출의 연결 이름을 본체 번호로 바꾼다(NATIVECALL의 n1, PTRCALL → APICALL의 n2).
	// Create() 안에서 딱 한 번만 실행된다. 등록부에 없는 이름이 있으면 실패한다.
	bool PatchNativeCalls(const SFunctionTable& fun, std::string* err);
	void PatchStorageOps(const SFunctionTable& fun);
	// 지역 전용 처리와 숫자 실행 명령을 선택한 뒤 함께 실행할 명령을 묶는다.
	bool PatchLocalOps(std::string* err);

public:
	SNeoVMHeader				header;
	std::vector<SVMOperation>	code;              // 패치 완료 상태
	std::once_flag jitPrepare;
	std::atomic<NeoCore::Jit::C1State*> jitState{ nullptr };
	int							localOpCount = 0;  // 지역 전용 명령과 묶음 등으로 치환한 수(진단용)
	std::vector<SFunctionTable>	functions;
    std::vector<SVMOperation> inlineCode; // 빠른 인터프리터와 JIT가 공유한다. 원본 명령 위치는 변하지 않는다.
    bool PrepareInlineBody(int base, const SVMOperation& call,
        SVMOperation (&body)[SVMOperation::MaxInlineBody], bool jit, int* nested = nullptr,
        int prefix = 0, int tests = 0) const;
    std::vector<SlotLayout> globalStorage;
    std::map<u32, CollectionLayout> collectionLayouts;
    // 고정 구조체 필드의 원래 피연산자 및 저장 계약이다.
    struct RecordBinding
    {
        int pc;
        short key, target;
        VAR_TYPE value;
        StoragePolicy policy;
        u16 offset;
    };
    std::vector<RecordBinding> recordBindings;
    std::vector<CollectionAllocation> allocations;
    // 호출 복귀부터 마지막 소유권 이동까지. 중단한 경우에만 다음 명령 번호로 찾는다.
    struct PendingWindow { int first, last; const CallStoragePlan* plan; };
    std::vector<PendingWindow> pendingWindows;
    const CallStoragePlan* PendingPlan(const SVMOperation* next) const;
    bool ValidateCollectionLayouts(const NeoCore::TypeRegistry& types);
    void BindCycleLayouts(const NeoCore::TypeRegistry& types);
    bool LinkCollectionLayouts(std::string* error);
    const CollectionAllocation& Allocation(const SVMOperation& op) const { return allocations[~op.n23]; }
    std::vector<RowListAccess> rowListAccesses;
    std::vector<RowBinding> rowBindings; // 검증한 명령 순서. 태그 저장소와 디버거에는 논리 번호가 필요하다.
    unsigned LogicalRowField(int pc, unsigned field) const;
    std::vector<ScalarRowLayout> rowLayouts; // 타입 번호 오름차순. 인스턴스와 실행 루프는 참조하지 않는다.
    // 이미지의 상수는 0부터 위로, 전역은 0xfffe부터 아래로 배치한다.
    // 로더가 논리 번호를 복원한 뒤 실행용 포인터 기준의 부호 있는 셀 거리로 바꾼다.
    int directConstants = 32768;
    int globalBias = 0;
    int LogicalSlot(int operand, bool local = false) const
    {
        return local ? operand : DecodeDirectSlot(operand, directConstants);
    }
    int globalInitializer = -1;
    CellLayout globalCells;
    std::vector<OwnedCell> globalOwned;
    int GlobalCell(int slot) const
    {
        return slot >= 0 ? slot : globalCells[ConstantBase() + slot] - globalCells.Size();
    }
    VAR_TYPE GlobalDeclaration(int slot) const
    {
        if (slot >= 0) return slot < header._iStaticVarCount ? staticValues[slot]._type : VAR_NONE;
        return IsGlobalVariable(slot) ? StorageValueType(FindSlotKind(globalStorage, slot)) : VAR_NONE;
    }
	std::map<std::string, int>	exportFunctions;   // 함수명 → 함수 ID
	std::map<std::string, int>	exportVariables;   // 전역 변수명 → 전역 슬롯 인덱스
	std::vector<SStaticConst>	staticValues;
	std::vector<ProgramSwitchTable>	switchTables;      // NOP_SWITCH.n1 이 이 배열의 인덱스
	std::vector<ProgramRangeJump>	rangeJumps;          // NOP_JMP_RANGE.n3이 이 배열의 인덱스

	// 디버그 정보. 디버그를 꺼도 컬렉션 연산 진단에 필요한 도우미 이름은 남긴다.
	std::vector<debug_info>		debugData;
	std::map<int, std::vector<DebugLocalScope>> debugLocalScopes;
    std::unique_ptr<DebugSourceVariables> debugSourceVariables;
    std::vector<bool> debugContinuations; // 별도로 멈추지 않는 후속 명령이 있을 때만 할당한다.
    bool IsDebugContinuation(size_t op) const
    { return op < debugContinuations.size() && debugContinuations[op]; }
    std::map<int, debug_info> debugSwitchHeaders; // 선택식 명령의 원본 위치를 유지하는 추가 중단점
    std::map<int, int> debugGlobalDeclarationLines; // 전역 슬롯 → 모듈을 합친 소스의 선언 줄
	std::map<int, std::map<int, std::string>>	debugVarNames;   // 함수 ID → (스택 슬롯 → 이름)
	std::map<int, std::string>	debugGlobalNames;                // 전역 슬롯 → 이름
	std::map<int, std::string>	debugFunctionNames;              // 함수 ID → 이름


	// 실패 시 nullptr. err 이 있으면 사유를 담는다. 반환된 프로그램의 refCount 는 1.
	static CNeoVMProgram* Create(const void* pBuffer, std::size_t iSize, std::string* err = nullptr,
		const NeoCore::TypeRegistry* types = nullptr);

	void AddRef()
	{
		_refCount.fetch_add(1, std::memory_order_relaxed);
	}
	void Release()
	{
		if (_refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
			delete this;
	}

	NEOS_FORCEINLINE bool IsDebugInfo() const { return (header._dwFlag & NEO_HEADER_FLAG_DEBUG) != 0; }
	NEOS_FORCEINLINE const SVMOperation* GetCodeBegin() const { return code.data(); }

	// The pointer between globals and constants is the origin for signed slots.
	NEOS_FORCEINLINE int ConstantBase() const { return header._iGlobalVarCount + 1; }
	NEOS_FORCEINLINE bool IsGlobalVariable(int slot) const
	{ return slot <= -2 && slot >= -header._iGlobalVarCount - 1; }
	NEOS_FORCEINLINE bool IsGlobalOperand(int slot) const
	{ return IsGlobalVariable(slot) || (slot >= 0 && slot < header._iStaticVarCount); }

	const std::vector<int>& FunctionIdsInCodeOrder() const { return functionOrder; }
	int FunctionIndexAt(int opIndex) const;
	int FindFunction(const std::string& name) const
	{
		auto it = exportFunctions.find(name);
		if (it == exportFunctions.end())
			return -1;
		return (*it).second;
	}
	int FindGlobalVar(const std::string& name) const
	{
		auto it = exportVariables.find(name);
		if (it == exportVariables.end())
			return -1;
		return (*it).second;
	}
};

// 컨텍스트가 소유할 수 있는 슬롯의 열거. 호출자가 저장한 프레임(콜스택), 실행 중인 네이티브가
// 기록한 프레임과 창, 저장된 현재 프레임(_info), 대기 중인 호출 창 순서로 (슬롯 포인터, 해제 정책)을
// 넘긴다. 태그 없는 스택에서 소유 참조를 찾는 유일한 방법이며, 실행 중인 컨텍스트는 먼저 _info를
// 저장해야 한다. 반환 슬롯과 참조 위치만 방문한다. 숫자와 인라인 벡터는 소유하지 않는다.
template<typename Visitor>
inline void ForEachContextFrameSlot(CoroutineInfo* ctx, Visitor visitor, const CNeoVMProgram* workerProgram = nullptr)
{
    const CNeoVMProgram* program = ctx->_frameProgram ? ctx->_frameProgram.get() : workerProgram;
    if (program == nullptr) return;
    VarInfo* stack = ctx->m_sVarStack.data();
    const int stackSize = static_cast<int>(ctx->m_sVarStack.size());
    const std::vector<SFunctionTable>& functions = program->functions;
    auto frame = [&](int base, int functionIndex)
    {
        if (functionIndex < 0 || functionIndex >= static_cast<int>(functions.size()) || base < 0) return;
        const SFunctionTable& fun = functions[functionIndex];
        if (base < stackSize && PolicyOwns(fun.resultPolicy)) visitor(stack + base, fun.resultPolicy);
        for (const OwnedCell& owned : fun.ownedCells)
            if (owned.offset < stackSize - base) visitor(stack + base + owned.offset, owned.policy);
    };
    auto window = [&](int base, const CallStoragePlan* plan)
    {
        if (plan == nullptr || base < 0) return;
        for (int i = plan->zeroFirst; i < plan->zeroEnd && plan->cells[i] < stackSize - base; ++i)
        {
            const StoragePolicy policy = static_cast<StoragePolicy>(plan->policies[i]);
            if (PolicyOwns(policy)) visitor(stack + base + plan->cells[i], policy);
        }
    };
    for (int i = 0; i < ctx->m_sCallStack.size(); ++i)
        frame(ctx->m_sCallStack[i]._iSP_Vars, ctx->m_sCallStack[i]._functionIndex);
    for (int i = 0; i < ctx->m_sNativeFrames.size(); ++i)
    {
        const SNativeFrame& native = ctx->m_sNativeFrames[i];
        frame(native._iSP_Vars, native._functionIndex);
        window(native._window, native._plan);
    }
    frame(ctx->_info._iSP_Vars, ctx->_info._functionIndex);
    const auto& info = ctx->_info;
    const CallStoragePlan* plan = info._activePlan;
    if (!plan && info._functionIndex >= 0 && info._iSP_VarsMax > info._iSP_Vars)
        plan = program->PendingPlan(info._pCodeCurrent);
    window(info._iSP_VarsMax, plan);
}

// opcode별 어셈블리 표기는 이 공통 포맷터만 사용한다. 컴파일러와 런타임은
// 각각 자기 심볼 표를 operand/function resolver로 공급한다.
struct DebugInstructionFormatContext
{
	const CNeoVMProgram* program = nullptr;
	const SVMOperation* operation = nullptr;
	// 점프 대상 계산의 기준점. 컴파일 타임은 함수 블록 기준 상대 인덱스, 런타임은 프로그램
	// 절대 인덱스다. 포맷터는 opIndex + 1 + n1 만 계산하고 표기는 jumpLabel 에 맡기므로
	// 어느 쪽이든 그대로 동작한다.
	int opIndex = 0;
	// argIndex(1,2,3) -> "[S.3]" / "[G.7 'text']" 같은 오퍼랜드 표기.
	std::function<std::string(int)> operand;
	// 함수 ID -> 이름. 컴파일 타임이 두 가지 표기를 쓰고 있어(전체이름 vs 짧은 이름)
	// 출력을 그대로 보존하려고 둘로 나눠 둔다. 런타임은 같은 것을 넣어도 된다.
	std::function<std::string(int)> functionFull;    // NOP_CALL 용
	std::function<std::string(int)> functionShort;   // NOP_FMOV1 용
	// 점프 대상 op 인덱스 -> " 'go_3'" 같은 라벨. 라벨이 없으면 빈 문자열.
	std::function<std::string(int)> jumpLabel;
};

// 어셈블리 한 줄(개행 없음)을 만든다. outByteCount 는 바이트 덤프에 표시할
// opcode + arg flag + 유효 operand 바이트 수다.
// 반환값 false = 이 포맷터가 모르는 opcode(문자열에는 "?? op(N)" 이 들어간다).
// 에러로 볼지 말지는 호출자가 정한다 — 컴파일 타임은 컴파일 에러, 런타임은 표시만.
bool FormatDebugOperation(const DebugInstructionFormatContext& context, std::string& outAssembly,
	int* outByteCount = nullptr);

};
