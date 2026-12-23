#pragma once

#include <cassert>

#include "NeoConfig.h"
#include "NeoCoreDiagnostics.h"
#include "NeoHttp.h"
#include "NeoNumeric.h"
#include "NeoVMHash.h"
#include <memory>
namespace NeoCore { struct TypedIR; }
namespace NeoCoreBackend { struct ValueAccess; }

namespace NeoScript
{

class CNArchive;

struct INeoVMWorker;
class CNeoVM;
class CNeoVMWorker;
class CNeoVMProgram;
struct FunctionPtr;
struct VarInfo;
struct BoundaryValue;
class ValueRef;
struct ClosureInfo;
struct NeoExecContextPool;
struct SFunctionLayer;
struct SFunctions;
struct ArrayInfo;
NEOS_FORCEINLINE void Move_DestNoRelease(ValueRef v1, ValueRef v2);

// 실행 컨텍스트 풀 팩토리. 내부 동기화가 없으므로 엔진이 스레드별(thread_local)로 하나 만들어 주입한다.
// varStackSize: 각 컨텍스트의 var 스택 엔트리 수.
NeoExecContextPool* NeoExecContextPool_Create(int varStackSize = 50 * 1024);
void                NeoExecContextPool_Destroy(NeoExecContextPool* pool);

// 최상위 실행의 결과 상태.
enum NeoExecStatus
{
	NEOEXEC_COMPLETED = 0,   // 실행이 끝까지 완료됨 → 컨텍스트 반납됨
	NEOEXEC_SUSPENDED = 1,   // sleep/yield/브레이크/슬라이스 제한으로 정지 → 컨텍스트 retain(반납 안 됨), Resume 필요
	NEOEXEC_ERROR     = 2,   // 에러 → 컨텍스트 반납됨
	NEOEXEC_CANCELLED = 3,   // 작업 풀 종료 요청을 워커가 처리함
};

// 워커의 현재 실행 상태. 별도 플래그를 저장하지 않고 워커의 실제 컨텍스트/정지 상태에서 계산한다.
enum class NeoExecutionState : u8
{
	Idle,
	Running,
	SuspendedSleep,
	SuspendedDebugger,
	SuspendedSlice,
};

// 호스트가 Script 함수를 시작하려 할 때의 컨텍스트 상태.
// Nested는 실행 중인 Script의 native callback에서만 현재 컨텍스트를 재사용한다.
enum class NeoHostCallBegin : u8
{
	Acquired,
	Nested,
	Suspended,
	NoPool,
	InvalidState,
	OutOfMemory,
};

enum NeoCompileDefineTokenType
{
	NEO_DEFINE_TOKEN_IDENTIFIER,
	NEO_DEFINE_TOKEN_INT,
	NEO_DEFINE_TOKEN_FLOAT,
	NEO_DEFINE_TOKEN_STRING,
	NEO_DEFINE_TOKEN_TRUE,
	NEO_DEFINE_TOKEN_FALSE,
	NEO_DEFINE_TOKEN_NULL,
};

struct NeoCompileDefineToken
{
	NeoCompileDefineTokenType type = NEO_DEFINE_TOKEN_IDENTIFIER;
	std::string text;
};

struct NeoCompileDefines
{
	std::unordered_map<std::string, NeoCompileDefineToken> values;

	void clear() { values.clear(); }
	bool empty() const { return values.empty(); }
};

struct INeoLoader
{
	virtual bool Load(const char* pFileName, void*& pBuffer, int& iLen) = 0;
	virtual void Unload(const char* pFileName, void* pBuffer, int iLen) = 0;
	virtual const char* GetLibPath() = 0;
};


typedef int(*Neo_CFunction) (INeoVMWorker* N, FunctionPtr* pFun, short args);
typedef bool(*Neo_NativeFunction) (INeoVMWorker* N, void* pUserData, const VMString* pStr, short args);
typedef bool(*Neo_NativeProperty) (INeoVMWorker* N, void* pUserData, const VMString* pStr, ValueRef p, bool get);

#define NEO_DEFAULT_CHECKOP		(500)

struct FunctionPtr
{
	u8							_argCount;
	Neo_CFunction				_fn;
	void* _func;
};

#pragma pack(1)
struct FunctionPtrNative
{
	Neo_NativeFunction			_func;
	Neo_NativeProperty			_property;
};
#pragma pack()
struct NeoFunction
{
	// Script Function
	INeoVMWorker* _pWorker;
	int			_fun_index;

	// C Function
	FunctionPtr _fun;
};
enum VAR_TYPE : u8
{
	VAR_INT,
	VAR_FLOAT,	// float or double 
	VAR_BOOL,
	VAR_NONE,
	VAR_FUN,

	VAR_ITERATOR,
	VAR_FUN_NATIVE,
	// Non-owning temporary, confined to the atomic chained-write handler.
	VAR_REF,
	// 벡터는 모두 비할당 값이다. Vector2는 한 슬롯, 나머지는 연속 두 슬롯을 쓴다.
	VAR_VEC,
	VAR_VEC3,
	VAR_VEC4,

	// =====================================================================
	// 여기부터 alloc — IsAllocType() == (_type >= VAR_STRING)
	// 문자열 상수와 switch 키에 VAR_STRING 번호를 기록하므로 번호가 바뀌면 NEO_VER도 올린다.
	//
	// [이 열거 순서를 바꾸면 반드시 함께 할 일]
	// VAR_TYPE 을 대상으로 하는 **모든 switch 의 case 순서**도 같은 순서로 맞춰야 한다.
	// case 순서가 열거 값 순서와 어긋나면 MSVC 가 다른 디스패치/코드 배치를 골라,
	// 인터프리터에 인라인되는 Var_ReleaseInternal / Move_DestNoRelease 등이 나빠진다.
	// (실측: 어긋난 상태로 두면 벤치 전체 +5%, float_math +13%, particles +26%)
	// =====================================================================

	// --- 비순환 alloc: 리프 또는 리프 자식만 가진 배열 ---
	// 순환 참조의 당사자가 될 수 없고, 해제가 다른 객체로 내려가지 않는다.
	VAR_STRING,

	// 네이티브 Function/Property 객체. map 저장소를 갖지 않는 독립 alloc 타입이다.
	// _pUserData 는 호스트 소유의 불투명 포인터라 VM 관점에서는 리프다.
	VAR_FP_NATIVE,

	// 밀집 배열. bool/int/float/Vector2/3/4 중 한 형식만 담는다. 벡터는 직접 저장한다.
	// List와 같은 참조 의미론(대입 뒤 같은 저장소 공유)을 쓴다.
	VAR_ARRAY,

