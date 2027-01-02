#pragma once
#include "NeoCoreGC.h"

#include <climits>
#include <type_traits>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <cstring>
#include <time.h>

#include "NeoConfig.h"
#include "NeoVM.h"
//#include "NeoVMWorker.h"
#include "NeoVMMemoryPool.h"
#include "NeoQueue.h"
#include "NeoRegex.h"
#include "NeoVMTypedOps.h"

#include "NeoVMMap.h"
#include "NeoVMSet.h"
#include "NeoVMList.h"
#include "NeoVMArray.h"


namespace NeoScript
{
// 호출자가 시프트 수를 0..63으로 검증한다. VM과 상수 계산은 같은 규칙을 쓴다.
// 왼쪽 시프트는 하위 64비트를 유지하고 오른쪽 시프트는 부호를 확장한다.
inline NS_INT NeoShiftLeft(NS_INT value, NS_INT count)
{
	const NS_UINT bits = static_cast<NS_UINT>(value) << count;
	NS_INT result;
	static_assert(sizeof(result) == sizeof(bits), "NeoScript integer and unsigned payload widths must match");
	std::memcpy(&result, &bits, sizeof(result));
	return result;
}
// 부호 있는 >> 가 산술 시프트인 컴파일러(MSVC·GCC·Clang 전부)에서는 그대로 쓴다. 부호 분기를 없애기 위한 것이며,
// 음수를 unsigned 로 돌려 맞추던 이전 식과 결과가 같다. 논리 시프트로 구현하는 컴파일러는 아래 검사에서 걸린다.
static_assert((NS_INT(-1) >> 1) == NS_INT(-1), "NeoShiftRight requires an arithmetic right shift on signed integers");
inline NS_INT NeoShiftRight(NS_INT value, NS_INT count)
{
	return value >> count;
}

// ==와 맵/set 키가 참조의 동일성 규칙을 공유한다. 내용 비교나 재귀 순회는 하지 않는다.
// 숫자/문자열/벡터는 값 비교 규칙이 따로 있으므로 여기서 처리하지 않는다.
inline bool ReferenceEquals(ValueRef a, ValueRef b)
{
	if (a.GetType() != b.GetType()) return false;
	switch (a.GetType())
	{
	case VAR_FUN:        return a.FunctionIndex() == b.FunctionIndex();
	case VAR_FP_NATIVE:
	{
		const NativeObjectInfo* x = a->_fpNative;
		const NativeObjectInfo* y = b->_fpNative;
		if (x == y) return true;
		if (!x || !y) return false;
		return x->_identityType == y->_identityType && x->_identityObject == y->_identityObject;
	}
	case VAR_ARRAY:      return a->_array == b->_array;
	case VAR_MAP:        return a->_tbl == b->_tbl;
	case VAR_LIST:       return a->_lst == b->_lst;
	case VAR_SET:        return a->_set == b->_set;
	case VAR_COROUTINE:  return a->_cor == b->_cor;
	case VAR_MODULE:     return a->_module == b->_module;
	case VAR_ASYNC:      return a->_async == b->_async;
	case VAR_CLOSURE:    return a->_closure == b->_closure;
	default:            return false;
	}
}

struct neo_libs;
class CNArchive;
class CNeoVMWorker;

// CNeoVM is intentionally incomplete in this header.  The non-interned
// string slow path uses this small bridge so MapInfo::FindString can remain
// inline for the usual (already canonical) key path.
StringInfo* FindCanonicalString(CNeoVM* pVM, StringInfo* pString);

enum eNeoDefaultString
{
	NDF_NULL,
	NDF_INT,
	NDF_FLOAT,
	NDF_BOOL,
	NDF_STRING,
	NDF_TABLE,
	NDF_LIST,
	NDF_SET,
	NDF_ARRAY,
	NDF_COROUTINE,
	NDF_FUNCTION,
	NDF_MODULE,
	NDF_ASYNC,

	NDF_TRUE,
	NDF_FALSE,

	NDF_SUSPENDED,
	NDF_RUNNING,
	NDF_DEAD,
	NDF_NORMAL,

	NDF_VEC2,
	NDF_VEC3,
	NDF_VEC4,
	NDF_QUAT,

	NDF_MAX
};

typedef u8	OpType;
typedef u8	ArgFlag;

// 하위 네 비트는 명령 계열의 세부 연산, 상위 세 비트는 슬롯 위치다.
#define NEOS_OP_SUB_MASK         0x0f
#define NEOS_OP_MODIFIER         0x10
#define NEOS_OP_ARITH_UPDATE     NEOS_OP_MODIFIER
#define NEOS_ARG_N1_LOCAL        0x80
#define NEOS_ARG_N2_LOCAL        0x40
#define NEOS_ARG_N3_LOCAL        0x20
// 제어 비트는 명령마다 의미가 다르며 서로 다른 의미를 동시에 쓰지 않는다.
#define NEOS_OP_CALL_NORESULT    NEOS_OP_MODIFIER
// 로드 후의 APICALL에서 n2는 API 번호이므로 위치 비트를 경량 호출 표시에 쓴다.
#define NEOS_OP_API_LEAF         NEOS_ARG_N2_LOCAL
#define NEOS_OP_CONCAT_SNAPSHOT  NEOS_OP_MODIFIER
#define NEOS_OP_COMPARE_INVERT   NEOS_OP_MODIFIER
#define NEOS_OP_FOREACH_TWOVAR      NEOS_OP_MODIFIER
// 검증한 뒤 로더가 foreach 하위 비트에 넣는다. 저장 이미지의 하위 비트는 0이다.
enum class ForEachPath : u8
{
    Text, Set, SetScalar,
    ArrayBit, ArraySlot, ArrayInt32, ArrayFloat32, ArrayWide,
    ListWide, MapWide, Map, MapScalar, List, ListScalar,
    Count // 항상 마지막에 둔다.
};
static_assert(static_cast<unsigned>(ForEachPath::Count) <= NEOS_OP_SUB_MASK + 1, "foreach paths must fit the sub-operation");
// CNeoVMWorker::ForEach는 구간 비교로 드문 순회(~SetScalar), 배열(~ArrayWide), 두 슬롯 값(ArrayWide~MapWide),
// 맵(MapWide~MapScalar)을 나눈다. 순서를 바꾸거나 종류를 추가하면 여기서 멈추므로 그 비교들도 함께 고친다.
static_assert(ForEachPath::Text < ForEachPath::Set && ForEachPath::Set < ForEachPath::SetScalar &&
    ForEachPath::SetScalar < ForEachPath::ArrayBit && ForEachPath::ArrayBit < ForEachPath::ArraySlot &&
    ForEachPath::ArraySlot < ForEachPath::ArrayInt32 && ForEachPath::ArrayInt32 < ForEachPath::ArrayFloat32 &&
    ForEachPath::ArrayFloat32 < ForEachPath::ArrayWide && ForEachPath::ArrayWide < ForEachPath::ListWide &&
    ForEachPath::ListWide < ForEachPath::MapWide && ForEachPath::MapWide < ForEachPath::Map &&
    ForEachPath::Map < ForEachPath::MapScalar && ForEachPath::MapScalar < ForEachPath::List &&
    ForEachPath::List < ForEachPath::ListScalar &&
    ForEachPath::ListScalar < ForEachPath::Count && static_cast<unsigned>(ForEachPath::Count) == 14,
    "update the range checks in CNeoVMWorker::ForEach");
// 이미지에는 없고, 로더에서 피연산자가 확정된 명령에만 사용한다.
enum class EqualityPath : u8 { Bool = 6, Bits, Text, Native, XY, XYZ, XYZW, IntFloat, FloatInt, Real };
enum class ConvertPath : u8 { Text, Integer, Real, Boolean };
enum class ReceiverPath : u8 { Text, Array, Map, List, Set, Native, Coroutine, Async, XY, XYZ, XYZW, Id, Integer, Real, Boolean, SetContains };
enum class ConcatPath : u8 { Strings, AppendInt, AppendReal, AppendBool, PrependInt, PrependReal, PrependBool };
enum class AccessPath : u8 { List, Map, Array, XY, XYZ, XYZW, XYInt, XYZInt, XYZWInt, Sequence, SequenceWide, SequenceOwned, Record };
enum class SwitchPath : u8 { Other, Integer, Text };

// NOP_JMP_RANGE descriptor 전용 플래그. opcode의 argFlag와 분리해
// lower/upper가 각각 stack인지 global/static인지와 경계 포함 여부를 보관한다.
#define NEOS_RANGE_LOWER_LOCAL		(1 << 0)
#define NEOS_RANGE_UPPER_LOCAL		(1 << 1)
#define NEOS_RANGE_LOWER_INCLUSIVE	(1 << 2)
#define NEOS_RANGE_UPPER_INCLUSIVE	(1 << 3)
#define NEOS_RANGE_UPPER_FIRST		(1 << 4)
// 혼합 범위 비교에서만 로더가 설정한다. 이미지에는 이 비트들이 없어야 한다.
#define NEOS_RANGE_TEST_FLOAT		(1 << 5)
#define NEOS_RANGE_LOWER_FLOAT		(1 << 6)
#define NEOS_RANGE_UPPER_FLOAT		(1 << 7)
#define NEOS_RANGE_ANY_FLOAT		(NEOS_RANGE_TEST_FLOAT | NEOS_RANGE_LOWER_FLOAT | NEOS_RANGE_UPPER_FLOAT)

// 범위 반복문은 읽기 전용 반복 변수와 끝값을 연속으로 저장한다.
constexpr int RangeLoopSlotCount = 2;

enum eNOperation : OpType
{
	// 모든 복사·즉값 저장은 이 명령 하나다. 하위 4비트가 복사·해제 정책(0~11), 즉값 int32(12),
	// 즉값 float32(13), 미확정 복사(15)를 고른다. 즉값은 n23에 실린다.
	NOP_MOV,
	// 32-bit constant index, 16-bit destination: still exactly eight bytes.
	// The destination flag selects local/global storage; no separate _L opcode is needed.
	NOP_LOADK,
	NOP_LOADG,
	NOP_STOREG,

	NOP_LOG_NOT,	// !
	//NOP_NOT2,		// ~
	//NOP_LOG_NOT2,	// ! not support ( a != 0x01; if(a != b) ... bit / logic )

	NOP_VAR_CLEAR,



	NOP_COMPARE,

	NOP_JMP,
	NOP_JMP_FALSE,
	NOP_JMP_TRUE,

	NOP_JMP_COMPARE,
	NOP_JMP_FOR,	// for: 반복 변수를 1 올린 뒤 끝값 미만이면 본문으로 돌아간다.
	NOP_JMP_FOREACH,// foreach
	NOP_SWITCH,		// n1 = switch table index, n2 = 조건식 위치. 매칭 offset(op 단위)만큼 상대 점프

	NOP_STR_ADD,	// ..

	NOP_TOSTRING,
	NOP_TOINT,
	NOP_TOINT_L,
	NOP_TOFLOAT,
	NOP_SLEEP, // arg1 unuse

	NOP_FMOV1, // n1: 목적지, n23: 함수 번호
	// 0183 이미지의 기존 명령 번호를 유지한다. 21과 35는 사용하지 않는다.
	NOP_CALL = 22, // n1: 반환 목적지, n23: 함수 번호. 인자 수는 함수 표에서 읽는다.
	NOP_CALL_L,
	NOP_PTRCALL,	// Multiple Call
	NOP_NATIVECALL,	// 함수형 내장 API. n1은 이미지에서 이름 상수, 연결 후 본체 번호다. n2=인자 수, n3=결과.
	NOP_APICALL,	// 메서드형 내장 API. 로드가 PTRCALL 의 연결 이름을 본체 번호로 바꾼 것(n1=수신자, n2=번호, n3=인자 수)
	NOP_RETURN,
	NOP_RETURN_L,

	NOP_CLT_ALLOC,	// n1=목적지, n23=크기. 세부 코드로 맵과 목록을 구분한다.
	NOP_CLT_READ,
	NOP_CLT_MOV,

	NOP_YIELD,
	NOP_IDLE,

	NOP_JMP_RANGE,	// n1=상대 점프, n2=검사 값, n3=범위 정보 번호. 세부 코드로 안쪽과 바깥쪽을 구분한다.
    NOP_I64_ARITH = 36,
    NOP_F64_ARITH,
    NOP_NUM_CONVERT,
    NOP_NUM_COMPARE,
    NOP_JMP_NUM_COMPARE,
#define NEOCORE_AGGREGATE_ENUM(op, name, suffix, arity, shape, dimension, controlMax) op,
    NOP_V2,
    NOP_V3,
    NOP_V4,
    NOP_QUAT_MAKE,
    NEOCORE_CELL_OPS(NEOCORE_AGGREGATE_ENUM)
    NOP_ARRAY_NEW,
#define NEOCORE_ARRAY_GET_ENUM(T, E, S, D, V) NOP_ARRAY_##T##_GET,
    NEOCORE_ARRAY_ELEMENTS(NEOCORE_ARRAY_GET_ENUM)
#undef NEOCORE_ARRAY_GET_ENUM
    NOP_ARRAY_SET,
    NEOCORE_IDENTITY_OPS(NEOCORE_AGGREGATE_ENUM)
    // n1은 값, n2는 구조체 목록, n3는 지역 첨자다. 하위 6비트를 필드 번호로 쓴다.
    NOP_ROW_LOAD,
    NOP_ROW_STORE,
    // 결과를 버리는 복합 갱신은 필드 번호 4비트, 실수 여부 1비트, 뺄셈 여부 1비트.
    NOP_ROW_UPDATE,
    // 불리언은 필드 번호 5비트, 쓰기 여부 1비트. 값만 복사하지 않고 상위 바이트도 정리한다.
    NOP_ROW_BOOL,
    // n1은 숫자 값, n2는 구조체 목록, n3는 두 첨자와 필드를 담은 표의 번호다.
    NOP_ROW_LIST,
#define NEOCORE_SCALAR_ENUM(O, I, S) \
    NOP_##O##_NUMBER_LOAD, NOP_##O##_NUMBER_STORE, \
    NOP_##O##_BOOL_LOAD, NOP_##O##_BOOL_STORE, NOP_##O##_I64_LOAD_ADD, NOP_##O##_F64_LOAD_ADD,
    NEOCORE_SCALAR_OWNERS(NEOCORE_SCALAR_ENUM)
#undef NEOCORE_SCALAR_ENUM
    NEOCORE_ARRAY_STORE_OPS(NEOCORE_AGGREGATE_ENUM)
#undef NEOCORE_AGGREGATE_ENUM
	// 인자 평가가 끝난 뒤 호출 창의 고정 배치와 수명을 선택한다.
	NOP_PREPARE_CALL,

