#include <set>
#include <cstdio>
#include <cstdlib>
#include <limits.h>

#include "NeoVMProgram.h"
#ifdef NEOCORE_ENABLE_C1
#include "Jit/NeoC1.h"
#endif
#include "NeoCoreTypes.h"
#include "NeoCoreApi.h"
#include "NeoCoreIR.h"
#include "NeoVMInternal.h"
#include "NeoArchive.h"
#include "NeoTextLoader.h"   // FormatAsm / FormatBytes
#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace NeoScript
{

CNeoVMProgram::~CNeoVMProgram()
{
#ifdef NEOCORE_ENABLE_C1
    NeoCore::Jit::Destroy(jitState.load(std::memory_order_relaxed));
#endif
}

extern u32 GetHashCode(u8* buffer, int len);
extern std::string GetDataType(VAR_TYPE t);   // NeoVMWorker.cpp

SlotType CoreStorageType(const NeoCore::TypeRegistry& types, NeoCore::TypeId id)
{
    using NeoCore::TypeKind;
    SlotType storage;
    storage.typeId = id;
    const NeoCore::TypeDesc& type = types.Get(id);
    switch (type.kind)
    {
    case TypeKind::Int: storage.kind = SlotKind::Int; break;
    case TypeKind::Float: storage.kind = SlotKind::Float; break;
    case TypeKind::Bool: storage.kind = SlotKind::Bool; break;
    case TypeKind::String: storage.kind = SlotKind::String; break;
    case TypeKind::Vector2: storage.kind = SlotKind::Vector2; break;
    case TypeKind::Vector3: storage.kind = SlotKind::Vector3; break;
    case TypeKind::Vector4: case TypeKind::Quaternion: storage.kind = SlotKind::Vector4; break;
    case TypeKind::Array: case TypeKind::Array32: storage.kind = SlotKind::Array; break;
    case TypeKind::List: case TypeKind::Struct: storage.kind = SlotKind::List; break;
    case TypeKind::Map: storage.kind = SlotKind::Map; break;
    case TypeKind::Set: storage.kind = SlotKind::Set; break;
    case TypeKind::Function: storage.kind = SlotKind::Function; break;
    case TypeKind::Native: storage.kind = SlotKind::ObjectId; break;
    case TypeKind::BuiltinObject: storage.kind = type.name == "AsyncRequest" ? SlotKind::Async : SlotKind::Native; break;
    case TypeKind::Coroutine: storage.kind = SlotKind::Coroutine; break;
    case TypeKind::Enum: storage.kind = SlotKind::Int; break;
    default: break;
    }
    return storage;
}

static ListLayout RecordStorage(const std::vector<SlotKind>& kinds)
{
    auto fields = std::make_shared<RecordLayout>();
    for (SlotKind kind : kinds)
    {
        if (PolicyOwns(PolicyOf(kind))) fields->owned.push_back(static_cast<int>(fields->fields.size()));
        const VAR_TYPE storage = StorageValueType(kind);
        if (ValueRef::MayStoreContainer(storage))
            fields->cycleFields.push_back(static_cast<int>(fields->fields.size()));
        fields->cells += SlotWidth(storage);
        fields->fields.push_back(storage);
    }
    if (static_cast<size_t>(fields->cells) != fields->fields.size())
    {
        fields->offsets.reserve(fields->fields.size());
        // 한 슬롯 필드를 먼저 모으면 물리 번호가 원래 필드 번호보다 커지지 않는다.
        // 따라서 행 명령의 4/5/6비트를 그대로 쓰며 벡터의 두 슬롯도 붙어 있다.
        int single = 0, wide = fields->SingleSlots();
        for (VAR_TYPE storage : fields->fields)
        {
            int& offset = IsWideVector(storage) ? wide : single;
            fields->offsets.push_back(offset);
            offset += SlotWidth(storage);
        }
        assert(single == fields->SingleSlots() && wide == fields->cells);
    }
    return ListLayout(std::move(fields));
}

// 순환을 만들 수 없는 타입만 탐색에서 제외한다. 타입 그래프의 각 간선은 한 번만
// 확인하고 재귀 타입, 함수 캡처, 코루틴, 알려지지 않은 타입은 기존 검사를 유지한다.
// 깊은 구조체도 C++ 호출 스택을 늘리지 않도록 방문 위치를 직접 보관한다.
static bool IsAcyclic(const NeoCore::TypeRegistry& types, u32 root, std::vector<u8>& state)
{
    using NeoCore::TypeKind;
    enum : u8 { Unknown, Visiting, Trace, Acyclic };
    if (root >= types.TypeCount()) return false;
    if (state.size() < types.TypeCount()) state.resize(types.TypeCount(), Unknown);
    if (state[root] != Unknown) return state[root] == Acyclic;
    struct Frame { u32 id; size_t field; };
    std::vector<Frame> stack(1, Frame{root, 0});
    while (!stack.empty())
    {
        Frame& current = stack.back();
        u8& result = state[current.id];
        result = Visiting;
        const auto& type = types.Get(current.id);
        u32 child = NeoCore::InvalidType;
        switch (type.kind)
        {
        case TypeKind::Int: case TypeKind::Float: case TypeKind::Bool: case TypeKind::String:
        case TypeKind::Vector2: case TypeKind::Vector3: case TypeKind::Vector4: case TypeKind::Quaternion:
        case TypeKind::Array: case TypeKind::Array32: case TypeKind::Set: case TypeKind::Enum:
            result = Acyclic;
            break;
        case TypeKind::List: child = type.element; break;
        case TypeKind::Map:
            if (types.IsCollectionKey(type.key)) child = type.value;
            break;
        case TypeKind::Struct:
            if (!type.fieldsDefined) break;
            if (current.field == type.fields.size()) result = Acyclic;
            else child = type.fields[current.field].type;
            break;
        default: break;
        }
        if (result == Visiting)
        {
            if (child < state.size() && state[child] == Unknown)
            {
                stack.push_back(Frame{child, 0});
                continue;
            }
            if (child < state.size() && state[child] == Acyclic)
            {
                if (type.kind == TypeKind::Struct) { ++current.field; continue; }
                result = Acyclic;
            }
            else result = Trace;
        }
        stack.pop_back();
    }
    return state[root] == Acyclic;
}

static void SetCycleLayout(CollectionLayout& layout, const NeoCore::TypeRegistry& types, u32 id, std::vector<u8>& state)
{
    if (layout.map.Fixed()) layout.map.acyclic = IsAcyclic(types, id, state);
    else if (layout.list.role != ListRole::Unbound) layout.list.acyclic = IsAcyclic(types, id, state);
}

void CNeoVMProgram::BindCycleLayouts(const NeoCore::TypeRegistry& types)
{
    std::vector<u8> state;
    for (auto& entry : collectionLayouts) SetCycleLayout(entry.second, types, entry.first, state);
}

CollectionLayout DescribeCollection(const NeoCore::TypeRegistry& types, u32 typeId, std::vector<u8>* cycleTypes)
{
    CollectionLayout layout;
    const auto& type = types.Get(typeId);
    if (type.kind == NeoCore::TypeKind::Map)
    {
        layout.map = MapLayout(StorageValueType(CoreStorageType(types, type.key).kind),
            StorageValueType(CoreStorageType(types, type.value).kind));
    }
    else if (type.kind == NeoCore::TypeKind::Set)
        layout.setElement = StorageValueType(CoreStorageType(types, type.element).kind);
    else if (type.kind == NeoCore::TypeKind::Array || type.kind == NeoCore::TypeKind::Array32)
    {
        // 반복 변수의 타입만으로는 32비트 저장소와 일반 배열을 구분할 수 없다.
        const bool narrow = type.kind == NeoCore::TypeKind::Array32;
        switch (CoreStorageType(types, type.element).kind)
        {
        case SlotKind::Int: layout.arrayElement = narrow ? NeoArrayElementType::Int32 : NeoArrayElementType::Int; break;
        case SlotKind::Float: layout.arrayElement = narrow ? NeoArrayElementType::Float32 : NeoArrayElementType::Float; break;
        case SlotKind::Bool: layout.arrayElement = NeoArrayElementType::Bool; break;
        case SlotKind::Vector2: layout.arrayElement = NeoArrayElementType::Vector2; break;
        case SlotKind::Vector3: layout.arrayElement = NeoArrayElementType::Vector3; break;
        case SlotKind::Vector4:
            layout.arrayElement = type.element == types.Quaternion() ? NeoArrayElementType::Quaternion : NeoArrayElementType::Vector4;
            break;
        default: return layout;
        }
        layout.isArray = !narrow || layout.arrayElement >= NeoArrayElementType::Int32;
    }
    else if (type.kind == NeoCore::TypeKind::Struct)
    {
        std::vector<SlotKind> kinds;
        for (const auto& field : type.fields)
        {
            const SlotKind kind = CoreStorageType(types, field.type).kind;
            if (kind == SlotKind::Boxed) return layout;
            kinds.push_back(kind);
        }
        layout.list = RecordStorage(kinds);
    }
    else if (type.kind == NeoCore::TypeKind::List)
    {
        if (types.Get(type.element).kind == NeoCore::TypeKind::Struct) layout.recordType = type.element;
        const auto kind = CoreStorageType(types, type.element).kind;
        if (kind != SlotKind::Boxed)
            layout.list = ListLayout(ListRole::Sequence, StorageValueType(kind));
    }
    if (cycleTypes) SetCycleLayout(layout, types, typeId, *cycleTypes);
    return layout;
}

// 연결이 끝난 프로그램은 불변이다. 같은 타입의 명령은 주소가 고정된 배치표를 공유한다.
bool CNeoVMProgram::ValidateCollectionLayouts(const NeoCore::TypeRegistry& types)
{
    for (const auto& entry : collectionLayouts)
    {
        const auto expected = DescribeCollection(types, entry.first);
        const auto& actual = entry.second;
        if (actual.isArray != expected.isArray || actual.arrayElement != expected.arrayElement ||
            actual.setElement != expected.setElement ||
            actual.recordType != expected.recordType || actual.map.key != expected.map.key ||
            actual.map.value != expected.map.value || actual.list.role != expected.list.role ||
            actual.list.element != expected.list.element || (actual.list.record &&
            actual.list.record->fields != expected.list.record->fields)) return false;
    }
    // 이미지에는 판정값을 저장하지 않는다. 타입과 실제 저장 형식의 대조가 끝난 뒤 계산한다.
    BindCycleLayouts(types);
    return true;
}

bool CNeoVMProgram::LinkCollectionLayouts(std::string* error)
{
    for (const auto& plan : allocations)
        if (!plan.layout) { if (error) *error = "Missing fixed collection layout for type " + std::to_string(plan.typeId) + " of size " + std::to_string(plan.count); return false; }
    size_t patched = 0;
    for (const RowBinding& binding : rowBindings)
    {
        const auto list = collectionLayouts.find(binding.listType);
        if (list == collectionLayouts.end()) { if (error) *error = "Missing row list layout"; return false; }
        const auto it = collectionLayouts.find(list->second.recordType);
        if (it == collectionLayouts.end()) { if (error) *error = "Missing record layout"; return false; }
        const auto& record = it->second.list.record;
        const auto row = std::lower_bound(rowLayouts.begin(), rowLayouts.end(), binding.listType,
            [](const ScalarRowLayout& layout, u32 id) { return layout.listType < id; });
        if (!record || binding.field >= record->fields.size() || row == rowLayouts.end() || row->listType != binding.listType ||
            record->fields[binding.field] != StorageValueType(row->Field(binding.field)))
        { if (error) *error = "Invalid row layout"; return false; }
        if (record->offsets.empty()) continue;
        SVMOperation& op = code[binding.pc];
        const u8 mask = RowFieldMask(PairFirstRuntimeOpcode(op));
        const int slot = record->offsets[binding.field];
        if (slot == binding.field || IsWideVector(record->fields[binding.field])) continue;
        assert(slot < binding.field && slot <= mask);
        op.argFlag = static_cast<u8>((op.argFlag & ~mask) | slot);
        rowBindings[patched++] = binding;
    }
    // 디버거에서 역변환이 필요한 명령만 남긴다.
    rowBindings.resize(patched);
    rowBindings.shrink_to_fit();
    return true;
}

unsigned CNeoVMProgram::LogicalRowField(int pc, unsigned field) const
{
    const auto it = std::lower_bound(rowBindings.begin(), rowBindings.end(), pc,
        [](const RowBinding& entry, int index) { return entry.pc < index; });
    return it != rowBindings.end() && it->pc == pc ? it->field : field;
}

bool RestoreRecordAccess(SVMOperation& op, const CNeoVMProgram* program)
{
    if (!program || static_cast<size_t>(op.n23) >= program->recordBindings.size()) return false;
    const auto& binding = program->recordBindings[op.n23];
    op.n2 = binding.key;
    op.n3 = binding.target;
    op.SetCode(op.op);
    return true;
}

bool RestoreAllocation(SVMOperation& op, const CNeoVMProgram* program)
{
    if (!program || static_cast<size_t>(~op.n23) >= program->allocations.size()) return false;
    op.n23 = program->Allocation(op).count;
    return true;
}

// ---- switch/case 테이블 ----
// 런타임 key(StringInfo)의 해시와 같은 알고리즘이어야 조회가 일치한다.
static u32 SwitchKeyHash(const ProgramSwitchKey& k)
{
	switch (k._type)
	{
	case VAR_INT:    return HashIntegerKey(k._int);
	case VAR_STRING: return GetHashCode(k._str);
	default:         return 0u;
	}
}

void ProgramSwitchTable::Build()
{
	buckets.clear();
	if (entries.empty())
		return;

	size_t capa = 8;
	while (capa < entries.size() * 2)
		capa <<= 1;
	buckets.assign(capa, -1);

	const u32 mask = (u32)(capa - 1);
	for (int i = 0; i < (int)entries.size(); ++i)
	{
		u32 b = SwitchKeyHash(entries[i].key) & mask;
		entries[i].next = buckets[b];
		buckets[b] = i;
	}
}

int ProgramSwitchTable::Find(const VarInfo* key, SwitchPath path) const
{
    if (buckets.empty() || path == SwitchPath::Other) return defaultOffset;
    const bool integer = path == SwitchPath::Integer;
    if (!integer && !key->_str) return defaultOffset;
    const u32 hash = integer ? HashIntegerKey(key->_int) : key->_str->GetHash();
    for (int i = buckets[hash & static_cast<u32>(buckets.size() - 1)]; i >= 0; i = entries[i].next)
    {
        const ProgramSwitchEntry& e = entries[i];
        if (integer ? e.key._type == VAR_INT && e.key._int == key->_int :
            e.key._type == VAR_STRING && e.key._str == key->_str->_str) return e.jumpOffset;
    }
    return defaultOffset;
}

// 저장과 외부 타입표 대조가 같은 규칙을 쓴다. enum의 저장형은 int와 같다.
bool ScalarRowLayout::Describe(const NeoCore::TypeRegistry& types, u32 id)
{
    static_assert(static_cast<unsigned>(SlotKind::Boxed) == 0 && static_cast<unsigned>(SlotKind::Bool) == 3,
        "Scalar field kinds must fit two bits");
    const auto& list = types.Get(id);
    if (list.kind != NeoCore::TypeKind::List) return false;
    const auto& row = types.Get(list.element);
    if (row.kind != NeoCore::TypeKind::Struct) return false;
    listType = id;
    fields.fill(0);
    for (std::size_t i = 0; i < row.fields.size() && i <= ROW_NUMBER_MASK; ++i)
    {
        const auto type = row.fields[i].type;
        const SlotKind kind = types.IsIntegerStorage(type) ? SlotKind::Int :
            type == types.Float() ? SlotKind::Float : type == types.Bool() ? SlotKind::Bool : SlotKind::Boxed;
        fields[i / 4] |= static_cast<u8>(static_cast<unsigned>(kind) << (2 * (i % 4)));
    }
    return true;
}

struct ImageLoadError { const char* message; };
static size_t ImageBytesRemaining(CNArchive& ar)
{
	return (size_t)(ar.GetBufferSize() - ar.GetBufferOffset());
}
static void RequireImageCount(CNArchive& ar, size_t count, size_t minimumBytes, const char* message)
{
	if (minimumBytes == 0 || count > ImageBytesRemaining(ar) / minimumBytes)
		throw ImageLoadError{message};
}
template<typename T> static void ReadRequired(CNArchive& ar, T& value)
{
	if (ar.Read(&value, sizeof(value)) != sizeof(value))
		throw ImageLoadError{"Truncated script image (required field)"};
}

static bool ReadImageBool(CNArchive& ar)
{
	u8 value = 0;
	ReadRequired(ar, value);
	if (value > 1) throw ImageLoadError{"Invalid boolean constant"};
	return value != 0;
}

static bool ReadString(CNArchive& ar, std::string& str)
{
	short nLen = 0;
	if (ar.Read(&nLen, sizeof(nLen)) == 0)
		return false;
	if (nLen < 0 || (size_t)nLen > ImageBytesRemaining(ar))
		return false;

	str.resize(nLen);
	if (nLen == 0)
		return true;
	return ar.Read((char*)str.data(), nLen) != 0;
}
static bool ReadCount(CNArchive& ar, u32& out)
{
	u16 wCount = 0;
	if (ar.Read(&wCount, sizeof(wCount)) == 0)
		return false;
	if (wCount < 0xFFFF)
	{
		out = wCount;
		return true;
	}
	u32 dwCount = 0;
	if (ar.Read(&dwCount, sizeof(dwCount)) == 0)
		return false;
	out = dwCount;
	return true;
}

static void SetLoadError(std::string* err, const char* msg)
{
	if (err != nullptr)
	{
		try { *err = msg; } catch (const std::bad_alloc&) {}
	}
}

CNeoVMProgram* CNeoVMProgram::Create(const void* pBuffer, std::size_t iSize, std::string* err,
	const NeoCore::TypeRegistry* types)
{
	if (pBuffer == nullptr || iSize <= sizeof(SNeoVMHeader) || iSize > UINT32_MAX)
	{
		SetLoadError(err, "Invalid script image");
		return nullptr;
	}

	try
	{
		CNeoVM::InitLib();
		CNArchive ar(const_cast<void*>(pBuffer), iSize);
		auto release = [](CNeoVMProgram* program) { if (program) program->Release(); };
		std::unique_ptr<CNeoVMProgram, decltype(release)> p(new CNeoVMProgram(), release);
		if (!p->Load(ar, err)) return nullptr;
		if (types) p->BindCycleLayouts(*types);
		return p.release();
	}
	catch (const ImageLoadError& error) { SetLoadError(err, error.message); }
	catch (const std::length_error&) { SetLoadError(err, "Invalid script image allocation size"); }
	catch (const std::bad_alloc&)
	{
		// 메모리 부족 메시지 작성 중에도 예외가 로더 API 밖으로 새어 나가지 않게 한다.
		try { SetLoadError(err, "Out of memory while loading script image"); } catch (...) {}
	}
	return nullptr;
}

int CNeoVMProgram::FunctionIndexAt(int opIndex) const
{
    if (opIndex < 2 || opIndex >= static_cast<int>(code.size())) return -1;
    const auto next = std::upper_bound(functionOrder.begin(), functionOrder.end(), opIndex,
        [this](int index, int id) { return index < functions[id]._entryOp; });
    return next == functionOrder.begin() ? -1 : *(next - 1);
}

void CNeoVMProgram::ReadDebugLocalScopes(CNArchive& ar)
{
    u32 functionCount = 0;
    if (!IsDebugInfo() || !ReadCount(ar, functionCount) || functionCount > functions.size())
        throw ImageLoadError{"Invalid debug scope function count"};
    for (u32 i = 0; i < functionCount; ++i)
    {
        int id;
        ReadRequired(ar, id);
        u32 count = 0;
        if (id < 0 || id >= static_cast<int>(functions.size()) || !debugVarNames.count(id) ||
            debugLocalScopes.count(id) || !ReadCount(ar, count) || !count)
            throw ImageLoadError{"Invalid debug scope table"};
        RequireImageCount(ar, count, 4 * sizeof(int) + sizeof(short), "Truncated debug scope table");
        const SFunctionTable& function = functions[id];
        const int firstOp = function._entryOp;
        auto& scopes = debugLocalScopes[id];
        scopes.reserve(count);
        // 범위마다 이름을 가진다. 닫힌 블록의 슬롯을 다음 선언이 다시 쓰므로 같은 슬롯이 여러 번 나올 수 있다.
        for (u32 n = 0; n < count; ++n)
        {
            DebugLocalScope scope;
            ReadRequired(ar, scope.slot); ReadRequired(ar, scope.beginOp);
            ReadRequired(ar, scope.endOp); ReadRequired(ar, scope.depth);
            if (!ReadString(ar, scope.name)) throw ImageLoadError{"Truncated debug scope table"};
            const bool validSlot = (scope.slot > 0 && scope.slot < function._localAddCount) ||
                (id == 0 && IsGlobalVariable(scope.slot));
            if (scope.name.empty() || !validSlot || scope.depth < 0 || scope.beginOp < 0 ||
                scope.beginOp > scope.endOp || scope.endOp > function._endOp - firstOp)
                throw ImageLoadError{"Invalid local variable scope"};
            scopes.push_back(scope);
        }
        // 같은 원본 이름이면 가장 안쪽 선언이 먼저 보이도록 한다. 같은 깊이는 슬롯 순서를 유지한다.
        std::stable_sort(scopes.begin(), scopes.end(), [](const DebugLocalScope& a, const DebugLocalScope& b) {
            return a.depth > b.depth;
        });
    }
}

bool CNeoVMProgram::PrepareFunctionCode(SFunctionTable& fun, std::string* err)
{
	// 호출 인자를 만드는 명령은 CALL보다 먼저 실행된다. 호출자 진입 시 전체 인자
	// 범위를 확보하되, 다음 프레임의 시작 위치는 기존 _localAddCount로 유지한다.
	fun._stackSlotCount = fun._localAddCount;
	for (int i = fun._entryOp; i < fun._endOp; ++i)
	{
		const SVMOperation& op = code[i];
		int outgoing = -1;
		switch (op.Code())
		{
		case NOP_CALL:
		case NOP_CALL_L:
			if (op.n23 < 0 || op.n23 >= header._iFunctionCount || op.n23 == globalInitializer)
			{
				SetLoadError(err, "Invalid call target");
				return false;
			}
			outgoing = functions[op.n23]._argsCount;
			break;
		case NOP_PTRCALL: outgoing = op.n3; break;
		case NOP_NATIVECALL: outgoing = op.n2; break;
		case NOP_APICALL: outgoing = op.n3; break;
		default: break;
		}
		if (outgoing >= 0)
			fun._stackSlotCount = (std::max)(fun._stackSlotCount, fun._localAddCount + outgoing + 1);

		// 캡처 원본은 함수를 생성한 프레임의 지역 슬롯이다.
		if (op.Code() == NOP_FMOV1)
		{
			const int id = op.n23;
			if (id < 0 || id >= static_cast<int>(functions.size()) || id == globalInitializer)
			{
				SetLoadError(err, "Invalid closure function reference");
				return false;
			}
			for (const auto& capture : functions[id]._captures)
			{
				if (capture.first >= fun._localAddCount)
				{
					SetLoadError(err, "Invalid closure source slot");
					return false;
				}
			}
		}
	}
	return true;
}

bool CNeoVMProgram::Load(CNArchive& ar, std::string* err)
{
	memset(&header, 0, sizeof(header));
	if (ar.Read(&header, sizeof(header)) == 0)
	{
		SetLoadError(err, "Truncated script image (header)");
		return false;
	}

	if (header._dwFileType != FILE_NEOS)
	{
		SetLoadError(err, "Not a NeoScript image");
		return false;
	}
	if (header._dwNeoVersion != NEO_VER)
	{
		// 버전은 상위 바이트부터 네 자리 문자다. 잘못된 헤더의 제어 문자는 출력하지 않는다.
		char actual[5] = {}, expected[5] = {};
		for (int i = 0; i < 4; ++i)
		{
			const int shift = (3 - i) * 8;
			const unsigned digit = (header._dwNeoVersion >> shift) & 0xff;
			actual[i] = digit >= '0' && digit <= '9' ? static_cast<char>(digit) : '?';
			expected[i] = static_cast<char>((NEO_VER >> shift) & 0xff);
		}
		char message[128];
		std::snprintf(message, sizeof(message),
			"NeoCore image version mismatch (bytecode %s, expected %s). Recompile the script.", actual, expected);
		SetLoadError(err, message);
		return false;
	}

	bool IsDataSinglePrecision = (header._dwFlag & NEO_HEADER_FLAG_SINGLE_PRECISION) ? true : false;
	if (IsDataSinglePrecision != NeoVMSystem::IsSinglePrecision())
	{
		SetLoadError(err, "NeoScript image float precision mismatch");
		return false;
	}

	if (header._iCodeSize % sizeof(SVMOperation) != 0)
	{
		SetLoadError(err, "Invalid code size");
		return false;
	}
	if (header._iFunctionCount <= 0 || header._iStaticVarCount < 0 ||
		header._iGlobalVarCount < 0 || header._iGlobalVarCount > NeoCore::MaxGlobalSlots || header._iExportVarCount < 0 ||
		header._iStaticVarCount > NeoCore::MaxConstants ||
		static_cast<u32>(header._iFunctionCount) > header._iCodeSize / sizeof(SVMOperation) || header.m_iDebugCount < 0)
	{
		SetLoadError(err, "Invalid script image counts");
		return false;
	}

	RequireImageCount(ar, header._iCodeSize, 1, "Truncated script image (code size)");
	code.resize(header._iCodeSize / sizeof(SVMOperation));
	if (header._iCodeSize > 0 && ar.Read(code.data(), header._iCodeSize) == 0)
	{
		SetLoadError(err, "Truncated script image (code)");
		return false;
	}

	directConstants = DirectConstantSlots(header._iStaticVarCount, header._iGlobalVarCount);
    RequireImageCount(ar, header._iFunctionCount, 19, "Truncated script image (function count)");
	functions.resize(header._iFunctionCount);
	std::vector<bool> functionIDs(header._iFunctionCount, false);
	std::string name;
	for (int i = 0; i < header._iFunctionCount; i++)
	{
		int iID = -1;
		SFunctionTable fun{};

		if (ar.Read(&iID, sizeof(iID)) == 0)
		{
			SetLoadError(err, "Truncated script image (function table)");
			return false;
		}
		u32 codeOffset;
		ReadRequired(ar, codeOffset);
		if (codeOffset < 2 * sizeof(SVMOperation) || codeOffset >= header._iCodeSize || codeOffset % sizeof(SVMOperation) != 0)
		{
			SetLoadError(err, "Invalid function code offset");
			return false;
		}
		fun._entryOp = static_cast<int>(codeOffset / sizeof(SVMOperation));
		ReadRequired(ar, fun._argsCount);
		ReadRequired(ar, fun._localTempMax); ReadRequired(ar, fun._localVarCount); ReadRequired(ar, fun._funType);
		if (fun._funType > FUNT_INIT)
		{
			SetLoadError(err, "Invalid function kind");
			return false;
		}
		if (fun._argsCount < 0 || fun._argsCount > NeoCore::MaxBackendArguments || fun._localTempMax < 0 || fun._localVarCount < 0 ||
			(int64_t)fun._argsCount + fun._localTempMax + fun._localVarCount + 1 > NeoCore::MaxFrameSlots)
		{
			SetLoadError(err, "Invalid function local counts");
			return false;
		}
		u16 captureCount = 0;
		ReadRequired(ar, captureCount);
		RequireImageCount(ar, captureCount, 2 * sizeof(short), "Truncated script image (captures)");
		if (captureCount > NeoCore::MaxLambdaCaptures || captureCount > (u16)fun._localVarCount)
		{
			SetLoadError(err, "Invalid function closure capture count");
			return false;
		}
		fun._captures.resize(captureCount);
		for (u16 c = 0; c < captureCount; ++c)
		{
			ReadRequired(ar, fun._captures[c].first); ReadRequired(ar, fun._captures[c].second);
			if (fun._captures[c].first <= 0 || fun._captures[c].second == 0)
			{
				SetLoadError(err, "Invalid function closure capture slot");
				return false;
			}
		}
		if (iID < 0 || iID >= header._iFunctionCount || functionIDs[iID])
		{
			SetLoadError(err, "Invalid function id");
			return false;
		}
		if (fun._funType == FUNT_INIT)
		{
			if (iID == 0 || globalInitializer >= 0 || fun._argsCount || captureCount)
			{
				SetLoadError(err, "Invalid global initializer");
				return false;
			}
			globalInitializer = iID;
		}
		if (fun._funType == FUNT_EXPORT)
		{
			if (false == ReadString(ar, name))
			{
				SetLoadError(err, "Truncated script image (function name)");
				return false;
			}
			exportFunctions[name] = iID;
		}

		fun._localAddCount = 1 + fun._argsCount + fun._localVarCount + fun._localTempMax;
		if (fun._localAddCount <= 0)
		{
			SetLoadError(err, "Invalid function local range");
			return false;
		}
		for (const std::pair<short, short>& capture : fun._captures)
		{
			if (std::abs(static_cast<int>(capture.second)) >= fun._localAddCount)
			{
				SetLoadError(err, "Invalid function closure local slot");
				return false;
			}
		}
		functionIDs[iID] = true;
		functions[iID] = std::move(fun);
	}

	// ERROR와 IDLE을 제외한 모든 명령이 정확히 한 함수에 속한다.
	functionOrder.reserve(functions.size());
	for (int id = 0; id < static_cast<int>(functions.size()); ++id) functionOrder.push_back(id);
	std::sort(functionOrder.begin(), functionOrder.end(),
		[this](int a, int b) { return functions[a]._entryOp < functions[b]._entryOp; });
	if (functions[functionOrder.front()]._entryOp != 2 || code[0].Code() != NOP_ERROR || code[1].Code() != NOP_IDLE)
	{
		SetLoadError(err, "Invalid script entry instructions");
		return false;
	}
	for (size_t i = 0; i < functionOrder.size(); ++i)
	{
		SFunctionTable& fun = functions[functionOrder[i]];
		fun._endOp = i + 1 < functionOrder.size() ? functions[functionOrder[i + 1]]._entryOp : static_cast<int>(code.size());
		if (fun._entryOp >= fun._endOp)
		{
			SetLoadError(err, "Invalid function code range");
			return false;
		}
		if (!PrepareFunctionCode(fun, err)) return false;
	}

	// 값 준비는 호스트가 인스턴스를 받기 전에 실행된다. 구조체 기본값 생성도 중첩될 수
	// 있으므로 직접 호출을 따라가 사용자 코드, 네이티브 호출, 양보가 끼어들지 않게 한다.
	if (globalInitializer >= 0)
	{
		std::vector<int> pending(1, globalInitializer);
		std::vector<bool> visited(functions.size());
		while (!pending.empty())
		{
			const int id = pending.back();
			pending.pop_back();
			const auto& fn = functions[id];
			for (int i = fn._entryOp; i < fn._endOp; ++i)
			{
				const auto& op = code[i];
				if (op.op == NOP_CALL || op.op == NOP_CALL_L)
				{
					if (op.n23 >= 0 && op.n23 < header._iFunctionCount && functions[op.n23]._funType == FUNT_INTERNAL)
					{
						if (!visited[op.n23])
						{
							visited[op.n23] = true;
							pending.push_back(op.n23);
						}
						continue;
					}
				}
				else if (op.op != NOP_PTRCALL && op.op != NOP_NATIVECALL && op.op != NOP_APICALL &&
					op.op != NOP_SLEEP && op.op != NOP_YIELD) continue;
				SetLoadError(err, "Invalid call or suspension in global initializer");
				return false;
			}
		}
	}

	RequireImageCount(ar, header._iExportVarCount, sizeof(int) + sizeof(short), "Truncated script image (export count)");
	for (int i = 0; i < header._iExportVarCount; i++)
	{
		int idx = -1;
		if (ar.Read(&idx, sizeof(idx)) == 0)
		{
			SetLoadError(err, "Truncated script image (export vars)");
			return false;
		}
		if (false == ReadString(ar, name))
		{
			SetLoadError(err, "Truncated script image (export var name)");
			return false;
		}
		if (!IsGlobalVariable(idx))
		{
			SetLoadError(err, "Invalid exported global slot");
			return false;
		}
		exportVariables[name] = idx;
	}

	RequireImageCount(ar, header._iStaticVarCount, sizeof(VAR_TYPE) + sizeof(bool), "Truncated script image (constant count)");
	staticValues.resize(header._iStaticVarCount);
	for (int i = 0; i < header._iStaticVarCount; i++)
	{
		SStaticConst& sc = staticValues[i];
		VAR_TYPE type = VAR_NONE;
		if (ar.Read(&type, sizeof(type)) == 0)
		{
			SetLoadError(err, "Truncated script image (static values)");
			return false;
		}
		sc._type = type;
		switch (type)
		{
		case VAR_INT:
			ReadRequired(ar, sc._int);
			break;
		case VAR_FLOAT:
			ReadRequired(ar, sc._float);
			break;
		case VAR_BOOL:
			sc._bl = ReadImageBool(ar);
			break;
		case VAR_STRING:
			if (false == ReadString(ar, sc._str))
			{
				SetLoadError(err, "Truncated script image (static string)");
				return false;
			}
			break;
		default:
			SetLoadError(err, "Error Invalid VAR Type");
			return false;
		}
	}

	if (header.m_iDebugCount > 0)
	{
		RequireImageCount(ar, header.m_iDebugCount, sizeof(debug_info), "Truncated script image (debug count)");
		debugData.resize(header.m_iDebugCount);
		if (ar.Read(&debugData[0], (int)(sizeof(debug_info) * (size_t)header.m_iDebugCount)) == 0)
		{
			SetLoadError(err, "Truncated script image (debug info)");
			return false;
		}
	}

	// 선택 청크: 디버그 변수명(BVDN) / 함수명(NFDN). 미지의 magic 을 만나면 되돌리고 종료.
    bool hasStorage = false, hasCollections = false;
    std::vector<std::vector<u8>> policies(functions.size());
    std::map<u32, std::vector<SlotKind>> listElements;
    bool hasDebugLocalScopes = false;
	while (ImageBytesRemaining(ar) != 0)
	{
		u32 magic = 0;
		const u32 oldOffset = ar.GetBufferOffset();
		ReadRequired(ar, magic);
		if (magic == 0x4E445642)
		{
			u32 funCount = 0;
			if (false == ReadCount(ar, funCount))
				throw ImageLoadError{"Invalid or truncated script image chunk"};
			RequireImageCount(ar, funCount, sizeof(int) + sizeof(short), "Invalid debug function count");
			for (u32 i = 0; i < funCount; ++i)
			{
				int funId = -1;
				if (ar.Read(&funId, sizeof(funId)) == 0)
					throw ImageLoadError{"Invalid or truncated script image chunk"};
				u32 nameCount = 0;
				if (false == ReadCount(ar, nameCount))
					throw ImageLoadError{"Invalid or truncated script image chunk"};
				RequireImageCount(ar, nameCount, sizeof(int) + sizeof(short), "Invalid debug variable count");
				if (funId < -1 || funId >= (int)functions.size()) throw ImageLoadError{"Invalid debug function id"};
				std::map<int, std::string>& names = (funId == -1) ? debugGlobalNames : debugVarNames[funId];
				for (u32 n = 0; n < nameCount; ++n)
				{
					int slot = -1;
					if (ar.Read(&slot, sizeof(slot)) == 0)
						throw ImageLoadError{"Invalid or truncated script image chunk"};
					if (false == ReadString(ar, name))
						throw ImageLoadError{"Invalid or truncated script image chunk"};
					names[slot] = name;
				}
			}
		}
		else if (magic == 0x4E44464E)
		{
			u32 funCount = 0;
			if (false == ReadCount(ar, funCount))
				throw ImageLoadError{"Invalid or truncated script image chunk"};
			RequireImageCount(ar, funCount, sizeof(int) + sizeof(short), "Invalid debug function count");
			for (u32 i = 0; i < funCount; ++i)
			{
				int funId = -1;
				if (ar.Read(&funId, sizeof(funId)) == 0)
					throw ImageLoadError{"Invalid or truncated script image chunk"};
				if (false == ReadString(ar, name))
					throw ImageLoadError{"Invalid or truncated script image chunk"};
				if (funId < 0 || funId >= (int)functions.size()) throw ImageLoadError{"Invalid debug function id"};
				debugFunctionNames[funId] = name;
			}
		}
		else if (magic == 0x54495753)   // 'SWIT' : switch/case 테이블
		{
			u32 tableCount = 0;
			if (false == ReadCount(ar, tableCount))
				throw ImageLoadError{"Invalid or truncated script image chunk"};
			RequireImageCount(ar, tableCount, sizeof(int) + sizeof(u16), "Invalid switch table count");
			if (tableCount > (u32)USHRT_MAX + 1) throw ImageLoadError{"Invalid switch table count"};
			switchTables.resize(tableCount);
			for (u32 t = 0; t < tableCount; ++t)
			{
				ProgramSwitchTable& tbl = switchTables[t];
				if (ar.Read(&tbl.defaultOffset, sizeof(tbl.defaultOffset)) == 0)
					throw ImageLoadError{"Invalid or truncated script image chunk"};
				u32 caseCount = 0;
				if (false == ReadCount(ar, caseCount))
					throw ImageLoadError{"Invalid or truncated script image chunk"};
				RequireImageCount(ar, caseCount, sizeof(u8) + sizeof(bool) + sizeof(int), "Invalid switch case count");
				tbl.entries.resize(caseCount);
				for (u32 c = 0; c < caseCount; ++c)
				{
					ProgramSwitchEntry& e = tbl.entries[c];
					u8 keyType = 0;
					if (ar.Read(&keyType, sizeof(keyType)) == 0)
						throw ImageLoadError{"Invalid or truncated script image chunk"};
					e.key._type = (VAR_TYPE)keyType;
					switch (e.key._type)
					{
					case VAR_INT:
						if (ar.Read(&e.key._int, sizeof(e.key._int)) == 0) throw ImageLoadError{"Invalid or truncated script image chunk"};
						break;
					case VAR_STRING:
						if (false == ReadString(ar, e.key._str)) throw ImageLoadError{"Invalid or truncated script image chunk"};
						break;
					default:
						throw ImageLoadError{"Invalid or truncated script image chunk"};   // 손상된 이미지
					}
					if (ar.Read(&e.jumpOffset, sizeof(e.jumpOffset)) == 0)
						throw ImageLoadError{"Invalid or truncated script image chunk"};
				}
				tbl.Build();
			}
		}
		else if (magic == 0x45474E52)   // 'RNGE' : range jump descriptors
		{
			u32 rangeCount = 0;
			if (false == ReadCount(ar, rangeCount) || rangeCount > (u32)USHRT_MAX + 1)
				throw ImageLoadError{"Invalid or truncated script image chunk"};
			RequireImageCount(ar, rangeCount, 2 * sizeof(short) + sizeof(u8), "Invalid range descriptor count");
			rangeJumps.resize(rangeCount);
			for (u32 i = 0; i < rangeCount; ++i)
			{
				ProgramRangeJump& range = rangeJumps[i];
				if (ar.Read(&range.lower, sizeof(range.lower)) == 0 ||
					ar.Read(&range.upper, sizeof(range.upper)) == 0 ||
					ar.Read(&range.flags, sizeof(range.flags)) == 0)
				{
					throw ImageLoadError{"Invalid or truncated script image chunk"};
				}
				if (range.flags & ~(NEOS_RANGE_LOWER_LOCAL | NEOS_RANGE_UPPER_LOCAL |
					NEOS_RANGE_LOWER_INCLUSIVE | NEOS_RANGE_UPPER_INCLUSIVE | NEOS_RANGE_UPPER_FIRST))
					throw ImageLoadError{"Invalid or truncated script image chunk"};
			}
		}
        else if (magic == 0x544f4c53)
        {
            u32 count = 0;
            if (hasStorage || !ReadCount(ar, count) || count != functions.size())
                throw ImageLoadError{"Invalid function storage count"};
            hasStorage = true;
            std::vector<bool> seen(functions.size(), false);
            for (u32 i = 0; i < count; ++i)
            {
                int id = -1; u32 slots = 0; SlotKind resultKind;
                ReadRequired(ar, id); ReadRequired(ar, resultKind);
                if (id < 0 || static_cast<std::size_t>(id) >= functions.size() || seen[id] ||
                    !ReadCount(ar, slots) || slots >= static_cast<u32>(functions[id]._localAddCount))
                    throw ImageLoadError{"Invalid function storage layout"};
                seen[id] = true;
                SFunctionTable& function = functions[id];
                if (resultKind > SlotKind::Iterator) throw ImageLoadError{"Invalid function result storage"};
                function._resultType = StorageValueType(resultKind);
                RequireImageCount(ar, slots, 7, "Truncated function storage layout");
                function._storage.resize(slots);
                int previous = 0;
                for (SlotLayout& slot : function._storage)
                {
                    short index;
                    ReadRequired(ar, index); slot.slot = index;
                    ReadRequired(ar, slot.kind); ReadRequired(ar, slot.typeId);
                    if (slot.slot <= previous || slot.slot >= function._localAddCount ||
                        slot.kind > SlotKind::Iterator)
                        throw ImageLoadError{"Invalid function storage slot"};
                    previous = slot.slot;
                }
                u32 owned = 0, infoCount = 0;
                if (!ReadCount(ar, owned) || !ReadCount(ar, infoCount) || infoCount != static_cast<u32>(function._localAddCount) ||
                    owned > infoCount)
                    throw ImageLoadError{"Invalid function slot layout"};
                RequireImageCount(ar, infoCount, 1, "Truncated function slot layout");
                policies[id].resize(infoCount);
                if (infoCount && ar.Read(policies[id].data(), static_cast<int>(infoCount)) == 0)
                    throw ImageLoadError{"Truncated function slot layout"};
                function._ownedCount = static_cast<int>(owned);
            }
            if (!ReadCount(ar, count) || count != static_cast<u32>(header._iGlobalVarCount))
                throw ImageLoadError{"Invalid global storage count"};
            RequireImageCount(ar, count, NeoCore::GlobalLayoutBytes, "Truncated global storage layout");
            globalStorage.resize(count);
            int index = -header._iGlobalVarCount - 1;
            for (SlotLayout& slot : globalStorage)
            {
                slot.slot = index++;
                ReadRequired(ar, slot.kind); ReadRequired(ar, slot.typeId);
                if (slot.kind > SlotKind::Iterator) throw ImageLoadError{"Invalid global storage kind"};
            }
        }
        else if (magic == CollectionLayoutsMagic)
        {
            u32 count = 0;
            if (hasCollections || !ReadCount(ar, count)) throw ImageLoadError{"Invalid collection layouts"};
            hasCollections = true;
            RequireImageCount(ar, count, sizeof(u32) + sizeof(u8), "Truncated collection layouts");
            auto readKind = [&]() -> SlotKind
            {
                SlotKind kind;
                ReadRequired(ar, kind);
                if (kind == SlotKind::Boxed || kind >= SlotKind::Iterator) throw ImageLoadError{"Invalid collection element"};
                return kind;
            };
            for (u32 n = 0; n < count; ++n)
            {
                u32 id;
                ImageCollection form;
                ReadRequired(ar, id); ReadRequired(ar, form);
                if (!id || collectionLayouts.count(id)) throw ImageLoadError{"Invalid collection layout id"};
                auto& layout = collectionLayouts[id];
                if (form == ImageCollection::Sequence)
                {
                    layout.list = ListLayout(ListRole::Sequence, StorageValueType(readKind()));
                    ReadRequired(ar, layout.recordType);
                    if (layout.recordType && layout.list.element != VAR_LIST) throw ImageLoadError{"Invalid row element"};
                }
                else if (form == ImageCollection::Record)
                {
                    u32 size = 0;
                    if (!ReadCount(ar, size) || size > SHRT_MAX) throw ImageLoadError{"Invalid record width"};
                    RequireImageCount(ar, size, sizeof(SlotKind), "Truncated record layout");
                    std::vector<SlotKind> kinds(size);
                    for (u32 index = 0; index < size; ++index)
                    {
                        kinds[index] = readKind();
                        if (kinds[index] != SlotKind::List) continue;
                        auto& elements = listElements[id];
                        elements.resize(index + 1);
                        elements[index] = readKind();
                    }
                    layout.list = RecordStorage(kinds);
                }
                else if (form == ImageCollection::Map)
                {
                    const VAR_TYPE key = StorageValueType(readKind());
                    const VAR_TYPE value = StorageValueType(readKind());
                    layout.map = MapLayout(key, value);
                    if (IsWideVector(layout.map.key)) throw ImageLoadError{"Invalid map key width"};
                }
                else if (form == ImageCollection::Array)
                {
                    layout.isArray = true;
                    ReadRequired(ar, layout.arrayElement);
                    if (layout.arrayElement > NeoArrayElementType::Float32)
                        throw ImageLoadError{"Invalid array storage"};
                }
                else if (form == ImageCollection::Set)
                {
                    layout.setElement = StorageValueType(readKind());
                    if (layout.setElement != VAR_INT && layout.setElement != VAR_STRING)
                        throw ImageLoadError{"Invalid set element"};
                }
                else throw ImageLoadError{"Invalid collection form"};
            }
        }
        else if (magic == RowLayoutsMagic)
        {
            u32 count = 0;
            if (!rowLayouts.empty() || !ReadCount(ar, count) || !count || count > code.size())
                throw ImageLoadError{"Invalid row layout count"};
            RequireImageCount(ar, count, sizeof(u32) + sizeof(ScalarRowLayout::fields), "Truncated row layouts");
            rowLayouts.resize(count);
            u32 previous = 0;
            for (auto& row : rowLayouts)
            {
                ReadRequired(ar, row.listType);
                ReadRequired(ar, row.fields);
                if (row.listType <= previous) throw ImageLoadError{"Invalid row layout type"};
                previous = row.listType;
            }
        }
        else if (magic == RowListMagic)
        {
            u32 count = 0;
            if (!rowListAccesses.empty() || !ReadCount(ar, count) || !count || count > SHRT_MAX + 1u || count > code.size())
                throw ImageLoadError{"Invalid row list access count"};
            RequireImageCount(ar, count, sizeof(u32) + 2 * sizeof(short) + 2 * sizeof(u8), "Truncated row list access");
            rowListAccesses.resize(count);
            for (auto& access : rowListAccesses)
            {
                ReadRequired(ar, access.listType);
                ReadRequired(ar, access.row); ReadRequired(ar, access.item);
                ReadRequired(ar, access.field); ReadRequired(ar, access.flags);
                if (!access.listType || (access.flags & ~(ROW_LIST_ROW_LOCAL | ROW_LIST_ITEM_LOCAL | ROW_LIST_FLOAT)))
                    throw ImageLoadError{"Invalid row list access"};
            }
        }
        else if (magic == 0x4c4c4143)
        {
            u32 count = 0;
            if (!ReadCount(ar, count) || count != functions.size()) throw ImageLoadError{"Invalid call layout count"};
            for (u32 index = 0; index < count; ++index)
            {
                int id = -1; u32 calls = 0; ReadRequired(ar, id);
                if (id != static_cast<int>(index) || !ReadCount(ar, calls) || calls > NeoCore::MaxCallPlans || calls > code.size())
                    throw ImageLoadError{"Invalid call storage layout"};
                functions[id]._calls.resize(calls);
                for (CallStoragePlan& call : functions[id]._calls)
                {
                    SlotKind result; u32 args = 0; ReadRequired(ar, result);
                    if (result > SlotKind::Iterator || !ReadCount(ar, args) || args > NeoCore::MaxBackendArguments)
                        throw ImageLoadError{"Invalid call signature"};
                    call.types.push_back(StorageValueType(result));
                    call.policies.push_back(static_cast<u8>(PolicyOf(result)));
                    for (u32 arg = 0; arg < args; ++arg)
                    {
                        SlotKind kind; ReadRequired(ar, kind);
                        if (kind > SlotKind::Iterator) throw ImageLoadError{"Invalid call argument storage"};
                        call.types.push_back(StorageValueType(kind));
                        call.policies.push_back(static_cast<u8>(PolicyOf(kind)));
                    }
                    // Out 인자의 슬롯은 호출 뒤에도 놓지 않는다. 표시는 실제 인자 범위 안에만 있어야 한다.
                    u32 keep = 0; ReadRequired(ar, keep);
                    if (args < 32 && (keep >> args) != 0) throw ImageLoadError{"Invalid call output arguments"};
                    call.keepMask = keep;
                    // 숫자 payload 슬롯은 비울 필요가 없다. 정책 복사가 이전 값을 놓는 슬롯만 0으로 채운다.
                    call.zeroFirst = call.zeroEnd = 0;
                    for (std::size_t slot = 0; slot < call.policies.size(); ++slot)
                    {
                        if (!PolicyOwns(static_cast<StoragePolicy>(call.policies[slot]))) continue;
                        if (call.zeroEnd == 0) call.zeroFirst = static_cast<int>(slot);
                        call.zeroEnd = static_cast<int>(slot) + 1;
                    }
                }
            }
        }
        else if (magic == DebugGlobalDeclarationsMagic)
        {
            u32 count = 0;
            if (!IsDebugInfo() || !debugGlobalDeclarationLines.empty() || !ReadCount(ar, count) ||
                !count || count > static_cast<u32>(header._iGlobalVarCount))
                throw ImageLoadError{"Invalid debug global declaration count"};
            RequireImageCount(ar, count, 2 * sizeof(int), "Truncated debug global declarations");
            for (u32 i = 0; i < count; ++i)
            {
                int slot, line;
                ReadRequired(ar, slot); ReadRequired(ar, line);
                if (!IsGlobalVariable(slot) || !debugGlobalNames.count(slot) || line <= 0 ||
                    !debugGlobalDeclarationLines.emplace(slot, line).second)
                    throw ImageLoadError{"Invalid debug global declaration"};
            }
        }
        else if (magic == DebugSwitchHeadersMagic)
        {
            u32 count = 0;
            if (!IsDebugInfo() || !debugSwitchHeaders.empty() || !ReadCount(ar, count) || !count || count > code.size())
                throw ImageLoadError{"Invalid debug switch header count"};
            RequireImageCount(ar, count, sizeof(int) + sizeof(u32), "Truncated debug switch headers");
            for (u32 i = 0; i < count; ++i)
            {
                int op;
                debug_info location;
                ReadRequired(ar, op);
                ReadRequired(ar, location);
                if (op < 2 || static_cast<size_t>(op) >= debugData.size() || static_cast<size_t>(op) >= code.size() ||
                    !location._lineseq || !debugSwitchHeaders.emplace(op, location).second)
                    throw ImageLoadError{"Invalid debug switch header"};
            }
        }
        else if (magic == DebugContinuationsMagic)
        {
            u32 count = 0;
            if (!IsDebugInfo() || !debugContinuations.empty() || !ReadCount(ar, count) || !count || count > debugData.size())
                throw ImageLoadError{"Invalid debug continuation count"};
            RequireImageCount(ar, count, sizeof(int), "Truncated debug continuations");
            debugContinuations.resize(debugData.size());
            int previous = 1;
            for (u32 i = 0; i < count; ++i)
            {
                int op;
                ReadRequired(ar, op);
                if (op <= previous || static_cast<size_t>(op) >= debugData.size() || static_cast<size_t>(op) >= code.size())
                    throw ImageLoadError{"Invalid debug continuation offset"};
                debugContinuations[op] = true;
                previous = op;
            }
        }
        else if (magic == DebugLocalScopesMagic)
        {
            if (hasDebugLocalScopes) throw ImageLoadError{"Duplicate debug scope chunk"};
            hasDebugLocalScopes = true;
            ReadDebugLocalScopes(ar);
        }
		else
		{
			ar.SetBufferOffset(oldOffset);
			break;
		}
	}

    if (!hasCollections) { SetLoadError(err, "Missing collection layouts"); return false; }
    // 내부 목록의 원소 폭을 확인한 뒤에만 숫자 전용 명령을 허용한다.
    for (const auto& access : rowListAccesses)
    {
        const auto list = collectionLayouts.find(access.listType);
        const auto record = list == collectionLayouts.end() ? listElements.end() : listElements.find(list->second.recordType);
        if (record == listElements.end() || access.field >= record->second.size() ||
            record->second[access.field] != ((access.flags & ROW_LIST_FLOAT) ? SlotKind::Float : SlotKind::Int))
        { SetLoadError(err, "Invalid row list element type"); return false; }
    }
    if (!hasStorage) { SetLoadError(err, "Missing compiler storage layouts"); return false; }
    for (const SlotLayout& slot : globalStorage)
        if (slot.kind == SlotKind::Boxed) { SetLoadError(err, "Missing global storage type"); return false; }
    for (SFunctionTable& function : functions)
    {
        if (!function._captures.empty())
        {
            auto layout = std::make_shared<ClosureCaptureLayout>();
            std::vector<VAR_TYPE> types;
            types.reserve(function._captures.size());
            layout->policies.reserve(function._captures.size());
            const auto isPlain = [](VAR_TYPE type) { return type == VAR_INT || type == VAR_FLOAT || type == VAR_BOOL; };
            std::size_t writableCount = 0;
            for (const auto& capture : function._captures)
            {
                const VAR_TYPE type = function.Declaration(std::abs(static_cast<int>(capture.second)));
                if (type == VAR_NONE) { SetLoadError(err, "Missing capture storage type"); return false; }
                types.push_back(type);
                layout->policies.push_back(PolicyOfType(type));
                if (ValueRef::MayStoreContainer(type)) layout->mayContainContainer = true;
                if (capture.second > 0)
                {
                    ++writableCount;
                    if (isPlain(type)) ++layout->plainCount;
                }
            }
            // 두 구간의 시작 위치를 먼저 정하면 캡처 순서를 유지하면서 각 항목을 한 번만 쓸 수 있다.
            layout->cells.Build(types, types.size());
            layout->mutableSlots.resize(writableCount);
            std::size_t nextPlain = 0, nextOther = layout->plainCount;
            for (std::size_t i = 0; i < function._captures.size(); ++i)
            {
                short& local = function._captures[i].second;
                if (local < 0)
                {
                    local = static_cast<short>(-local);
                    continue;
                }
                const std::size_t index = isPlain(types[i]) ? nextPlain++ : nextOther++;
                layout->mutableSlots[index] = {static_cast<u16>(i), local};
            }
            if (IsDebugInfo()) layout->debugTypes = std::move(types);
            function._captureLayout = std::move(layout);
        }
        // 로더는 컴파일러의 정리 계획을 검증할 뿐 새 최적화를 선택하지 않는다.
        // 슬롯 정책은 저장표의 종류와 일치해야 하고, 소유 슬롯은 인자 뒤 연속 구간 안에만 있어야 한다.
        const auto& info = policies[&function - functions.data()];
        if (static_cast<int>(info.size()) != function._localAddCount)
        { SetLoadError(err, "Missing function slot layout"); return false; }
        const int ownedEnd = 1 + function._argsCount + function._ownedCount;
        if (ownedEnd > function._localAddCount) { SetLoadError(err, "Invalid function owned range"); return false; }
        std::size_t typed = 0;
        for (int i = 0; i < function._localAddCount; ++i)
        {
            SlotKind kind = SlotKind::Boxed;
            if (typed < function._storage.size() && function._storage[typed].slot == i)
                kind = function._storage[typed++].kind;
            const StoragePolicy policy = SlotInfoPolicy(info[i]);
            if (i == 0)
            {
                function.resultPolicy = policy;
                if (policy != PolicyOfType(function._resultType) && policy != StoragePolicy::Boxed)
                { SetLoadError(err, "Invalid function result policy"); return false; }
                continue;
            }
            if (policy != PolicyOf(kind) && !(kind == SlotKind::Boxed && i <= function._argsCount))
            { SetLoadError(err, "Invalid function slot policy"); return false; }
            if ((info[i] & ~(SLOT_INFO_POLICY_MASK | SLOT_INFO_TEMPORARY)) != 0)
            { SetLoadError(err, "Invalid function slot flags"); return false; }
            if (i >= ownedEnd && policy != StoragePolicy::Payload)
            { SetLoadError(err, "Owned slot outside the owned range"); return false; }
        }
        // 직렬화된 소유 구간에는 벡터도 포함된다. 실행 시 해제하는 구간은 실제 참조만 양 끝에 둔다.
        function._releaseFirst = 1;
        function._releaseCount = ownedEnd;
        while (function._releaseFirst < ownedEnd && !PolicyOwns(SlotInfoPolicy(info[function._releaseFirst])))
            ++function._releaseFirst;
        while (function._releaseFirst < function._releaseCount && !PolicyOwns(SlotInfoPolicy(info[function._releaseCount - 1])))
            --function._releaseCount;
    }
    if (!PrepareCells(policies, err) || !VerifyCode(policies, err) || !LinkCollectionLayouts(err)) return false;
    if (!IsDebugInfo())
    {
        for (SFunctionTable& fun : functions)
        {
            auto& entries = fun._storage;
            entries.erase(std::remove_if(entries.begin(), entries.end(),
                [&](const SlotLayout& entry) { return entry.slot > fun._argsCount; }), entries.end());
            entries.shrink_to_fit();
        }
        std::set<int> exported;
        for (const auto& item : exportVariables) exported.insert(item.second);
        globalStorage.erase(std::remove_if(globalStorage.begin(), globalStorage.end(),
            [&](const SlotLayout& entry) { return exported.count(entry.slot) == 0; }), globalStorage.end());
        globalStorage.shrink_to_fit();
    }
    return true;
}

// 한 호출의 직접 인자를 만드는 구간에는 다른 호출이 없다. 구간을 한 번만 훑어 실제 소비하는 호출을 찾는다.
// 숫자만 주고받는 직접 호출은 PREPARE_CALL이 생략되므로 피호출자의 서명으로도 검사해야 한다.
static VAR_TYPE RowArgumentType(const CNeoVMProgram& program, std::size_t endOp,
    std::size_t i, int argument, const CallStoragePlan* prepared, std::size_t& nextCall)
{
    if (nextCall <= i)
    {
        nextCall = i + 1;
        while (nextCall < endOp)
        {
            const auto op = program.code[nextCall].op;
            if (op == NOP_CALL || op == NOP_PTRCALL || op == NOP_NATIVECALL) break;
            if (op == NOP_PREPARE_CALL || op == NOP_RETURN || op == NOP_ERROR || op == NOP_SWITCH) return VAR_NONE;
            ++nextCall;
        }
        if (nextCall == endOp) return VAR_NONE;
    }
    const SVMOperation& call = program.code[nextCall];
    // 아직 검증하지 않은 명령이다. 함수 번호 범위를 확인한 다음 인자 수와 슬롯 타입을 읽는다.
    if (call.op == NOP_CALL && (call.n23 < 0 || static_cast<std::size_t>(call.n23) >= program.functions.size()))
        return VAR_NONE;
    const SFunctionTable* callee = call.op == NOP_CALL ? &program.functions[call.n23] : nullptr;
    const int count = callee ? callee->_argsCount : (call.op == NOP_PTRCALL ? call.n3 : call.n2);
    if (argument <= 0 || argument > count) return VAR_NONE;
    if (prepared && prepared->types.size() != static_cast<std::size_t>(count + 1)) return VAR_NONE;
    if (!callee) return prepared ? prepared->types[argument] : VAR_NONE;
    const VAR_TYPE type = callee->Declaration(argument);
    return prepared && prepared->types[argument] != type ? VAR_NONE : type;
}

// 피연산자 범위를 확인한 뒤에 호출한다. n3는 항상 지역 정수이고 호출 창과 반환 슬롯은 쓰지 않는다.
// n2는 일반 목록과 구조체 자체도 List이므로 정확한 목록 타입의 필드표를 찾아야 한다.
static bool ValidRowOperands(CNeoVMProgram& program, const SFunctionTable& fun, std::size_t i,
    const CallStoragePlan* prepared, std::size_t& nextCall)
{
    const SVMOperation& op = program.code[i];
    if (op.n3 <= 0 || op.n3 >= fun._localAddCount || fun.Declaration(op.n3) != VAR_INT) return false;
    const auto& storage = (op.argFlag & NEOS_ARG_N2_LOCAL) ? fun._storage : program.globalStorage;
    const SlotLayout* list = FindSlotLayout(storage, program.LogicalSlot(op.n2, (op.argFlag & NEOS_ARG_N2_LOCAL) != 0));
    if (!list || list->kind != SlotKind::List) return false;
    const auto layout = std::lower_bound(program.rowLayouts.begin(), program.rowLayouts.end(), list->typeId,
        [](const ScalarRowLayout& row, u32 id) { return row.listType < id; });
    if (layout == program.rowLayouts.end() || layout->listType != list->typeId) return false;
    const u8 fieldIndex = op.argFlag & RowFieldMask(op.op);
    program.rowBindings.push_back({static_cast<int>(i), list->typeId, fieldIndex});
    const SlotKind field = layout->Field(fieldIndex);
    const bool local = (op.argFlag & NEOS_ARG_N1_LOCAL) != 0;
    const bool load = op.op == NOP_ROW_LOAD || (op.op == NOP_ROW_BOOL && !(op.argFlag & ROW_BOOL_STORE));
    if (load && !local) return false;
    if (local && (op.n1 <= 0 || op.n1 == fun._localAddCount)) return false;
    VAR_TYPE value;
    if (!local) value = program.GlobalDeclaration(program.LogicalSlot(op.n1));
    else if (op.n1 < fun._localAddCount) value = fun.Declaration(op.n1);
    else if (load) value = RowArgumentType(program, fun._endOp, i, op.n1 - fun._localAddCount, prepared, nextCall);
    else return false;
    if (op.op == NOP_ROW_BOOL) return field == SlotKind::Bool && value == VAR_BOOL;
    if (field != SlotKind::Int && field != SlotKind::Float) return false;
    if (op.op == NOP_ROW_UPDATE && ((op.argFlag & ROW_UPDATE_FLOAT) != 0) != (field == SlotKind::Float))
        return false;
    return value == StorageValueType(field);
}

// n3는 슬롯이 아니다. 명령이 속한 함수에서 두 첨자를 따로 검사하고 수신 목록의 정확한 타입을 대조한다.
static bool ValidRowListOperands(const CNeoVMProgram& program, const SFunctionTable& fun, const SVMOperation& op)
{
    if (op.n3 < 0 || static_cast<size_t>(op.n3) >= program.rowListAccesses.size()) return false;
    const RowListAccess& access = program.rowListAccesses[op.n3];
    const auto& storage = (op.argFlag & NEOS_ARG_N2_LOCAL) ? fun._storage : program.globalStorage;
    const SlotLayout* list = FindSlotLayout(storage, program.LogicalSlot(op.n2, (op.argFlag & NEOS_ARG_N2_LOCAL) != 0));
    if (!list || list->kind != SlotKind::List || list->typeId != access.listType) return false;
    const auto valid = [&](short slot, bool local, VAR_TYPE kind) -> bool
    {
        if (local) return slot > 0 && slot < fun._localAddCount && fun.Declaration(slot) == kind;
        return program.IsGlobalOperand(program.LogicalSlot(slot)) && program.GlobalDeclaration(program.LogicalSlot(slot)) == kind;
    };
    return valid(access.row, (access.flags & ROW_LIST_ROW_LOCAL) != 0, VAR_INT) &&
        valid(access.item, (access.flags & ROW_LIST_ITEM_LOCAL) != 0, VAR_INT) &&
        valid(op.n1, (op.argFlag & NEOS_ARG_N1_LOCAL) != 0, (access.flags & ROW_LIST_FLOAT) ? VAR_FLOAT : VAR_INT);
}

// 저장된 슬롯 번호는 바꾸지 않는다. 함수·호출 창별로 필요한 연속 셀을 한 번 계산한다.
bool CNeoVMProgram::PrepareCells(const std::vector<std::vector<u8>>& policies, std::string* err)
{
    // 폭 계산용 임시 선언은 로드가 끝나기 전에 해제한다.
    std::vector<VAR_TYPE> widths(ConstantBase(), VAR_NONE);
    for (const SlotLayout& slot : globalStorage) widths[ConstantBase() + slot.slot] = StorageValueType(slot.kind);
    globalCells.Build(widths, widths.size());
    directConstants = DirectConstantSlots(header._iStaticVarCount, globalCells.Size() - 1);
    globalBias = directConstants - 32768;
    if (globalCells.Size() > INT_MAX - header._iStaticVarCount)
    { SetLoadError(err, "Global vector storage exceeds slot limit"); return false; }
    for (const SlotLayout& slot : globalStorage)
        if (PolicyOwns(PolicyOf(slot.kind))) globalOwned.push_back({GlobalCell(slot.slot), PolicyOf(slot.kind)});

    for (SFunctionTable& fun : functions)
    {
        widths.assign(fun._localAddCount, VAR_NONE);
        widths[0] = fun._resultType;
        for (const SlotLayout& slot : fun._storage) widths[slot.slot] = StorageValueType(slot.kind);
        fun.cells.Build(widths, widths.size());
        const auto& info = policies[&fun - functions.data()];
        for (int i = fun._releaseFirst; i < fun._releaseCount; ++i)
        {
            const StoragePolicy policy = SlotInfoPolicy(info[i]);
            if (PolicyOwns(policy)) fun.ownedCells.push_back({fun.cells[i], policy});
        }
        fun.frameCells = fun.cells.Size();
        fun.ownedBegin = fun.cells[(std::max)(1 + fun._argsCount, fun._releaseFirst)];
        fun.ownedEnd = fun.cells[fun._releaseCount];
        int outgoing = fun._stackSlotCount - fun._localAddCount;
        for (CallStoragePlan& plan : fun._calls)
        {
            plan.cells.Build(plan.types, plan.types.size());
            outgoing = (std::max)(outgoing, plan.cells.Size());
        }
        if (fun.frameCells + outgoing > NeoCore::MaxFrameCells)
        { SetLoadError(err, "Function vector storage exceeds slot limit"); return false; }

    }
    return true;
}

// 저장된 명령 형식을 한 번 검증한다. 로드 후 치환용 opcode는 파일에서 받지 않고,
// 아래의 패치 단계에서 원본 명령 검증을 마친 뒤에만 만든다.
const CallStoragePlan* CNeoVMProgram::PendingPlan(const SVMOperation* next) const
{
    if (!next || pendingWindows.empty()) return nullptr;
    const int pc = static_cast<int>(next - code.data());
    const auto it = std::lower_bound(pendingWindows.begin(), pendingWindows.end(), pc,
        [](const PendingWindow& entry, int index) { return entry.last < index; });
    return it != pendingWindows.end() && it->first <= pc ? it->plan : nullptr;
}

static VAR_TYPE ArrayValueType(NeoArrayElementType format)
{
    switch (format)
    {
#define NEOCORE_ARRAY_VALUE_TYPE(T, E, S, D, V) case NeoArrayElementType::E: return V;
    NEOCORE_ARRAY_ELEMENTS(NEOCORE_ARRAY_VALUE_TYPE)
#undef NEOCORE_ARRAY_VALUE_TYPE
    default: return VAR_NONE;
    }
}

// 반복 변수와 컨테이너의 배치를 함께 검증한 뒤 실행 사본만 바꾼다.
static bool BindForEach(const CNeoVMProgram& program, const SFunctionTable& fun, SVMOperation& op)
{
    const bool local = (op.argFlag & NEOS_ARG_N2_LOCAL) != 0;
    const bool outputLocal = (op.argFlag & NEOS_ARG_N3_LOCAL) != 0;
    const VAR_TYPE owner = local ? fun.Declaration(op.n2) : program.GlobalDeclaration(program.LogicalSlot(op.n2));
    const VAR_TYPE key = outputLocal ? fun.Declaration(op.n3) : program.GlobalDeclaration(program.LogicalSlot(op.n3));
    if (owner == VAR_STRING) return key == VAR_STRING;
    const SlotLayout* source = FindSlotLayout(local ? fun._storage : program.globalStorage, program.LogicalSlot(op.n2, local));
    if (!source) return false;
    const auto found = program.collectionLayouts.find(source->typeId);
    if (found == program.collectionLayouts.end()) return false;
    const auto& layout = found->second;
    ForEachPath path;
    switch (owner)
    {
    case VAR_ARRAY:
        if (!layout.isArray || key != ArrayValueType(layout.arrayElement)) return false;
        switch (layout.arrayElement)
        {
        case NeoArrayElementType::Bool: path = ForEachPath::ArrayBit; break;
        case NeoArrayElementType::Int:
        case NeoArrayElementType::Float:
        case NeoArrayElementType::Vector2: path = ForEachPath::ArraySlot; break;
        case NeoArrayElementType::Vector3:
        case NeoArrayElementType::Vector4:
        case NeoArrayElementType::Quaternion: path = ForEachPath::ArrayWide; break;
        case NeoArrayElementType::Int32: path = ForEachPath::ArrayInt32; break;
        case NeoArrayElementType::Float32: path = ForEachPath::ArrayFloat32; break;
        default: return false;
        }
        break;
    case VAR_MAP:
    {
        const VAR_TYPE value = outputLocal ? fun.Declaration(op.n3 + 1) : program.GlobalDeclaration(program.LogicalSlot(op.n3) + 1);
        if (!layout.map.Fixed() || key != layout.map.key || value != layout.map.value) return false;
        path = layout.map.valuePolicy == StoragePolicy::Vec ? ForEachPath::MapWide :
            layout.map.keyPolicy == StoragePolicy::Payload && layout.map.valuePolicy == StoragePolicy::Payload
            ? ForEachPath::MapScalar : ForEachPath::Map;
        break;
    }
    case VAR_LIST:
        if (layout.list.role != ListRole::Sequence || key != layout.list.element) return false;
        path = layout.list.elementPolicy == StoragePolicy::Vec ? ForEachPath::ListWide :
            layout.list.elementPolicy == StoragePolicy::Payload ? ForEachPath::ListScalar : ForEachPath::List;
        break;
    case VAR_SET:
        if (layout.setElement == VAR_NONE || key != layout.setElement) return false;
        path = key == VAR_INT ? ForEachPath::SetScalar : ForEachPath::Set;
        break;
    default: return false;
    }
    op.SetCode(MakeOperation(NOP_JMP_FOREACH, static_cast<unsigned>(path)));
    return true;
}

// 명령의 피연산자는 함수 단위로 고친다. 공용 표의 원래 값은 전체 검증이 끝날 때까지 유지한다.
struct CNeoVMProgram::Relocations
{
    struct Patch { short* operand; short cell; };
    std::vector<Patch> instructions;
    std::vector<Patch> tables;

    static void Apply(std::vector<Patch>& patches)
    {
        for (const Patch& patch : patches) *patch.operand = patch.cell;
        patches.clear();
    }
};

bool CNeoVMProgram::VerifyFunction(const SFunctionTable& fun, const std::vector<u8>& policies,
    Relocations& patches, std::string* err)
{
    auto reject = [&](const char* reason) { SetLoadError(err, reason); return false; };
    const u8 L1 = NEOS_ARG_N1_LOCAL, L2 = NEOS_ARG_N2_LOCAL, L3 = NEOS_ARG_N3_LOCAL;
    const CallStoragePlan* prepared = nullptr;
    std::size_t nextRowCall = 0;
    const CallStoragePlan* completed = nullptr;
    int afterCall = 0;
    for (int i = fun._entryOp; i < fun._endOp; ++i)
    {
        const SVMOperation& op = code[i];
        unsigned slots = 0, writes = 0;
        int argumentCount = -1;
        bool jump = false, terminal = false;
        const bool noResult = (op.argFlag & NEOS_OP_CALL_NORESULT) != 0;
        const bool immediateMove = IsImmediateMove(op);
        const bool fixedCopy = op.op == NOP_MOV && !immediateMove;
        const bool rowOp = IsRowOperation(op.op);
        const OperationCode checkedCode = (op.op == NOP_MOV || op.op == NOP_LOADK || op.op == NOP_LOADG || op.op == NOP_STOREG || op.op == NOP_VAR_CLEAR)
            ? static_cast<OperationCode>(op.op) : OperandLayoutCode(op);
        if (immediateMove)
        {
            // 즉값은 숫자 슬롯에만 쓴다. 소유 참조 슬롯에 payload를 덮어쓰는 이미지는 거부한다.
            const SlotKind actual = FindSlotKind((op.argFlag & L1) ? fun._storage : globalStorage, LogicalSlot(op.n1, (op.argFlag & L1) != 0));
            const SlotKind expected = (op.argFlag & NEOS_OP_SUB_MASK) == MOV_SUB_IMMEDIATE_FLOAT ? SlotKind::Float : SlotKind::Int;
            if (actual != expected && actual != SlotKind::Boxed) return reject("Invalid immediate destination");
            if (op.argFlag & NEOS_OP_MODIFIER) return reject("Invalid immediate flags");
        }
        // 정책을 실은 복사·해제는 목적지(와 원본)의 선언 정책과 같아야 한다. 창 슬롯은 호출 계획이 정한다.
        if (fixedCopy || op.op == NOP_LOADK || op.op == NOP_VAR_CLEAR)
        {
            const StoragePolicy policy = static_cast<StoragePolicy>(op.argFlag & NEOS_OP_SUB_MASK);
            if (static_cast<unsigned>(policy) > static_cast<unsigned>(StoragePolicy::Callable) && policy != StoragePolicy::Boxed)
                return reject("Invalid storage policy");
            auto SlotPolicyOf = [&](short slot, bool local) -> StoragePolicy
            {
                if (!local)
                {
                    const int index = LogicalSlot(slot);
                    if (index >= 0) return index < header._iStaticVarCount ? PolicyOfType(staticValues[index]._type) : StoragePolicy::Boxed;
                    return PolicyOf(FindSlotKind(globalStorage, index));
                }
                if (slot >= 0 && slot < fun._localAddCount) return SlotInfoPolicy(policies[slot]);
                return StoragePolicy::Boxed; // 창 슬롯: 호출 계획이 정한다.
            };
            if (policy == StoragePolicy::Boxed)
            {
                StoragePolicy resolved = SlotPolicyOf(op.n1, (op.argFlag & L1) != 0);
                if (resolved == StoragePolicy::Boxed && fixedCopy) resolved = SlotPolicyOf(op.n2, (op.argFlag & L2) != 0);
                if (resolved == StoragePolicy::Boxed) resolved = StoragePolicy::Payload;
                code[i].SetCode(MakeOperation(op.op, static_cast<unsigned>(resolved)));
            }
            else
            {
                const StoragePolicy destination = SlotPolicyOf(op.n1, (op.argFlag & L1) != 0);
                if (destination != StoragePolicy::Boxed && destination != policy) return reject("Invalid storage policy destination");
                if (fixedCopy)
                {
                    const StoragePolicy source = SlotPolicyOf(op.n2, (op.argFlag & L2) != 0);
                    if (source != StoragePolicy::Boxed && source != policy) return reject("Invalid storage policy source");
                }
            }
        }
        switch (checkedCode)
        {
        case NOP_MOV: slots = immediateMove ? 1 : 3; writes = 1; break;
        case NOP_LOADK:
            slots = writes = 1;
            if (op.n23 < 0 || op.n23 >= header._iStaticVarCount) return reject("Invalid constant operand");
            break;
        case NOP_LOADG:
        case NOP_STOREG:
        {
            if ((op.argFlag & ~NEOS_OP_SUB_MASK) != L1 || !IsGlobalVariable(op.n23) ||
                op.n1 <= 0 || op.n1 >= fun._localAddCount) return reject("Invalid extended global operand");
            const SlotLayout* local = FindSlotLayout(fun._storage, op.n1);
            const SlotLayout* global = FindSlotLayout(globalStorage, op.n23);
            if (!local || !global || global->kind != local->kind || global->typeId != local->typeId ||
                PolicyOf(global->kind) != static_cast<StoragePolicy>(op.argFlag & NEOS_OP_SUB_MASK))
                return reject("Invalid extended global storage");
            slots = 1;
            writes = op.op == NOP_LOADG ? 1 : 0;
            code[i].n23 = GlobalCell(op.n23);
            break;
        }
        case NOP_LOG_NOT:
            slots = 3; writes = 1; break;
        case NOP_VAR_CLEAR: slots = writes = 1; break;
        case NOP_COMPARE: slots = 7; writes = 1; break;
        case NOP_JMP: jump = terminal = true; break;
        case NOP_JMP_FALSE:
        case NOP_JMP_TRUE: slots = 2; jump = true; break;
        case NOP_JMP_COMPARE: slots = 6; jump = true; break;
        case NOP_JMP_FOR:
            slots = writes = 2; jump = true;
            if (!(op.argFlag & L2) || op.n2 < 0 || op.n2 > fun._localAddCount - RangeLoopSlotCount)
                return reject("Invalid for frame span");
            for (int offset = 0; offset < RangeLoopSlotCount; ++offset)
                if (fun.Declaration(op.n2 + offset) != VAR_INT) return reject("Invalid for slot type");
            break;
        case NOP_JMP_FOREACH:
            slots = 6; writes = 4; jump = true;
            if (op.argFlag & L3) {
                if (op.n3 < 0 || op.n3 > fun._localAddCount - 4) return reject("Invalid foreach frame span");
            } else if (!IsGlobalVariable(LogicalSlot(op.n3)) || !IsGlobalVariable(LogicalSlot(op.n3) + 3))
                return reject("Invalid foreach global span");
            break;
        case NOP_SWITCH: slots = 2; terminal = true; break;
        case NOP_STR_ADD: slots = 7; writes = 1; break;
        case NOP_TOSTRING:
        case NOP_TOINT:
        case NOP_TOFLOAT: slots = 3; writes = 1; break;
        case NOP_SLEEP: slots = 2; break;
        case NOP_FMOV1:
            if (op.argFlag & ~L1) return reject("Invalid function reference flags");
            slots = writes = 1; break;
        case NOP_CALL:
            if (op.argFlag & ~(L1 | NEOS_OP_CALL_NORESULT)) return reject("Invalid direct call flags");
            slots = writes = noResult ? 0 : 1;
            if (op.n23 < 0 || op.n23 >= (int)functions.size()) return reject("Invalid call target");
            argumentCount = functions[op.n23]._argsCount;
            if (prepared && prepared->types.size() != static_cast<std::size_t>(argumentCount + 1))
                return reject("Invalid call plan argument count");
            break;
        case NOP_PTRCALL:
            slots = ((op.argFlag & L2) || op.n2 != -1) ? 3 : 1;
            argumentCount = op.n3;
            break;
        case NOP_NATIVECALL:
            // n1은 이름 상수, n2는 인자 수다. 본체 번호를 담은 연결 완료 형식은 이미지에 없다.
            if (op.argFlag & (L1 | L2)) return reject("Invalid native call flags");
            slots = noResult ? 1 : 5; writes = noResult ? 0 : 4; argumentCount = op.n2; break;
        case NOP_RETURN:
        {
            if (op.n2 != 0) return reject("Invalid reserved return operand");
            // 이미지의 빠른 반환 비트는 모든 슬롯이 한 칸인 경우에만 허용한다.
            const auto& info = policies;
            const StoragePolicy result = fun.resultPolicy;
            bool payloadFrame = fun._captures.empty() &&
                (result == StoragePolicy::Payload || (result == StoragePolicy::Boxed && noResult));
            bool simpleReturn = payloadFrame;
            for (std::size_t slot = 1; simpleReturn && slot < info.size(); ++slot)
            {
                const StoragePolicy policy = SlotInfoPolicy(info[slot]);
                if (policy == StoragePolicy::Payload) continue;
                payloadFrame = false;
                simpleReturn = policy == StoragePolicy::Vec;
            }
            const unsigned expected = static_cast<unsigned>(result) | (payloadFrame ? RETURN_PAYLOAD_FRAME : 0);
            if (static_cast<unsigned>(op.n3) != expected) return reject("Invalid return storage policy");
            // 검증 후에는 두 슬롯 벡터 인자·지역값도 정리를 생략한다. 반환값 자체는 한 칸이어야 한다.
            if (simpleReturn) code[i].n3 |= RETURN_PAYLOAD_FRAME;
            slots = noResult ? 0 : 1; terminal = true; break;
        }
        case NOP_CLT_ALLOC:
            if (op.argFlag & ~(L1 | NEOS_OP_SUB_MASK)) return reject("Invalid collection allocation flags");
            if (op.n23 < 0) return reject("Invalid collection allocation count");
            slots = writes = 1; break;
        case NOP_CLT_READ: slots = 7; writes = 4; break;
        case NOP_CLT_MOV:
            if (op.argFlag & NEOS_OP_MODIFIER) return reject("Invalid collection write flags");
            slots = 7; writes = 1; break;
        case NOP_YIELD: break;
        case NOP_JMP_RANGE:
        {
            if (op.argFlag & ~(L2 | NEOS_OP_SUB_MASK)) return reject("Invalid range jump flags");
            const u16 rangeIndex = static_cast<u16>(op.n3);
            if (rangeIndex >= rangeJumps.size()) return reject("Invalid range jump descriptor");
            const auto& range = rangeJumps[rangeIndex];
            auto valid = [&](short slot, bool local) {
                return local ? slot >= 0 && slot < fun._localAddCount : IsGlobalOperand(LogicalSlot(slot));
            };
            if (!valid(op.n2, (op.argFlag & L2) != 0) ||
                !valid(range.lower, (range.flags & NEOS_RANGE_LOWER_LOCAL) != 0) ||
                !valid(range.upper, (range.flags & NEOS_RANGE_UPPER_LOCAL) != 0))
                return reject("Invalid range jump operand");
            slots = 2; jump = true; break;
        }
        case NOP_ROW_LOAD:
        case NOP_ROW_STORE:
        case NOP_ROW_UPDATE:
        case NOP_ROW_BOOL:
            slots = 7; break;
        case NOP_ROW_LIST:
            if ((op.argFlag & ~(L1 | L2 | NEOS_OP_SUB_MASK)) ||
                OperationSubCode(op.Code()) > static_cast<unsigned>(RowListOp::Sub))
                return reject("Invalid row list flags");
            slots = 3;
            writes = OperationSubCode(op.Code()) == static_cast<unsigned>(RowListOp::Load) ? 1 : 0;
            break;
        case NOP_PREPARE_CALL:
            if (op.argFlag || op.TableIndex() >= fun._calls.size() || op.n23)
                return reject("Invalid call preparation");
            prepared = &fun._calls[op.TableIndex()];
            break;
        case NOP_ERROR: terminal = true; break;
        default:
        {
            const TypedOpInfo* typed = GetTypedOpInfo(op.Code());
            const AggregateOpInfo* aggregate = GetAggregateOpInfo(op.Code());
            if (typed == nullptr && aggregate == nullptr) return reject("Invalid saved instruction opcode");
            slots = typed ? (IsArithmeticUpdate(op) ? 3 : typed->slots) : aggregate->Slots();
            writes = typed ? typed->writes : aggregate->shape == AggregateOpShape::Store ? 0 : 1;
            jump = typed && typed->jump;
            const u8 allowedFlags = static_cast<u8>(((slots & 1) ? L1 : 0) | ((slots & 2) ? L2 : 0) | ((slots & 4) ? L3 : 0)
                | NEOS_OP_SUB_MASK | (typed && typed->comparison ? NEOS_OP_COMPARE_INVERT : 0)
                | (SupportsArithmeticUpdate(op.Code()) ? NEOS_OP_ARITH_UPDATE : 0));
            if (op.argFlag & ~allowedFlags) return reject("Invalid typed instruction flags");
            if (IsArithmeticUpdate(op) && op.n3 != 0) return reject("Invalid in-place arithmetic operand");
            if (aggregate && aggregate->Slots() != 7)
            {
                if (op.n3 < 0 || op.n3 > aggregate->controlMax) return reject("Invalid typed aggregate control");
                if (aggregate->shape == AggregateOpShape::Window &&
                    (!(op.argFlag & L2) || op.n2 < 0 ||
                        static_cast<int64_t>(op.n2) + aggregate->arity > fun._stackSlotCount))
                    return reject("Invalid typed aggregate argument window");
            }
            break;
        }
        }
        if ((op.Code() == NOP_CALL || op.Code() == NOP_PTRCALL || op.Code() == NOP_NATIVECALL) && argumentCount < 0)
            return reject("Invalid call argument count");
        const short values[] = {op.n1, op.n2, op.n3};
        const u8 flags[] = {L1, L2, L3};
        for (unsigned n = 0; n < 3; ++n)
        {
            if (!(slots & (1u << n))) continue;
            const int value = values[n];
            if ((op.argFlag & flags[n]) || (rowOp && n == 2)) {
                if (value < 0 || value >= fun._stackSlotCount) return reject("Invalid local operand");
            } else if ((writes & (1u << n)) ? !IsGlobalVariable(LogicalSlot(value)) : !IsGlobalOperand(LogicalSlot(value)))
                return reject("Invalid global operand");
        }
        auto relocate = [&](std::vector<Relocations::Patch>& list, short& operand, bool local, bool output) -> bool
        {
            int cell;
            if (!local)
            {
                const int slot = LogicalSlot(operand);
                if (!IsGlobalOperand(slot)) return false;
                cell = GlobalCell(slot) - globalBias;
            }
            else if (operand < fun._localAddCount) cell = fun.cells[operand];
            else
            {
                const int offset = operand - fun._localAddCount;
                const CallStoragePlan* plan = prepared ? prepared : (output ? completed : nullptr);
                if (plan && offset >= static_cast<int>(plan->types.size())) return false;
                cell = fun.frameCells + (plan ? plan->cells[offset] : offset);
            }
            if (cell < SHRT_MIN || cell > SHRT_MAX) return false;
            if (cell != operand) list.push_back({&operand, static_cast<short>(cell)});
            return true;
        };
        short* operands[] = {&code[i].n1, &code[i].n2, &code[i].n3};
        for (unsigned n = 0; n < 3; ++n)
        {
            if (!(slots & (1u << n))) continue;
            const bool local = (op.argFlag & flags[n]) || (rowOp && n == 2);
            // 연결용 이름은 셀 피연산자가 아니며 아래에서 API 번호로 바뀐다.
            if (!local && ((op.op == NOP_NATIVECALL && n == 0) || (op.op == NOP_PTRCALL && n == 1)))
            {
                if (LogicalSlot(values[n]) < 0) return reject("Invalid call name");
                continue;
            }
            if (!relocate(patches.instructions, *operands[n], local, fixedCopy && n == 1))
                return reject("Invalid expanded slot");
        }
        if (op.op == NOP_JMP_RANGE)
        {
            ProgramRangeJump& range = rangeJumps[static_cast<u16>(op.n3)];
            if (!relocate(patches.tables, range.lower, (range.flags & NEOS_RANGE_LOWER_LOCAL) != 0, false) ||
                !relocate(patches.tables, range.upper, (range.flags & NEOS_RANGE_UPPER_LOCAL) != 0, false))
                return reject("Invalid range cell");
        }
        // 범위를 확인한 뒤 반환 슬롯(0)까지 포함해 고정 타입을 검사한다. 호출 창의 타입은 호출 계획이 정한다.
        const auto matches = [&](int slot, bool local, VAR_TYPE expected)
        {
            if (local && slot >= fun._localAddCount) return true;
            return (local ? fun.Declaration(slot) : GlobalDeclaration(LogicalSlot(slot))) == expected;
        };
        if (op.op == NOP_STR_ADD && (op.argFlag & NEOS_OP_CONCAT_SNAPSHOT))
        {
            if (!(op.argFlag & L2) || op.n2 <= 0 || op.n2 >= fun._localAddCount ||
                !matches(op.n2, true, VAR_STRING) || !matches(op.n1, (op.argFlag & L1) != 0, VAR_STRING) ||
                ((op.argFlag & L1) && op.n1 == op.n2) || ((op.argFlag & L3) && op.n3 == op.n2))
                return reject("Invalid string concatenation snapshot");
        }
        if (op.op == NOP_CLT_READ || op.op == NOP_CLT_MOV)
        {
            const bool local = (op.argFlag & L1) != 0;
            if ((!local || op.n1 < fun._localAddCount) && matches(op.n1, local, VAR_FP_NATIVE))
                return reject("Invalid native collection access");
            if ((!local || op.n1 < fun._localAddCount) && matches(op.n1, local, VAR_LIST) &&
                !matches(op.n2, (op.argFlag & L2) != 0, VAR_INT))
                return reject("Invalid list index type");
        }
        if (op.op == NOP_JMP_FOREACH && !BindForEach(*this, fun, code[i]))
            return reject("Invalid foreach storage layout");
        if (op.op == NOP_NUM_COMPARE || op.op == NOP_JMP_NUM_COMPARE)
        {
            // 유효한 비교끼리도 실수 비트만 바꾸면 다른 저장형의 페이로드를 읽게 된다.
            const VAR_TYPE inputType = (op.argFlag & NUM_COMPARE_FLOAT) ? VAR_FLOAT : VAR_INT;
            if (!matches(op.n2, (op.argFlag & L2) != 0, inputType) || !matches(op.n3, (op.argFlag & L3) != 0, inputType) ||
                (op.op == NOP_NUM_COMPARE && !matches(op.n1, (op.argFlag & L1) != 0, VAR_BOOL)))
                return reject("Invalid numeric comparison operands");
        }
        // 전용 맵 명령은 키 검색에서 타입을 다시 확인하지 않는다. 논리 번호가
        // 물리 슬롯으로 바뀌기 전에 원본 맵의 배치와 키 피연산자를 함께 검사한다.
        const bool intMap = op.op == NOP_MAP_I64_READ ||
            (op.op >= NOP_MAP_INT_NUMBER_LOAD && op.op <= NOP_MAP_INT_F64_LOAD_ADD);
        const bool stringMap = op.op == NOP_MAP_STRING_READ ||
            (op.op >= NOP_MAP_STR_NUMBER_LOAD && op.op <= NOP_MAP_STR_F64_LOAD_ADD);
        if (intMap || stringMap)
        {
            const bool store = op.op == NOP_MAP_INT_NUMBER_STORE || op.op == NOP_MAP_INT_BOOL_STORE ||
                op.op == NOP_MAP_STR_NUMBER_STORE || op.op == NOP_MAP_STR_BOOL_STORE;
            const bool local = (op.argFlag & (store ? L1 : L2)) != 0;
            const SlotLayout* owner = FindSlotLayout(local ? fun._storage : globalStorage, LogicalSlot(store ? op.n1 : op.n2, local));
            const VAR_TYPE key = intMap ? VAR_INT : VAR_STRING;
            if (!owner || owner->kind != SlotKind::Map ||
                !matches(store ? op.n2 : op.n3, (op.argFlag & (store ? L2 : L3)) != 0, key))
                return reject("Invalid typed map operands");
            const auto layout = collectionLayouts.find(owner->typeId);
            if (layout == collectionLayouts.end() || layout->second.map.key != key)
                return reject("Invalid typed map key layout");
        }
        const bool numberLoad = op.op == NOP_LIST_NUMBER_LOAD || op.op == NOP_MAP_INT_NUMBER_LOAD || op.op == NOP_MAP_STR_NUMBER_LOAD;
        if (op.op == NOP_I64_ARITH || op.op == NOP_F64_ARITH || numberLoad)
        {
            const bool floating = numberLoad ? OperationSubCode(op.Code()) == 1 : op.op == NOP_F64_ARITH;
            if (!matches(op.n1, (op.argFlag & L1) != 0, floating ? VAR_FLOAT : VAR_INT))
                return reject("Invalid fixed storage destination");
        }
        // 읽기의 목적지는 n1이고 쓰기의 값은 n3다. 숫자 쓰기는 새 맵 항목에도 이 타입을 사용한다.
        if (op.op == NOP_LIST_NUMBER_STORE || op.op == NOP_MAP_INT_NUMBER_STORE || op.op == NOP_MAP_STR_NUMBER_STORE)
        {
            const VAR_TYPE owner = op.op == NOP_LIST_NUMBER_STORE ? VAR_LIST : VAR_MAP;
            const VAR_TYPE key = op.op == NOP_MAP_STR_NUMBER_STORE ? VAR_STRING : VAR_INT;
            const VAR_TYPE value = OperationSubCode(op.Code()) == 1 ? VAR_FLOAT : VAR_INT;
            if (!matches(op.n1, (op.argFlag & L1) != 0, owner) || !matches(op.n2, (op.argFlag & L2) != 0, key) ||
                !matches(op.n3, (op.argFlag & L3) != 0, value))
                return reject("Invalid numeric collection store operands");
        }
        // 같은 기본 명령 안에서 세부 연산만 바뀌어도 슬롯의 저장 타입이 맞아야 한다.
        if (op.op == NOP_CLT_ALLOC && !matches(op.n1, (op.argFlag & L1) != 0, op.Code() == OP_TABLE_ALLOC ? VAR_MAP : VAR_LIST))
            return reject("Invalid collection allocation destination");
        if (IsVectorOperation(op.op) && !VisitVectorSlots(op, matches))
            return reject("Invalid vector operands");
        if (IsCellOperation(op.op))
        {
            const int cell = op.op == NOP_CELL_NEW ? 0 : op.op == NOP_CELL_GET ? 1 : 2;
            if (!matches(values[cell], (op.argFlag & flags[cell]) != 0, VAR_LIST))
                return reject("Invalid cell operand");
        }
        const bool arrayRead = op.op >= NOP_ARRAY_BOOL_GET && op.op <= NOP_ARRAY_F32_GET;
        if (op.op == NOP_ARRAY_NEW || arrayRead || op.op == NOP_ARRAY_SET)
        {
            // 슬롯 폭이 같아도 배열 원소형은 일치해야 한다(Vector4와 Quaternion, int와 int32 등).
            const auto format = static_cast<NeoArrayElementType>(arrayRead ?
                op.op - NOP_ARRAY_BOOL_GET : OperationSubCode(op.Code()));
            const bool local = op.op == NOP_ARRAY_SET || (op.argFlag & (arrayRead ? L2 : L1)) != 0;
            const short slot = arrayRead ? op.n2 : op.op == NOP_ARRAY_NEW ? op.n1 : static_cast<short>(op.n2 + 1);
            const SlotLayout* owner = FindSlotLayout(local ? fun._storage : globalStorage, LogicalSlot(slot, local));
            const auto layout = collectionLayouts.find(owner ? owner->typeId : 0u);
            if (layout == collectionLayouts.end() || !layout->second.isArray || layout->second.arrayElement != format)
                return reject("Invalid array storage layout");
            const VAR_TYPE element = ArrayValueType(format);
            if (element == VAR_NONE) return reject("Invalid array element type");
            if (arrayRead)
            {
                if (!matches(op.n1, (op.argFlag & L1) != 0, element) ||
                    !matches(op.n2, (op.argFlag & L2) != 0, VAR_ARRAY) ||
                    !matches(op.n3, (op.argFlag & L3) != 0, VAR_INT))
                    return reject("Invalid array read operands");
            }
            else if (op.op == NOP_ARRAY_NEW)
            {
                if (!matches(op.n1, (op.argFlag & L1) != 0, VAR_ARRAY) ||
                    !matches(op.n2, (op.argFlag & L2) != 0, VAR_INT) ||
                    !matches(op.n3, (op.argFlag & L3) != 0, element))
                    return reject("Invalid array creation operands");
            }
            else if (!matches(op.n1, (op.argFlag & L1) != 0, element) || !matches(op.n2, true, element) ||
                !matches(op.n2 + 1, true, VAR_ARRAY) || !matches(op.n2 + 2, true, VAR_INT))
                return reject("Invalid array write operands");
        }
        if (rowOp && !ValidRowOperands(*this, fun, i, prepared, nextRowCall)) return reject("Invalid scalar row operands");
        // 호출자는 MOV로 소유권을 가져오거나 RETURN으로 결과를 바로 전달한다.
        // 두 명령 사이에 중단된 경우에도 창의 반환값과 Out 인자는 여전히 살아 있다.
        const bool forward = op.op == NOP_RETURN && !noResult && (op.argFlag & L1) && op.n1 >= fun._localAddCount;
        const bool take = fixedCopy && (op.argFlag & L2) && op.n2 >= fun._localAddCount;
        if (forward || take)
        {
            const StoragePolicy policy = forward ? fun.resultPolicy : static_cast<StoragePolicy>(op.argFlag & NEOS_OP_SUB_MASK);
            if (PolicyOwns(policy))
            {
                const int source = (forward ? op.n1 : op.n2) - fun._localAddCount;
                if (!completed || source >= static_cast<int>(completed->policies.size()) ||
                    completed->policies[source] != static_cast<u8>(policy))
                    return reject("Invalid call window transfer");
                if (take) code[i].argFlag |= NEOS_OP_MODIFIER;
                if (pendingWindows.empty() || pendingWindows.back().first != afterCall)
                    pendingWindows.push_back({afterCall, static_cast<int>(i), completed});
                else pendingWindows.back().last = static_cast<int>(i);
            }
        }
        // 인자 삼항식의 JMP는 같은 호출 창 안에서 합류한다. 다음 인자도 준비된 타입을 사용한다.
        if (argumentCount >= 0 || (terminal && !jump))
        {
            completed = prepared;
            afterCall = static_cast<int>(i + 1);
            prepared = nullptr;
        }
        if (op.op == NOP_ROW_LIST && !ValidRowListOperands(*this, fun, op)) return reject("Invalid row list operands");
        if (op.op == NOP_ROW_LIST)
        {
            RowListAccess& access = rowListAccesses[op.n3];
            if (!relocate(patches.tables, access.row, (access.flags & ROW_LIST_ROW_LOCAL) != 0, false) ||
                !relocate(patches.tables, access.item, (access.flags & ROW_LIST_ITEM_LOCAL) != 0, false))
                return reject("Invalid row cell");
        }
        // 고정 숫자 슬롯에 다른 타입을 쓰는 이미지는 실행 전에 거부한다.
        if (fixedCopy || checkedCode == NOP_LOADK)
        {
            // 기존 이미지의 벡터 이동 표시는 두 슬롯 복사로 처리한다.
            const StoragePolicy policy = static_cast<StoragePolicy>(op.argFlag & NEOS_OP_SUB_MASK);
            if (fixedCopy && (op.argFlag & NEOS_OP_MODIFIER) && policy != StoragePolicy::Vec && !PolicyOwns(policy))
                return reject("Invalid ownership transfer copy");
            const SlotKind target = FindSlotKind((op.argFlag & L1) ? fun._storage : globalStorage, LogicalSlot(op.n1, (op.argFlag & L1) != 0));
            if (target >= SlotKind::Int && target <= SlotKind::Bool)
            {
                const bool local = checkedCode == NOP_MOV && (op.argFlag & L2);
                const int source = checkedCode == NOP_LOADK ? op.n23 : LogicalSlot(op.n2, local);
                if (!local && source >= 0)
                {
                    const VAR_TYPE type = staticValues[source]._type;
                    if ((target == SlotKind::Int && type != VAR_INT) ||
                        (target == SlotKind::Float && type != VAR_FLOAT) ||
                        (target == SlotKind::Bool && type != VAR_BOOL))
                        return reject("Incompatible fixed storage write");
                }
                else
                {
                    const SlotKind from = FindSlotKind(local ? fun._storage : globalStorage, source);
                    if (from != SlotKind::Boxed && from != target)
                        return reject("Incompatible fixed storage copy");
                }
            }
        }
        auto validJump = [&](int offset) {
            const int64_t target = (int64_t)i + 1 + offset;
            return target >= fun._entryOp && target < fun._endOp;
        };
        if (jump && !validJump(op.n1)) return reject("Invalid branch target");
        if (op.Code() == NOP_SWITCH)
        {
            const size_t tableIndex = (u16)op.n1;
            if (tableIndex >= switchTables.size()) return reject("Invalid switch table reference");
            const auto& table = switchTables[tableIndex];
            if (!validJump(table.defaultOffset)) return reject("Invalid switch default target");
            for (const auto& entry : table.entries)
                if (!validJump(entry.jumpOffset)) return reject("Invalid switch case target");
        }
        if (!terminal && i + 1 == fun._endOp)
            return reject("Instruction falls through function boundary");
    }
    return true;
}

bool CNeoVMProgram::VerifyCode(const std::vector<std::vector<u8>>& policies, std::string* err)
{
    Relocations patches;
    for (int id : functionOrder)
    {
        const auto& fun = functions[id];
        if (!VerifyFunction(fun, policies[id], patches, err) || !PatchNativeCalls(fun, err)) return false;
        PatchStorageOps(fun);
        // 비교식 정규화가 피연산자를 바꾸기 전에 원래 필드에 실제 위치를 반영한다.
        Relocations::Apply(patches.instructions);
    }
    Relocations::Apply(patches.tables);
    for (SFunctionTable& fun : functions)
    {
        int outgoing = fun._stackSlotCount - fun._localAddCount;
        for (const CallStoragePlan& plan : fun._calls) outgoing = (std::max)(outgoing, plan.cells.Size());
        fun._stackSlotCount = fun.frameCells + outgoing;
    }
    for (std::size_t index = 0; index < recordBindings.size(); ++index)
    {
        RecordBinding& binding = recordBindings[index];
        SVMOperation& op = code[binding.pc];
        binding.key = op.n2;
        binding.target = op.n3;
        op.n23 = static_cast<int>(index);
    }
    return PatchLocalOps(err);
}

// 내장 API 호출을 연결한다. 이미지에는 본체 번호 대신 연결 이름(소유자.이름) 상수가 남아 있으므로 등록부에서 번호를
// 한 번 찾아 명령에 적는다. 실행 중에는 이름을 다시 보지 않는다.
//   NATIVECALL n1=이름 상수          → NATIVECALL n1=번호      (함수형: math.sin, print …)
//   PTRCALL  n2=이름 상수('.' 포함)  → APICALL    n2=번호      (메서드형: map.contains …)
// 등록부에 없는 이름은 다른 버전의 등록부로 만든 이미지이므로 로드를 거부한다.
bool CNeoVMProgram::PatchNativeCalls(const SFunctionTable& fun, std::string* err)
{
	const int staticCount = (int)staticValues.size();
	auto linkName = [&](short operand) -> const std::string*
	{
        const int slot = LogicalSlot(operand);
		if (slot < 0 || slot >= staticCount) return nullptr;
		const SStaticConst& sc = staticValues[slot];
		return sc._type == VAR_STRING ? &sc._str : nullptr;
	};
	auto reject = [&](const std::string& name)
	{
		if (err) *err = "unknown built-in API '" + name + "'; rebuild the program image for this runtime";
		return false;
	};
	for (int i = fun._entryOp; i < fun._endOp; ++i)
	{
		SVMOperation& op = code[i];
		if (op.Code() == NOP_NATIVECALL)
		{
			const std::string* name = linkName(op.n1);
			if (name == nullptr)
			{
				if (err) *err = "native call without a built-in API name";
				return false;
			}
			const int index = CNeoVM::FindApiIndex(*name);
			if (index < 0 || index > SHRT_MAX) return reject(*name);
			op.SetCode(OP_NATIVECALL_LINKED);
			op.n1 = (short)index;
		}
		else if (op.Code() == NOP_PTRCALL)
		{
			// 함수값 호출(n2 = -1)과 호스트 객체의 호출(연결 이름이 아닌 멤버)은 그대로 둔다.
			const std::string* name = (op.argFlag & NEOS_ARG_N2_LOCAL) ? nullptr : linkName(op.n2);
			if (name == nullptr || name->find('.') == std::string::npos) continue;
			const int index = CNeoVM::FindApiIndex(*name);
			if (index < 0 || index > SHRT_MAX) return reject(*name);
			op.SetCode(NOP_APICALL);
			op.n2 = (short)index;
			if (NeoCore::CoreApi()[index].Is(NeoCore::ApiLeaf)) op.argFlag |= NEOS_OP_API_LEAF;
		}
	}
	return true;
}

// 타입 정보와 호출 계획의 슬롯 번호가 명령과 일치할 때 저장 형식에 따른 치환을 끝낸다.
static ReceiverPath ReceiverFor(VAR_TYPE type)
{
    switch (type)
    {
    case VAR_INT: return ReceiverPath::Integer;
    case VAR_FLOAT: return ReceiverPath::Real;
    case VAR_BOOL: return ReceiverPath::Boolean;
    case VAR_VEC: return ReceiverPath::XY;
    case VAR_VEC3: return ReceiverPath::XYZ;
    case VAR_VEC4: return ReceiverPath::XYZW;
    case VAR_STRING: return ReceiverPath::Text;
    case VAR_FP_NATIVE: return ReceiverPath::Native;
    case VAR_ARRAY: return ReceiverPath::Array;
    case VAR_MAP: return ReceiverPath::Map;
    case VAR_LIST: return ReceiverPath::List;
    case VAR_SET: return ReceiverPath::Set;
    case VAR_COROUTINE: return ReceiverPath::Coroutine;
    case VAR_ASYNC: return ReceiverPath::Async;
    default: return ReceiverPath::Id;
    }
}

static EqualityPath EqualityFor(VAR_TYPE a, VAR_TYPE b)
{
    if (a == VAR_NONE || b == VAR_NONE) return EqualityPath::Bits;
    if (a == VAR_INT && b == VAR_FLOAT) return EqualityPath::IntFloat;
    if (a == VAR_FLOAT && b == VAR_INT) return EqualityPath::FloatInt;
    if (a != b) return EqualityPath::Bits;
    switch (a)
    {
    case VAR_BOOL: return EqualityPath::Bool;
    case VAR_FLOAT: return EqualityPath::Real;
    case VAR_VEC: return EqualityPath::XY;
    case VAR_VEC3: return EqualityPath::XYZ;
    case VAR_VEC4: return EqualityPath::XYZW;
    case VAR_STRING: return EqualityPath::Text;
    case VAR_FP_NATIVE: return EqualityPath::Native;
    default: return EqualityPath::Bits;
    }
}

void CNeoVMProgram::PatchStorageOps(const SFunctionTable& fun)
{
    const u8 L1 = NEOS_ARG_N1_LOCAL, L2 = NEOS_ARG_N2_LOCAL, L3 = NEOS_ARG_N3_LOCAL;
    auto SlotTypeOf = [&](short slot, bool local) -> VAR_TYPE
    {
        return local ? fun.Declaration(slot) : GlobalDeclaration(LogicalSlot(slot));
    };
    // VerifyCode와 같이 준비 명령부터 그 창을 쓰는 호출까지 이어지는 계획이다.
    const CallStoragePlan* prepared = nullptr;
	for (int i = fun._entryOp; i < fun._endOp; ++i)
	{
		SVMOperation& op = code[i];
		const u8 f = op.argFlag;
        const CallStoragePlan* const callPlan = prepared;
        if (op.op == NOP_PREPARE_CALL) prepared = &fun._calls[op.TableIndex()];
        else if (op.op == NOP_CALL || op.op == NOP_PTRCALL || op.op == NOP_NATIVECALL || op.op == NOP_APICALL) prepared = nullptr;
        // 인자 전체가 단순 복사이면 호출 창을 채우는 연속 명령을 한 번에 처리할 수 있다.
        // 원본은 호출 창 밖에 있고, 각 목적지는 한 번만 쓴다. 원래 명령은 그대로 남겨 둔다.
        if (op.op == NOP_PREPARE_CALL && !IsDebugInfo())
        {
            const CallStoragePlan& plan = fun._calls[op.TableIndex()];
            const int count = static_cast<int>(plan.types.size()) - 1;
            // 이미지 검증에서 0으로 확인한 n2와 n3에 복사 수와 벡터 비트를 넣는다.
            if (count < 1 || count > 15 || count >= fun._endOp - i) continue;
            int vectors = 0;
            int k = 1;
            for (; k <= count; ++k)
            {
                const SVMOperation& move = code[i + k];
                if (move.op != NOP_MOV ||
                    (move.argFlag & (L1 | NEOS_OP_MODIFIER)) != L1 || move.n1 != fun._localAddCount + k ||
                    ((move.argFlag & L2) && move.n2 >= fun._localAddCount) ||
                    (move.argFlag & NEOS_OP_SUB_MASK) != plan.policies[k]) break;
                const StoragePolicy policy = static_cast<StoragePolicy>(plan.policies[k]);
                if (policy == StoragePolicy::Vec) vectors |= 1 << (k - 1);
                else if (policy != StoragePolicy::Payload) break;
            }
            if (k > count)
            {
                op.n2 = static_cast<short>(count);
                op.n3 = static_cast<short>(vectors);

                // 연속 복사 직후의 순수 수학 호출은 원본 슬롯에서 바로 읽는다.
                // 15개 이하 인자의 벡터 비트는 항상 음수가 아니므로 -1과 겹치지 않는다.
                const int next = i + count + 1;
                if (next >= fun._endOp) continue;
                const SVMOperation& call = code[next];
                if (call.Code() != OP_NATIVECALL_LINKED || call.n2 != count ||
                    (call.argFlag & NEOS_OP_CALL_NORESULT) || ((call.argFlag & L3) && call.n3 >= fun._localAddCount) ||
                    !CNeoVM::CanBorrowMathArgs(call.n1, plan) ||
                    SlotTypeOf(call.n3, (call.argFlag & L3) != 0) != plan.types[0]) continue;
                for (k = 1; k <= count; ++k)
                {
                    const SVMOperation& move = code[i + k];
                    if (SlotTypeOf(move.n2, (move.argFlag & L2) != 0) != plan.types[k]) break;
                }
                if (k > count) op.n3 = -1;
            }
            continue;
        }

        if (op.op == NOP_CLT_ALLOC)
        {
            // 검증된 크기는 계획에 보존한다. 음수는 실행 중에만 쓰는 계획 번호다.
            const auto& storage = (f & L1) ? fun._storage : globalStorage;
            const SlotLayout* slot = FindSlotLayout(storage, LogicalSlot(op.n1, (f & L1) != 0));
            const u32 id = slot ? slot->typeId : 0u;
            const auto it = collectionLayouts.find(id);
            const CollectionLayout* layout = it == collectionLayouts.end() ? nullptr : &it->second;
            if (layout && (op.Code() == OP_TABLE_ALLOC ? !layout->map.Fixed() :
                layout->list.role == ListRole::Unbound || (layout->list.record &&
                static_cast<size_t>(op.n23) != layout->list.record->fields.size()))) layout = nullptr;
            allocations.push_back({op.n23, id, layout});
            op.n23 = ~static_cast<int>(allocations.size() - 1);
            continue;
        }
        if (op.op == NOP_COMPARE || op.op == NOP_JMP_COMPARE)
        {
            const ComparisonOp compare = static_cast<ComparisonOp>(f & NEOS_OP_SUB_MASK);
            const VAR_TYPE a = SlotTypeOf(op.n2, (f & L2) != 0);
            const VAR_TYPE b = SlotTypeOf(op.n3, (f & L3) != 0);
            if (a == b && (a == VAR_INT || a == VAR_FLOAT))
            {
                op.SetCode(MakeOperation(op.op == NOP_COMPARE ? NOP_NUM_COMPARE : NOP_JMP_NUM_COMPARE,
                    static_cast<unsigned>(compare) | (a == VAR_FLOAT ? NUM_COMPARE_FLOAT : 0)));
            }
            else if (compare == ComparisonOp::Equal || compare == ComparisonOp::NotEqual)
            {
                const auto path = EqualityFor(a, b);
                op.SetCode(MakeOperation(op.op, static_cast<unsigned>(path)));
                if (compare == ComparisonOp::NotEqual) op.argFlag |= NEOS_OP_COMPARE_INVERT;
            }
            continue;
        }
        if (op.op == NOP_APICALL)
        {
            ReceiverPath path = ReceiverFor(SlotTypeOf(op.n1, (f & L1) != 0));
            if (path == ReceiverPath::Set && op.n3 == 1 && std::strcmp(CNeoVM::ApiName(op.n2), "set.contains") == 0)
            {
                // 결과와 키의 저장 타입은 실행할 때마다 보지 않고 여기서 한 번 확인한다.
                const SlotLayout* slot = FindSlotLayout((f & L1) ? fun._storage : globalStorage, LogicalSlot(op.n1, (f & L1) != 0));
                const auto layout = collectionLayouts.find(slot ? slot->typeId : 0u);
                if (layout != collectionLayouts.end() && callPlan && callPlan->types.size() == 2 &&
                    callPlan->types[0] == VAR_BOOL && callPlan->types[1] == layout->second.setElement)
                    path = ReceiverPath::SetContains;
            }
            op.SetCode(MakeOperation(op.op, static_cast<unsigned>(path)));
            continue;
        }
        if (IsCellOperation(op.op))
        {
            const VAR_TYPE value = op.op == NOP_CELL_NEW ? SlotTypeOf(op.n2, (f & L2) != 0)
                : SlotTypeOf(op.n1, (f & L1) != 0);
            if (op.op == NOP_CELL_NEW) op.n3 = static_cast<short>(value);
            op.SetCode(MakeOperation(op.op, static_cast<unsigned>(PolicyOfType(value))));
            continue;
        }
        if (op.op == NOP_TOINT || op.op == NOP_TOFLOAT || op.op == NOP_SLEEP || op.op == NOP_SWITCH ||
            op.op == NOP_TOSTRING)
        {
            const VAR_TYPE source = SlotTypeOf(op.n2, (f & L2) != 0);
            if (op.op == NOP_SWITCH)
                op.SetCode(MakeOperation(op.op, static_cast<unsigned>(source == VAR_INT ? SwitchPath::Integer :
                    source == VAR_STRING ? SwitchPath::Text : SwitchPath::Other)));
            else
                op.SetCode(MakeOperation(op.op, static_cast<unsigned>(source == VAR_INT ? ConvertPath::Integer :
                    source == VAR_FLOAT ? ConvertPath::Real : source == VAR_BOOL ? ConvertPath::Boolean : ConvertPath::Text)));
            continue;
        }
        if (op.op == NOP_STR_ADD)
        {
            const VAR_TYPE a = SlotTypeOf(op.n2, (f & L2) != 0);
            const VAR_TYPE b = SlotTypeOf(op.n3, (f & L3) != 0);
            const bool prepend = a != VAR_STRING;
            const VAR_TYPE other = prepend ? a : b;
            const auto path = other == VAR_INT ? (prepend ? ConcatPath::PrependInt : ConcatPath::AppendInt) :
                other == VAR_FLOAT ? (prepend ? ConcatPath::PrependReal : ConcatPath::AppendReal) :
                other == VAR_BOOL ? (prepend ? ConcatPath::PrependBool : ConcatPath::AppendBool) : ConcatPath::Strings;
            op.SetCode(MakeOperation(op.op, static_cast<unsigned>(path)));
            continue;
        }
        if (op.op == NOP_CLT_READ || op.op == NOP_CLT_MOV)
        {
            const VAR_TYPE owner = SlotTypeOf(op.n1, (f & L1) != 0);
            AccessPath path = AccessPath::List;
            if (owner == VAR_LIST)
            {
                const auto& storage = (f & L1) ? fun._storage : globalStorage;
                const SlotLayout* slot = FindSlotLayout(storage, LogicalSlot(op.n1, (f & L1) != 0));
                const auto it = collectionLayouts.find(slot ? slot->typeId : 0u);
                if (it != collectionLayouts.end())
                {
                    const ListLayout& layout = it->second.list;
                    if (layout.role == ListRole::Sequence)
                    {
                        path = layout.elementPolicy == StoragePolicy::Payload ? AccessPath::Sequence :
                            layout.elementPolicy == StoragePolicy::Vec ? AccessPath::SequenceWide : AccessPath::SequenceOwned;
                    }
                    // 상수 필드는 원래 키를 보관하고 실제 슬롯과 소유 정책을 한 번만 연결한다.
                    else if (layout.record && !(f & L2) &&
                        static_cast<size_t>(LogicalSlot(op.n2)) < staticValues.size() && staticValues[LogicalSlot(op.n2)]._type == VAR_INT)
                    {
                        const NS_UINT index = static_cast<NS_UINT>(staticValues[LogicalSlot(op.n2)]._int);
                        const auto& record = *layout.record;
                        if (index < record.fields.size())
                        {
                            const auto offset = layout.direct ? static_cast<int>(index) : record.offsets[index];
                            if (offset <= USHRT_MAX)
                            {
                                const auto type = record.fields[index];
                                recordBindings.push_back({i, op.n2, op.n3, type, PolicyOfType(type), static_cast<u16>(offset)});
                                path = AccessPath::Record;
                            }
                        }
                    }
                }
            }
            else if (owner == VAR_MAP) path = AccessPath::Map;
            else if (owner == VAR_ARRAY) path = AccessPath::Array;
            else if (owner >= VAR_VEC && owner <= VAR_VEC4)
            {
                const bool integer = op.op == NOP_CLT_MOV && SlotTypeOf(op.n3, (f & L3) != 0) == VAR_INT;
                path = static_cast<AccessPath>(static_cast<unsigned>(integer ? AccessPath::XYInt : AccessPath::XY) + owner - VAR_VEC);
            }
            op.SetCode(MakeOperation(op.op, static_cast<unsigned>(path)));
            continue;
        }
		if (op.op == NOP_JMP_RANGE)
		{
			if ((size_t)(u16)op.n3 >= rangeJumps.size()) continue;
			ProgramRangeJump& range = rangeJumps[(u16)op.n3];
			const bool inside = op.Code() == OP_JMP_RANGE_INSIDE;
			// 검사값과 두 경계가 모두 int이거나 모두 float이면 뷰와 타입 검사 없이 payload만 비교하는
			// 런타임 opcode로 바꾼다. 섞인 타입도 각 피연산자의 표현을 범위 플래그에 기록한다.
			const VAR_TYPE test = SlotTypeOf(op.n2, (f & L2) != 0);
			const VAR_TYPE lower = SlotTypeOf(range.lower, (range.flags & NEOS_RANGE_LOWER_LOCAL) != 0);
			const VAR_TYPE upper = SlotTypeOf(range.upper, (range.flags & NEOS_RANGE_UPPER_LOCAL) != 0);
			if (test == VAR_INT && lower == VAR_INT && upper == VAR_INT)
			{
				op.SetCode(inside ? NOP_RT_JMP_I64_RANGE_INSIDE : NOP_RT_JMP_I64_RANGE_OUTSIDE);
			}
			else if (test == VAR_FLOAT && lower == VAR_FLOAT && upper == VAR_FLOAT)
			{
				op.SetCode(inside ? NOP_RT_JMP_F64_RANGE_INSIDE : NOP_RT_JMP_F64_RANGE_OUTSIDE);
			}
            else
            {
                // 혼합 숫자 비교의 각 피연산자를 실수로 읽을지 정한다. 세 비트가 모두 0이면 문자열이다.
                range.flags |= (test == VAR_FLOAT ? NEOS_RANGE_TEST_FLOAT : 0) |
                    (lower == VAR_FLOAT ? NEOS_RANGE_LOWER_FLOAT : 0) | (upper == VAR_FLOAT ? NEOS_RANGE_UPPER_FLOAT : 0);
            }
			continue;
		}
    }
}

// 단순 복사로 확인된 인자 중 연속된 지역 슬롯을 한 번에 복사한다. 뒤에는 한 칸짜리 지역값만 허용한다.
static void GroupLocalArguments(SVMOperation& prepare, const SVMOperation* copies)
{
	const int count = prepare.n2;
	// PatchStorageOps가 연속 MOV를 확인했고 이제 피연산자는 실제 슬롯 번호다.
	if (count < 2 || prepare.n3 < 0) return;
	assert(count <= NEOS_OP_SUB_MASK && prepare.argFlag == 0);
	int prefix = 0;
	int cells = 0;
	for (int i = 0; i < count; ++i)
	{
		const SVMOperation& move = copies[i];
		if (!(move.argFlag & NEOS_ARG_N2_LOCAL)) return;
		const int width = 1 + ((prepare.n3 >> i) & 1);
		if (prefix == i && move.n2 == copies[0].n2 + cells)
		{
			++prefix;
			cells += width;
		}
		else if (width != 1) return;
	}
	if (prefix < 2 || copies[0].n2 + cells > copies[0].n1) return;
	// 위치 비트가 없는 PREPARE_CALL에만 쓴다. 복사 수(n2)는 그대로 두고
	// 하위 네 비트에 연속 인자 수, 기존 벡터 마스크(n3)에 그 구간의 실제 슬롯 수를 기록한다.
	prepare.argFlag = static_cast<u8>(prefix);
	prepare.n3 = static_cast<short>(cells);
}

// 두 곱으로 시작하는 내적 형태를 확인한다. 첫 두 명령과 소속 함수는 쌍 규칙에서 검사했다.
// 각 결과를 원래 순서로 기록하므로 중간 슬롯을 재사용하거나 다른 피연산자가 읽어도 안전하다.
static bool CanGroupDot3(const SVMOperation* p, int remaining)
{
	if (remaining < 5) return false;
	if (p[2].op != NOP_RT_F64_ADD || p[3].op != NOP_RT_F64_MUL || p[4].op != NOP_RT_F64_ADD) return false;

	// 세 곱은 우변의 기준 주소를 공유한다. 나머지 슬롯은 모두 지역이어야 한다.
	const u8 local = NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL;
	const u8 mul = p[0].argFlag & local;
	return (mul | NEOS_ARG_N3_LOCAL) == local &&
		(p[1].argFlag & local) == mul && (p[2].argFlag & local) == local &&
		(p[3].argFlag & local) == mul && (p[4].argFlag & local) == local;
}

// 인자 평가가 끝난 호출 창을 그대로 쓴다. 원본과 복사본의 명령 수가 같아 앞쪽으로
// 진행하는 분기의 상대 거리는 바뀌지 않는다. 중단·재진입·참조 정리가 필요한 명령은 제외한다.
bool CNeoVMProgram::PrepareInlineBody(int base, const SVMOperation& call,
    SVMOperation (&body)[SVMOperation::MaxInlineBody], bool jit, int* nested, int prefix, int tests) const
{
    const auto& fun = functions[call.n23];
    const int length = fun._endOp - fun._entryOp;
    // 앞쪽 조건들은 JIT가 별도로 검증한다. 나머지 분기는 선택한 반환 구간 안에서 끝나야 한다.
    if (prefix && (!jit || nested || tests < 1 || tests >= prefix || prefix >= length)) return false;
    const int count = prefix ? prefix : length;
    if (count < 1 || count > (jit ? SVMOperation::MaxInlineBody : SVMOperation::MaxSharedInlineBody)) return false;
    if (nested) *nested = -1;
    const auto last = code[fun._entryOp + count - 1].op;
    if (call.n1 >= base ||
        fun.resultPolicy != StoragePolicy::Payload || !fun._captures.empty() ||
        !fun.ownedCells.empty() || (!prefix && !fun._calls.empty()) || fun.frameCells != fun._localAddCount ||
        (!nested && !prefix && fun._stackSlotCount != fun.frameCells) || base > SHRT_MAX - fun._stackSlotCount ||
        (last != NOP_RETURN_L && !(jit && last == NOP_RETURN))) return false;

    for (int i = prefix ? tests : 0; i < count; ++i)
    {
        SVMOperation& op = body[i];
        op = code[fun._entryOp + i];
        // 중첩 호출은 한 곳만 허용한다. 내부 함수는 별도로 검증하고 원래 함수 번호를 유지한다.
        if (jit && nested && op.op == NOP_CALL_L)
        {
            if (*nested >= 0 || op.n1 >= fun.frameCells) return false;
            *nested = i;
            op.n1 = static_cast<short>(base + op.n1);
            continue;
        }
        if (op.op == NOP_RETURN_L || (jit && op.op == NOP_RETURN))
        {
            if (!(op.n3 & RETURN_PAYLOAD_FRAME)) return false;
            if (op.op == NOP_RETURN_L) op.n1 = static_cast<short>(base + op.n1);
            // 상수와 전역 슬롯은 호출자의 프레임 기준으로 옮기지 않는다.
            else if (op.argFlag & (NEOS_ARG_N1_LOCAL | NEOS_OP_CALL_NORESULT)) return false;
            continue;
        }

        const eNOperation first = PairFirstRuntimeOpcode(op);
        SVMOperation normalized = op;
        if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(normalized)) return false;
        bool branch = false;
        unsigned slots = 3;
        switch (normalized.op)
        {
        case NOP_MOV:
            // 마지막 전역 저장 직후 같은 지역 숫자를 반환하면 저장 뒤 재실행할 경로가 없다.
            // 검증된 전역 목적지는 그대로 두고 호출 창 안의 원본만 옮긴다.
            if (jit && !prefix && i == count - 2 && last == NOP_RETURN_L &&
                op.argFlag == (NEOS_ARG_N2_LOCAL | static_cast<unsigned>(StoragePolicy::Payload)) &&
                (fun._resultType == VAR_INT || fun._resultType == VAR_FLOAT) &&
                op.n2 == code[fun._endOp - 1].n1)
            {
                op.n2 = static_cast<short>(base + op.n2);
                continue;
            }
            if (first == NOP_RT_MOVI_L || first == NOP_RT_MOVF_L) slots = 1;
            else if (first != NOP_RT_MOV_PAYLOAD_L && first != NOP_RT_MOV_PAYLOAD_GL) return false;
            break;
        case NOP_LOG_NOT: break;
        case NOP_JMP: slots = 0; branch = true; break;
        case NOP_JMP_FALSE:
        case NOP_JMP_TRUE: slots = 2; branch = true; break;
        case NOP_I64_ARITH:
        case NOP_F64_ARITH:
        case NOP_NUM_CONVERT:
        case NOP_NUM_COMPARE:
        case NOP_JMP_NUM_COMPARE:
        {
            const auto* typed = GetTypedOpInfo(normalized.Code());
            if (!typed) return false;
            slots = IsArithmeticUpdate(normalized) ? 3 : typed->slots;
            branch = typed->jump;
            break;
        }
        case NOP_ARRAY_BOOL_GET:
        case NOP_ARRAY_I64_GET:
        case NOP_ARRAY_F64_GET: slots = 7; break;
        case NOP_ROW_LOAD:
        case NOP_ROW_BOOL:
            if (!jit || (normalized.op == NOP_ROW_BOOL && (normalized.argFlag & ROW_BOOL_STORE))) return false;
            // 행의 n3은 항상 지역 색인이다. 일반 위치 비트와 겹치는 필드 번호를 보존한다.
            op.n3 = static_cast<short>(base + op.n3);
            slots = 3;
            break;
        case NOP_LIST_NUMBER_LOAD:
        case NOP_LIST_BOOL_LOAD: slots = 7; break;
        default: return false;
        }

        if (branch)
        {
            if (op.n1 < 0 || i + 1 + op.n1 >= count) return false;
        }
        else
        {
            if (!(op.argFlag & NEOS_ARG_N1_LOCAL)) return false;
            op.n1 = static_cast<short>(base + op.n1);
        }
        if ((slots & 2) && (op.argFlag & NEOS_ARG_N2_LOCAL)) op.n2 = static_cast<short>(base + op.n2);
        if ((slots & 4) && !IsImmediateRuntimeOp(first) && (op.argFlag & NEOS_ARG_N3_LOCAL))
            op.n3 = static_cast<short>(base + op.n3);
    }
    return true;
}