	// =====================================================================
	// 여기부터 컨테이너 alloc — IsContainerType() == (_type >= VAR_MAP)
	//
	// 자식으로 다른 alloc 객체를 든다. 그래서
	//   - 순환 참조가 생길 수 있고(참조 카운팅만으로는 회수 불가),
	//   - 해제가 자식으로 내려간다(재귀/재진입을 고려해야 하는 쪽).
	//
	// 각 타입이 무엇을 들고 있는지:
	//   MAP       MapData{key, value}          — 키도 값도 컨테이너가 될 수 있다
	//   LIST      VarInfo 배열과 목록 배치표
	//   SET       SetData{key}
	//   COROUTINE CoroutineInfo::m_sVarStack   — 실행 컨텍스트의 var 스택
	//   MODULE    CNeoVMWorker 의 전역 + var 스택
	//   ASYNC     AsyncInfo::_LockReferance    — 완료까지 자기 자신을 붙들어 두는 참조
	// =====================================================================
	VAR_MAP,
	VAR_LIST,
	VAR_SET,
	VAR_COROUTINE,
	VAR_MODULE,
	VAR_ASYNC,
	// 익명 함수가 생성 시점에 복사한 상위 지역 VarInfo 묶음. 함수 인덱스만
	// 가진 VAR_FUN과 달리 호출 가능한 인스턴스이며, 자식 VarInfo를 소유한다.
	VAR_CLOSURE,
};

// 벡터 성분 수 계산과 할당·컨테이너 판정에 쓰는 연속 구간을 고정한다.
static_assert(VAR_VEC + 1 == VAR_VEC3 && VAR_VEC3 + 1 == VAR_VEC4 && VAR_VEC4 + 1 == VAR_STRING,
    "VAR_TYPE: 벡터 구간 바로 뒤에 alloc 구간이 와야 한다");
static_assert(VAR_ARRAY + 1 == VAR_MAP, "VAR_TYPE: 리프 alloc 구간 바로 뒤에 컨테이너 구간이 와야 한다");
static_assert(VAR_MAP < VAR_CLOSURE, "VAR_TYPE: 컨테이너 구간이 열거 맨 뒤여야 한다");

struct SNeoVMAllocStats
{
	int strings = 0;
	int maps = 0;
	int lists = 0;
	int sets = 0;
	int coroutines = 0;
	int modules = 0;
	int asyncs = 0;
	int closures = 0;
	int arrays = 0;
	// VM이 풀 밖에서 직접 보유하는 가변 buffer의 논리적 바이트 합계. 현재는 ArrayInfo
	// 원소 payload가 기여하며, 이후 같은 종류의 저장소도 이 카운터에 합산한다.
	long long bufferBytes = 0;
	// VM 메모리풀이 OS 에서 확보해 들고 있는 총 바이트(사용중 + 여유). 풀은 반납해도 페이지를
	// 돌려주지 않으므로 이 값이 곧 실제 점유량이다. 전역 조회면 모든 VM 의 오브젝트 풀 +
	// 스레드별 실행 컨텍스트 풀(var 스택 포함) 합계, VM 단위 조회면 그 VM 의 오브젝트 풀만.
	// 컬렉션이 따로 잡는 힙(ListInfo/MapInfo 의 _Bucket, StringInfo 의 문자열 본문)과
	// ArrayInfo의 원소 payload(bufferBytes)는 풀 밖이라 제외한다.
	long long poolBytes = 0;
	// 반납되어 놀고 있는 문자열 노드가 아직 붙들고 있는 문자 버퍼 합계.
	// poolBytes 에는 안 잡히는 값이다(풀 밖 힙). 이게 계속 크면 유지 임계값을 낮춰야 한다.
	long long stringIdleBytes = 0;
};

void GetNeoVMAllocStats(SNeoVMAllocStats& outStats);
bool GetNeoVMAllocStats(CNeoVM* pVM, SNeoVMAllocStats& outStats);

struct CoroutineInfo;
struct StringInfo;
struct MapInfo;
struct ListInfo;
struct SetInfo;
struct AsyncInfo;
struct MapNode;
struct SetNode;

// system.array의 원소 형식. bool은 비트, int/float은 원시 배열, 벡터는 원소당 한두 슬롯에 저장한다.
enum class NeoArrayElementType : u8
{
	Bool,
	Int,
	Float,
	Vector2,
	Vector3,
	Vector4,
	Int32,
	Float32,
};

// 순환 수집 후보의 intrusive FIFO 링크와 수명 상태. 후보 큐에 없을 때는
// _cyclePrev == owner 를 유지해 별도 queued 플래그 없이 중복 등록을 막는다.
template<typename T>
struct CycleState
{
	// 후보에서 분리된 객체는 같은 공간에 파괴 스택의 다음 객체를 보관한다.
	union { T* _cycleNext; void* _destroyNext; };
	T* _cyclePrev;
	bool _destroying;
	bool _cycleCollecting;
	bool _mayContainContainerChild;
	// 순환 수집 중에만 쓰는 임시 상태다. x64에서는 기존 bool 뒤의 padding을
	// 사용하므로 CycleState 크기는 24B 그대로다.
	u8   _cycleColor;
	union { int _cycleScratchRefCount; VAR_TYPE _destroyNextType; };

	NEOS_FORCEINLINE void Init(T* owner)
	{
		_cycleNext = nullptr;
		_cyclePrev = owner;
		_destroying = false;
		_cycleCollecting = false;
		_mayContainContainerChild = false;
		_cycleColor = 0;
		_cycleScratchRefCount = 0;
	}
	NEOS_FORCEINLINE bool IsQueued(T* owner) const
	{
		return _cyclePrev != owner;
	}
};

// 네이티브 객체의 Function/Property와 사용자 데이터. MapInfo와 의도적으로
// 분리되어 일반 map/set 탐색과 네이티브 객체가 서로의 메모리 비용을 만들지 않는다.
struct FunctionPropertyInfo
{
	int				_refCount;
	FunctionPtrNative	_fun;
	void*				_pUserData;
	// 호출 컨텍스트와 별개인 호스트 객체 식별자. 반환 래퍼/스크립트 인스턴스가
	// 달라도 (등록 타입, 호스트 핸들)이 같으면 동일한 객체다. null 타입은 구 API다.
	const void*		_identityType;
	const void*		_identityObject;
	std::shared_ptr<void> _payloadOwner; // 네이티브 값의 별칭들이 선택적으로 바인딩 수명을 공유한다.
};

#pragma pack(1)
struct CollectionIterator
{
	union
	{
		MapNode* _pTableNode;
		SetNode* _pSetNode;
		int			_iListOffset;
		int			_iStringOffset;
	};
};
#pragma pack()

// 실행 슬롯은 값 8바이트만 보관한다. 타입과 수명은 소유 프레임·컨테이너의 고정 서술자에 있다.
// Vector3·Vector4·Quaternion은 연속 두 슬롯, 나머지 값은 한 슬롯을 사용한다.
NEOS_FORCEINLINE bool IsVectorType(VAR_TYPE type) { return type >= VAR_VEC && type <= VAR_VEC4; }
NEOS_FORCEINLINE int VectorDimensionOf(VAR_TYPE type) { return IsVectorType(type) ? type - VAR_VEC + 2 : 0; }
NEOS_FORCEINLINE bool IsWideVector(VAR_TYPE type) { return type == VAR_VEC3 || type == VAR_VEC4; }
NEOS_FORCEINLINE int SlotWidth(VAR_TYPE type) { return 1 + static_cast<int>(IsWideVector(type)); }
NEOS_FORCEINLINE bool IsOwnedType(VAR_TYPE type) { return type >= VAR_STRING; }

// 이미지와 디버거는 논리 슬롯 번호를 유지한다. 실행 시에는 로더가 계산한 셀 오프셋을 쓴다.
struct CellLayout
{
    std::vector<int> offsets;
    template<class Types>
    void Build(const Types& types, size_t count)
    {
        offsets.resize(count + 1);
        int cells = 0;
        for (size_t i = 0; i < count; ++i)
        {
            offsets[i] = cells;
            cells += SlotWidth(types[i]);
        }
        offsets[count] = cells;
    }
    int operator[](size_t i) const { return offsets[i]; }
    int Size() const { return offsets.back(); }
};

struct VarInfo
{
	union
	{
		bool		_bl;
		CoroutineInfo* _cor;
		StringInfo* _str;
		MapInfo* _tbl;
		ListInfo* _lst;
		SetInfo* _set;
		FunctionPtr* _funPtr; // C Native
		FunctionPropertyInfo* _fpNative; // VAR_FP_NATIVE
		NS_INT			_int;
		NS_FLOAT	_float;
		int			_fun_index;
		INeoVMWorker* _module;
		AsyncInfo*	_async;
		ClosureInfo*	_closure;
		CollectionIterator	_it;