	// 아래는 런타임 전용 opcode다. PatchLocalOps가 숫자 계열의 (기본 opcode, 세부 연산, 제자리 여부)를
	// 펼쳐 만들며 이미지에는 없다. 표기와 검증은 NormalizeRuntimeOp으로 이미지 형식으로 되돌린다.
#define NEOCORE_RT_ENUM_ARITH(T, N, S) NOP_RT_##T##_##N, NOP_RT_##T##_##N##2,
	NEOCORE_RUNTIME_I64_ARITH(NEOCORE_RT_ENUM_ARITH)
	NEOCORE_RUNTIME_F64_ARITH(NEOCORE_RT_ENUM_ARITH)
#undef NEOCORE_RT_ENUM_ARITH
	NOP_RT_I64_NEG,
	NOP_RT_F64_NEG,
	NOP_RT_I64_TO_F64,
	NOP_RT_F64_TO_I64,
#define NEOCORE_RT_ENUM_COMPARE(T, N, S) NOP_RT_##T##_##N, NOP_RT_JMP_##T##_##N,
	NEOCORE_RUNTIME_COMPARE(NEOCORE_RT_ENUM_COMPARE)
#undef NEOCORE_RT_ENUM_COMPARE
	// 검사값과 두 경계가 모두 같은 숫자 타입인 범위 점프. 로드 시 배치표로 고르며 뷰 없이 payload만 비교한다.
	NOP_RT_JMP_I64_RANGE_INSIDE,
	NOP_RT_JMP_I64_RANGE_OUTSIDE,
	NOP_RT_JMP_F64_RANGE_INSIDE,
	NOP_RT_JMP_F64_RANGE_OUTSIDE,
	// 오른쪽이 16비트 정수 상수인 형식. n3가 슬롯 번호가 아니라 상수 값이다(NEOCORE_RUNTIME_I64_IMM_ARITH 참조).
#define NEOCORE_RT_ENUM_IMM(T, N, S) NOP_RT_##T##_##N##_IMM,
	NEOCORE_RUNTIME_I64_IMM_ARITH(NEOCORE_RT_ENUM_IMM)
#undef NEOCORE_RT_ENUM_IMM
#define NEOCORE_RT_ENUM_JMP_IMM(T, N, S) NOP_RT_JMP_##T##_##N##_IMM,
	NEOCORE_RUNTIME_COMPARE_BASE(NEOCORE_RT_ENUM_JMP_IMM, I64)
#undef NEOCORE_RT_ENUM_JMP_IMM
	// 지역 슬롯끼리의 payload 복사와 지역 슬롯에 쓰는 즉값. 정책·위치 비트를 실행 중에 보지 않는다.
	NOP_RT_MOV_PAYLOAD_L,
	NOP_RT_MOVI_L,
	NOP_RT_MOVF_L,
	// 전역 변수·상수 풀에서 지역 슬롯으로 가는 payload 복사. 일반 MOV의 정책 분기 없이 두 기준 포인터만 쓴다.
	NOP_RT_MOV_PAYLOAD_GL,
	// 반복 점검(JMP_FOR)으로 가는 무조건·조건 점프와 일반 인접 쌍은 각각 하위 4비트로 세분한다.
	NOP_RT_TO_FOR,
	NOP_RT_PAIR,
	// 배열 두 쌍은 직접 디스패치하고, 행 쌍은 하위 비트의 필드 번호를 보존한다.
#define NEOCORE_RT_ENUM_PAIR(NAME, FIRST, SECOND) NOP_RT_PAIR_##NAME,
	NEOCORE_RUNTIME_ARRAY_PAIRS(NEOCORE_RT_ENUM_PAIR)
	NEOCORE_RUNTIME_ROW_PAIRS(NEOCORE_RT_ENUM_PAIR)
#undef NEOCORE_RT_ENUM_PAIR
	// 세 개나 네 개의 명령을 한 디스패치로 실행하는 묶음(NEOCORE_RUNTIME_CHAINS). 뒤의 명령들은 바로 뒤에 그대로 있다.
#define NEOCORE_RT_ENUM_CHAIN(NAME, FIRST, SECOND, THIRD, FOURTH) NOP_RT_CHAIN_##NAME,
	NEOCORE_RUNTIME_CHAINS(NEOCORE_RT_ENUM_CHAIN)
#undef NEOCORE_RT_ENUM_CHAIN