static bool ExpandScalarCall(CNeoVMProgram& program, const SFunctionTable& caller, int pc)
{
    SVMOperation& call = program.code[pc];
    const auto& fun = program.functions[call.n23];
    const int count = fun._endOp - fun._entryOp;
    // 호출자별 확장량은 CALL_L의 6비트 안에, 전체 확장량은 원본 코드 크기 안에 둔다.
    const std::size_t used = program.inlineCode.size() - caller.inlineBase;
    if (used + count > SVMOperation::MaxInlineOffset ||
        program.inlineCode.size() + count > program.code.size()) return false;
    SVMOperation body[SVMOperation::MaxInlineBody];
    if (!program.PrepareInlineBody(caller.frameCells, call, body, false)) return false;
    program.inlineCode.insert(program.inlineCode.end(), body, body + count);
    call.SetInlineOffset(static_cast<unsigned>(used) + 1);
    return true;
}

// 전용 처리가 있는 지역 명령만 치환한다. 숫자 기본 명령은 디버그 이미지에서도 반드시 펼친다.
bool CNeoVMProgram::PatchLocalOps(std::string* err)
{
	const u8 L1 = NEOS_ARG_N1_LOCAL, L2 = NEOS_ARG_N2_LOCAL, L3 = NEOS_ARG_N3_LOCAL;
	const int opCount = (int)code.size();
	int patched = 0;
	for (int i = 0; i < opCount; ++i)
	{
		SVMOperation& op = code[i];
		const u8 f = op.argFlag;
		const bool noResult = (f & NEOS_OP_CALL_NORESULT) != 0;
		OperationCode to = NOP_NONE;

		if (op.op == NOP_PREPARE_CALL && op.n2 > 0)
		{
			GroupLocalArguments(op, &code[i + 1]);
			continue;
		}

		// 지역 슬롯끼리의 payload 복사와 지역 슬롯 즉값 저장은 전용 opcode로 바꾼다. 핸들러가 정책·위치 비트를
		// 보지 않고 프레임 기준만으로 쓴다. 표기와 검증은 NormalizeRuntimeOp이 원래 MOV로 되돌린다.
		if (op.op == NOP_MOV)
		{
			const unsigned sub = f & NEOS_OP_SUB_MASK;
			if (sub == static_cast<unsigned>(StoragePolicy::Payload) && (f & (L1|L2)) == (L1|L2) && (f & NEOS_OP_MODIFIER) == 0)
			{ op.op = NOP_RT_MOV_PAYLOAD_L; ++patched; continue; }
			// 전역 변수·상수 풀 → 지역 슬롯의 payload 복사(전역 읽기, true/false 같은 상수 적재).
			if (sub == static_cast<unsigned>(StoragePolicy::Payload) && (f & (L1|L2)) == L1 && (f & NEOS_OP_MODIFIER) == 0)
			{ op.op = NOP_RT_MOV_PAYLOAD_GL; ++patched; continue; }
			if (sub == MOV_SUB_IMMEDIATE_INT && (f & L1)) { op.op = NOP_RT_MOVI_L; ++patched; continue; }
			if (sub == MOV_SUB_IMMEDIATE_FLOAT && (f & L1)) { op.op = NOP_RT_MOVF_L; ++patched; continue; }
		}

		switch (op.Code())
		{
		case NOP_TOINT:        if ((f & (L1|L2)) == (L1|L2)) to = NOP_TOINT_L;      break;
		case NOP_CALL:         if (!noResult && (f & L1)) to = NOP_CALL_L;           break;
		case NOP_RETURN:       if (!noResult && (f & L1)) to = NOP_RETURN_L;         break;
		default:
			break;
		}

		if (to != NOP_NONE)
		{
			op.SetCode(to);
			++patched;
			continue;
		}
		// 숫자 계열은 (기본 opcode, 세부 연산, 제자리 여부)를 한 바이트 런타임 opcode로 펼친다.
		// 디스패치 루프가 switch 한 번으로 고르고, 표기는 NormalizeRuntimeOp이 되돌린다.
		if (op.op < NOP_I64_ARITH || op.op > NOP_JMP_NUM_COMPARE) continue;
		const OperationCode meaning = CanonicalComparison(op.Code());
		const eNOperation runtime = RuntimeOpcode(meaning, IsArithmeticUpdate(op));
		if (!IsRuntimeOpcode(runtime))
		{
			SetLoadError(err, "Missing runtime opcode for numeric instruction");
			return false;
		}
		if (meaning != op.Code()) TransformComparison(op);
		op.op = runtime;
		// 오른쪽이 16비트 정수 상수(정적 풀)면 n3에 값을 넣은 즉값 형식으로 바꾼다. 상수 슬롯 적재와
		// 위치 해독이 사라진다. 검증은 이 단계 전에 끝났다.
		const int constant = op.n3 + globalBias;
		if ((op.argFlag & L3) == 0 && constant >= 0 && constant < (int)staticValues.size() && staticValues[constant]._type == VAR_INT)
		{
			const NS_INT value = staticValues[constant]._int;
			const eNOperation immediate = ImmediateRuntimeOpcode(runtime, value);
			if (immediate == NOP_NONE) continue;
			op.op = immediate;
			op.n3 = static_cast<short>(runtime == NOP_RT_I64_SUB ? -value : value);
		}
	}
	// 디버그 정보가 있는 이미지는 명령마다 정지 검사를 하므로 두 명령을 한 디스패치로 묶지 않는다.
	if (!IsDebugInfo())
	{
		// 반복 점검으로 가는 점프를 한 계열로 묶는다. 원래 거리와 비교 반전 비트는 그대로 둔다.
		for (int id : functionOrder)
		{
			const auto& fun = functions[id];
			for (int i = fun._entryOp; i < fun._endOp; ++i)
			{
				SVMOperation& op = code[i];
				OperationCode jump;
				if (op.op == NOP_JMP) jump = OP_RT_JMP_TO_FOR;
				// 같은 실행 명령을 쓰는 정수 !=와 실수 >는 기존과 같은 명령 예산 단위를 유지한다.
				else if (op.op == NOP_RT_JMP_I64_EQ && OperationSubCode(op.Code()) == OperationSubCode(OP_JMP_I64_EQ))
					jump = OP_RT_JMP_I64_EQ_TO_FOR;
				else if (op.op == NOP_RT_JMP_F64_LT && OperationSubCode(op.Code()) == OperationSubCode(OP_JMP_F64_LT))
					jump = OP_RT_JMP_F64_LT_TO_FOR;
				else continue;
				const int target = i + 1 + op.n1;
				if (target < fun._entryOp || target >= fun._endOp || code[target].op != NOP_JMP_FOR) continue;
				op.SetCode(jump);
				++patched;
			}
			// 쌍과 묶음은 첫 명령만 바꾼다. 뒤의 명령이 다른 묶음을 시작하거나 별도 점프의 대상이 될 수 있다.
			// TO_FOR만 세부 연산까지 비교한다. 다른 명령의 하위 비트는 필드 번호나 이미 확정한 연산일 수 있다.
		}
		const auto groupKey = [](const SVMOperation& op) -> OperationCode {
			return op.op == NOP_RT_TO_FOR ? op.Code() : static_cast<OperationCode>(op.op);
		};
		static const struct { eNOperation first; OperationCode second, pair; } rules[] = {
#define NEOCORE_RT_PAIR_RULE(NAME, FIRST, SECOND) { FIRST, SECOND, MakeOperation(NOP_RT_PAIR, static_cast<unsigned>(PairOp::NAME)) },
			NEOCORE_RUNTIME_PAIRS(NEOCORE_RT_PAIR_RULE)
#undef NEOCORE_RT_PAIR_RULE
#define NEOCORE_RT_DIRECT_PAIR_RULE(NAME, FIRST, SECOND) { FIRST, SECOND, NOP_RT_PAIR_##NAME },
			NEOCORE_RUNTIME_ARRAY_PAIRS(NEOCORE_RT_DIRECT_PAIR_RULE)
			NEOCORE_RUNTIME_ROW_PAIRS(NEOCORE_RT_DIRECT_PAIR_RULE)
#undef NEOCORE_RT_DIRECT_PAIR_RULE
		};
		static const struct { OperationCode ops[4]; eNOperation chain; } chains[] = {
#define NEOCORE_RT_CHAIN_RULE(NAME, FIRST, SECOND, THIRD, FOURTH) { { FIRST, SECOND, THIRD, FOURTH }, NOP_RT_CHAIN_##NAME },
			NEOCORE_RUNTIME_CHAINS(NEOCORE_RT_CHAIN_RULE)
#undef NEOCORE_RT_CHAIN_RULE
		};
		for (size_t r = 0; r < sizeof(rules) / sizeof(rules[0]); ++r)
		{
			// 첫 명령이 제어를 옮기거나, 핸들러가 확인하지 않는 오류를 낼 수 있는 규칙은 쓰지 않는다(목록을 고칠 때의 안전판).
			if (IsPairFirstOpcode(rules[r].first) || IsPairGuardedFirst(rules[r].first)) continue;
			SetLoadError(err, "Invalid runtime pair rule");
			return false;
		}
		for (size_t r = 0; r < sizeof(chains) / sizeof(chains[0]); ++r)
		{
			// 묶음은 마지막을 뺀 모든 명령 뒤에 다음 명령을 이어서 실행한다.
			const int length = chains[r].ops[3] == NOP_NONE ? 3 : 4;
			for (int k = 0; k + 1 < length; ++k)
			{
				const eNOperation op = PrimaryOperation(chains[r].ops[k]);
				if (IsPairFirstOpcode(op) || IsPairGuardedFirst(op)) continue;
				SetLoadError(err, "Invalid runtime chain rule");
				return false;
			}
		}
		// 앞에서 뒤로 훑으므로 뒤의 명령은 아직 바뀌지 않은 원래 opcode다. 같은 자리에서는 묶음을 쌍보다 먼저 고른다.
		for (int id : functionOrder)
		{
			const auto& fun = functions[id];
			for (int i = fun._entryOp; i + 1 < fun._endOp; ++i)
			{
				const eNOperation first = code[i].op;
				const OperationCode second = groupKey(code[i + 1]);
				// bool 행 읽기와 쓰기는 같은 opcode다. 읽기만 쌍으로 만든다.
				if (first == NOP_ROW_BOOL && (code[i].argFlag & ROW_BOOL_STORE)) continue;
				bool grouped = false;
				for (size_t r = 0; r < sizeof(chains) / sizeof(chains[0]) && !grouped; ++r)
				{
					const int length = chains[r].ops[3] == NOP_NONE ? 3 : 4;
					if (i + length > fun._endOp) continue;
					bool match = true;
					for (int k = 0; k < length && match; ++k)
						match = groupKey(code[i + k]) == chains[r].ops[k];
					if (!match) continue;
					code[i].op = chains[r].chain;
					++patched;
					grouped = true;
				}
				for (size_t r = 0; r < sizeof(rules) / sizeof(rules[0]) && !grouped; ++r)
				{
					if (rules[r].first != first || rules[r].second != second) continue;
					if (rules[r].pair == MakeOperation(NOP_RT_PAIR, static_cast<unsigned>(PairOp::F64_DOT3)) &&
						!CanGroupDot3(&code[i], fun._endOp - i)) continue;
					if (rules[r].pair == NOP_RT_PAIR_ROW_LOAD_SAME_ROW)
					{
						// 같은 목록 슬롯과 같은 색인 슬롯을 읽을 때만 행을 재사용한다.
						// 첫 결과가 색인이나 지역 목록을 덮으면 다음 일반 쌍으로 두 번 조회한다.
						const SVMOperation& a = code[i];
						const SVMOperation& b = code[i + 1];
						if (a.n2 != b.n2 || ((a.argFlag ^ b.argFlag) & NEOS_ARG_N2_LOCAL) || a.n3 != b.n3 ||
							a.n1 == a.n3 || ((a.argFlag & NEOS_ARG_N2_LOCAL) && a.n1 == a.n2)) continue;
					}
					// 독립 쌍은 첫 명령의 하위 비트(행 필드 번호 등)를 그대로 둔다.
					if (PrimaryOperation(rules[r].pair) == NOP_RT_PAIR) code[i].SetCode(rules[r].pair);
					else code[i].op = PrimaryOperation(rules[r].pair);
					++patched;
					grouped = true;
				}
			}
		}
		// 이미 선택한 명령 묶음을 보존한다. 제어 실행은 원래 호출을 사용한다.
		for (int id : functionOrder)
		{
			auto& fun = functions[id];
			fun.inlineBase = static_cast<unsigned>(inlineCode.size());
			for (int pc = fun._entryOp; pc < fun._endOp; ++pc)
				if (code[pc].op == NOP_CALL_L && ExpandScalarCall(*this, fun, pc)) ++patched;
		}
	}
	localOpCount = patched;
	return true;
}