		float _vecXY[2]; // 2성분 벡터는 값 영역 안에 직접 보관한다.
		ArrayInfo*	_array; // VAR_ARRAY 밀집 원시 배열
		VarInfo* _ref; // VAR_REF: never stored in script values
	};

    VarInfo() : _int(0) {}
};
static_assert(sizeof(VarInfo) == 8, "VM payload must be exactly eight bytes");

// 두 슬롯의 바이트를 통째로 옮긴다. 16바이트 정렬이나 float[4] 별칭을 가정하지 않는다.
NEOS_FORCEINLINE void CopyWide(VarInfo* dst, const VarInfo* src)
{
    // 원본을 먼저 읽으면 자기 대입과 겹치는 범위 모두 같은 코드로 처리한다.
    unsigned char bytes[2 * sizeof(VarInfo)];
    std::memcpy(bytes, src, sizeof(bytes));
    std::memcpy(static_cast<void*>(dst), bytes, sizeof(bytes));
}

// 호스트 호출·컴파일 상수·GC 작업 항목처럼 독립된 값 경계에서만 타입과 최대 두 슬롯을 함께 보관한다.
struct BoundaryValue : VarInfo
{
	friend class ValueRef;
private:
    VarInfo _upper;
	VAR_TYPE	_type;
	NEOS_FORCEINLINE void SetType(VAR_TYPE t) { _type = t; }
	NEOS_FORCEINLINE void SetVecType(int count) { _type = count == 2 ? VAR_VEC : count == 3 ? VAR_VEC3 : VAR_VEC4; }
	NEOS_FORCEINLINE void SetInlineVec(float x, float y)
	{
		SetVecType(2); _vecXY[0] = x; _vecXY[1] = y;
	}

	NEOS_FORCEINLINE void ClearType()
	{
		_type = VAR_NONE;
	}

	friend struct INeoVMWorker;
	friend struct NeoCoreBackend::ValueAccess;
	friend class CNeoVM;
	friend class CNeoVMWorker;
	friend struct MapInfo;
	friend struct ListInfo;
	friend struct SetInfo;
	friend struct ArrayInfo;
	friend struct SFunctionLayer;
	friend struct SFunctions;
	friend void Move_DestNoRelease(ValueRef v1, ValueRef v2);
public:

	NEOS_FORCEINLINE BoundaryValue() { _type = VAR_NONE; }
	BoundaryValue(ValueRef value);
	ValueRef operator&();
	ValueRef operator&() const;
	NEOS_FORCEINLINE BoundaryValue(VAR_TYPE t) { _type = t; }
	NEOS_FORCEINLINE BoundaryValue(NS_INT v) { _type = VAR_INT; _int = v; }

	NEOS_FORCEINLINE VAR_TYPE GetType() const { return _type; }
	// 풀 객체 + refcount 를 쓰는 타입인가. 대입/해제 때 참조 카운트를 만져야 하는지 판정.
	NEOS_FORCEINLINE bool IsAllocType()
	{
		return IsOwnedType(_type);
	}
	// alloc 타입 중 **다른 alloc 객체를 자식으로 들 수 있는가**.
	// 참이면 순환 참조의 당사자가 될 수 있고, 해제가 자식으로 내려간다.
	// 열거 배치가 이 판정을 단일 비교로 만들어 준다(VAR_MAP 이 컨테이너 구간의 시작).
	NEOS_FORCEINLINE bool IsContainerType()
	{
		return ((_type >= VAR_MAP));
	}
	NEOS_FORCEINLINE bool IsTrue()
	{
		if (VAR_BOOL == _type)
			return _bl;
		return false;
	}
	NEOS_FORCEINLINE bool IsNumber()
	{
		return (VAR_INT == _type || VAR_FLOAT == _type);
	}
	NEOS_FORCEINLINE bool IsVector() const
	{
		return IsVectorType(_type);
	}
	// 벡터가 아니면 0. 내부 저장 방식과 무관하게 같은 성분 수를 돌려준다.
	NEOS_FORCEINLINE int VectorComponentCount() const
	{
		return VectorDimensionOf(_type);
	}
	NEOS_FORCEINLINE float VectorComponent(int index) const;
	NEOS_FORCEINLINE void CopyVectorComponents(float* out) const;
	// 컴파일 때 차원이 확정된 내부 경로는 런타임 성분 수로 복사 길이를 고르지 않는다.
	template<int Dimension> NEOS_FORCEINLINE void CopyVectorComponents(float* out) const;
	NEOS_FORCEINLINE NS_FLOAT GetFloatNumber()
	{
		if (VAR_INT == _type) return (NS_FLOAT)_int;
		if (VAR_FLOAT == _type) return (NS_FLOAT)_float;
		return 0;
	}

	bool MapInsertFloat(const std::string& pKey, NS_FLOAT value);
	bool MapFindFloat(const std::string& pKey, NS_FLOAT& value);

	bool ListInsertFloat(int idx, NS_FLOAT value);
	bool ListFindFloat(int idx, NS_FLOAT& value);
	bool SetListIndexer(VMHash<int>* pIndexer);

