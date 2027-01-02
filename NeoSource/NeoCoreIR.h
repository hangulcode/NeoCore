#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "NeoCoreTypes.h"

namespace NeoCore
{

// 사용자 식별자에 없는 '$'로 백엔드 내부 이름을 분리한다.
inline const char* InternalSymbolPrefix() { return "$neocore_"; }

// 연산 도우미의 이름은 디버그 정보가 없어도 null 피연산자 오류를 원래 연산에 연결한다.
enum class CollectionHelper { None, ListConcat, ListClone, ListResize, MapClone, MapValues };

inline CollectionHelper IdentifyCollectionHelper(const std::string& name)
{
    const char* prefix = InternalSymbolPrefix();
    const std::size_t length = std::char_traits<char>::length(prefix);
    if (name.compare(0, length, prefix) != 0) return CollectionHelper::None;
    const auto matches = [&](const char* stem) {
        return name.compare(length, std::char_traits<char>::length(stem), stem) == 0;
    };
    if (matches("concat_")) return CollectionHelper::ListConcat;
    if (matches("clonelist_")) return CollectionHelper::ListClone;
    if (matches("resize_")) return CollectionHelper::ListResize;
    if (matches("clonemap_")) return CollectionHelper::MapClone;
    if (matches("mapvalues_")) return CollectionHelper::MapValues;
    return CollectionHelper::None;
}

enum class IRValueType { Invalid, Int, Float, Bool, String, Void, Value };
enum class IROp
{
    IntLiteral, FloatLiteral, BoolLiteral, Symbol, LegacyExpression,
    Add, Subtract, Multiply, Divide, Remainder, BitAnd, BitOr, BitXor,
    ShiftLeft, ShiftRight, Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual,
    Negate, BitNot, LogicalNot, ToFloat, ToInt,
    LoadStorage, Assign, AddAssign, SubtractAssign, MultiplyAssign, DivideAssign,
    RemainderAssign, BitAndAssign, BitOrAssign, BitXorAssign, ShiftLeftAssign, ShiftRightAssign,
    PreIncrement, PreDecrement, PostIncrement, PostDecrement,
    ScriptCall, NullableConvert, CopyStruct, StringLiteral, Conditional, CollectionRead, CollectionWrite,
    // Out 인자가 있는 API 호출. 호출은 legacySource 의 표기로 컴파일하고, 끝난 뒤 outputs 의 대상에 값을 되돌려 쓴다.
    ApiCall, NullLiteral, ListLiteral, BuiltinCall, ToString, Concat, HostCall,
    // int와 enum 사이의 명시적 변환은 타입 검증만 하고 같은 64비트 값을 사용한다.
    EnumCast
};

enum class IRStorageKind { Invalid, Variable, Cell, IndexedElement };

struct IRStorageTarget
{
    // IndexedElement의 마지막 두 입력은 수신 목록·맵과 키다. 그 앞에 대입 우변이 올 수 있다.
    IRStorageKind kind = IRStorageKind::Invalid;
    std::string backendName;
    std::size_t symbolId = 0;
    // 구조체의 평탄한 필드 경로는 우변 실행 뒤 루트부터 다시 찾는다.
    std::vector<std::size_t> fields;
};

// API 호출의 Out 인자 하나. 호출 창의 parameter 번째 인자 슬롯에 남은 값을 호출 뒤 storage 에 대입한다.
struct IROutput
{
    std::uint32_t parameter = 0;
    IRStorageTarget storage;
    std::uint32_t typeId = 0;
    // 구조체 값은 대입 전에 이 헬퍼로 복제한다. 맵이 가진 값과 변수가 같은 객체를 가리키지 않게 한다.
    std::string cloneHelper;
};

// 프런트엔드와 바이트코드 작성기가 같은 인코딩 한도를 적용한다.
enum
{
    MaxEncodedBytes = 32767,
    MaxScriptFunctions = INT32_MAX - 1, // 이미지의 32비트 함수 개수에 0번 최상위 함수도 포함된다. 변수 준비 함수가 있으면 생성 도우미 수에 더한다.
    // 전역마다 SLOT 청크에 종류 1바이트와 타입 번호 4바이트가 필요하다.
    GlobalLayoutBytes = 5,
    MaxGlobalSlots = UINT32_MAX / GlobalLayoutBytes,
    // 컴파일러의 상수 영역은 임시 슬롯 뒤에서 시작해 호출 인자 영역 직전까지다.
    FirstConstantSlot = 0x10000,
    FirstArgumentSlot = 0x40000000,
    MaxConstants = FirstArgumentSlot - FirstConstantSlot,
    MaxCallArguments = 1024,
    MaxFunctionTypeParameters = 1024,
    MaxStructFields = 1024,
    MaxLambdaCaptures = 4096,
    // 람다 생성 도우미는 캡처를 인자로 전달한다. 원본 함수의 인자 한도와 구분한다.
    MaxBackendArguments = MaxLambdaCaptures,
    MaxCallPlans = 1 << 16,
    MaxFrameSlots = INT16_MAX,
    MaxFrameCells = INT16_MAX + 1,
    MaxBackendDepth = 128
};

struct IRSourceSpan
{
    std::size_t begin = 0, end = 0;
    int line = 1, column = 1;
};

struct IRNode
{
    IROp op = IROp::IntLiteral;
    IRValueType type = IRValueType::Invalid;
    std::uint32_t typeId = 0;
    IRSourceSpan source;
    std::vector<std::size_t> inputs;
    std::int64_t integer = 0;
    double number = 0;
    bool boolean = false;
    std::string text;
    std::size_t symbolId = 0;
    std::string backendName;
    // 아직 이전 컴파일 경로를 쓰는 잎은 평가 순서에 도달했을 때만 해석한다.
    std::string legacySource;
    // legacySource 전체가 호출식 하나다. 그 호출의 결과가 이 노드의 값이므로 결과 타입은 typeId다.
    bool legacyCall = false;
    // legacySource 전체가 맵 리터럴 하나이고 그 값이 이 노드의 값이다.
    bool legacyMap = false;
    // 연결 왼쪽의 문자열을 변경할 수 없는 단순 읽기다. 호출 창의 효과는 유지한다.
    bool legacyReadOnly = false;
    IRStorageTarget storage;
    std::vector<IROutput> outputs;
    // 호출 종류에 따라 스크립트 서명, 내장 API 등록부, 호스트 바인딩 서명의 색인이다.
    std::size_t functionIndex = static_cast<std::size_t>(-1);
    // 문장 위치의 대입·증감은 결과를 쓰지 않는다. 백엔드가 임시 슬롯 없이 변수에 바로 저장할 수 있다.
    bool discardResult = false;
};

struct IRFunction
{
    std::string backendName;
    TypeId returnType = InvalidType;
    bool internalHelper = false;
    std::vector<TypeId> parameterTypes;
};

// 디버그 이름과 별도로 선언의 저장 계약을 백엔드에 전달한다.
struct IRStorageSymbol
{
    std::string backendName;
    std::string ownerFunction;
    TypeId type;
    bool boxed;
    bool parameter;
    // 선언의 식이 인스턴스 생성 시 실행 가능한 값으로 낮춰졌을 때만 참이다.
    bool prepareGlobal = false;
};

struct IRReturn
{
    std::size_t functionIndex = static_cast<std::size_t>(-1);
    std::size_t valueIndex = static_cast<std::size_t>(-1);
    IRSourceSpan source;
};

// 대상 문장의 변환 후 UTF-8 오프셋과 원본 위치. 디버그 정보 없이도 컴파일 오류에 사용한다.
struct IRStatementLocation
{
    std::size_t offset;
    int line, column;
};

// 실행용 컴파일에서는 완성한 식을 작은 묶음으로 넘긴다. 검사 도구는 수정 가능한 전체 nodes를 사용한다.
// 한 식의 입력과 내부 호출 표시는 항상 같은 묶음에 있다. 다른 묶음을 요청하면 이전 참조는 만료된다.
struct IRStatementSource
{
    // 컴파일 요청이 넘긴 UTF-8 본문이다. 백엔드가 문자 버퍼를 만든 직후 해제한다.
    std::string text;
    virtual ~IRStatementSource() {}
    // 코드 생성이 끝난 뒤 슬롯 배치와 내보내기 전에 식 버퍼를 반환한다.
    virtual void Finish() = 0;
    virtual const IRNode& Read(std::size_t index, const std::vector<IRStorageSymbol>& symbols) const = 0;
};

struct TypedIR
{
    std::vector<IRStatementLocation> statements;
    // 본문에는 루트 번호만 남기고 타입·연산·피연산자는 이 구조에 보관한다.
    std::string prefix;
    std::string returnPrefix;
    // 실제 사용한 내부 네이티브 객체만 초기화 명령 없이 전역 슬롯으로 선언한다.
    std::vector<std::string> nativeGlobals;
    // 호출 경계의 정확한 타입 계약은 컴파일 요청 동안만 유지한다.
    TypeRegistry types;
    std::vector<IRNode> nodes;
    std::shared_ptr<IRStatementSource> stream;
    std::size_t firstNode = 0;
    std::size_t NodeCount() const { return firstNode + nodes.size(); }
    const IRNode& Node(std::size_t index) const
    {
        return index >= firstNode ? nodes[index - firstNode] : stream->Read(index, storageSymbols);
    }
    std::vector<IRFunction> functions;
    std::vector<IRFunction> nativeCalls;
    // 람다 팩토리 인자 순서의 쓰기 여부. 백엔드는 실제 캡처의 부모 슬롯으로 찾는다.
    std::map<std::string, std::vector<bool>> lambdaCaptureWrites;
    std::vector<IRStorageSymbol> storageSymbols;
    // 실제 파일 전역만 저장한다. 저장 심볼 번호와 모듈을 합친 원본의 이름 토큰 줄이다.
    std::vector<std::pair<std::size_t, int>> globalDeclarationLines;
    std::vector<IRReturn> returns;
};

}