CNeoVMProgram* NeoVMSystem::CreateProgram(const void* pBuffer, std::size_t iSize, std::string* err)
{
	return CNeoVMProgram::Create(pBuffer, iSize, err);
}

// ---------------------------------------------------------------------------
// 어셈블리 표기 (컴파일 리스팅 / 디버거 어셈블리 뷰 공용)
//
// opcode 별 표기는 이 파일의 FormatDebugOperation 한 곳에만 있다. 심볼(오퍼랜드 이름,
// 함수 이름, 점프 라벨)은 컴파일 타임과 런타임이 서로 다른 표에서 오므로 resolver 로 받는다.
// 예전엔 이 switch 가 NeoExport.cpp 안에 있었고 std::cout 으로 직접 찍었다.
// ---------------------------------------------------------------------------

// 지역 전용 변환과 호출·복귀도 원래 명령으로 표시한다.
static OperationCode NormalizeLocalOp(OperationCode op, bool* outIsLocal)
{
	OperationCode base = op;
	switch (op)
	{
	case NOP_TOINT_L:        base = NOP_TOINT;        break;
	case NOP_CALL_L:         base = NOP_CALL;         break;
	case NOP_RETURN_L:       base = NOP_RETURN;       break;
	default: break;
	}
	if (outIsLocal != nullptr)
		*outIsLocal = (base != op);
	return base;
}