	// 벡터 Get (호스트/엔진용). VAR_VEC* 전용 — 리스트 폴백 없음.
	// Quaternion 은 엔진 컨벤션대로 wxyz 순서, Vector4 는 xyzw.
	// Set 은 이전 값 해제와 4성분 저장소 할당을 위해 VM을 경유한다.
	// 세팅은 INeoVMWorker::Var_SetVec2/3/4/Quat 를 쓴다.
	// 성공/실패 모두 해당 성분 수만 쓴다. 남는 레인은 호출자 몫이다.
	bool GetVec2(float out[2]);
	bool GetVec3(float out[3]);
	bool GetVec4(float out[4]); // xyzw
	bool GetQuat(float out[4]); // wxyz
};


// 타입 바이트의 읽기 전용 표시. 뷰가 가리키는 바이트에 이 비트가 켜져 있으면 공유하는 저장 표현
// 식별자라 SetType이 쓰지 않는다. 경계 값(BoundaryValue::_type)은 실제 태그만 담아
// 비트가 꺼져 있고, 거기에만 쓴다. VAR_TYPE의 실제 값은 모두 이 비트 아래에 있어야 한다.
#define NEOS_TYPE_READONLY 0x80
// 리터럴 타입으로 만든 뷰와 null 뷰가 가리키는 읽기 전용 셀. g_typeIdentity[t] == (t | NEOS_TYPE_READONLY).
// 정적 배열이라 주소가 프로그램 수명 내내 유효하고, 1바이트 원소라 정렬 조건이 없다.
extern const VAR_TYPE g_typeIdentity[NEOS_TYPE_READONLY];

// 함수의 고정 슬롯이나 컨테이너 원소를 빌려 쓰는 뷰. 값 자체에는 태그를 쓰지 않는다.
// 경계 전용 뷰: 태그 있는 경계 값(BoundaryValue)이나 선언 타입이 고정된 슬롯을 같은 API로 다룬다.
// 인터프리터 핫 패스는 이 뷰를 만들지 않고 VarInfo*와 명령에 실린 정책만 쓴다.
// 포인터 둘로 16바이트다. 타입은 항상 type_가 가리키는 바이트에서 읽고, 그 바이트의 읽기 전용 비트가
// 경계 값(쓰기 가능)과 고정 슬롯(선언 타입, 쓰지 않음)을 가른다. 분기 대신 마스크 하나로 끝난다.
class ValueRef
{
    VarInfo* value_ = nullptr;
    // 타입 바이트. 경계 값이면 그 값의 _type, 고정 뷰와 리터럴·null 뷰면
    // g_typeIdentity의 셀이다. null 포인터가 되는 일은 없으므로 GetType은 value_를 보지 않고도 안전하다.
    VAR_TYPE* type_ = const_cast<VAR_TYPE*>(&g_typeIdentity[VAR_NONE]);
    static VAR_TYPE* ReadOnlyCell(VAR_TYPE type)
    {
        assert(static_cast<unsigned>(type) < NEOS_TYPE_READONLY);
        return const_cast<VAR_TYPE*>(&g_typeIdentity[static_cast<unsigned>(type)]);
    }
public:
    ValueRef() {}
    ValueRef(std::nullptr_t) {}
    ValueRef(BoundaryValue* value) : value_(value), type_(value ? &value->_type : ReadOnlyCell(VAR_NONE)) {}
    ValueRef(const BoundaryValue* value) : ValueRef(const_cast<BoundaryValue*>(value)) {}
    // 리터럴 선언 타입. 읽기 전용 셀을 가리키므로 SetType은 계약 검사만 한다.
    ValueRef(VarInfo* value, VAR_TYPE type) : value_(value), type_(ReadOnlyCell(type)) {}
    VarInfo* operator->() const { return value_; }
    VarInfo* Data() const { return value_; }
    NEOS_FORCEINLINE bool IsBoundary() const { return (*type_ & NEOS_TYPE_READONLY) == 0; }
    explicit operator bool() const { return value_ != nullptr; }
    bool operator!() const { return value_ == nullptr; }
    bool operator==(ValueRef other) const { return value_ == other.value_; }
    bool operator!=(ValueRef other) const { return value_ != other.value_; }
    bool operator<(ValueRef other) const { return value_ < other.value_; }
    bool operator>(ValueRef other) const { return value_ > other.value_; }
    bool operator<=(ValueRef other) const { return value_ <= other.value_; }
    bool operator>=(ValueRef other) const { return value_ >= other.value_; }
    ValueRef operator&() const { return *this; }
    // 이 두 값은 값 태그가 아니라 불변 배치표의 저장 표현 식별자다. 읽기 전용 비트 아래의 맨 위 번호를 쓴다.
    static constexpr VAR_TYPE CallableStorageType() { return static_cast<VAR_TYPE>(NEOS_TYPE_READONLY - 1); }
    static constexpr VAR_TYPE ObjectIdStorageType() { return static_cast<VAR_TYPE>(NEOS_TYPE_READONLY - 2); }
    int FunctionIndex() const
    { assert(GetType() == VAR_FUN); return DeclaredType() == CallableStorageType() ? static_cast<int>(NS_UINT(value_->_int) >> 1) : value_->_fun_index; }
    void SetFunctionIndex(int index) const
    {
        SetType(VAR_FUN);
        if (DeclaredType() == CallableStorageType()) value_->_int = static_cast<NS_INT>((NS_UINT(index) << 1) | 1);
        else { value_->_int = 0; value_->_fun_index = index; }
    }
    // 경계 값과 호출 가능한 슬롯은 실제 값을 확인해야 한다.
    static bool MayStoreContainer(VAR_TYPE type)
    {
        return type == VAR_NONE || (type >= VAR_MAP && type <= VAR_CLOSURE) || type == CallableStorageType();
    }
    // 범용 쓰기는 슬롯을 지우기 전에 실제 값이 고정 저장형과 호환되는지 확인한다.
    static bool AcceptsStorage(VAR_TYPE declared, VAR_TYPE actual)
    {
        if (declared == VAR_NONE || declared == actual) return true;
        if (declared == CallableStorageType()) return actual == VAR_FUN || actual == VAR_CLOSURE || actual == VAR_NONE;
        if (declared == ObjectIdStorageType()) return actual == VAR_INT || actual == VAR_NONE;
        return actual == VAR_NONE && IsOwnedType(declared);
    }
    // 읽기 전용 비트를 벗긴 선언 타입. 분기 없이 로드 하나와 마스크 하나다.
    NEOS_FORCEINLINE VAR_TYPE DeclaredType() const { return static_cast<VAR_TYPE>(*type_ & ~NEOS_TYPE_READONLY); }
    // 인터프리터의 경계 연산이 명령마다 부르므로 반드시 인라인한다. 숫자·없음·함수·반복자는 저장 표현이
    // 곧 타입이라 먼저 돌려주고, 참조 저장만 고정 슬롯의 0 payload를 null로 푼다.
    NEOS_FORCEINLINE VAR_TYPE GetType() const
    {
        const VAR_TYPE type = DeclaredType();
        if (type < VAR_FUN_NATIVE) return type;
        if (type >= ObjectIdStorageType()) return StorageIdentityType(type);
        if (!IsBoundary() && (IsOwnedType(type) || type == VAR_FUN_NATIVE) && value_->_int == 0) return VAR_NONE;
        return type;
    }
    // 함수 슬롯은 같은 정적 함수 타입 안에서 이름 함수 ID와 캡처 포인터를 표현하고, 객체 ID 슬롯은 0을 null로 본다.
    VAR_TYPE StorageIdentityType(VAR_TYPE type) const
    {
        if (type == CallableStorageType())
            return value_->_int == 0 ? VAR_NONE : (NS_UINT(value_->_int) & 1) ? VAR_FUN : VAR_CLOSURE;
        return value_->_int == 0 ? VAR_NONE : VAR_INT;
    }
    // 경계 값의 태그만 쓴다. 읽기 전용 바이트(고정 슬롯의 선언 타입, 리터럴 셀)에 쓰려는 것은 VM 내부의 계약
    // 위반이라 Debug에서 assert로 잡고 Release에서는 쓰지 않는다. 고정 슬롯은 선언 타입과 같은 타입, null,
    // 그리고 저장 식별자가 허용하는 실제 타입만 받을 수 있다.
    NEOS_FORCEINLINE void SetType(VAR_TYPE type) const
    {
        if (IsBoundary()) { *type_ = type; return; }
        assert(type == DeclaredType() || type == VAR_NONE ||
            (DeclaredType() == ObjectIdStorageType() && type == VAR_INT) ||
            (DeclaredType() == CallableStorageType() && (type == VAR_FUN || type == VAR_CLOSURE)));
    }
    NEOS_FORCEINLINE void ClearType() const
    {
        value_->_int = 0;
        if (IsBoundary()) *type_ = VAR_NONE;
        else if (IsWideVector(DeclaredType())) value_[1]._int = 0;
    }
    void SetVecType(int count) const { SetType(count == 2 ? VAR_VEC : count == 3 ? VAR_VEC3 : VAR_VEC4); }
    void SetInlineVec(float x, float y) const { SetVecType(2); value_->_vecXY[0] = x; value_->_vecXY[1] = y; }
    NEOS_FORCEINLINE bool IsAllocType() const { return IsOwnedType(GetType()); }
    NEOS_FORCEINLINE bool IsContainerType() const { return GetType() >= VAR_MAP; }
    NEOS_FORCEINLINE bool IsNumber() const { return GetType() == VAR_INT || GetType() == VAR_FLOAT; }
    bool IsVector() const { return IsVectorType(GetType()); }
    NEOS_FORCEINLINE bool IsTrue() const { return GetType() == VAR_BOOL && value_->_bl; }
    int VectorComponentCount() const { return VectorDimensionOf(GetType()); }
    NS_FLOAT GetFloatNumber() const { return GetType() == VAR_INT ? static_cast<NS_FLOAT>(value_->_int) : GetType() == VAR_FLOAT ? value_->_float : 0; }
    float VectorComponent(int index) const;
    void CopyVectorComponents(float* out) const;
    template<int Dimension> void CopyVectorComponents(float* out) const;
    bool GetVec2(float out[2]) const;
    bool GetVec3(float out[3]) const;
    bool GetVec4(float out[4]) const;
    bool GetQuat(float out[4]) const;
    bool MapInsertFloat(const std::string& key, NS_FLOAT v) const;
    bool MapFindFloat(const std::string& key, NS_FLOAT& v) const;
    bool ListInsertFloat(int index, NS_FLOAT v) const;
    bool ListFindFloat(int index, NS_FLOAT& v) const;
    bool SetListIndexer(VMHash<int>* indexer) const;
    void CopyPayload(ValueRef source) const
    {
        // 원본 타입은 한 번만 읽는다. SetType의 태그 쓰기 뒤에 다시 읽으면 로드가 되풀이된다.
        const VAR_TYPE type = source.GetType();
        SetType(type);
        if (type == VAR_NONE) value_->_int = 0;
        else if (type == VAR_FUN) SetFunctionIndex(source.FunctionIndex());
        else if (IsWideVector(type)) CopyWide(value_, source.value_);
        else *value_ = *source.value_;
    }
    class Element;
    Element operator*() const;
};
class ValueRef::Element : public ValueRef
{
public:
    Element(ValueRef value) : ValueRef(value) {}
    Element& operator=(const Element& other) { CopyPayload(other); return *this; }
    Element& operator=(const BoundaryValue& other) { CopyPayload(&other); return *this; }
    Element& operator=(ValueRef other) { CopyPayload(other); return *this; }
};
inline ValueRef::Element ValueRef::operator*() const { return Element(*this); }
inline BoundaryValue::BoundaryValue(ValueRef value) : VarInfo(*value.Data()), _type(value.GetType())
{
    if (IsWideVector(_type)) CopyWide(this, value.Data());
    else if (_type == VAR_FUN) { _int = 0; _fun_index = value.FunctionIndex(); }
}
// 고정 슬롯(선언 타입 payload)을 함수 슬롯 표현까지 풀어 경계 값으로 복사한다.
inline BoundaryValue BoundaryFromSlot(const VarInfo* slot, VAR_TYPE declared)
{ return BoundaryValue(ValueRef(const_cast<VarInfo*>(slot), declared)); }
inline ValueRef BoundaryValue::operator&() { return ValueRef(this); }
inline ValueRef BoundaryValue::operator&() const { return ValueRef(this); }
inline bool ValueRef::GetVec2(float out[2]) const { BoundaryValue v(*this); return v.GetVec2(out); }
inline bool ValueRef::GetVec3(float out[3]) const { BoundaryValue v(*this); return v.GetVec3(out); }
inline bool ValueRef::GetVec4(float out[4]) const { BoundaryValue v(*this); return v.GetVec4(out); }
inline bool ValueRef::GetQuat(float out[4]) const { BoundaryValue v(*this); return v.GetQuat(out); }
inline bool ValueRef::MapInsertFloat(const std::string& key, NS_FLOAT v) const { BoundaryValue b(*this); return b.MapInsertFloat(key,v); }
inline bool ValueRef::MapFindFloat(const std::string& key, NS_FLOAT& v) const { BoundaryValue b(*this); return b.MapFindFloat(key,v); }
inline bool ValueRef::ListInsertFloat(int index, NS_FLOAT v) const { BoundaryValue b(*this); return b.ListInsertFloat(index,v); }
inline bool ValueRef::ListFindFloat(int index, NS_FLOAT& v) const { BoundaryValue b(*this); return b.ListFindFloat(index,v); }
inline bool ValueRef::SetListIndexer(VMHash<int>* indexer) const { BoundaryValue b(*this); return b.SetListIndexer(indexer); }

// 복사·해제 정책. 언어 타입이 아니라 VM이 슬롯 payload를 다루는 방식이다.
// argFlag 하위 4비트(NEOS_OP_SUB_MASK)에 실리므로 16개 안에 들어야 한다.
// Payload는 참조 카운트가 없는 8바이트 값, Vec은 두 슬롯 값이며 소유 참조는 종류별로 해제한다.
enum class StoragePolicy : u8
{
    Payload = 0, String, Vec, Native, Array, Map, List, Set, Coroutine, Async, Module, Callable,
    Boxed = 15 // 컴파일러가 종류를 정하지 못한 슬롯. 해제할 수 없으므로 디버그 빌드에서 검출한다.
};
inline StoragePolicy PolicyOfType(VAR_TYPE type)
{
    switch (type)
    {
    case VAR_FUN: return StoragePolicy::Callable;
    case VAR_VEC3:
    case VAR_VEC4: return StoragePolicy::Vec;
    case VAR_STRING: return StoragePolicy::String;
    case VAR_FP_NATIVE: return StoragePolicy::Native;
    case VAR_ARRAY: return StoragePolicy::Array;
    case VAR_MAP: return StoragePolicy::Map;
    case VAR_LIST: return StoragePolicy::List;
    case VAR_SET: return StoragePolicy::Set;
    case VAR_COROUTINE: return StoragePolicy::Coroutine;
    case VAR_MODULE: return StoragePolicy::Module;
    case VAR_ASYNC: return StoragePolicy::Async;
    case VAR_CLOSURE: return StoragePolicy::Callable;
    default: break;
    }
    if (type == ValueRef::CallableStorageType()) return StoragePolicy::Callable;
    return StoragePolicy::Payload;
}

// 경계 값의 태그는 일반 VM 슬롯의 크기에 포함되지 않는다.
static_assert(sizeof(BoundaryValue) == 24, "Two cells and a boundary tag");
// 뷰는 값 포인터와 타입 바이트 포인터뿐이다. 멤버를 더하면 인라인된 경계 연산마다 복사와 스필이 늘어난다.
static_assert(sizeof(ValueRef) == 2 * sizeof(void*), "ValueRef must stay two pointers");
static_assert(VAR_CLOSURE < NEOS_TYPE_READONLY, "VAR_TYPE values must leave the read-only bit clear");

enum NeoDebugStopReason
{
	NEO_DEBUG_STOP_NONE = 0,
	NEO_DEBUG_STOP_BREAKPOINT,
	NEO_DEBUG_STOP_STEP,
	NEO_DEBUG_STOP_PAUSE,
	NEO_DEBUG_STOP_EXCEPTION,
};

struct NeoDebugLocation
{
	int opIndex = -1;
	int file = -1;
	int line = -1;
	int callDepth = 0;
};

struct NeoDebugBreakpoint
{
	int file = -1;
	int line = -1;
};

struct NeoDebugStackFrame
{
	int frameId = 0;
	int functionId = -1;
	std::string functionName;
	int file = -1;
	int line = -1;
	int opIndex = -1;
	int stackBase = 0;
	int argsCount = 0;
	int localCount = 0;
	int tempCount = 0;
};

struct NeoDebugVariable
{
	std::string name;
	std::string type;
	std::string value;
	int stackIndex = -1;
	std::vector<NeoDebugVariable> children;
	NeoCore::DebugVariableScope scope = NeoCore::DebugVariableScope::Child;
};

struct INeoVMDebugListener
{
	virtual void OnNeoDebugStopped(INeoVMWorker* worker, const NeoDebugLocation& location, NeoDebugStopReason reason) = 0;
};

struct INeoVMWorker
{
protected:
	std::vector<BoundaryValue>* _args = nullptr;
	CNeoVM* _pVM;