	// NOP_NONE은 내부 표시값이자 실행 전용 구간의 끝이다. 이미지에는 NOP_ERROR만 기록한다.
	NOP_NONE,
	NOP_ERROR,
	NOP_MAX,
}; // Operation length
// 별도의 명령 번호를 쓰지 않는 실행 전용 구간 [NOP_RT_BEGIN, NOP_NONE).
constexpr eNOperation NOP_RT_BEGIN = NOP_RT_I64_ADD;
static_assert(NOP_NONE + 1 == NOP_ERROR && NOP_ERROR + 1 == NOP_MAX, "Keep NONE and ERROR immediately before MAX");
static_assert(NOP_MAX <= 255, "Runtime opcodes must fit the one-byte instruction field");

// 행 명령은 n3 위치 비트까지 사용하므로 일반적인 Code()의 하위 4비트로 해석하지 않는다.
static const u8 ROW_NUMBER_MASK = 0x3f;
static const u8 ROW_UPDATE_MASK = 0x0f;
static const u8 ROW_UPDATE_FLOAT = 0x10;
static const u8 ROW_UPDATE_SUB = 0x20;
static const u8 ROW_BOOL_MASK = 0x1f;
static const u8 ROW_BOOL_STORE = 0x20;
inline bool IsRowOperation(eNOperation op) { return op >= NOP_ROW_LOAD && op <= NOP_ROW_BOOL; }
constexpr u8 RowFieldMask(eNOperation op)
{ return op == NOP_ROW_BOOL ? ROW_BOOL_MASK : op == NOP_ROW_UPDATE ? ROW_UPDATE_MASK : ROW_NUMBER_MASK; }

enum class RowListOp : u8 { Load, Store, Add, Sub };
static const u8 ROW_LIST_ROW_LOCAL = 1;
static const u8 ROW_LIST_ITEM_LOCAL = 2;
static const u8 ROW_LIST_FLOAT = 4;

enum class ArithmeticOp : u8 { Add, Sub, Mul, Div, Mod, BitAnd, BitOr, BitXor, ShiftLeft, ShiftRight, Neg };
enum class ComparisonOp : u8 { Equal, Less, LessEqual, NotEqual, Greater, GreaterEqual };
enum class ConversionOp : u8 { IntToFloat, FloatToInt };

enum class ToForOp : u8 { Jump, I64Eq, F64Lt };
enum class PairOp : u8
{
#define NEOCORE_RT_PAIR_SUB(NAME, FIRST, SECOND) NAME,
    NEOCORE_RUNTIME_PAIRS(NEOCORE_RT_PAIR_SUB)
#undef NEOCORE_RT_PAIR_SUB
    Count
};
static_assert(static_cast<unsigned>(PairOp::Count) <= NEOS_OP_SUB_MASK + 1, "Runtime pairs must fit the subcode");

// 숫자 비교의 하위 3비트는 조건, 비트 3은 실수 여부다. 비교 반전 비트(4)는 독립적으로 유지한다.
static const u8 NUM_COMPARE_RELATION_MASK = 0x07;
static const u8 NUM_COMPARE_FLOAT = 0x08;

// 컴파일·검증용 키는 기본 opcode와 세부 연산을 함께 담는다. VM 실행은 두 단계로 분리한다.
NEOS_FORCEINLINE constexpr OperationCode MakeOperation(eNOperation op, unsigned sub)
{ return static_cast<OperationCode>(static_cast<unsigned>(op) | (sub << 8)); }
NEOS_FORCEINLINE constexpr OperationCode MakeOperation(eNOperation op, ArithmeticOp sub)
{ return MakeOperation(op, static_cast<unsigned>(sub)); }
NEOS_FORCEINLINE constexpr OperationCode MakeOperation(eNOperation op, ComparisonOp sub)
{ return MakeOperation(op, static_cast<unsigned>(sub)); }
NEOS_FORCEINLINE constexpr OperationCode MakeOperation(eNOperation op, ConversionOp sub)
{ return MakeOperation(op, static_cast<unsigned>(sub)); }
constexpr eNOperation PrimaryOperation(OperationCode code)
{ return static_cast<eNOperation>(code & 0xff); }
constexpr u8 OperationSubCode(OperationCode code)
{ return static_cast<u8>(code >> 8); }

// 쌍과 묶음의 규칙에서 같은 opcode를 쓰는 점프 세 종류를 구분한다.
constexpr OperationCode OP_RT_JMP_TO_FOR = MakeOperation(NOP_RT_TO_FOR, static_cast<unsigned>(ToForOp::Jump));
constexpr OperationCode OP_RT_JMP_I64_EQ_TO_FOR = MakeOperation(NOP_RT_TO_FOR, static_cast<unsigned>(ToForOp::I64Eq));
constexpr OperationCode OP_RT_JMP_F64_LT_TO_FOR = MakeOperation(NOP_RT_TO_FOR, static_cast<unsigned>(ToForOp::F64Lt));

// NOP_MOV의 세부 코드. 0~11은 StoragePolicy, 아래 둘은 즉값, 15는 종류를 정하지 못한 복사다.
// 소유 정책에 NEOS_OP_MODIFIER가 붙으면 참조 증감 없이 원본의 소유권을 옮기고 원본을 비운다.
static const unsigned MOV_SUB_IMMEDIATE_INT = 12;
static const unsigned MOV_SUB_IMMEDIATE_FLOAT = 13;
static const unsigned MOV_SUB_BOXED = 15;
constexpr OperationCode OP_MOV_IMM_INT = MakeOperation(NOP_MOV, 12u);
constexpr OperationCode OP_MOV_IMM_FLOAT = MakeOperation(NOP_MOV, 13u);

// 로더만 저장형이나 연결 완료를 표시한다. 저장된 이미지에서는 이 세부 코드를 허용하지 않는다.
constexpr OperationCode OP_STR_ADD_INT = MakeOperation(NOP_STR_ADD, 1u);
constexpr OperationCode OP_NATIVECALL_LINKED = MakeOperation(NOP_NATIVECALL, 1u);

constexpr OperationCode OP_TABLE_ALLOC = MakeOperation(NOP_CLT_ALLOC, 0u);
constexpr OperationCode OP_LIST_ALLOC = MakeOperation(NOP_CLT_ALLOC, 1u);
constexpr OperationCode OP_JMP_RANGE_INSIDE = MakeOperation(NOP_JMP_RANGE, 0u);
constexpr OperationCode OP_JMP_RANGE_OUTSIDE = MakeOperation(NOP_JMP_RANGE, 1u);

constexpr OperationCode OP_GREAT = MakeOperation(NOP_COMPARE, ComparisonOp::Greater);
constexpr OperationCode OP_JMP_GREAT = MakeOperation(NOP_JMP_COMPARE, ComparisonOp::Greater);
constexpr OperationCode OP_GREAT_EQ = MakeOperation(NOP_COMPARE, ComparisonOp::GreaterEqual);
constexpr OperationCode OP_JMP_GREAT_EQ = MakeOperation(NOP_JMP_COMPARE, ComparisonOp::GreaterEqual);
constexpr OperationCode OP_LESS = MakeOperation(NOP_COMPARE, ComparisonOp::Less);
constexpr OperationCode OP_JMP_LESS = MakeOperation(NOP_JMP_COMPARE, ComparisonOp::Less);
constexpr OperationCode OP_LESS_EQ = MakeOperation(NOP_COMPARE, ComparisonOp::LessEqual);
constexpr OperationCode OP_JMP_LESS_EQ = MakeOperation(NOP_JMP_COMPARE, ComparisonOp::LessEqual);
constexpr OperationCode OP_EQUAL2 = MakeOperation(NOP_COMPARE, ComparisonOp::Equal);
constexpr OperationCode OP_JMP_EQUAL2 = MakeOperation(NOP_JMP_COMPARE, ComparisonOp::Equal);
constexpr OperationCode OP_NEQUAL = MakeOperation(NOP_COMPARE, ComparisonOp::NotEqual);
constexpr OperationCode OP_JMP_NEQUAL = MakeOperation(NOP_JMP_COMPARE, ComparisonOp::NotEqual);
// 타입 정보는 검증·저장소 추론·역어셈블에 쓰고, 실행할 때는 기본 명령으로 분기한다.
#define NEOCORE_ARRAY_CODE(T, E, S, D, V) \
    constexpr OperationCode OP_ARRAY_##T##_NEW = MakeOperation(NOP_ARRAY_NEW, static_cast<unsigned>(NeoArrayElementType::E)); \
    constexpr OperationCode OP_ARRAY_##T##_SET = MakeOperation(NOP_ARRAY_SET, static_cast<unsigned>(NeoArrayElementType::E));
NEOCORE_ARRAY_ELEMENTS(NEOCORE_ARRAY_CODE)
#undef NEOCORE_ARRAY_CODE
#define NEOCORE_SCALAR_CODE(O, I, S) \
    constexpr OperationCode OP_##O##_I64_LOAD = MakeOperation(NOP_##O##_NUMBER_LOAD, 0u); \
    constexpr OperationCode OP_##O##_F64_LOAD = MakeOperation(NOP_##O##_NUMBER_LOAD, 1u); \
    constexpr OperationCode OP_##O##_I64_STORE = MakeOperation(NOP_##O##_NUMBER_STORE, 0u); \
    constexpr OperationCode OP_##O##_F64_STORE = MakeOperation(NOP_##O##_NUMBER_STORE, 1u);
NEOCORE_SCALAR_OWNERS(NEOCORE_SCALAR_CODE)
#undef NEOCORE_SCALAR_CODE

enum class VectorOp : u8 { Add, Sub, Mul, Div, Make, Get, Set };
constexpr bool IsVectorOperation(eNOperation op) { return op >= NOP_V2 && op <= NOP_QUAT_MAKE; }
constexpr bool IsCellOperation(eNOperation op) { return op >= NOP_CELL_NEW && op <= NOP_CELL_SET; }
#define NEOCORE_VECTOR_CODE(op, family, sub, name, suffix, arity, shape, dimension, controlMax) \
    constexpr OperationCode op = MakeOperation(family, static_cast<unsigned>(sub));
NEOCORE_VECTOR_FAMILIES(NEOCORE_VECTOR_CODE)
#undef NEOCORE_VECTOR_CODE
#define NEOCORE_TYPED_CODE(op, family, sub, name, suffix, arity, slots, writes, comparison, jump, branchOp) \
    constexpr OperationCode op = MakeOperation(family, sub);
NEOCORE_TYPED_OPS(NEOCORE_TYPED_CODE)
#undef NEOCORE_TYPED_CODE

// 원래 비교 조건은 하위 비트에 두고 실행할 조건만 선택한다.
inline OperationCode CanonicalComparison(OperationCode code)
{
    switch (code)
    {
    case OP_I64_NE: return OP_I64_EQ;
    case OP_JMP_I64_NE: return OP_JMP_I64_EQ;
    case OP_I64_GT: return OP_I64_LE;
    case OP_JMP_I64_GT: return OP_JMP_I64_LE;
    case OP_I64_GE: return OP_I64_LT;
    case OP_JMP_I64_GE: return OP_JMP_I64_LT;
    case OP_F64_NE: return OP_F64_EQ;
    case OP_JMP_F64_NE: return OP_JMP_F64_EQ;
    case OP_F64_GT: return OP_F64_LT;
    case OP_JMP_F64_GT: return OP_JMP_F64_LT;
    case OP_F64_GE: return OP_F64_LE;
    case OP_JMP_F64_GE: return OP_JMP_F64_LE;
    default: return code;
    }
}

// 정규화한 숫자 명령을 실행 전용 opcode로 펼친다. 지원하지 않는 조합은 NOP_NONE이다.
inline eNOperation RuntimeOpcode(OperationCode meaning, bool update)
{
    switch (PrimaryOperation(meaning))
    {
#define NEOCORE_RT_MAP_ARITH(T, N, S) case OP_##T##_##N: return update ? NOP_RT_##T##_##N##2 : NOP_RT_##T##_##N;
    case NOP_I64_ARITH:
        switch (meaning)
        {
        NEOCORE_RUNTIME_I64_ARITH(NEOCORE_RT_MAP_ARITH)
        case OP_I64_NEG: return NOP_RT_I64_NEG;
        default: return NOP_NONE;
        }
    case NOP_F64_ARITH:
        switch (meaning)
        {
        NEOCORE_RUNTIME_F64_ARITH(NEOCORE_RT_MAP_ARITH)
        case OP_F64_NEG: return NOP_RT_F64_NEG;
        default: return NOP_NONE;
        }
#undef NEOCORE_RT_MAP_ARITH
    case NOP_NUM_CONVERT:
        switch (meaning)
        {
        case OP_I64_TO_F64: return NOP_RT_I64_TO_F64;
        case OP_F64_TO_I64: return NOP_RT_F64_TO_I64;
        default: return NOP_NONE;
        }
    case NOP_NUM_COMPARE:
    case NOP_JMP_NUM_COMPARE:
        switch (meaning)
        {
#define NEOCORE_RT_MAP_COMPARE(T, N, S) \
        case OP_##T##_##N: return NOP_RT_##T##_##N; \
        case OP_JMP_##T##_##N: return NOP_RT_JMP_##T##_##N;
        NEOCORE_RUNTIME_COMPARE(NEOCORE_RT_MAP_COMPARE)
#undef NEOCORE_RT_MAP_COMPARE
        default: return NOP_NONE;
        }
    default: return NOP_NONE;
    }
}
inline bool IsRuntimeOpcode(eNOperation op) { return op >= NOP_RT_BEGIN && op < NOP_NONE; }

inline const TypedOpInfo* TypedOperations(unsigned& count)
{
    static const TypedOpInfo operations[] = {
#define NEOCORE_TYPED_INFO(op, family, sub, name, suffix, arity, slots, writes, comparison, jump, branchOp) { op, name, suffix, arity, slots, writes, comparison, jump, branchOp },
        NEOCORE_TYPED_OPS(NEOCORE_TYPED_INFO)
#undef NEOCORE_TYPED_INFO
    };
    count = sizeof(operations) / sizeof(operations[0]);
    return operations;
}
inline const TypedOpInfo* GetTypedOpInfo(OperationCode op)
{
    struct Index
    {
        const TypedOpInfo* entries[NOP_JMP_NUM_COMPARE - NOP_I64_ARITH + 1][16];
        Index() : entries{}
        {
            unsigned count = 0;
            const TypedOpInfo* all = TypedOperations(count);
            for (unsigned i = 0; i < count; ++i)
                entries[PrimaryOperation(all[i].op) - NOP_I64_ARITH][OperationSubCode(all[i].op)] = all + i;
        }
    };
    static const Index index;
    const unsigned family = static_cast<unsigned>(PrimaryOperation(op)) - NOP_I64_ARITH;
    const unsigned sub = OperationSubCode(op);
    return family <= NOP_JMP_NUM_COMPARE - NOP_I64_ARITH && sub < 16 ? index.entries[family][sub] : nullptr;
}

inline const AggregateOpInfo* AggregateOperations(unsigned& count)
{
	static const AggregateOpInfo operations[] = {
#define NEOCORE_AGGREGATE_INFO(op, name, suffix, arity, shape, dimension, controlMax) { op, name, suffix, arity, AggregateOpShape::shape, dimension, controlMax },
#define NEOCORE_VECTOR_INFO(op, family, sub, name, suffix, arity, shape, dimension, controlMax) NEOCORE_AGGREGATE_INFO(op, name, suffix, arity, shape, dimension, controlMax)
        NEOCORE_VECTOR_FAMILIES(NEOCORE_VECTOR_INFO)
#undef NEOCORE_VECTOR_INFO
        NEOCORE_AGGREGATE_INFO(NOP_QUAT_MAKE, "QUAT_MAKE", "qmake", 4, Window, 4, 0)
        NEOCORE_CELL_OPS(NEOCORE_AGGREGATE_INFO)
#define NEOCORE_ARRAY_INFO(T, E, S, D, V) \
        NEOCORE_AGGREGATE_INFO(OP_ARRAY_##T##_NEW, "ARRAY_" #T "_NEW", "a" S "new", 2, Binary, D, 0) \
        NEOCORE_AGGREGATE_INFO(NOP_ARRAY_##T##_GET, "ARRAY_" #T "_GET", "a" S "get", 2, Binary, D, 0) \
        NEOCORE_AGGREGATE_INFO(OP_ARRAY_##T##_SET, "ARRAY_" #T "_SET", "a" S "set", 3, Window, D, 0)
        NEOCORE_ARRAY_ELEMENTS(NEOCORE_ARRAY_INFO)
#undef NEOCORE_ARRAY_INFO
        NEOCORE_IDENTITY_OPS(NEOCORE_AGGREGATE_INFO)
#define NEOCORE_SCALAR_INFO(O, I, S) \
        NEOCORE_AGGREGATE_INFO(OP_##O##_I64_LOAD, #O "_I64_LOAD", S "iload", 2, Binary, 0, 0) \
        NEOCORE_AGGREGATE_INFO(OP_##O##_F64_LOAD, #O "_F64_LOAD", S "fload", 2, Binary, 0, 0) \
        NEOCORE_AGGREGATE_INFO(OP_##O##_I64_STORE, #O "_I64_STORE", "", 3, Store, 0, 0) \
        NEOCORE_AGGREGATE_INFO(OP_##O##_F64_STORE, #O "_F64_STORE", "", 3, Store, 0, 0) \
        NEOCORE_AGGREGATE_INFO(NOP_##O##_BOOL_LOAD, #O "_BOOL_LOAD", S "bload", 2, Binary, 0, 0) \
        NEOCORE_AGGREGATE_INFO(NOP_##O##_BOOL_STORE, #O "_BOOL_STORE", "", 3, Store, 0, 0) \
        NEOCORE_AGGREGATE_INFO(NOP_##O##_I64_LOAD_ADD, #O "_I64_LOAD_ADD", S "iloadadd", 2, Binary, 0, 0) \
        NEOCORE_AGGREGATE_INFO(NOP_##O##_F64_LOAD_ADD, #O "_F64_LOAD_ADD", S "floadadd", 2, Binary, 0, 0)
        NEOCORE_SCALAR_OWNERS(NEOCORE_SCALAR_INFO)
#undef NEOCORE_SCALAR_INFO
        NEOCORE_ARRAY_STORE_OPS(NEOCORE_AGGREGATE_INFO)
#undef NEOCORE_AGGREGATE_INFO
	};
    count = sizeof(operations) / sizeof(operations[0]);
    return operations;
}

inline const AggregateOpInfo* GetAggregateOpInfo(OperationCode op)
{
    unsigned count = 0;
    const AggregateOpInfo* operations = AggregateOperations(count);
    struct Index
    {
        const AggregateOpInfo* entries[NOP_MAX][16];
        Index(const AggregateOpInfo* all, unsigned count) : entries{}
        {
            for (unsigned i = 0; i < count; ++i)
                entries[PrimaryOperation(all[i].op)][OperationSubCode(all[i].op)] = all + i;
        }
    };
    static const Index index(operations, count);
    const unsigned primary = PrimaryOperation(op), sub = OperationSubCode(op);
    return primary < NOP_MAX && sub < 16 ? index.entries[primary][sub] : nullptr;
}

enum eYield_Type : s16
{
	YILED_RETURN,
};

#pragma pack(1)
struct SVMOperation
{
	eNOperation	  op;
	u8		argFlag;
	short	n1;
    u16 TableIndex() const { return static_cast<u16>(n1); }

    // CALL_L은 n23 전체가 함수 번호다. 검증 후 비어 있는 위치 비트와 하위 4비트에만
    // 호출자별 인라인 위치(1부터)를 넣는다. 결과 슬롯과 NORESULT 비트는 유지한다.
    static constexpr int MaxSharedInlineBody = 10;
    static constexpr int MaxInlineBody = 20;
    static constexpr unsigned MaxInlineOffset = 63;
    unsigned InlineOffset() const
    {
        return ((argFlag & (NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL)) >> 1) | (argFlag & NEOS_OP_SUB_MASK);
    }
    void SetInlineOffset(unsigned offset)
    {
        assert(op == NOP_CALL_L && offset > 0 && offset <= MaxInlineOffset);
        argFlag = static_cast<u8>(NEOS_ARG_N1_LOCAL | ((offset & 0x30) << 1) | (offset & NEOS_OP_SUB_MASK));
    }

	union
	{
		struct
		{
			short	n2;
			short	n3;
		};
		int	n23;
	};
	NEOS_FORCEINLINE OperationCode Code() const { return MakeOperation(op, argFlag & NEOS_OP_SUB_MASK); }
	void SetCode(OperationCode code)
	{ op = PrimaryOperation(code); argFlag = static_cast<u8>((argFlag & ~NEOS_OP_SUB_MASK) | OperationSubCode(code)); }
};
#pragma pack()
static_assert((NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL | NEOS_OP_MODIFIER | NEOS_OP_SUB_MASK) == 0xff, "Instruction flags fill exactly one byte");
static_assert(sizeof(SVMOperation) == 8, "NeoScript instructions must remain eight bytes");

// 컴파일러의 슬롯 추론과 이미지 검증이 같은 피연산자 배치를 사용한다.
// V2 생성은 두 슬롯을 직접 읽고, V3/V4/Quaternion 생성과 성분 갱신은 연속 지역 슬롯을 읽는다.
template<class Op, class Visit>
inline bool VisitVectorSlots(const Op& op, Visit visit)
{
    const VectorOp sub = op.op == NOP_QUAT_MAKE ? VectorOp::Make : static_cast<VectorOp>(OperationSubCode(op.Code()));
    const VAR_TYPE vector = op.op == NOP_V2 ? VAR_VEC : op.op == NOP_V3 ? VAR_VEC3 : VAR_VEC4;
    const bool local2 = (op.argFlag & NEOS_ARG_N2_LOCAL) != 0;
    const bool local3 = (op.argFlag & NEOS_ARG_N3_LOCAL) != 0;
    if (!visit(op.n1, (op.argFlag & NEOS_ARG_N1_LOCAL) != 0, sub == VectorOp::Get ? VAR_FLOAT : vector))
        return false;
    if (sub == VectorOp::Make)
    {
        if (op.op == NOP_V2)
            return visit(op.n2, local2, VAR_FLOAT) && visit(op.n3, local3, VAR_FLOAT);
        const int count = op.op == NOP_V3 ? 3 : 4;
        for (int i = 0; i < count; ++i)
            if (!visit(op.n2 + i, true, VAR_FLOAT)) return false;
        return true;
    }
    if (!visit(op.n2, local2, vector)) return false;
    if (sub == VectorOp::Get) return true;
    if (sub == VectorOp::Set) return visit(op.n2 + 1, true, VAR_FLOAT);
    return visit(op.n3, local3, sub == VectorOp::Mul || sub == VectorOp::Div ? VAR_FLOAT : vector);
}

inline bool ReversesComparisonInputs(OperationCode code)
{
    return code == OP_F64_GT || code == OP_JMP_F64_GT || code == OP_F64_GE || code == OP_JMP_F64_GE;
}

// 실수의 a > b는 NaN에서 !(a <= b)와 다르므로 b < a로 바꾼다. 이미 평가된 슬롯과 위치 비트만
// 교환하며 원래 반전 비트는 유지한다. 디버거에서 같은 변환을 한 번 더 적용하면 원래 식이 된다.
inline void TransformComparison(SVMOperation& op)
{
    if (!ReversesComparisonInputs(op.Code()))
    {
        op.argFlag ^= NEOS_OP_COMPARE_INVERT;
        return;
    }
    const short left = op.n2;
    op.n2 = op.n3;
    op.n3 = left;
    if (((op.argFlag & NEOS_ARG_N2_LOCAL) != 0) != ((op.argFlag & NEOS_ARG_N3_LOCAL) != 0))
        op.argFlag ^= NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL;
}

inline bool RestoreRuntimeComparison(SVMOperation& op, eNOperation family)
{
    op.op = family;
    if (CanonicalComparison(op.Code()) != op.Code()) TransformComparison(op);
    return true;
}

// 쌍 명령이면 첫 명령의 opcode, 아니면 그대로. 표기가 첫 명령의 형식(즉값 n3 등)을 알아야 할 때 쓴다.
inline eNOperation PairFirstRuntimeOpcode(const SVMOperation& op)
{
    switch (op.op)
    {
    case NOP_RT_PAIR:
        switch (static_cast<PairOp>(op.argFlag & NEOS_OP_SUB_MASK))
        {
#define NEOCORE_RT_SUB_FIRST(NAME, FIRST, SECOND) case PairOp::NAME: return FIRST;
        NEOCORE_RUNTIME_PAIRS(NEOCORE_RT_SUB_FIRST)
#undef NEOCORE_RT_SUB_FIRST
        default: return NOP_RT_PAIR;
        }
#define NEOCORE_RT_PAIR_FIRST(NAME, FIRST, SECOND) case NOP_RT_PAIR_##NAME: return FIRST;
    NEOCORE_RUNTIME_ARRAY_PAIRS(NEOCORE_RT_PAIR_FIRST)
    NEOCORE_RUNTIME_ROW_PAIRS(NEOCORE_RT_PAIR_FIRST)
#undef NEOCORE_RT_PAIR_FIRST
#define NEOCORE_RT_CHAIN_FIRST(NAME, FIRST, SECOND, THIRD, FOURTH) case NOP_RT_CHAIN_##NAME: return FIRST;
    NEOCORE_RUNTIME_CHAINS(NEOCORE_RT_CHAIN_FIRST)
#undef NEOCORE_RT_CHAIN_FIRST
    default: return op.op;
    }
}

bool RestoreRecordAccess(SVMOperation& op, const CNeoVMProgram* program);
bool RestoreAllocation(SVMOperation& op, const CNeoVMProgram* program);

inline bool NormalizeRuntimeOp(SVMOperation& op, const CNeoVMProgram* program = nullptr)
{
    if (op.op == NOP_CALL_L && op.InlineOffset())
    {
        op.argFlag = NEOS_ARG_N1_LOCAL;
        return true;
    }
    if ((op.op == NOP_CLT_READ || op.op == NOP_CLT_MOV) &&
        (op.argFlag & NEOS_OP_SUB_MASK) == static_cast<unsigned>(AccessPath::Record))
        return RestoreRecordAccess(op, program);
    if (op.op == NOP_CLT_ALLOC && op.n23 < 0) return RestoreAllocation(op, program);
    if ((op.op == NOP_COMPARE || op.op == NOP_JMP_COMPARE) &&
        (op.argFlag & NEOS_OP_SUB_MASK) >= static_cast<unsigned>(EqualityPath::Bool))
    {
        op.SetCode(MakeOperation(op.op, (op.argFlag & NEOS_OP_COMPARE_INVERT) ? ComparisonOp::NotEqual : ComparisonOp::Equal));
        op.argFlag &= ~NEOS_OP_COMPARE_INVERT;
        return true;
    }
    if (IsCellOperation(op.op))
    {
        if (op.op == NOP_CELL_NEW) op.n3 = 0;
        op.SetCode(op.op);
        return true;
    }
    if ((op.op == NOP_SWITCH || op.op == NOP_SLEEP || op.op == NOP_TOINT || op.op == NOP_TOFLOAT ||
        op.op == NOP_TOSTRING || op.op == NOP_STR_ADD || op.op == NOP_APICALL ||
        op.op == NOP_CLT_READ || op.op == NOP_CLT_MOV) && (op.argFlag & NEOS_OP_SUB_MASK))
    {
        op.SetCode(op.op);
        return true;
    }
    if (op.op == NOP_JMP_FOREACH && (op.argFlag & NEOS_OP_SUB_MASK))
    {
        op.SetCode(NOP_JMP_FOREACH);
        return true;
    }
    if (!IsRuntimeOpcode(op.op)) return false;
    if (op.op == NOP_RT_TO_FOR)
    {
        // 로더가 원래 비교식이 == 또는 <인 경우만 묶는다. 위치와 비교 반전 비트는 그대로 둔다.
        switch (static_cast<ToForOp>(op.argFlag & NEOS_OP_SUB_MASK))
        {
        case ToForOp::Jump:  op.SetCode(NOP_JMP); break;
        case ToForOp::I64Eq: op.SetCode(OP_JMP_I64_EQ); break;
        case ToForOp::F64Lt: op.SetCode(OP_JMP_F64_LT); break;
        default: return false;
        }
        return true;
    }
    // 일반 쌍의 하위 비트만 비운다. 배열은 그대로 복원되고, 이동·산술은 아래에서 원래 세부 코드를 채운다.
    // 독립 쌍과 묶음은 첫 명령의 필드 번호와 세부 코드를 이미 보존하고 있다.
    const eNOperation first = PairFirstRuntimeOpcode(op);
    if (first == NOP_RT_PAIR) return false; // 알 수 없는 쌍을 첫 번째 세부 연산으로 바꾸지 않는다.
    if (op.op == NOP_RT_PAIR) op.SetCode(first);
    else op.op = first;
    if (!IsRuntimeOpcode(op.op)) return true;
    // 원래 뺄셈의 즉값도 n3에 들어갈 때만 로드가 덧셈으로 바꿨다.
    if (op.op == NOP_RT_I64_ADD_IMM && OperationSubCode(op.Code()) == static_cast<u8>(ArithmeticOp::Sub))
    {
        op.op = NOP_RT_I64_SUB;
        op.n3 = static_cast<short>(-op.n3);
    }
    OperationCode meaning = NOP_NONE;
    bool arithmetic = false, update = false;
    switch (op.op)
    {
#define NEOCORE_RT_UNMAP_ARITH(T, N, S) \
    case NOP_RT_##T##_##N: meaning = OP_##T##_##N; arithmetic = true; break; \
    case NOP_RT_##T##_##N##2: meaning = OP_##T##_##N; arithmetic = true; update = true; break;
    NEOCORE_RUNTIME_I64_ARITH(NEOCORE_RT_UNMAP_ARITH)
    NEOCORE_RUNTIME_F64_ARITH(NEOCORE_RT_UNMAP_ARITH)
#undef NEOCORE_RT_UNMAP_ARITH
    case NOP_RT_I64_NEG: meaning = OP_I64_NEG; arithmetic = true; break;
    case NOP_RT_F64_NEG: meaning = OP_F64_NEG; arithmetic = true; break;
    case NOP_RT_I64_TO_F64: meaning = OP_I64_TO_F64; break;
    case NOP_RT_F64_TO_I64: meaning = OP_F64_TO_I64; break;
#define NEOCORE_RT_UNMAP_COMPARE(T, N, S) \
    case NOP_RT_##T##_##N: return RestoreRuntimeComparison(op, NOP_NUM_COMPARE); \
    case NOP_RT_JMP_##T##_##N: return RestoreRuntimeComparison(op, NOP_JMP_NUM_COMPARE);
    NEOCORE_RUNTIME_COMPARE(NEOCORE_RT_UNMAP_COMPARE)
#undef NEOCORE_RT_UNMAP_COMPARE
    case NOP_RT_JMP_I64_RANGE_INSIDE: meaning = OP_JMP_RANGE_INSIDE; break;
    case NOP_RT_JMP_I64_RANGE_OUTSIDE: meaning = OP_JMP_RANGE_OUTSIDE; break;
    case NOP_RT_JMP_F64_RANGE_INSIDE: meaning = OP_JMP_RANGE_INSIDE; break;
    case NOP_RT_JMP_F64_RANGE_OUTSIDE: meaning = OP_JMP_RANGE_OUTSIDE; break;
    // 즉값 형식은 같은 의미의 3항 형식으로 표기한다. n3는 상수 값이라 표기 쪽이 따로 다룬다.
#define NEOCORE_RT_UNMAP_IMM(T, N, S) case NOP_RT_##T##_##N##_IMM: meaning = OP_##T##_##N; arithmetic = true; break;
    NEOCORE_RUNTIME_I64_IMM_ARITH(NEOCORE_RT_UNMAP_IMM)
#undef NEOCORE_RT_UNMAP_IMM
#define NEOCORE_RT_UNMAP_JMP_IMM(T, N, S) case NOP_RT_JMP_##T##_##N##_IMM: return RestoreRuntimeComparison(op, NOP_JMP_NUM_COMPARE);
    NEOCORE_RUNTIME_COMPARE_BASE(NEOCORE_RT_UNMAP_JMP_IMM, I64)
#undef NEOCORE_RT_UNMAP_JMP_IMM
    // 하위 4비트 0은 StoragePolicy::Payload다(NeoVMProgram.h).
    case NOP_RT_MOV_PAYLOAD_L: meaning = MakeOperation(NOP_MOV, 0u); break;
    case NOP_RT_MOVI_L: meaning = MakeOperation(NOP_MOV, MOV_SUB_IMMEDIATE_INT); break;
    case NOP_RT_MOVF_L: meaning = MakeOperation(NOP_MOV, MOV_SUB_IMMEDIATE_FLOAT); break;
    case NOP_RT_MOV_PAYLOAD_GL: meaning = MakeOperation(NOP_MOV, 0u); break;
    default: return false;
    }
    op.SetCode(meaning);
    if (arithmetic)
        op.argFlag = static_cast<u8>((op.argFlag & ~NEOS_OP_ARITH_UPDATE) | (update ? NEOS_OP_ARITH_UPDATE : 0));
    return true;
}
// 쌍 명령의 첫 명령(묶음에서는 마지막을 뺀 명령)이 될 수 있는 런타임 opcode인가(NEOCORE_RUNTIME_PAIRS 참조). 제어를
// 옮기지 않고 오류 트랩을 세우지 않고 VM에 다시 들어오지 않는 명령만 허용한다. 로더가 규칙을 쓰기 전에 검사한다.
inline bool IsPairFirstOpcode(eNOperation op)
{
    switch (op)
    {
    case NOP_PREPARE_CALL:
    case NOP_RT_I64_ADD:
    case NOP_RT_I64_ADD2:
    case NOP_RT_F64_ADD:
    case NOP_RT_F64_SUB:
    case NOP_RT_F64_MUL:
    case NOP_RT_F64_DIV:
    case NOP_RT_I64_MUL_IMM:
    case NOP_RT_MOV_PAYLOAD_L:
    case NOP_RT_MOVI_L:
    case NOP_RT_MOV_PAYLOAD_GL:
        return true;
    default:
        return false;
    }
}
// 실패할 수 있는 명령 가운데 쌍·묶음의 앞쪽에 올 수 있는 것. 제어를 옮기지 않고 VM에 다시 들어오지 않으며, 실패하면
// 오류 트랩만 세운다. 이 명령 뒤에 다른 명령을 잇는 핸들러는 성공을 확인한 뒤에만 다음 명령을 실행해야 한다.
inline bool IsPairGuardedFirst(eNOperation op)
{
    return op == NOP_ARRAY_I64_GET || op == NOP_ARRAY_F64_GET || op == NOP_ARRAY_BOOL_GET ||
        op == NOP_ARRAY_I64_STORE || op == NOP_ROW_LOAD || op == NOP_ROW_BOOL;
}
// n3에 정수 상수 값을 담은 런타임 opcode인가. 표기와 피연산자 해석은 n3를 슬롯으로 읽으면 안 된다.
inline bool IsImmediateRuntimeOp(OpType op)
{
    return op >= NOP_RT_I64_ADD_IMM && op <= NOP_RT_JMP_I64_LE_IMM;
}
// 상수 승격과 로드가 같은 조건을 사용한다. 뺄셈은 원래 상수와 그 반대 부호가 모두 16비트여야 한다.
inline eNOperation ImmediateRuntimeOpcode(eNOperation runtime, NS_INT value)
{
    if (value < -32768 || value > 32767) return NOP_NONE;
    if (runtime == NOP_RT_I64_SUB) return value == -32768 ? NOP_NONE : NOP_RT_I64_ADD_IMM;
    if ((runtime == NOP_RT_I64_SHL || runtime == NOP_RT_I64_SHR) && (value < 0 || value >= 64)) return NOP_NONE;
    switch (runtime)
    {
#define NEOCORE_RT_TO_IMM(T, N, S) case NOP_RT_##T##_##N: return NOP_RT_##T##_##N##_IMM;
    NEOCORE_RUNTIME_I64_IMM_ARITH(NEOCORE_RT_TO_IMM)
#undef NEOCORE_RT_TO_IMM
#define NEOCORE_RT_TO_JMP_IMM(T, N, S) case NOP_RT_JMP_##T##_##N: return NOP_RT_JMP_##T##_##N##_IMM;
    NEOCORE_RUNTIME_COMPARE_BASE(NEOCORE_RT_TO_JMP_IMM, I64)
#undef NEOCORE_RT_TO_JMP_IMM
    default: return NOP_NONE;
    }
}
// 피연산자 배치가 같은 세부 코드만 기본 명령으로 묶는다.
// 정의되지 않은 세부 코드는 그대로 두어 이미지 검사에서 거부한다.
template<class Op>
inline OperationCode OperandLayoutCode(const Op& op)
{
    if (IsRowOperation(op.op) || op.op == NOP_ROW_LIST || op.Code() == OP_LIST_ALLOC || op.Code() == OP_JMP_RANGE_OUTSIDE ||
        ((op.op == NOP_COMPARE || op.op == NOP_JMP_COMPARE) &&
         OperationSubCode(op.Code()) <= static_cast<unsigned>(ComparisonOp::GreaterEqual)))
        return static_cast<OperationCode>(op.op);
    return op.Code();
}
template<class Op>
inline bool IsImmediateMove(const Op& op)
{
    const unsigned sub = op.argFlag & NEOS_OP_SUB_MASK;
    return op.op == NOP_MOV && (sub == MOV_SUB_IMMEDIATE_INT || sub == MOV_SUB_IMMEDIATE_FLOAT);
}
inline bool SupportsArithmeticUpdate(OperationCode code)
{
    const TypedOpInfo* info = GetTypedOpInfo(code);
    return info && info->arity == 2 &&
        (PrimaryOperation(code) == NOP_I64_ARITH || PrimaryOperation(code) == NOP_F64_ARITH);
}
template<class Op>
inline bool IsArithmeticUpdate(const Op& op)
{
    return (op.op == NOP_I64_ARITH || op.op == NOP_F64_ARITH) &&
        (op.argFlag & NEOS_OP_ARITH_UPDATE) != 0;
}
template<class Op>
inline void PackArithmeticUpdate(Op& op)
{
    // 모든 평가 순서 처리와 슬롯 재배치가 끝난 뒤, 같은 저장 위치만 합친다.
    if (!SupportsArithmeticUpdate(op.Code()) || (op.argFlag & NEOS_OP_MODIFIER) ||
        op.n1 != op.n2 || ((op.argFlag & NEOS_ARG_N1_LOCAL) != 0) != ((op.argFlag & NEOS_ARG_N2_LOCAL) != 0)) return;
    op.n2 = op.n3; op.n3 = 0;
    op.argFlag = static_cast<u8>((op.argFlag & (NEOS_ARG_N1_LOCAL | NEOS_OP_SUB_MASK)) |
        NEOS_OP_ARITH_UPDATE | ((op.argFlag & NEOS_ARG_N3_LOCAL) << 1));
}


struct BoundaryValue;
class CNeoVMWorker;



// 명령은 8바이트이므로 코드 시작점 기준 바이트 오프셋의 하위 3비트가 비어 있다.
// 비트 2는 예약한다. 복귀 주소를 읽을 때는 세 비트를 모두 지운다.
static constexpr u32 FLAG_CLOSURE = 1u << 0;   // 보조 스택에서 호출자의 클로저를 복원한다.
static constexpr u32 FLAG_ASYNCWAIT = 1u << 1; // 콜백 반환 후 wait()의 다음 완료 건을 처리한다.
static constexpr u32 IP_MASK = ~static_cast<u32>(sizeof(SVMOperation) - 1);
static_assert((FLAG_CLOSURE & FLAG_ASYNCWAIT) == 0 && ((FLAG_CLOSURE | FLAG_ASYNCWAIT) & IP_MASK) == 0,
    "return flags must occupy distinct low bits");

// 호출자의 프레임 끝(_iSP_VarsMax)은 기록하지 않는다. 호출은 그 자리에서 피호출자 프레임을 시작하므로, 반환할 때의
// 프레임 기준이 곧 호출자의 프레임 끝이다.
struct SCallStack
{
	int		_iSP_Vars;
	u32		_ReturnIP;  // 다음 명령의 바이트 오프셋과 복귀 플래그
	// >= 0: 절대 실행 스택 인덱스, -1: 명시적 목적지 없음(기본 반환 임시 슬롯 사용),
	// <= -2: opcode와 같은 전역 음수 오프셋. 상수 0 포인터에 그대로 더해 복원한다.
	// RETURN_DISCARD: 결과를 쓰지 않는다(함수값 호출문). 피호출자가 정리한다.
	// 물리 배열 인덱스로 재인코딩하지 않으며, 상수 개수와 무관하다.
	int	 _iReturnValueIndex = -1;
	// 저장된(호출자) 프레임의 함수 번호. 오류 정리와 디버거가 프레임 배치를 찾는 열쇠다.
	int	 _functionIndex = -1;

	// 비동기 콜백은 IDLE로 복귀하지만 디버거와 오류 추적은 원래 복귀 위치를 사용한다.
	NEOS_FORCEINLINE u32 ResumeByteOffset() const
	{
		return (_ReturnIP & FLAG_ASYNCWAIT) ? static_cast<u32>(sizeof(SVMOperation)) : (_ReturnIP & IP_MASK);
	}
	int ReturnOpIndex() const { return static_cast<int>((_ReturnIP & IP_MASK) / sizeof(SVMOperation)); }
};
static const int RETURN_DISCARD = (std::numeric_limits<int>::min)();
// RETURN의 n3: 하위 정책 비트와 소유 슬롯·캡처가 없는 프레임 표시. 컴파일러가 확정한다.
static const u16 RETURN_PAYLOAD_FRAME = 1u << 4;

// 일반 호출 프레임에는 closure 포인터를 넣지 않는다. 캡처 함수가 다른 함수를
// 호출할 때만 이 보조 스택에 부모 프레임을 보관한다.
struct SClosureCallState
{
	ClosureInfo* _closure = nullptr;
	int		_iSP_Vars = 0;
	// 호출 전에 캡처를 게시한 직후의 보관함 판 번호. 복귀할 때 같으면 다시 읽지 않는다.
	unsigned long long _boxVersion = 0;
};

enum COROUTINE_STATE
{
	COROUTINE_STATE_SUSPENDED,
	COROUTINE_STATE_RUNNING,
	COROUTINE_STATE_DEAD,
	COROUTINE_STATE_NORMAL,
};
enum COROUTINE_SUB_STATE
{
	COROUTINE_SUB_NORMAL,
	COROUTINE_SUB_START,
	COROUTINE_SUB_CLOSE,
};

enum ASYNC_STATE
{
	ASYNC_READY,
	ASYNC_PENDING,
	ASYNC_COMPLETED,
	ASYNC_EXPIRED,
};

enum ASYNC_COMMAND
{
	ASYNC_GET,
	ASYNC_POST,
	ASYNC_POST_JSON,
};



struct CallStoragePlan;
// 네이티브가 실행되는 동안 네이티브를 부른 스크립트 프레임과 그 호출 창은 콜스택에 없다.
// 네이티브 호출 범위가 이 기록을 남겨, 중첩 스크립트 호출의 오류 정리가 그 프레임의 소유 슬롯과
// 창을 찾을 수 있게 한다.
struct SNativeFrame
{
	int _callOpIndex = -1;
	int		_iSP_Vars = 0;        // 네이티브를 부른 스크립트 프레임의 base
	int		_functionIndex = -1;  // 그 프레임의 함수 번호
	int		_window = 0;          // 호출 창의 base
	const CallStoragePlan* _plan = nullptr; // 창의 계획. 없으면 창을 보지 않는다
};
struct CoroutineBase
{
	int			_iSP_Vars;
	int			_iSP_Vars_Max2;
	int			_iSP_VarsMax;
	// 코드는 CNeoVMProgram 이 소유하는 불변 이미지다. IP 는 읽기 전용 포인터.
	const SVMOperation* _pCodeCurrent;
	// 현재 프레임의 함수 번호. 슬롯 정책·디버거·오류 정리가 이 번호로 배치를 찾는다.
	int			_functionIndex;
	// PREPARE_CALL이 고른 호출 창 계획. 네이티브 호출의 인자 타입과 오류 정리가 쓴다.
	const CallStoragePlan* _activePlan;
	void ClearSP()
	{
		_iSP_Vars = 0;
		_iSP_Vars_Max2 = 0;
		_iSP_VarsMax = 0;
		_functionIndex = -1;
		_activePlan = nullptr;
	}
};

struct AsyncResumeInfo
{
	// 전송 중이거나 완료 큐에 있는 요청은 _LockReferance가 보유한다.
	// 콜백을 꺼내기 전에 이 포인터를 지우며, 중단을 취소해도 큐 소유권은 변하지 않는다.
	AsyncInfo* waiting = nullptr;
	// 첫 디스패치에서 확정한 완료 순번. 중첩 wait가 가져간 항목은 다시 호출하지 않는다.
	std::uint64_t through = 0;
	int		opIndex = 0;
	int		returnSlot = -1;
	bool		returnValue = false;
};

// 풀 페이지와 각 스택 버퍼를 따로 집계한다. 메모리를 확보하고 반환할 때만
// 차이를 게시하므로 새 컨텍스트를 대여하거나 키울 때 다른 컨텍스트를 순회하지 않는다.
void NeoExecPool_PublishBytes(long long delta);

// 값 슬롯과 프레임 기록은 모두 연속 배열이다. 버퍼가 바뀌어도 스택 객체는
// 컨텍스트 안에 남는다. 재진입·대기·확장을 넘겨 보관할 위치는 인덱스로 기록한다.
template<class T>
class ExecutionStack
{
	static_assert(std::is_trivially_copyable<T>::value, "stack records must relocate without ownership changes");
	std::unique_ptr<T[]> _data;
	int _size = 0;
	int _capacity = 0;

	NEOS_NOINLINE void GrowRecords()
	{
		if (_capacity > INT_MAX / 2) throw std::bad_alloc();
		Allocate(_capacity ? _capacity * 2 : 8);
	}

	void Allocate(int count)
	{
		// 새 배열 확보에 실패하면 기존 주소, 크기, 소유 참조 모두 그대로 둔다.
		// VarInfo 생성자가 새 슬롯을 0으로 채운다. 이전 슬롯은 소유권째 이동하므로
		// 값 복사 정책이나 참조 수 증감을 적용하지 않는다.
		EnsureMemoryHeadroom(sizeof(T) * (size_t)count);
		std::unique_ptr<T[]> next(new T[count]);
		if (_size) std::memcpy(next.get(), _data.get(), sizeof(T) * _size);
		_data.swap(next);
		NeoExecPool_PublishBytes(static_cast<long long>(sizeof(T)) * (count - _capacity));
		_capacity = count;
	}
public:
	~ExecutionStack() { Reset(); }

	void Reset()
	{
		if (!_capacity) return;
		_data.reset();
		NeoExecPool_PublishBytes(-static_cast<long long>(sizeof(T)) * _capacity);
		_size = _capacity = 0;
	}
	T* data() { return _data.get(); }
	T& operator[](int index) { return _data[index]; }
	const T& operator[](int index) const { return _data[index]; }
	int size() const { return _size; }
	bool empty() const { return !_size; }
	void clear() { _size = 0; }
	T& back() { return _data[_size - 1]; }
	T& pop_back() { return _data[--_size]; }

	// 호출 기록은 실제 깊이에 따라 늘어난다. 값 스택은 별도의 슬롯 상한을 적용한다.
	NEOS_FORCEINLINE T& push_back()
	{
		if (_size == _capacity) GrowRecords();
		return _data[_size++];
	}
	void GrowSlots(int count)
	{
		assert(count > _size);
		Allocate(count);
		_size = count;
	}
};

// 슬롯의 종류는 콜스택의 함수 번호와 프로그램의 소유권 계획에서 찾는다.
using ValueStack = ExecutionStack<VarInfo>;

// 스택 한도를 검사할 때까지 끝 위치를 넓은 정수로 유지한다.
constexpr long long ValueStackEnd(int base, int slots)
{
	return static_cast<long long>(base) + slots;
}

class CNeoVMProgram;
struct FrameProgramRelease
{
	void operator()(CNeoVMProgram* program) const;
};
struct CoroutineInfo : CycleAllocBase
{
	// 공유 풀에서 이 VM이 만든 코루틴만 연결한다. 메인 실행 컨텍스트는 제외한다.
	CoroutineInfo* _livePrev = nullptr;
	CoroutineInfo* _liveNext = nullptr;
	// 양보한 프레임과 HTTP 완료 순번은 생성한 워커에서만 유효하다.
	u32 _ownerWorkerId = 0;
	int	_fun_index;
	// 코루틴은 첫 실행부터 저장 프레임을 비울 때까지 코드와 슬롯 배치를 보유한다.
	// 메인 컨텍스트는 워커 안에서만 정리되므로 별도의 참조를 잡지 않는다.
	std::unique_ptr<CNeoVMProgram, FrameProgramRelease> _frameProgram;
	// coroutine.create가 받은 호출 가능 값. VAR_CLOSURE면 캡처 보관함의 소유권도 가진다.
	BoundaryValue	_function;
	// yield로 컨텍스트를 바꿀 때 현재 값-캡처 프레임 보유분을 함께 옮긴다.
	ClosureInfo*	_activeClosure = nullptr;
	COROUTINE_STATE _state;
	COROUTINE_SUB_STATE _sub_state;

	CoroutineBase _info;
	// async.wait가 Idle dispatcher를 거쳐 돌아갈 원래 IP. 실행 컨텍스트마다
	// 보관해 중첩 async 대기가 공유 바이트코드를 패치하지 않도록 한다.
	ExecutionStack<AsyncResumeInfo>	m_sAsyncResumeCodePtrs;

	ValueStack	m_sVarStack;
	ExecutionStack<SCallStack>	m_sCallStack;
	ExecutionStack<SClosureCallState>	m_sClosureCallStack;
	// 실행 중인 네이티브 호출마다 하나. 네이티브가 끝나면 걷어낸다.
	ExecutionStack<SNativeFrame>	m_sNativeFrames;

	// 파괴 재진입 방지와 순환 후보 intrusive FIFO 링크. 실행 스택의 저장 경로가
	// 여러 곳에 분산돼 있어 대여 시 _mayContainContainerChild는 보수적으로 true로 둔다.
	CycleState<CoroutineInfo> _cycleState;
};

// 실행 컨텍스트(파이버) = var 스택 + 콜 스택 + SP/IP 레지스터.
// default(메인) 실행과 코루틴이 동일 타입·동일 풀을 공유한다.
typedef CoroutineInfo NeoExecContext;

// 실행 컨텍스트 풀. 호스트(엔진)가 스레드별로 소유(thread_local)하고 VM 로드 시 주입한다.
// 스레드 귀속 사용 전제라 내부 동기화가 없다. 재사용 fast path는 free-list pop/push이며, 확장은 할당할 수 있다.
struct NeoExecContextPool
{
	CNVMInstPool<CoroutineInfo, 16> _pool;
	const int _varStackSize;
	long long _publishedPages = 0;

	void PublishPages()
	{
		const long long current = static_cast<long long>(_pool.ReservedBytes());
		NeoExecPool_PublishBytes(current - _publishedPages);
		_publishedPages = current;
	}

	// Acquire 중 초기 값 스택 할당이 실패해도 Receive한 슬롯을 되돌린다. 예외 경계는
	// 정상 경로의 코드 배치를 키우므로, catch 대신 소멸자에서 처리한다.
	struct AcquiredContextGuard
	{
		CNVMInstPool<CoroutineInfo, 16>* pool;
		NeoExecContext* context;

		AcquiredContextGuard(CNVMInstPool<CoroutineInfo, 16>* p, NeoExecContext* c)
			: pool(p), context(c) {}
		~AcquiredContextGuard()
		{
			if (context != nullptr)
				pool->Confer(context);
		}
		AcquiredContextGuard(const AcquiredContextGuard&) = delete;
		AcquiredContextGuard& operator=(const AcquiredContextGuard&) = delete;

		NeoExecContext* Release()
		{
			NeoExecContext* result = context;
			context = nullptr;
			return result;
		}
	};

	NeoExecContextPool(int varStackSize = 50 * 1024) : _varStackSize(varStackSize < 100 ? 100 : varStackSize) {}
	~NeoExecContextPool()
	{
		NeoExecPool_PublishBytes(-_publishedPages);
	}

	NeoExecContext* Acquire()
	{
		NeoExecContext* p = _pool.Receive();
		AcquiredContextGuard guard(&_pool, p);
		if (!p->m_sVarStack.size())
		{
			PublishPages();
			p->m_sVarStack.GrowSlots((std::min)(_varStackSize, 128));
		}

		// 실행 컨텍스트 풀은 VM 사이에서도 재사용된다. 이전 코루틴의 약한 순환
		// 후보/파괴 상태가 남아 있으면 새 대여자가 stale ticket을 건드릴 수 있으므로
		// 대여 경계에서 항상 초기화한다.
		p->ResetGlobalOwners();
		p->_cycleState.Init(p);
		p->_cycleState._mayContainContainerChild = true;
		p->_info._pCodeCurrent = nullptr;
		p->_info.ClearSP();
		p->m_sAsyncResumeCodePtrs.clear();
		p->_state = COROUTINE_STATE_RUNNING;
		p->_sub_state = COROUTINE_SUB_NORMAL;
		p->m_sCallStack.clear();
		p->m_sClosureCallStack.clear();
		p->m_sNativeFrames.clear();
		assert(!p->_frameProgram);
		return guard.Release();
	}
	// 반납 전 사용 슬롯의 BoundaryValue 참조 정리는 호출측(워커)이 수행한다(Var_Release 가 워커 멤버라서).
	void Release(NeoExecContext* p)
	{
		p->_frameProgram.reset();
		_pool.Confer(p);
	}

	// 강제 회수에서만 빈 페이지와 부분 사용 페이지의 유휴 버퍼를 돌려준다.
	// 대기 중인 메인 실행과 코루틴은 풀에 반납되지 않으므로 방문 대상이 아니다.
	long long Trim(NeoPoolClock::time_point now)
	{
		int budget = INT_MAX;
		// 페이지와 유휴 컨텍스트의 스택을 반납한 뒤 통계를 게시한다.
		struct PublishOnExit
		{
			NeoExecContextPool& pool;
			~PublishOnExit() { pool.PublishPages(); }
		} publish{*this};
		const long long freed = static_cast<long long>(_pool.Collect(now, 0, budget));
		_pool.ForEachFree([](NeoExecContext& ctx) {
			ctx.m_sVarStack.Reset();
			ctx.m_sCallStack.Reset();
			ctx.m_sClosureCallStack.Reset();
			ctx.m_sNativeFrames.Reset();
			ctx.m_sAsyncResumeCodePtrs.Reset();
		});
		return freed;
	}
};

struct StringInfo : VMString
{
	// 연결로 문자가 완성될 수 있는 경우와 외부 입력은 길이와 UTF-8 유효성을 다시 센다.
	void ResetText(int chars = -1, bool validUtf8 = false)
	{
		_cursorIndex = _cursorByte = 0;
		_hash = 0;
		if (chars < 0) MeasureText();
		else { _StringLen = chars; _validUtf8 = validUtf8; }
	}

	int ByteOffset(int index);
	int CodePointAt(int index);
	int Find(const std::string& needle, NS_INT start);

private:
	void MeasureText();
	void AdvanceTo(int index, int byte);
};

// 벡터는 값 타입이다. ==, 맵 키, set 원소가 같은 성분 수와 실수 비교 규칙을 쓴다.
// 포인터가 같아도 NaN 성분은 같지 않으므로 저장소 동일성으로 건너뛰지 않는다.
inline bool VectorValuesEqual(ValueRef a, ValueRef b)
{
	const int count = a.VectorComponentCount();
	if (count == 0 || count != b.VectorComponentCount()) return false;
	for (int i = 0; i < count; ++i)
		if (a.VectorComponent(i) != b.VectorComponent(i)) return false;
	return true;
}


// HTTP 스레드와 VM은 워커 주소 대신 이 큐만 공유한다. 연결은 VM의 완료 잠금으로 보호한다.
struct AsyncCompletionQueue
{
	AsyncInfo* head = nullptr;
	AsyncInfo* tail = nullptr;
	std::uint64_t published = 0;
	std::uint64_t consumed = 0;
	bool detached = false;
	void Push(AsyncInfo* request);
	AsyncInfo* Pop();
};

struct AsyncInfo : CycleAllocBase
{
	// 전송 전에는 완료 큐가 없으므로 요청을 만들 때부터 소유자를 따로 기록한다.
	u32 _ownerWorkerId = 0;
	std::shared_ptr<AsyncCompletionQueue> _destination;
	AsyncInfo* _nextCompleted = nullptr;
	std::string _request;
	std::string _body;
	std::vector< std::pair<std::string, std::string> > _headers;

	int			_fun_index;
	// 일반 함수와 캡처 lambda를 모두 보관한다. _fun_index는 작업 스레드가
	// 바이트코드를 식별할 때만 쓰고, 호출 시에는 이 값으로 실제 환경을 복원한다.
	BoundaryValue		_callback;
	// 큐에 넣을 때 정한 기한은 wait를 반복해도 바뀌지 않는다. max는 무제한이다.
	HttpQueue::Time _deadline;
	HttpQueue::Timers::iterator _timer;

	std::atomic<ASYNC_STATE> _state;
	ASYNC_COMMAND _type;
	bool		_success;
	int			_statusCode;
	std::string _resultValue;

	BoundaryValue		_LockReferance;

	// 파괴 재진입 방지와 순환 후보 intrusive FIFO 링크.
	CycleState<AsyncInfo> _cycleState;
};

static_assert(static_cast<unsigned>(StoragePolicy::Boxed) <= NEOS_OP_SUB_MASK, "Storage policies must fit the sub-operation");
inline VAR_TYPE OwnedStorageType(StoragePolicy policy)
{
    switch (policy)
    {
    case StoragePolicy::String: return VAR_STRING;
    case StoragePolicy::Native: return VAR_FP_NATIVE;
    case StoragePolicy::Array: return VAR_ARRAY;
    case StoragePolicy::Map: return VAR_MAP;
    case StoragePolicy::List: return VAR_LIST;
    case StoragePolicy::Set: return VAR_SET;
    case StoragePolicy::Coroutine: return VAR_COROUTINE;
    case StoragePolicy::Async: return VAR_ASYNC;
    case StoragePolicy::Module: return VAR_MODULE;
    case StoragePolicy::Callable: return ValueRef::CallableStorageType();
    default: return VAR_NONE;
    }
}

struct ClosureCaptureLayout
{
    CellLayout cells;
    std::vector<StoragePolicy> policies;
    std::vector<VAR_TYPE> debugTypes;
    bool mayContainContainer = false;
    // 중첩 호출에서 동기화할 캡처 번호와 프레임 슬롯. 앞의 plainCount 개는 int·float·bool이라
    // 값만 복사하고, 나머지는 각 저장 타입의 복사 규칙을 따른다.
    struct MutableSlot { u16 capture; short slot; };
    std::vector<MutableSlot> mutableSlots;
    std::size_t plainCount = 0;
};

// 값 캡처 익명 함수 인스턴스. _captures는 람다 생성 시 부모의 지역 VarInfo를
// 정식 AddRef 복사한 값이며, 호출 종료 시 람다 프레임의 capture 슬롯에서 다시
// 갱신된다. alloc 타입의 자식을 들 수 있어 순환 수집 대상이다.
struct ClosureInfo : CycleAllocBase
{
	CNeoVM*	_pVM = nullptr;
	int			_funIndex = -1;
	// 호스트가 보관한 캡처가 다른 인스턴스나 초기화된 워커로 넘어가지 않게 생성자를 기록한다.
	u32         _ownerWorkerId = 0;
	std::vector<VarInfo> _captures;
	// 프로그램보다 오래 살아 있는 호스트 보유 클로저도 불변 배치의 수명을 공유한다.
	std::shared_ptr<const ClosureCaptureLayout> _captureLayout;
	// 보관함(_captures)에 쓸 때마다 올리는 판 번호. 대기 중인 프레임은 자기가 게시한 뒤의 번호를 기억했다가,
	// 복귀할 때 번호가 그대로면 그 사이에 같은 클로저가 다시 실행되지 않은 것이므로 캡처를 다시 읽지 않는다.
	unsigned long long _boxVersion = 0;
	// 마지막 캡처를 해제한 뒤에는 슬롯과 개수의 근거가 되는 배치를 함께 비운다.
	void ClearCaptures() { _captures.clear(); _captureLayout.reset(); }
	size_t CaptureCount() const { return _captureLayout ? _captureLayout->policies.size() : 0; }
	VarInfo* Capture(size_t index) { return _captures.data() + _captureLayout->cells[index]; }
	ValueRef OwnedCapture(size_t index) { return ValueRef(Capture(index), OwnedStorageType(_captureLayout->policies[index])); }
	ValueRef DebugCapture(size_t index)
	{
		return _captureLayout->debugTypes.empty() ? OwnedCapture(index) : ValueRef(Capture(index), _captureLayout->debugTypes[index]);
	}
	CycleState<ClosureInfo> _cycleState;
	ClosureInfo*	_livePrev = nullptr;
	ClosureInfo*	_liveNext = nullptr;
};


struct MapInfo;
struct MapNode;
struct ListInfo;
struct SetInfo;
struct SetNode;

int& GetModuleRefCount(ValueRef p);

NEOS_FORCEINLINE void Move_DestNoRelease(ValueRef v1, ValueRef v2)
{
	// 타입은 한 번만 읽는다. SetType이 태그 바이트에 쓰므로 뒤에서 다시 읽으면 컴파일러가 로드를 되풀이한다.
	const VAR_TYPE type = v2.GetType();
	v1.SetType(type);
	// case 순서 = VAR_TYPE 열거 순서. Var_ReleaseInternal 과 같은 이유로 순서가 성능을 좌우한다.
	switch (type)
	{
	case VAR_INT: v1->_int = v2->_int; break;
	case VAR_FLOAT: v1->_float = v2->_float; break;
	case VAR_BOOL: v1->_bl = v2->_bl; break;
	// 고정 슬롯의 null은 payload 0이다. 태그만 지우면 이전 포인터가 남는다.
	case VAR_NONE: v1->_int = 0; break;
	case VAR_FUN: v1.SetFunctionIndex(v2.FunctionIndex()); break;
	case VAR_VEC:
		// 인라인 벡터는 참조 조정 없이 슬롯 전체를 값으로 복사한다. 자기 대입도 허용한다.
		*v1 = *v2; break;
	case VAR_VEC3:
	case VAR_VEC4:
		CopyWide(v1.Data(), v2.Data()); break;
	case VAR_STRING: v1->_str = v2->_str; ++v1->_str->_refCount; break;
	case VAR_FP_NATIVE: v1->_fpNative = v2->_fpNative; ++v1->_fpNative->_refCount; break;
	case VAR_ARRAY: v1->_array = v2->_array; ++v1->_array->_refCount; break;
	case VAR_MAP: v1->_tbl = v2->_tbl; ++v1->_tbl->_refCount; break;
	case VAR_LIST: v1->_lst = v2->_lst; ++v1->_lst->_refCount; break;
	case VAR_SET: v1->_set = v2->_set; ++v1->_set->_refCount; break;
	case VAR_COROUTINE: v1->_cor = v2->_cor; ++v1->_cor->_refCount; break;
	case VAR_MODULE: v1->_module = v2->_module; ++GetModuleRefCount(v1); break;
	case VAR_ASYNC: v1->_async = v2->_async; ++v1->_async->_refCount; break;
	case VAR_CLOSURE: v1->_closure = v2->_closure; ++v1->_closure->_refCount; break;
	default: break;
	}
}

// 고정 키는 체인에 들어가기 전에 한 번만 타입을 확인한다. 문자열 키는 이미 인터닝되어 있다.
inline bool FixedKeyEquals(const VarInfo& stored, NS_INT key) { return stored._int == key; }
inline bool FixedKeyEquals(const VarInfo& stored, const StringInfo* key) { return stored._str == key; }

template<class Node, class Key>
NEOS_FORCEINLINE int FindFixedKeyIndex(const Node* bucket, int main, Key key, int* previous = nullptr)
{
	static_assert(MAP_NODE_END == SET_NODE_END, "shared hash chain sentinel");
	if (!bucket[main].data) return MAP_NODE_END;
	int prior = MAP_NODE_END;
	for (int i = main; i != MAP_NODE_END; i = bucket[i].next)
	{
		if (FixedKeyEquals(bucket[i].data->key, key))
		{
			if (previous) *previous = prior;
			return i;
		}
		prior = i;
	}
	return MAP_NODE_END;
}

// 읽기에는 위치가 필요 없다. 첫 버킷에서 찾으면 데이터 포인터를 그대로 쓰고 충돌만 체인을 따라간다.
template<class Key>
NEOS_FORCEINLINE VarInfo* FindFixedMapValue(const MapNode* bucket, int main, Key key)
{
	const MapNode& head = bucket[main];
	MapData* data = head.data;
	if (!data) return nullptr;
	if (FixedKeyEquals(data->key, key)) return std::addressof(data->value);
	if (head.next == MAP_NODE_END) return nullptr;
	const int index = FindFixedKeyIndex(bucket, head.next, key);
	return index == MAP_NODE_END ? nullptr : std::addressof(bucket[index].data->value);
}

// 문자열 키 전용 fast path.
// MapInfo::Find의 문자열 의미론을 인라인해 타입 switch / GetHashCode 디스패치를 생략한다.
// 정규 문자열 키의 적중 경로. _hash 는 인터닝 시점에 이미 채워졌으므로 GetHash() 의 "아직 계산 안 됨(0)"
// 분기는 여기서 죽은 분기다. 뷰를 만들지 않아 타입 있는 맵 읽기의 핫 경로가 포인터 하나로 끝난다.
NEOS_FORCEINLINE VarInfo* MapInfo::FindInternedString(StringInfo* pKeyStr)
{
	if (_BucketCapa <= 0)
		return nullptr;
	const u32 hash = pKeyStr->_hash;
	if (_layout.key != VAR_STRING) return nullptr;
	return FindFixedMapValue(_Bucket, hash & _HashBase, pKeyStr);
}

NEOS_FORCEINLINE ValueRef MapInfo::FindString(StringInfo* pKeyStr)
{
	if (pKeyStr == nullptr)
		return nullptr;
	if (pKeyStr->_interned == false)
	{
		pKeyStr = FindCanonicalString(_pVM, pKeyStr);
		if (pKeyStr == nullptr)
			return nullptr;
	}
	VarInfo* found = FindInternedString(pKeyStr);
	return found ? ValueRef(found, _layout.value) : ValueRef();
}

// 정수 키 전용 fast path. 문자열 키와 대칭 — 없으면 CltReadRare -> GetTableItem ->
// MapInfo::Find -> GetHashCode(타입 switch) -> 일반 탐색으로
// 아웃오브라인 호출 4단을 타게 된다(실측: 문자열 키의 1.8배).
// 해시는 GetHashCode(ValueRef) 의 VAR_INT 경로와 같아야 한다.
NEOS_FORCEINLINE ValueRef MapInfo::FindInt(NS_INT key)
{
	if (_BucketCapa <= 0)
		return nullptr;
	const int main = HashIntegerKey(key) & _HashBase;
	if (_layout.key != VAR_INT) return nullptr;
	VarInfo* found = FindFixedMapValue(_Bucket, main, key);
	return found ? ValueRef(found, _layout.value) : ValueRef();
}


// 함수 슬롯 payload: 0은 null, 홀수는 이름 함수 번호, 짝수는 클로저 포인터다.
static NEOS_FORCEINLINE ClosureInfo* CallableClosure(const VarInfo* slot)
{
	return slot->_int != 0 && (slot->_int & 1) == 0 ? slot->_closure : nullptr;
}

// 객체별로 다른 위치의 수집 상태를 값의 저장 정책으로 한 번만 찾는다.
struct CycleChild
{
	CycleAllocBase* object;
	CycleFlags* flags;
	template<class T> CycleChild(T* p) : object(p), flags(p ? &p->_cycleState : nullptr) {}
	CycleChild() : object(nullptr), flags(nullptr) {}
};

inline CycleChild StoredCycleChild(const VarInfo* slot, StoragePolicy policy)
{
	switch (policy)
	{
	case StoragePolicy::Map:       return slot->_tbl;
	case StoragePolicy::List:      return slot->_lst;
	case StoragePolicy::Coroutine: return slot->_cor;
	case StoragePolicy::Async:     return slot->_async;
	case StoragePolicy::Callable:  return CallableClosure(slot);
	default: return CycleChild();
	}
}

inline CycleAllocBase* CycleTarget(const VarInfo* slot, StoragePolicy policy)
{
	return StoredCycleChild(slot, policy).object;
}

class CNeoVM final
{
	friend struct NeoVMSystem;
	friend struct CollectionTestAccess;
//	friend					CNeoVMWorker;
	friend					MapInfo;
	friend					ListInfo;
	friend					SetInfo;
	friend					ArrayInfo;
	friend					neo_libs;
private:
	// 살아있는 컨테이너와 코루틴을 intrusive 이중연결 리스트로 추적한다.
	// 기존 std::map<ID,ptr> 레지스트리 대체 — 할당/해제당 트리 연산 2~3회를 O(1) 링크로 교체.
	// String 은 CNVMInstPool(소멸자 지원)이라 별도 추적 불필요 → 레지스트리 제거.
	ListInfo* _sListHead = nullptr;
	MapInfo* _sTableHead = nullptr;
	SetInfo* _sSetHead = nullptr;
	ArrayInfo* _sArrayHead = nullptr;
	ClosureInfo* _sClosureHead = nullptr;
	CoroutineInfo* _sCoroutineHead = nullptr;
	// 컨테이너 파괴는 자식 Var_Release 로 다시 컨테이너 파괴를 유발한다. 호출 스택 대신
	// 이 대기열을 깊이 우선으로 비워서, 깊은 트리와 순환 모두 안전하게 처리한다.
	BoundaryValue _destroyHead;
	// 지연 파괴는 먼저 등록된 객체부터 꺼낸다. 중단된 부모는 큐 밖에서 이어 간다.
	BoundaryValue _deferredHead, _deferredTail, _deferredOwner;
	size_t _deferredSlot = 0;
	bool _deferDestruction = false;
	bool _preferGraph = false;
	void DestroyOne(BoundaryValue value);
	bool ReleaseSlice(BoundaryValue owner, size_t& cursor, size_t& work);
	// 대기 중인 부모의 완료 비용과 아직 해제하지 않은 슬롯 수를 합친다.
	std::uint64_t _pendingUnits = 0;
	std::uint64_t DrainDeferred(size_t& work);
	void FinishSweep(size_t& work);
	bool _bDrainingDestroyQueue = false;
	// CollectCycles는 객체 내부의 임시 color/scratch를 쓴다. 재진입하면 상태가
	// 겹치므로 수집 중에는 같은 VM의 중첩 호출을 무시한다.
	bool _isCollectingCycles = false;
	// VM 종료 중에는 참조 감소가 순환 후보를 새로 만들 필요가 없다. live registry를
	// 강제 순회해 전부 해제하므로, 후보 티켓만 남기지 않도록 이 구간을 분리한다.
	bool _isTearingDown = false;
	// 순환 후보 intrusive FIFO. 타입별 링크라 타입 태그나 별도 heap ticket이 필요 없다.
	// _cycleCandidateCount 는 예산 계산과 empty 판정을 O(1)로 유지한다.
	MapInfo* _sCycleMapHead = nullptr;
	MapInfo* _sCycleMapTail = nullptr;
	ListInfo* _sCycleListHead = nullptr;
	ListInfo* _sCycleListTail = nullptr;
	SetInfo* _sCycleSetHead = nullptr;
	SetInfo* _sCycleSetTail = nullptr;
	CoroutineInfo* _sCycleCoroutineHead = nullptr;
	CoroutineInfo* _sCycleCoroutineTail = nullptr;
	// Module 큐는 현재 항상 비어 있다. QueueContainerForCycleCheck 가 VAR_MODULE 을
	// 초입에서 걸러내기 때문이다 — module 은 worker registry 가 raw 포인터로 수명을
	// 소유하고 FreeWorker 가 유일한 정리 경로라, 수집기가 회수할 대상이 아니다.
	// (전개해봐야 native root 로 판정돼 결과가 바뀌지 않으면서 worker 의 전역 변수
	//  전체를 훑는 비용만 든다.) Pop/Cancel/Clear 의 VAR_MODULE 분기도 같은 이유로
	// 지금은 죽은 경로다. 타입별 링크 구조의 대칭을 깨지 않으려고 남겨둔다 —
	// module 을 다시 후보로 올리려면 Append 한 줄만 되살리면 된다.
	CNeoVMWorker* _sCycleModuleHead = nullptr;
	CNeoVMWorker* _sCycleModuleTail = nullptr;
	AsyncInfo* _sCycleAsyncHead = nullptr;
	AsyncInfo* _sCycleAsyncTail = nullptr;
	ClosureInfo* _sCycleClosureHead = nullptr;
	ClosureInfo* _sCycleClosureTail = nullptr;
	size_t _cycleCandidateCount = 0;
	// 전역에서 읽은 객체에만 슬롯을 배정한다. 부모의 주소 대신 슬롯과 세대를
	// 기록하므로 풀에서 주소를 재사용해도 이전 경로가 새 객체로 이어지지 않는다.
	struct GlobalPath
	{
		std::uint32_t generation = 1;
		std::uint32_t parent = 0; // 0은 직접 전역, 빈 슬롯에서는 다음 빈 슬롯 번호
		// 세대 0은 빈 슬롯이다. 부모가 없는 전역도 사용 중에는 0이 아닌 값을 둔다.
		std::uint32_t parentGeneration = 1;
		// 검사 번호의 상위 비트로 실패를 구분한다. 0은 아직 검사하지 않은 경로다.
		static constexpr std::uint32_t Broken = 1u << 30;
		mutable std::uint32_t checked : 31;
		// 이 세대에 다른 슬롯이 부모로 기록한 적이 없다면 이 슬롯을 끊어도
		// 다른 객체의 검사 결과가 달라질 수 없다. 별도 자식 목록은 만들지 않는다.
		std::uint32_t wasParent : 1;
		GlobalPath() : checked(0), wasParent(0) {}
	};
	static_assert(sizeof(GlobalPath) == 16, "global path entry size");
	std::vector<GlobalPath> _globalPaths;
	std::uint32_t _freeGlobalPath = 0;
	std::uint32_t _pathRevision = 1;
	std::uint32_t _brokenPathRevision = GlobalPath::Broken;
	// 분리한 가지의 부모에서 시작해 이번 차수에 확인한 가장 위쪽 조상의 슬롯이다.
	mutable std::uint32_t _verifiedAncestor = 0;
	size_t _activeGlobalPaths = 0;
	bool EnsureGlobalPathSlot(CycleAllocBase& object);
	void ConfirmGlobalPath(GlobalPath& path);
	void ExtendVerifiedPath() const;
	bool ValidateGlobalPath(std::uint32_t slot) const;
	bool HasGlobalPath(const CycleAllocBase& object) const
	{
		if (object._globalOwners) return true;
		const auto slot = object._globalPathSlot;
		if (!slot) return false;
		const auto checked = _globalPaths[slot - 1].checked;
		return checked == _pathRevision || (checked != _brokenPathRevision && ValidateGlobalPath(slot));
	}
	void LinkGlobalChild(CycleAllocBase& parent, CycleChild child, unsigned field);
	void ForgetGlobalPath(CycleAllocBase& object);
	void TrimGlobalPaths();
	template<class T> bool NeedsCycleScan(const T* object) const
	{
		return object->_cycleState._mayContainContainerChild && !HasGlobalPath(*object);
	}
	bool NeedsCycleScan(VAR_TYPE type, void* object) const;
	int _cycleQueueRoundRobin = 0;
	bool _preferNativeRoots = false;
	bool _preferAsyncRoot = false;
	// 한 번의 탐색이 여러 프레임에 걸칠 수 있다. 힙을 전혀 쓸 수 없어도 작은
	// 순환은 VM 안의 배열에서 분류하고, 큰 배열은 다음 탐색에서도 재사용한다.
	struct CycleWorkList
	{
		enum { InlineCount = 16 };
		BoundaryValue local[InlineCount];
		std::unique_ptr<BoundaryValue[]> heap;
		size_t count = 0, capacity = InlineCount;

		NEOS_NOINLINE void Grow();
		BoundaryValue* begin() { return heap ? heap.get() : local; }
		BoundaryValue* end() { return begin() + count; }
		BoundaryValue& operator[](size_t index) { return begin()[index]; }
		size_t size() const { return count; }
		size_t HeapBytes() const { return heap ? capacity * sizeof(BoundaryValue) : 0; }
		void clear() { count = 0; }
		void push_back(const BoundaryValue& value)
		{
			if (count == capacity) Grow();
			begin()[count++] = value;
		}
		void Trim()
		{
			if (HeapBytes() <= 65536) return;
			clear();
			heap.reset();
			capacity = InlineCount;
		}
	};
	CycleWorkList _cycleWorkList;
	NeoCore::CollectionStats _collectionStats;
	NeoCore::ObjectStats _objectStats;
	// 일반 해제의 처리 기회 사이에서만 추세를 관찰한다. 그래프에 막힌 프레임은 건너뛴다.
	struct ReleasePolicy
	{
		std::uint32_t budget = 1024, ceiling = 65536;
		std::uint64_t previous = 0, lastServed = 0, windowStart = 0, sum = 0;
		enum { History = 16 };
		std::uint32_t arrivals[History] = {};
		bool available[History] = {};
		unsigned index = 0, samples = 0, opportunities = 0, pressure = 0, window = 0;
		void Observe(std::uint64_t pending, std::uint64_t processed);
	};
	ReleasePolicy _releasePolicy;
	// 순환 탐색은 지연 파괴와 별개로 후보 유입 속도와 실제 탐색량을 추적한다.
	struct GraphPolicy
	{
		size_t budget = 1024, previous = 0, arrivals = 0;
		size_t deferredArrivals = 0; // 해제 차례에 밀린 순환 후보 유입량
		size_t retryLimit = SIZE_MAX; // 작업 목록 확장 실패 후에만 루트 묶음을 제한한다.
		unsigned retryBatches = 0;
		size_t RootLimit(size_t pending) const;
		void Observe(size_t before, size_t pending, size_t spent, bool interrupted, bool skippedForRelease);
	};
	GraphPolicy _graphPolicy;
	// 같은 런타임을 쓰는 인스턴스가 여러 개여도 프레임당 한 번만 긴급 회수를 허용한다.
	struct CollectionPressure
	{
		std::uint64_t objects = 0, deferred = 0;
		size_t roots = 0;
		// 다른 큐의 증가가 직전 큐의 연속 증가로 이어지지 않도록 원인을 구분한다.
		enum : unsigned { Graph = 1, Deferred = 2 };
		unsigned growing = 0, armed = 0;
	};
	CollectionPressure _pressure;
	// 긴급 회수가 일반 회수 직전에 비운 양은 같은 프레임의 유입 추정에 한 번 더한다.
	size_t _emergencyRoots = 0;
	std::uint64_t _emergencyUnits = 0;
	CollectionPressure SamplePressure() const;
	typedef std::uint64_t (*MicroClock)();
	int CollectAdaptive(NeoCore::FrameCollectionStats& frame, std::uint32_t availableMicros, MicroClock clock);
	int CollectStep(bool force, size_t work, NeoCore::FrameCollectionStats* frame,
		std::uint32_t availableMicros = 0, MicroClock clock = nullptr, size_t* graphSpent = nullptr);
	struct CyclePass
	{
		enum Phase { Idle, Gray, Seeds, Black, Edges, Holds } phase = Idle;
		// Gray/Seeds/Black은 취소 가능한 약한 참조다. roots개를 다시 큐에 넣으면 된다.
		// Edges/Holds는 보유 참조가 있는 확정된 회수 대상이므로 끝까지 진행해야 한다.
		// 작업 배열의 순서는 방문한 객체, 살아 있는 객체, 회수할 객체 순이다.
		size_t roots = 0, cursor = 0, touched = 0, whiteBegin = 0, slot = 0;
		// 부분 순회 중에는 인덱스만 보존하고 재할당될 수 있는 버킷 주소는 보존하지 않는다.
		u32 version = 0;
		bool entered = false;
	};
	CyclePass _pass;
	bool Sweeping() const { return _pass.phase == CyclePass::Edges || _pass.phase == CyclePass::Holds; }
	void AbortCyclePass(bool retrySmaller = false, const BoundaryValue* popped = nullptr);
	u32 _dwLastIDVMWorker = 0;


	// 워커는 게임 오브젝트 단위로 수천~수만 개가 살아있고 프레임당 수십~수백 개가
	// 생성/삭제된다. std::map 은 조회마다 트리를 log n 단계 타서(=캐시 미스) 불리하다.
	std::unordered_map<u32, CNeoVMWorker*> _sVMWorkers;
	std::thread _httpThread;
	HttpQueue _httpQueue;
	bool _httpStopping = false;
	std::shared_ptr<IHttpTransport> _httpTransport;
	std::mutex _httpMutex;
	std::condition_variable _httpWork;
	std::shared_ptr<std::atomic<bool> > _httpCancellation;
	// 송신 등록, 대기열, 완료 큐는 같은 잠금을 쓴다. 전송과 스크립트 호출은 잠금 밖에서 한다.
	void PublishHttp(AsyncInfo* p, ASYNC_STATE state);
	void ExpireQueuedHttp(HttpQueue::Time now, size_t limit = SIZE_MAX);
	void ThreadFunction();
	AsyncCompletionQueue _orphanCompletions;
	std::atomic<size_t> _readyOrphans{0};
	bool _preferOrphans = true;
	size_t _maxRegexPatternBytes = 16 * 1024;
	RegexEngine _regex;
	StringInfo* ReceiveString();
	void ReturnString(StringInfo* value);
	SNeoVMAllocStats m_sAllocStats;
	SNeoVMAllocStats m_sPublishedAllocStats;
	// VM-local weak string interner. Open-addressed slots own pointers only:
	// a StringInfo remains here exactly while script values retain it, so unique
	// dynamic strings do not accumulate for the lifetime of the VM.
	std::vector<StringInfo*> m_sStringIntern;
	int m_sStringInternCount = 0;
	StringInfo* FindInternedString(const std::string& str, u32 hash) const;
	void InsertInternedString(StringInfo* p);
	void RemoveInternedString(StringInfo* p);
	void RehashStringIntern(int capacity);
public:
	void PublishAllocStats();
	// 완전히 빈 페이지를 OS 로 돌려준다. 반환값 = 돌려준 바이트.
	// 빈 페이지를 Collect 가 처음 본 뒤 m_iEmptyPageHoldMs 가 지나야 대상이 된다
	// (경계에서 free/malloc 반복 방지). 빈 시각 기록이 지연되는 이유는 .cpp 참고.
	// force=false 는 한 번에 m_iTrimPagesPerCall 장까지만 해제하고, 빈 페이지가 없으면
	// 시계도 안 읽고 빠진다. 호스트의 CollectGarbage가 객체를 정리한 뒤 이 단계를 호출한다.
	long long CollectEmptyPages(bool force = false);
	// 일반 호출은 후보 수와 탐색 작업량을 나누며 진행한 호출은 최소 1을 반환한다.
	// 강제 호출은 중단된 탐색과 남은 후보를 모두 처리한다.
	int CollectCycles(bool force = false);
	void CollectAtSafePoint() noexcept;
	NeoCore::FrameCollectionStats CollectForFrame(std::uint32_t availableMicros, MicroClock clock = nullptr);
	NeoCore::CollectionStats GetCollectionStats() const;
	NeoCore::ObjectStats GetObjectStats() const { return _objectStats; }
	void SetDeferredDestruction(bool enabled) { _deferDestruction = enabled; }
	// 어느 풀이든 완전히 빈 페이지가 있는가. 매 프레임 경로의 조기 반환용.
	bool AnyEmptyPages() const
	{
		return m_sPool_TableData.HasEmptyPages() || m_sPool_WideMapData.HasEmptyPages() || m_sPool_TableInfo.HasEmptyPages()
			|| m_sPool_NativeObject.HasEmptyPages()
			|| m_sPool_SetData.HasEmptyPages()
			|| m_sPool_SetInfo.HasEmptyPages()
			|| m_sPool_ListInfo.HasEmptyPages()
			|| m_sPool_Array.HasEmptyPages()
			|| m_sPool_Async.HasEmptyPages()     || m_sPool_String.HasEmptyPages()
			|| m_sPool_Closure.HasEmptyPages();
	}
	void SetEmptyPageHoldSeconds(float sec);
	// 한 번의 CollectEmptyPages(false) 가 해제할 페이지 수 상한. 0 이하 = 상한 없음.
	void SetTrimPagesPerCall(int pages) { m_iTrimPagesPerCall = pages; }

	long long PoolBytes() const;   // 이 VM 의 오브젝트 풀이 확보한 총 바이트
	void Var_SetStringA(ValueRef d, const std::string& str);
	// 완성한 뒤 호출자가 이전 값을 놓는다. 두 조각 중 어느 쪽이든 이전 버퍼를 빌릴 수 있다.
	StringInfo* StringConcatAlloc(const char* left, size_t leftSize, int leftChars,
		const char* right, size_t rightSize, int rightChars, bool validUtf8);
	void Var_SetTable(ValueRef d, MapInfo* p);
	bool CloneCollection(ValueRef output, ValueRef input);


	CNeoVMWorker* WorkerAlloc();
	void FreeWorker(CNeoVMWorker *d);

	NeoExecContextPool* _pExecPool = nullptr;             // 이 VM 의 실행 컨텍스트 풀(로드 시 주입)
	NeoExecContextPool* GetExecPool() { return _pExecPool; }

	CoroutineInfo* CoroutineAlloc();
	void FreeCoroutine(ValueRef d);

	// 일반 문자열: 해시와 인터너 작업을 지연한다. 임시 문자열 핫패스용.
	StringInfo* StringAlloc(const std::string& str);
	// 정규 문자열: 프로그램 상수와 Map/Set 키용. 같은 VM 안에서 내용당 하나다.
	StringInfo* StringIntern(const std::string& str);
	// Finds an already-live canonical string without creating or retaining one.
	StringInfo* StringFind(const std::string& str) const;
	// Reuses an existing object's lazy hash cache for dynamic Map/Set keys.
	StringInfo* StringFind(StringInfo* pString) const;
	void FreeString(ValueRef d);

	MapInfo* TableAlloc(int cnt, MapLayout layout);
	void FreeTable(MapInfo* tbl);
	NativeObjectInfo* NativeObjectAlloc();
	void FreeNativeObject(NativeObjectInfo* fp);

	ListInfo* ListAlloc(int cnt, const ListLayout& layout);
	void FreeList(ListInfo* tbl);
	ArrayInfo* ArrayAlloc(NeoArrayElementType elementType, int count, const BoundaryValue& initialValue);
	bool ArrayResize(ArrayInfo* array, int count);
	void ArrayReserve(ArrayInfo* array, int capacity);
	void FreeArray(ArrayInfo* array);

	SetInfo* SetAlloc(VAR_TYPE element);
	void FreeSet(SetInfo* tbl);
	// 구조체의 필드만 위치가 고정된다. 일반 목록과 맵은 이동할 수 있으므로 부모까지만 기억한다.
	bool RecordedParent(const CycleAllocBase& parent, const CycleAllocBase& child) const
	{
		if (!parent._globalPathSlot || !child._globalPathSlot) return false;
		const auto& path = _globalPaths[child._globalPathSlot - 1];
		return path.parent == parent._globalPathSlot &&
			path.parentGeneration == _globalPaths[path.parent - 1].generation;
	}
	void ObserveGlobalChild(CycleAllocBase& parent, const VarInfo* slot, StoragePolicy policy, unsigned field = 0)
	{
		if (policy < StoragePolicy::Map || (!parent._globalOwners && !parent._globalPathSlot)) return;
		const auto child = StoredCycleChild(slot, policy);
		if (!child.object || child.object == &parent) return;
		if (policy == StoragePolicy::List && slot->_lst->_layout.acyclic) return;
		if (policy == StoragePolicy::Map && slot->_tbl->_layout.acyclic) return;
		if (!HasGlobalPath(*child.object))
			LinkGlobalChild(parent, child, field);
		else if (field && !child.object->_globalOwners)
		{
			// 교환 도중 두 필드에 같은 객체가 잠시 들어간다. 새 필드를 기록해야
			// 이전 필드를 덮어써도 새 경로가 유지된다.
			if (RecordedParent(parent, *child.object)) child.flags->_globalParentField = field;
			else if (parent._globalOwners || !_globalPaths[child.object->_globalPathSlot - 1].wasParent)
				LinkGlobalChild(parent, child, field);
		}
	}
	void DetachGlobalChild(const CycleAllocBase& parent, const VarInfo* slot, StoragePolicy policy, unsigned field = 0)
	{
		if (!parent._globalPathSlot || policy < StoragePolicy::Map) return;
		const auto child = StoredCycleChild(slot, policy);
		if (!child.object || !RecordedParent(parent, *child.object)) return;
		if (field && child.flags->_globalParentField && child.flags->_globalParentField != field) return;
		ForgetGlobalPath(*child.object);
	}
	void ObserveRecordFields(ListInfo& record, CycleAllocBase* container = nullptr);
	void ObserveStoredChild(CycleAllocBase& parent, const VarInfo* slot, StoragePolicy policy, unsigned field = 0)
	{
		if ((!parent._globalOwners && !parent._globalPathSlot) || !slot->_int) return;
		if (field) ObserveGlobalChild(parent, slot, policy, field);
		if (policy != StoragePolicy::List || !slot->_lst->_layout.record || slot->_lst->_layout.acyclic) return;
		if (field && !HasGlobalPath(*slot->_lst)) return;
		ObserveRecordFields(*slot->_lst, field ? nullptr : &parent);
	}
	void GlobalOwnerChanged(CycleAllocBase& object)
	{
		if (!object._globalPathSlot) return;
		if (!object._globalOwners) ForgetGlobalPath(object);
		else
		{
			auto& path = _globalPaths[object._globalPathSlot - 1];
			path.parent = 0;
			ConfirmGlobalPath(path);
		}
	}
	void QueueContainerForDestroy(const BoundaryValue& value);
	enum class ReleaseSource { Unknown, WorkerSlot };
	void QueueContainerForCycleCheck(const BoundaryValue& value, ReleaseSource from = ReleaseSource::Unknown);
	void CancelCycleCandidate(VAR_TYPE type, void* object);
	template<typename T>
	void ForgetEmptyContainer(VAR_TYPE type, T* p)
	{
		if (p->_itemCount != 0 || !p->_cycleState._mayContainContainerChild) return;
		p->_cycleState._mayContainContainerChild = false;
		CancelCycleCandidate(type, p);
	}
	enum class CycleRoots { Ordinary, Native, All };
	bool PopCycleCandidate(VAR_TYPE& type, void*& object, CycleRoots roots);
	void ClearCycleCandidates();
	template<typename Visitor>
	void VisitCycleContainerChildren(BoundaryValue source, size_t& work, Visitor visitor);
	int CollectUnreachableCycleCandidates(size_t rootBudget, size_t& work, CycleRoots roots);

	AsyncInfo* AsyncAlloc();
	void FreeAsync(ValueRef d);
	ClosureInfo* ClosureAlloc(int functionIndex, const std::shared_ptr<const ClosureCaptureLayout>& layout);
	void FreeClosure(ClosureInfo* closure);

	void AddHttp_Request(CNeoVMWorker* owner, AsyncInfo* p, int timeoutMs);
	void PrepareHttpBatch(AsyncCompletionQueue& queue, AsyncInfo* request, AsyncResumeInfo& resume);
	void FinishAsync(AsyncInfo* p);
	AsyncInfo* Pop_AsyncInfo(AsyncCompletionQueue& queue, std::uint64_t through);
	size_t DiscardOrphanedAsync(size_t limit);
	void DiscardAsyncByWorker(AsyncCompletionQueue& queue);

	NEOS_FORCEINLINE bool Var_ReleaseStringFast(ValueRef d)
	{
		StringInfo* str = d->_str;
		if (str->_refCount <= 1)
			return false;

		--str->_refCount;
		d->_str = nullptr;
		d.ClearType();
		return true;
	}

	NEOS_FORCEINLINE bool Var_ReleaseListFast(ValueRef d)
	{
		ListInfo* list = d->_lst;
		if (list->_refCount <= 1 || list->_cycleState._mayContainContainerChild)
			return false;

		--list->_refCount;
		d->_lst = nullptr;
		d.ClearType();
		return true;
	}

	NEOS_FORCEINLINE bool Var_ReleaseArrayFast(ValueRef d)
	{
		ArrayInfo* array = d->_array;
		if (array->_refCount <= 1)
			return false;

		--array->_refCount;
		d->_array = nullptr;
		d.ClearType();
		return true;
	}



	NEOS_FORCEINLINE void Move(ValueRef v1, ValueRef v2)
	{
		if (v1.IsAllocType())
		{
			if (v1 == v2)
				return;
			Var_Release(v1);
		}

		if (v2.IsAllocType() == false)
			*v1 = *v2;
		else
			Move_DestNoRelease(v1, v2);
	}


	NEOS_FORCEINLINE void Var_Release(ValueRef d)
	{
		if (d.IsAllocType() == false)
		{
			d.ClearType();
			return;
		}

		const VAR_TYPE type = d.GetType();
		if (type == VAR_STRING && Var_ReleaseStringFast(d))
			return;
		if (type == VAR_LIST && Var_ReleaseListFast(d))
			return;
		if (type == VAR_ARRAY && Var_ReleaseArrayFast(d))
			return;

		Var_ReleaseInternal(d);
	}

	BoundaryValue m_sDefaultValue[NDF_MAX];

	// 페이지 크기는 고정이다(배증 없음 — 마지막 한 장이 필요량을 크게 넘겨 잡던 문제).
	// 아래 개수는 노드 크기(헤더 포함)를 기준으로 한 장이 대략 3~13KB 가 되게 잡은 값이다.
	// 개수가 적은 타입은 더 작게 — 안 쓰는 타입이 페이지 한 장을 통째로 물지 않게 한다.
	// (구조체 크기는 필드가 늘 때마다 바뀌므로 여기 적지 않는다. 필요하면 sizeof 로 확인할 것)
	// MapNode/SetNode 자체는 컬렉션별 연속 배열에 있고, key/value는 안정 주소의 별도 풀에 둔다.
	CNVMAllocPool < MapData, 256> m_sPool_TableData;
	CNVMAllocPool< MapInfo, 64> m_sPool_TableInfo;
	CNVMInstPool< NativeObjectInfo, 64> m_sPool_NativeObject;
	CNVMAllocPool < SetData, 256> m_sPool_SetData;
	CNVMAllocPool< SetInfo, 32> m_sPool_SetInfo;
	CNVMAllocPool< ListInfo, 64> m_sPool_ListInfo;

	CNVMAllocPool< WideMapData, 256> m_sPool_WideMapData;
	CNVMAllocPool< ArrayInfo, 64> m_sPool_Array;

	CNVMInstPool< AsyncInfo, 16> m_sPool_Async;
	CNVMInstPool< StringInfo, 128> m_sPool_String;
	CNVMInstPool< ClosureInfo, 64> m_sPool_Closure;

	// 빈 페이지 보유 시간(기본 5초). -1은 강제 회수만 허용한다.
	std::int64_t m_iEmptyPageHoldMs = 5000;
	// 매 프레임 호출을 전제로 한 회수 예산. 4장/호출 = 60fps 에서 초당 240장이니
	// 9MB 규모(약 700장)도 3초 남짓에 다 돌아가면서 프레임당 비용은 상한선 안이다.
	int m_iTrimPagesPerCall = 4;
	// 라운드로빈 시작 풀. 앞쪽 풀이 예산을 독식해 뒤쪽이 굶는 것을 막는다.
	int m_iTrimPoolCursor = 0;
	static const int kTrimPoolCount = 11;
	size_t CollectPoolAt(int idx, NeoPoolClock::time_point now, std::int64_t holdMs, int& pageBudget);

public:
	// 내장 API 본체 표(NeoLib.cpp). 번호는 NeoCore::CoreApi() 의 선언 순서와 같고, 이미지에는 연결 이름이 남는다.
	static int ApiCount();
	static bool CanBorrowMathArgs(int index, const CallStoragePlan& plan);
#ifdef NEOCORE_ENABLE_C1
	struct ScalarMath
	{
		NS_FLOAT (*unary)(NS_FLOAT) = nullptr;
		NS_FLOAT (*binary)(NS_FLOAT, NS_FLOAT) = nullptr;
		NS_FLOAT (*ternary)(NS_FLOAT, NS_FLOAT, NS_FLOAT) = nullptr;
	};
	static bool ResolveScalarMath(int index, const CallStoragePlan& plan, ScalarMath& target);
#endif
	// 이미지의 연결 이름(소유자.이름)을 본체 번호로 바꾼다. 프로그램을 읽을 때 한 번만 쓴다. 없으면 -1 이다.
	static int FindApiIndex(const std::string& key);
	static bool CallApi(int index, CNeoVMWorker* pWorker, ValueRef receiver, short args);
	static const char* ApiName(int index);
	static void InitLib();
	explicit CNeoVM(bool enableJit = false);
	const bool jitEnabled;
	std::atomic<bool> jitFailed{false};
	~CNeoVM();

	bool ReleaseWorker(INeoVMWorker* worker);
	void Var_ReleaseInternal(ValueRef d);

	bool PrepareJit(CNeoVMProgram* pProgram, std::string* loadError);
	INeoVMWorker*	LoadVM(const NeoLoadVMParam* vparam, CNeoVMProgram* pProgram, bool init, std::string* loadError);
};

// 삽입 도중 예외가 발생해도 이번에 새로 인턴한 키가 풀에 남지 않는다.
struct PendingInternedKey
{
    CNeoVM* vm;
    BoundaryValue& key;
    PendingInternedKey(CNeoVM* owner, BoundaryValue& value) : vm(owner), key(value) {}
    ~PendingInternedKey()
    {
        if (key.GetType() == VAR_STRING && key._str->_refCount == 0) vm->FreeString(&key);
    }
};

};