bool FormatDebugOperation(const DebugInstructionFormatContext& context, std::string& outAssembly,
	int* outByteCount)
{
	outAssembly.clear();
	if (outByteCount != nullptr)
		*outByteCount = 0;
	if (context.operation == nullptr)
		return false;

	// 원본 switch 가 v 를 쓰고 있어 이름을 유지한다(치환 실수를 줄인다).
	SVMOperation v = *context.operation;
	bool isLocalVariant = false;
	// 즉값 형식의 n3는 슬롯이 아니라 상수 값이다. 되돌리기 전에 기억해 그대로 찍는다.
	const bool immediate3 = IsImmediateRuntimeOp(PairFirstRuntimeOpcode(v));
	// 로드가 펼친 런타임 opcode는 이미지 형식으로 되돌려 같은 표기를 쓴다.
	if (!NormalizeRuntimeOp(v, context.program) && v.op == NOP_CLT_ALLOC && v.n23 < 0) return false;
	if (context.program && IsRowOperation(v.op))
	{
		const u8 mask = RowFieldMask(v.op);
		v.argFlag = static_cast<u8>((v.argFlag & ~mask) | context.program->LogicalRowField(context.opIndex, v.argFlag & mask));
	}
	v.SetCode(NormalizeLocalOp((OperationCode)v.Code(), &isLocalVariant));
	// MOV·LOADK·CLR은 하위 4비트에 정책이나 즉값 종류를 싣는다. 표기 뒤에 정책 이름을 붙인다.
	const unsigned storageSub = v.argFlag & NEOS_OP_SUB_MASK;
	const bool storageOp = v.op == NOP_MOV || v.op == NOP_LOADK || v.op == NOP_LOADG || v.op == NOP_STOREG || v.op == NOP_VAR_CLEAR;
	const bool immediateMove = IsImmediateMove(v);
	if (storageOp) v.SetCode(static_cast<OperationCode>(v.op));

	// 원본 WriteFunLog 의 지역 상수 그대로.
	const int OpFlagByteChars = 2;
	int byteCount = 0;
	bool known = true;

    const bool rowOp = IsRowOperation(v.op) || v.op == NOP_ROW_LIST;
    switch (rowOp ? static_cast<OperationCode>(v.op) : v.Code())
	{
	case NOP_MOV:
		if (storageSub == MOV_SUB_IMMEDIATE_INT)
		{
			byteCount = OpFlagByteChars + 2 * 3;
			outAssembly = FormatAsm("MOVI %s = %d", context.operand(1).c_str(), v.n23);
		}
		else if (storageSub == MOV_SUB_IMMEDIATE_FLOAT)
		{
			byteCount = OpFlagByteChars + 2 * 3;
			float value;
			std::memcpy(&value, &v.n23, sizeof(value));
			outAssembly = FormatAsm("MOVF %s = %.17g", context.operand(1).c_str(), static_cast<double>(value));
		}
		else
		{
			byteCount = OpFlagByteChars + 2 * 2;
			outAssembly = FormatAsm("MOV  %s = %s%s", context.operand(1).c_str(), context.operand(2).c_str(),
				(v.argFlag & NEOS_OP_MODIFIER) ? " (take)" : "");
		}
		break;
	case NOP_LOADK:
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("LOADK %s = K[%d]", context.operand(1).c_str(), v.n23);
		break;
    case NOP_LOADG:
    case NOP_STOREG:
        byteCount = OpFlagByteChars + 2 * 3;
        outAssembly = FormatAsm("%s %s, G[%d]", v.op == NOP_LOADG ? "LOADG" : "STOREG", context.operand(1).c_str(), v.n23);
        break;
	case NOP_LOG_NOT:
		byteCount = OpFlagByteChars + 2 * 2;
		outAssembly = FormatAsm("NOT  %s = !%s", context.operand(1).c_str(), context.operand(2).c_str());
		break;
	case NOP_VAR_CLEAR:
		byteCount = OpFlagByteChars + 2 * 1;
		outAssembly = FormatAsm("CLR  %s", context.operand(1).c_str());
		break;
	case OP_EQUAL2:	// ==
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("EQ   %s = %s == %s", context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case NOP_JMP:
		byteCount = OpFlagByteChars + 2 * 1;
		outAssembly = FormatAsm("JMP  %d%s", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str());
		break;
	case NOP_JMP_FALSE:
		byteCount = OpFlagByteChars + 2 * 2;
		outAssembly = FormatAsm("JF   %d%s %s is False", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str());
		break;
	case NOP_JMP_TRUE:
		byteCount = OpFlagByteChars + 2 * 2;
		outAssembly = FormatAsm("JT   %d%s %s is True", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str());
		break;
	case OP_JMP_EQUAL2:	// ==
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("JEQ  %d%s,  %s == %s", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case NOP_JMP_FOR:	// for
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("JFOR %d%s,  ++C[S.%d] < E[S.%d]", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), v.n2, v.n2 + 1);
		break;
	case NOP_JMP_FOREACH:	// foreach
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("JFRE %d%s,  T%s, K[S.%d], V[S.%d]", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), v.n3, v.n3+1);
		break;
	case NOP_SWITCH:
		byteCount = OpFlagByteChars + 2 * 2;
		outAssembly = FormatAsm("SWTC table[%u], key %s", (unsigned)(u16)v.n1, context.operand(2).c_str());
		break;
	case NOP_STR_ADD:	// ..
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("SADD %s = ToStr%s + ToStr%s", context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case NOP_TOSTRING:
		byteCount = OpFlagByteChars + 2 * 2;
		outAssembly = FormatAsm("ToStr %s = %s", context.operand(1).c_str(), context.operand(2).c_str());
		break;
	case NOP_TOINT:
		byteCount = OpFlagByteChars + 2 * 2;
		outAssembly = FormatAsm("ToInt %s = %s", context.operand(1).c_str(), context.operand(2).c_str());
		break;
	case NOP_TOFLOAT:
		byteCount = OpFlagByteChars + 2 * 2;
		outAssembly = FormatAsm("ToFlo %s = %s", context.operand(1).c_str(), context.operand(2).c_str());
		break;
	case NOP_SLEEP:
		byteCount = OpFlagByteChars + 2 * 2;
		outAssembly = FormatAsm("Sleep %s", context.operand(2).c_str());
		break;
	case NOP_FMOV1:
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("MOV  %s = &%s", context.operand(1).c_str(), context.functionShort(v.n23).c_str());
		break;
	case NOP_CALL:
		byteCount = OpFlagByteChars + 2 * 3;
		if (v.argFlag & NEOS_OP_CALL_NORESULT)
			outAssembly = FormatAsm("CALL %s", context.functionFull(v.n23).c_str());
		else
			outAssembly = FormatAsm("CALL %s = %s", context.operand(1).c_str(), context.functionFull(v.n23).c_str());
		break;
	case NOP_PTRCALL:
		byteCount = OpFlagByteChars + 2 * 3;
		if(v.n2 != -1)
			outAssembly = FormatAsm("PCAL %s.%s arg:%d", context.operand(1).c_str(), context.operand(2).c_str(), v.n3);
		else
			outAssembly = FormatAsm("PCAL %s arg:%d", context.operand(1).c_str(), v.n3);
		break;
	case NOP_NATIVECALL:
		if (v.argFlag & NEOS_OP_CALL_NORESULT)
		{
			byteCount = OpFlagByteChars + 2 * 2;
			outAssembly = FormatAsm("PCA2 %s arg:%d", context.operand(1).c_str(), v.n2);
		}
		else
		{
			byteCount = OpFlagByteChars + 2 * 3;
			outAssembly = FormatAsm("PCA2 %s = %s arg:%d", context.operand(3).c_str(), context.operand(1).c_str(), v.n2);
		}
		break;
	case NOP_APICALL: // 컴파일에 나오지 않는다. 로드가 PTRCALL 의 연결 이름을 내장 API 본체 번호로 바꾼 것이다.
		outAssembly = FormatAsm("ACAL %s.%s arg:%d", context.operand(1).c_str(), CNeoVM::ApiName(v.n2), v.n3);
		break;
	case NOP_RETURN:
		// NORESULT = 값 없는 'return;'. n1(반환값 슬롯)을 쓰지 않으므로 op/flag 2바이트만 덤프한다.
		if (v.argFlag & NEOS_OP_CALL_NORESULT)
		{
			byteCount = OpFlagByteChars;
			outAssembly = FormatAsm("RET");
		}
		else
		{
			byteCount = OpFlagByteChars + 2 * 1;
			outAssembly = FormatAsm("RET  %s", context.operand(1).c_str());
		}
		break;
	//case NOP_FUNEND:
	//	outAssembly = FormatAsm("- End -");
	//	break;
	case OP_TABLE_ALLOC:
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("Table Alloc %s, %d", context.operand(1).c_str(), v.n23);
		break;
	case NOP_CLT_READ:
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("READ %s = %s.%s", context.operand(3).c_str(), context.operand(1).c_str(), context.operand(2).c_str());
		break;
	case NOP_CLT_MOV:
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("MOV  %s.%s = %s", context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case NOP_YIELD:
		byteCount = OpFlagByteChars + 2 * 2;
		if(v.n1 == YILED_RETURN)
			outAssembly = FormatAsm("yield return");
		else
			{ outAssembly = FormatAsm("?? yield sub(%d)", v.n1); known = false; }
		break;
	case OP_JMP_RANGE_INSIDE:
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("JRIN %d%s,  %s in range[%u]", v.n1,
			context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), (unsigned)(u16)v.n3);
		break;
    case NOP_ROW_LOAD:
    case NOP_ROW_STORE:
        byteCount = 8;
        outAssembly = FormatAsm("%s %s, %s[S.%d].field(%d)", v.op == NOP_ROW_LOAD ? "ROW_LOAD" : "ROW_STORE",
            context.operand(1).c_str(), context.operand(2).c_str(), v.n3, v.argFlag & ROW_NUMBER_MASK);
        break;
    case NOP_ROW_UPDATE:
        byteCount = 8;
        outAssembly = FormatAsm("ROW_%s_%s %s[S.%d].field(%d), %s", (v.argFlag & ROW_UPDATE_FLOAT) ? "F64" : "I64",
            (v.argFlag & ROW_UPDATE_SUB) ? "SUB" : "ADD", context.operand(2).c_str(), v.n3, v.argFlag & ROW_UPDATE_MASK, context.operand(1).c_str());
        break;
    case NOP_ROW_BOOL:
        byteCount = 8;
        outAssembly = FormatAsm("ROW_BOOL_%s %s, %s[S.%d].field(%d)", (v.argFlag & ROW_BOOL_STORE) ? "STORE" : "LOAD",
            context.operand(1).c_str(), context.operand(2).c_str(), v.n3, v.argFlag & ROW_BOOL_MASK);
        break;
    case NOP_ROW_LIST:
    {
        const char* const names[] = { "LOAD", "STORE", "ADD", "SUB" };
        const unsigned mode = OperationSubCode(v.Code());
        byteCount = 8;
        outAssembly = FormatAsm("ROW_LIST_%s %s, %s, access[%d]", mode < 4 ? names[mode] : "?",
            context.operand(1).c_str(), context.operand(2).c_str(), v.n3);
        break;
    }
    case NOP_PREPARE_CALL:
        byteCount = OpFlagByteChars + 2;
        outAssembly = FormatAsm("PREPARE_CALL plan[%d]", v.TableIndex()); break;
	case NOP_ERROR:
		outAssembly = FormatAsm("Begin");
		break;
	case OP_LESS:		// <
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("LS   %s = %s < %s", context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_JMP_LESS:		// <
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("%s %d%s,  %s < %s", (v.argFlag & NEOS_OP_COMPARE_INVERT) ? "JLS.NOT" : "JLS", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_NATIVECALL_LINKED:
		if (v.argFlag & NEOS_OP_CALL_NORESULT)
		{
			byteCount = OpFlagByteChars + 2 * 2;
			outAssembly = FormatAsm("NCAL %s arg:%d", CNeoVM::ApiName(v.n1), v.n2);
		}
		else
		{
			byteCount = OpFlagByteChars + 2 * 3;
			outAssembly = FormatAsm("NCAL %s = %s arg:%d", context.operand(3).c_str(), CNeoVM::ApiName(v.n1), v.n2);
		}
		break;
	case OP_LIST_ALLOC:
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("List Alloc %s, %d", context.operand(1).c_str(), v.n23);
		break;
	case OP_JMP_RANGE_OUTSIDE:
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("JROT %d%s,  %s outside range[%u]", v.n1,
			context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), (unsigned)(u16)v.n3);
		break;
	case OP_LESS_EQ:	// <=
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("LE   %s = %s <= %s", context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_JMP_LESS_EQ:	// <=
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("%s %d%s,  %s <= %s", (v.argFlag & NEOS_OP_COMPARE_INVERT) ? "JLE.NOT" : "JLE", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_NEQUAL:	// !=
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("NE   %s = %s != %s", context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_JMP_NEQUAL:	// !=
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("JNE  %d%s,  %s != %s", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_GREAT:		// >
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("GR   %s = %s > %s", context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_JMP_GREAT:		// >
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("%s %d%s,  %s > %s", (v.argFlag & NEOS_OP_COMPARE_INVERT) ? "JGR.NOT" : "JGR", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_GREAT_EQ:	// >=
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("GE   %s = %s >= %s", context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	case OP_JMP_GREAT_EQ:	// >=
		byteCount = OpFlagByteChars + 2 * 3;
		outAssembly = FormatAsm("%s %d%s,  %s >= %s", (v.argFlag & NEOS_OP_COMPARE_INVERT) ? "JGE.NOT" : "JGE", v.n1, context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
		break;
	default:
	{
		const TypedOpInfo* typed = GetTypedOpInfo(v.Code());
		const AggregateOpInfo* aggregate = GetAggregateOpInfo(v.Code());
		if (typed != nullptr)
		{
			byteCount = OpFlagByteChars + 2 * (typed->arity + 1);
			const char* invert = typed->comparison && (v.argFlag & NEOS_OP_COMPARE_INVERT) ? ".NOT" : "";
            if (IsArithmeticUpdate(v))
            {
                static const char* signs[] = { "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=" };
                const unsigned sub = v.argFlag & NEOS_OP_SUB_MASK;
                byteCount = OpFlagByteChars + 4;
                outAssembly = FormatAsm("%s2 %s %s %s", typed->name, context.operand(1).c_str(),
                    sub < sizeof(signs) / sizeof(signs[0]) ? signs[sub] : "?=", context.operand(2).c_str());
            }
			else if (typed->arity == 2)
			{
				// operand 콜백은 복구한 v가 아니라 실제 명령을 읽으므로 교환 전 순서로 조회한다.
				const bool reversed = IsRuntimeOpcode(context.operation->op) && ReversesComparisonInputs(v.Code());
				const std::string left = context.operand(reversed ? 3 : 2);
				const std::string right = immediate3 ? FormatAsm("#%d", v.n3) : context.operand(reversed ? 2 : 3);
				if (typed->jump)
					outAssembly = FormatAsm("%s%s %d%s, %s, %s", typed->name, invert, v.n1,
						context.jumpLabel(context.opIndex + 1 + v.n1).c_str(), left.c_str(), right.c_str());
				else
					outAssembly = FormatAsm("%s%s %s = %s, %s", typed->name, invert, context.operand(1).c_str(),
						left.c_str(), right.c_str());
			}
			else outAssembly = FormatAsm("%s %s = %s", typed->name, context.operand(1).c_str(), context.operand(2).c_str());
		}
		else if (aggregate != nullptr)
		{
			byteCount = static_cast<int>(sizeof(SVMOperation));
			if (aggregate->shape == AggregateOpShape::Binary)
				outAssembly = FormatAsm(strstr(aggregate->name, "_LOAD_ADD") != nullptr ? "%s %s += %s, %s" : "%s %s = %s, %s",
					aggregate->name, context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
            else if (aggregate->shape == AggregateOpShape::Store)
                outAssembly = FormatAsm("%s %s[%s] = %s", aggregate->name, context.operand(1).c_str(), context.operand(2).c_str(), context.operand(3).c_str());
			else if (aggregate->shape == AggregateOpShape::Window)
				outAssembly = FormatAsm("%s %s = window(%s, %d), control(%d)", aggregate->name, context.operand(1).c_str(), context.operand(2).c_str(), aggregate->arity, v.n3);
			else if (aggregate->controlMax)
				outAssembly = FormatAsm("%s %s = %s[%d]", aggregate->name, context.operand(1).c_str(), context.operand(2).c_str(), v.n3);
			else
				outAssembly = FormatAsm("%s %s = %s", aggregate->name, context.operand(1).c_str(), context.operand(2).c_str());
		}
		else { outAssembly = FormatAsm("?? op(%d)", (int)v.Code()); known = false; }
		break;
	}
	}

	if (outByteCount != nullptr)
		*outByteCount = byteCount;
	// 로컬 전용 변형이었다는 표시. 같은 명령이지만 실행 경로가 다르다는 걸 볼 수 있게 한다.
	if (isLocalVariant)
		outAssembly += "  ;L";
	if (storageOp && !immediateMove)
	{
		outAssembly += "  ;";
		outAssembly += StoragePolicyName(static_cast<StoragePolicy>(storageSub));
	}
	return known;
}

void NeoVMSystem::ProgramRelease(CNeoVMProgram* pProgram)
{
	if (pProgram != nullptr)
		pProgram->Release();
}

CNeoVMProgram* NeoVMSystem::CompileToProgram(const NeoCompilerParam& param)
{
	CNArchive ar;
	if (NeoVMSystem::Compile(ar, param) == false)
		return nullptr;

	// (ANSI 색상 리터럴 인라인 — NeoParser.h 의존 회피, "\x1b[32m"=green, "\x1b[0m"=reset)
	if (param.putASM)
		printf("\x1b[32m" "Compile Success. Code : %u bytes !!" "\x1b[0m" "\n", ar.GetBufferOffset());

	return CNeoVMProgram::Create(ar.GetData(), ar.GetBufferOffset(), param.err,
		param.coreTypedIR ? &param.coreTypedIR->types : nullptr);
}



};