	u32						_idWorker;
	int	_BytesSize = 0;
public:
	inline void* GetVMPointer() { return _pVM; }
	inline u32 GetWorkerID() { return _idWorker; }
	inline int GetBytesSize() { return _BytesSize; }

	virtual void GC() =0;
	virtual ValueRef GetReturnVar() =0;
	virtual ValueRef GetStackVar(int idx) =0;
	virtual bool ResetVarType(ValueRef p, VAR_TYPE type, int capa = 0) =0;
	virtual void DebugSetListener(INeoVMDebugListener* listener) = 0;
	virtual void DebugSetBreakpoints(const std::vector<int>& lines) = 0;
	virtual void DebugSetBreakpoints(const std::vector<NeoDebugBreakpoint>& breakpoints) = 0;
	virtual void DebugContinue() = 0;
	virtual void DebugStepInto() = 0;
	virtual void DebugStepOver() = 0;
	virtual void DebugStepOut() = 0;
	virtual void DebugPause() = 0;
	virtual bool DebugIsPaused() = 0;
	virtual void DebugGetStackTrace(std::vector<NeoDebugStackFrame>& frames) = 0;
	virtual void DebugGetFrameVariables(int frameId, std::vector<NeoDebugVariable>& vars) = 0;
	virtual void DebugGetExecutableLocations(std::vector<NeoDebugLocation>& locations) = 0;

	static void neo_pushcclosureNative(FunctionPtrNative* pOut, Neo_NativeFunction pFun)
	{
		pOut->_func = pFun;
	}
	static void neo_pushcclosureNative(FunctionPtrNative* pOut, Neo_NativeProperty property)
	{
		pOut->_property = property;
	}
	static void neo_pushcclosure(FunctionPtr* pOut, Neo_CFunction fn, void* pFun)
	{
		pOut->_fn = fn;
		pOut->_func = pFun;
	}
	void Var_Release(ValueRef d);
	// alloc 여부를 이미 확인한 호출자용 — 재검사를 건너뛴다.
	void Var_ReleaseAlloc(ValueRef d);
	void Var_SetNone(ValueRef d);

protected:
	// 공유 중인 리프/비순환 list는 full release dispatcher를 거치지 않고
	// refcount만 내린다. false면 마지막 참조 또는 순환 후보라 fallback한다.

	NEOS_FORCEINLINE bool Var_ReleaseStringFast(ValueRef d);
	NEOS_FORCEINLINE bool Var_ReleaseListFast(ValueRef d);
	NEOS_FORCEINLINE bool Var_ReleaseArrayFast(ValueRef d);

public:

	virtual void Var_Move(ValueRef v1, ValueRef v2) =0;


	void PushInt(NS_INT v)
	{
		BoundaryValue d;
		d.SetType(VAR_INT);
		d._int = v;
		_args->push_back(d);
	}
	void PushFloat(NS_FLOAT v)
	{
		BoundaryValue d;
		d.SetType(VAR_FLOAT);
		d._float = v;
		_args->push_back(d);
	}
	void PushString(const char* p);
	void PushBool(bool b)
	{
		BoundaryValue d;
		d.SetType(VAR_BOOL);
		d._bl = b;
		_args->push_back(d);
	}
	void PushNeoFunction(NeoFunction v);

	NS_INT PopInt(ValueRef V)
	{
		switch (V.GetType())
		{
		case VAR_INT:
			return V->_int;
		case VAR_FLOAT:
			return NeoFloatToInt(V->_float);
		default:
			break;
		}
		return -1;
	}
	NS_FLOAT PopFloat(ValueRef V)
	{
		switch (V.GetType())
		{
		case VAR_INT:
			return (NS_FLOAT)V->_int;
		case VAR_FLOAT:
			return V->_float;
		default:
			break;
		}
		return -1;
	}
	const char* PopString(ValueRef V);
	const std::string* PopStlString(ValueRef V);
	bool PopBool(ValueRef V)
	{
		if (V.GetType() == VAR_BOOL)
			return V->_bl;

		return false;
	}
	NeoFunction PopNeoFunction(ValueRef V)
	{
		NeoFunction r;
		if (V.GetType() == VAR_FUN)
		{
			r._pWorker = this;
			r._fun_index = V.FunctionIndex();
		}
		else
		{
			r._pWorker = nullptr;
			r._fun_index = -1;
		}
		return r;
	}

	bool GetArg_StlString(int idx, std::string &r);
	bool GetArg_Int(int idx, NS_INT& r);
	bool GetArg_Float(int idx, NS_FLOAT& r);
	bool GetArg_Bool(int idx, bool &r);

	inline void push(char ret) { PushInt(ret); }
	inline void push(unsigned char ret) { PushInt(ret); }
	inline void push(short ret) { PushInt(ret); }
	inline void push(unsigned short ret) { PushInt(ret); }
	inline void push(long ret) { PushInt(ret); }
	inline void push(unsigned long ret) { PushInt(ret); }
	inline void push(int ret) { PushInt(ret); }
	inline void push(unsigned int ret) { PushInt(ret); }
	inline void push(NS_FLOAT ret) { PushFloat(ret); }
	inline void push(char* ret) { PushString(ret); }
	inline void push(const char* ret) { PushString(ret); }
	inline void push(bool ret) { PushBool(ret); }
	inline void push(long long ret) { PushInt((NS_INT)ret); }
	inline void push(unsigned long long ret) { PushInt((NS_INT)ret); }
	inline void push(NeoFunction ret) { PushNeoFunction(ret); }

	inline void		_read(ValueRef V, std::string*& r) { r = (std::string*)PopStlString(V); }
	inline void		_read(ValueRef V, char*& r) { r = (char*)PopString(V); }
	inline void		_read(ValueRef V, const char*& r) { r = PopString(V); }
	inline void		_read(ValueRef V, char& r) { r = (char)PopInt(V); }
	inline void		_read(ValueRef V, unsigned char& r) { r = (unsigned char)PopInt(V); }
	inline void		_read(ValueRef V, short& r) { r = (short)PopInt(V); }
	inline void		_read(ValueRef V, unsigned short& r) { r = (unsigned short)PopInt(V); }
	inline void		_read(ValueRef V, long& r) {
		const NS_INT value = PopInt(V);
		r = value > (std::numeric_limits<long>::max)() ? (std::numeric_limits<long>::max)() :
			value < (std::numeric_limits<long>::min)() ? (std::numeric_limits<long>::min)() : static_cast<long>(value);
	}
	inline void		_read(ValueRef V, unsigned long& r) { r = (unsigned long)PopInt(V); }
	inline void		_read(ValueRef V, int& r) { r = NeoNarrowInt(PopInt(V)); }
	inline void		_read(ValueRef V, unsigned int& r) { r = (unsigned int)PopInt(V); }
	inline void		_read(ValueRef V, NS_FLOAT& r) { r = (NS_FLOAT)PopFloat(V); }
	inline void		_read(ValueRef V, float& r) { r = NeoNarrowFloat32(PopFloat(V)); }
	inline void		_read(ValueRef V, bool& r) { r = PopBool(V); }
	inline void		_read(ValueRef V) {}
	inline void		_read(ValueRef V, long long& r) { r = (long long)PopInt(V); }
	inline void		_read(ValueRef V, unsigned long long& r) { r = (unsigned long long)PopInt(V); }
	inline void		_read(ValueRef V, ValueRef& r) { r = V; }
	inline void		_read(ValueRef V, NeoFunction& r) { r = PopNeoFunction(V); }

	void Var_SetInt(ValueRef d, NS_INT v);
	void Var_SetFloat(ValueRef d, NS_FLOAT v);
	void Var_SetBool(ValueRef d, bool v);
	// 3·4성분 저장소는 단독 소유일 때 재사용한다. 2성분은 StoreVector가 직접 저장한다.

	void StoreVector(ValueRef d, int count, float x, float y, float z, float w);
	float&	WritableVectorComponent(ValueRef d, int index);
	// 외부 setter의 인자 수와 벡터 성분 수는 기존과 같다.
	void Var_SetVec2(ValueRef d, float x, float y);
	void Var_SetVec3(ValueRef d, float x, float y, float z);
	void Var_SetVec4(ValueRef d, float x, float y, float z, float w);
	void Var_SetQuat(ValueRef d, float w, float x, float y, float z);
	void Var_SetCoroutine(ValueRef d, CoroutineInfo* p);
	void Var_SetString(ValueRef d, const char* str);
	void Var_SetStringA(ValueRef d, const std::string& str);
	void Var_SetTable(ValueRef d, MapInfo* p);
	void Var_SetList(ValueRef d, ListInfo* p);
	void Var_SetArray(ValueRef d, ArrayInfo* p);
	void Var_SetSet(ValueRef d, SetInfo* p);
	void Var_SetFun(ValueRef d, int fun_index);
	void Var_SetAsync(ValueRef d, AsyncInfo* p);

	inline void	ReturnValue() { Var_Release(GetReturnVar()); }
	inline void	ReturnValue(ValueRef p) { Var_Move(GetReturnVar(), p); }
	inline void	ReturnValue(char* p) { Var_SetString(GetReturnVar(), p); }
	inline void	ReturnValue(const char* p) { Var_SetString(GetReturnVar(), p); }
	inline void	ReturnValue(char p) { Var_SetInt(GetReturnVar(), p); }
	inline void	ReturnValue(unsigned char p) { Var_SetInt(GetReturnVar(), p); }
	inline void	ReturnValue(short p) { Var_SetInt(GetReturnVar(), p); }
	inline void	ReturnValue(unsigned short p) { Var_SetInt(GetReturnVar(), p); }
	inline void	ReturnValue(long p) { Var_SetInt(GetReturnVar(), p); }
	inline void	ReturnValue(unsigned long p) { Var_SetInt(GetReturnVar(), p); }
	inline void	ReturnValue(int p) { Var_SetInt(GetReturnVar(), p); }
	inline void	ReturnValue(unsigned int p) { Var_SetInt(GetReturnVar(), p); }
	inline void	ReturnValue(NS_FLOAT p) { Var_SetFloat(GetReturnVar(), p); }
	inline void	ReturnValue(bool p) { Var_SetBool(GetReturnVar(), p); }
	inline void	ReturnValue(long long p) { Var_SetInt(GetReturnVar(), (NS_INT)p); }
	inline void	ReturnValue(unsigned long long p) { Var_SetInt(GetReturnVar(), (NS_INT)p); }
	inline void	ReturnValue(CoroutineInfo* p) { Var_SetCoroutine(GetReturnVar(), p); }
	inline void	ReturnValue(AsyncInfo* p) { Var_SetAsync(GetReturnVar(), p); }

	inline void PushArgs() { }
	template<typename  T, typename ... Types>
	inline void PushArgs(T arg1, Types ... args)
	{
		push(arg1);
		PushArgs(args...);
	}
	inline void ReleaseArgs(std::vector<BoundaryValue>& args)
	{
		for (BoundaryValue& arg : args)
			Var_Release(&arg);
	}

	// 최상위 실행(엔진 이벤트 진입). 풀에서 컨텍스트를 대여해 iFID 를 실행한다.
	// 반환: NeoExecStatus. SUSPENDED 면 컨텍스트를 retain 하고, 다음엔 ResumeTop() 으로 이어가야 한다.
	template<typename ... Types>
	int ExecuteN(int iFID, Types ... args)
	{
		std::vector<BoundaryValue> args_;
		_args = &args_;
		PushArgs(args...);
		_args = nullptr;

		int st = ExecuteTop(iFID, args_);
		ReleaseArgs(args_);
		return st;
	}

	virtual int FindFunction(const std::string& name) = 0;
	virtual bool	Setup(int iFunctionID, std::vector<BoundaryValue>& _args) = 0;
	virtual bool	Run() =0;
	// 최상위 실행/재개 (NeoExecStatus 반환). IsSuspended() 가 true 면 ResumeTop() 을 호출한다.
	virtual int	ExecuteTop(int iFunctionID, std::vector<BoundaryValue>& _args) = 0;
	virtual int	ResumeTop(bool retainCompletedResult = false) = 0;
	virtual NeoExecutionState GetExecutionState() = 0;
	// OOM은 이 워커의 실행 상태를 복구 불가로 만든다. 호스트는 워커를 가진
	// 인스턴스를 폐기하거나 ResetInstance로 새 워커를 만들어야 한다.
	virtual bool IsOutOfMemoryPoisoned() const = 0;
	// sleep/debugger/slice 제한 정지일 때 true. Running 상태는 포함하지 않는다.
	virtual bool IsSuspended() = 0;
	// 호스트 Invocation 호출용. idle 이면 최상위 컨텍스트를 대여하고
	// (반환값=대여했는지), 완료 후 EndHostCall 에서 반납한다. 실행 중(중첩 호출)이면 현재 컨텍스트 재사용.
	virtual NeoHostCallBegin BeginHostCall() = 0;
	virtual void EndHostCall(NeoHostCallBegin begin) = 0;
	virtual void BeginNestedScriptCall() = 0;
	virtual void EndNestedScriptCall() = 0;
	// BeginHostCall로 확보한 컨텍스트에서 실행하고 상태를 반환한다.
	// closureValue가 있으면(VAR_CLOSURE), 함수 번호뿐 아니라 생성 시점에 보관한
	// 캡처 환경까지 최상위 호출 프레임에 주입한다. nullptr은 기존 일반 함수 경로.
	virtual int RunHostCall(int iFunctionID, std::vector<BoundaryValue>& _args, ValueRef closureValue = nullptr, ValueRef completedResult = nullptr) = 0;
	// 정지(sleep/디버거/슬라이스 제한)된 실행을 버리고 컨텍스트를 풀로 반납한다.
	// 전역 변수는 보존된다(워커는 그대로 살아있고 idle 로 돌아감).
	// 인터프리터 실행 중(네이티브 콜백 안 등)에는 컨텍스트를 해제할 수 없으므로 false 를 반환한다.
	virtual bool CancelExecution() = 0;
	virtual void SetTimeout(int iTimeout, int iCheckOpCount) = 0;
	// 0은 슬라이스별 명령 제한을 해제한다. 디버거 슬라이스는 동기 콜백을 허용할 수 있다.
	virtual void SetInstructionBudget(uint64_t budget, bool restrictNested = true) = 0;
	virtual bool IsInterpreterRunning() const = 0;
	virtual ValueRef GetVar(const std::string& name) = 0;
};


// 호스트(게임 엔진)가 컴파일러에 넘기는 네이티브 전역 심볼 하나.
// 소스 텍스트(preCompileHeader) 주입 대신 구조화 테이블로 전역 변수를 사전 선언한다.
struct NeoGlobalSymbol
{
	constexpr NeoGlobalSymbol(const char* value = nullptr, bool isExported = true)
		: name(value), exported(isExported) {}
	const char* name;
	bool        exported = true;   // true 면 GetVar 로 호스트가 바인딩 가능
};
struct NeoGlobalSymbolTable
{
	constexpr NeoGlobalSymbolTable(const NeoGlobalSymbol* values = nullptr, int size = 0)
		: symbols(values), count(size) {}
	const NeoGlobalSymbol* symbols = nullptr;
	int                    count = 0;
};

struct NeoCompileDiagnostic
{
	std::string sourceName;
	uint32_t line = 0;
	uint32_t column = 0;
};

struct NeoCompilerParam
{
	const void* pBufferSrc;
	int iLenSrc;

	std::string* err = nullptr;
	std::string sourceName;
	std::string coreIntrinsicPrefix; // 타입 검사한 NeoCore 식의 컴파일 전용 명령 이름.
	const NeoCore::TypedIR* coreTypedIR = nullptr;
	NeoCompileDiagnostic* diagnostic = nullptr;
	bool putASM = false;
	bool debug = false;
	bool allowGlobalInitLogic = true;
	int iStackSize = 50 * 1024;

	const NeoGlobalSymbolTable* globalSymbols = nullptr;
	const char* debugSourcePath = nullptr;
	std::vector<std::string>* debugSourceFiles = nullptr;
	// 합친 소스의 줄(1부터)마다 디버그 정보에 적을 (파일, 줄). 없으면 소스의 줄을 그대로 적는다.
	const debug_info* debugLines = nullptr;
	int debugLineCount = 0;
	const NeoCompileDefines* defines = nullptr;
	INeoLoader* loader = nullptr;              // import 모듈 해석용 loader(이 Runtime 것). 전역 대신 컴파일마다 주입.

	NeoCompilerParam(const void* pSrc, int SrcLen)
	{
		pBufferSrc = pSrc;
		iLenSrc = SrcLen;
	}
};

typedef void (*NEO_GLOBALINTERFACE)(INeoVMWorker*, void*);
struct NeoLoadVMParam
{
	NEO_GLOBALINTERFACE NeoGlobalInterface = nullptr;
	void* param = nullptr;
	NeoExecContextPool* execPool = nullptr;   // 실행 컨텍스트 풀(필수). 워커가 실행 시 여기서 대여/반납한다.

	NeoLoadVMParam()
	{
	}
};


// 컴파일러/빌트인/로그 훅처럼 VM 인스턴스에 속하지 않는 프로세스 전역 서비스.
// 실행 상태와 메모리 풀은 CNeoVM 하나가 소유한다.
struct NeoVMSystem
{
	static FunctionPtrNative RegisterNative(Neo_NativeFunction func);

	// 프로세스 전역 print/error 훅. 최초 초기화(1회) 때만 설정한다(VM 생성마다 X).
	// io_print / 에러 리포트가 이걸 통해 호스트로 출력. null 이면 std::cout 로 fallback.
	typedef void(*IO_Print)(const char* pMsg);
	static IO_Print m_pFunPrint;
	static IO_Print m_pFunError;

	static bool	RegisterTableCallBack(ValueRef p, void* pUserData, Neo_NativeFunction func, Neo_NativeProperty property,
		const void* identityType = nullptr, const void* identityObject = nullptr,
		const std::shared_ptr<void>& payloadOwner = {});

	static CNeoVM* 	CreateVM(const std::shared_ptr<IHttpTransport>& transport = {}, size_t maxRegexPatternBytes = 16 * 1024);
	static void		ReleaseVM(CNeoVM* pVM);
	static bool		Compile(CNArchive& arw, const NeoCompilerParam& param);

	// 컴파일 이미지 → 공유 가능한 프로그램. 실패하면 nullptr(err 에 사유).
	// 반환값의 refCount 는 1 이며, 호출측이 Release() 로 자기 참조를 반납할 책임이 있다.
	static CNeoVMProgram* CreateProgram(const void* pBuffer, int iSize, std::string* err = nullptr);
	// Compile + CreateProgram 을 한 번에.
	static CNeoVMProgram* CompileToProgram(const NeoCompilerParam& param, std::vector<uint8_t>* bytecode = nullptr);
	// 호스트가 내부 헤더를 포함하지 않고 프로그램 수명을 다루기 위한 접근자. nullptr 안전.
	static void ProgramAddRef(CNeoVMProgram* pProgram);
	static void ProgramRelease(CNeoVMProgram* pProgram);

	static bool		Initialize(INeoLoader* loader = nullptr);
	static bool		Shutdown();

	static CNeoVM*	CompileAndLoadVM(const NeoCompilerParam& param, const NeoLoadVMParam* vparam = nullptr);
	static CNeoVM*  CompileAndLoadRunVM(const NeoCompilerParam& param, const NeoLoadVMParam* vparam = nullptr);

	static bool		IsSinglePrecision() 
	{
		return sizeof(NS_FLOAT) == 4;
	}
};

};

