#include <stdio.h>
#include <set>
#include "NeoCoreIR.h"
#include <math.h>
#include "NeoParser.h"
#include "NeoCoreApi.h"
#include "NeoTextLoader.h"
#include "NeoExport.h"
#include "NeoVMProgram.h"   // DebugInstructionFormatContext / FormatDebugOperation

namespace NeoScript
{

void	SetCompileError(CArchiveRdWC& ar, const char*	lpszString, ...);

enum EExportCompileError
{
	ECE_INVALID_OPCODE,
	ECE_INVALID_YIELD_SUBTYPE,
	ECE_FUNCTION_COUNT_MISMATCH,
	ECE_INVALID_VARIABLE_TYPE,
	ECE_COUNT,
};

static const char* g_sExportCompileErrors[ECE_COUNT] =
{
	"Invalid opcode while writing bytecode (%d)",
	"Invalid yield subtype while disassembling bytecode (%d)",
	"Function count mismatch while writing bytecode",
	"Invalid variable type while writing bytecode (%d)",
};

// 함수 프레임의 최종 슬롯 배치. 컴파일 중 번호를 소유 슬롯이
// 인자 바로 뒤에 연속으로 오는 실행 번호로 바꾼다. 숫자 슬롯은 그 뒤에 놓인다.
struct FrameLayout
{
	int localAddCount = 0;
	std::vector<int> perm;   // 컴파일 프레임 번호 -> 실행 프레임 번호
	std::vector<u8> slotInfo;  // 실행 프레임 번호 -> 정책 | 임시 표시
	int ownedCount = 0;
};

// 컴파일 중 번호를 재배치 전 프레임 번호로 바꾼다. 임시는 지역 뒤에 이어진다.
static int CompileFrameSlot(int value, int localCount)
{
	return value >= COMPILE_LOCALTMP_VAR_BEGIN ? value - COMPILE_LOCALTMP_VAR_BEGIN + localCount : value;
}

static int PermuteFrameSlot(const FrameLayout* layout, int frameSlot)
{
	if (layout != nullptr && frameSlot > 0 && frameSlot < static_cast<int>(layout->perm.size()))
	{
		assert(layout->perm[frameSlot] >= 0);
		return layout->perm[frameSlot];
	}
	return CompileShort("frame slot", frameSlot);
}

u8 ChangeIndex(int staticCount, int localCount, int curFunStatkSize, SCompileOperation& op, int argIndex, const FrameLayout* layout = nullptr)
{
    int& slot = argIndex == 1 ? op.n1 : argIndex == 2 ? op.n2 : op.n3;
    if (slot == -1) return 0;
    if (slot <= COMPILE_GLOBAL_VAR_BEGIN)
    {
        CheckCompileRange("direct global slot", slot, -65536, -2);
        if (slot < SHRT_MIN) slot += 65536;
        return 0;
    }
    if (IsCompileConstant(slot))
    {
        slot = StaticPoolIndex(slot);
        CheckCompileRange("direct constant index", slot, 0, (std::min)(staticCount - 1, 65534));
        if (slot > SHRT_MAX) slot -= 65536;
        return 0;
    }
    if (slot == STACK_POS_RETURN) slot = curFunStatkSize;
    else if (slot >= COMPILE_CALLARG_VAR_BEGIN) slot = slot - COMPILE_CALLARG_VAR_BEGIN + curFunStatkSize;
    else slot = PermuteFrameSlot(layout, CompileFrameSlot(slot, localCount));
    return argIndex == 1 ? NEOS_ARG_N1_LOCAL : argIndex == 2 ? NEOS_ARG_N2_LOCAL : NEOS_ARG_N3_LOCAL;
}

static bool ChangeRangeOperand(int staticCount, int localCount, int curFunStatkSize, int& operand, const FrameLayout* layout)
{
	SCompileOperation temp;
	memset(&temp, 0, sizeof(temp));
	temp.n1 = operand;
	const bool isLocal = (ChangeIndex(staticCount, localCount, curFunStatkSize, temp, 1, layout) & NEOS_ARG_N1_LOCAL) != 0;
	operand = temp.n1;
	return isLocal;
}

// 연속 슬롯 묶음(for/foreach 숨은 지역, 집계 명령의 창)은 한 블록으로 움직인다.
// 묶음 안에 소유 슬롯이 하나라도 있으면 묶음 전체가 소유 구간에 놓인다.
static void CollectFrameGroups(SFunctions& funs, SFunctionInfo& fi, std::vector<int>& groupOf, std::vector<int>& groupSize, std::vector<u8>& used)
{
	const int localCount = fi._localVarCount;
	const int frameCount = static_cast<int>(groupOf.size());
	auto Use = [&](int operand)
	{
		if (operand <= 0 || operand >= COMPILE_STATIC_VAR_BEGIN) return;
		const int slot = CompileFrameSlot(operand, localCount);
		if (slot > 0 && slot < frameCount) used[slot] = 1;
	};
	auto AddGroup = [&](int first, int count)
	{
		if (first <= 0 || count <= 1 || first + count > frameCount) return;
		const int id = static_cast<int>(groupSize.size());
		groupSize.push_back(count);
		for (int i = 0; i < count; ++i) groupOf[first + i] = id;
	};
	for (int i = 0; i < fi._iCode_Size; ++i)
	{
		const SCompileOperation& v = fi.body.Data()[i];
		// CALL과 FMOV1의 n23은 함수 번호다. 두 조각을 임시 슬롯으로 세지 않는다.
		Use(v.n1);
		if (!v.wide)
		{
			Use(v.n2);
			if (v.op == NOP_ROW_LIST)
			{
				const auto& access = funs._rowListAccesses.at(v.n3);
				Use(access.row); Use(access.item);
			}
			else if (v.op != NOP_FMOV2) Use(v.n3);
		}
		const int closureId = v.op == NOP_FMOV1 ? v.n2 : v.op == NOP_FMOV2 ? v.n3 : -1;
		const auto closure = funs._funIDs.find(closureId);
		if (closure != funs._funIDs.end())
			for (const SClosureCapture& capture : closure->second->_captures) Use(capture._sourceSlot);
		if (v.op == NOP_JMP_FOR)
		{
			if (v.n2 > 0 && v.n2 < COMPILE_LOCALTMP_VAR_BEGIN) AddGroup(v.n2, 4);
			continue;
		}
		if (v.op == NOP_JMP_FOREACH)
		{
			if (v.n3 > 0 && v.n3 < COMPILE_LOCALTMP_VAR_BEGIN) AddGroup(v.n3, 4);
			continue;
		}
		const AggregateOpInfo* aggregate = GetAggregateOpInfo(v.Code());
		if (aggregate != nullptr && aggregate->shape == AggregateOpShape::Window &&
			v.n2 > 0 && v.n2 < COMPILE_STATIC_VAR_BEGIN)
			AddGroup(CompileFrameSlot(v.n2, localCount), aggregate->arity);
	}
	for (const auto& range : funs._rangeJumps)
		if (range._ownerFunction == fi._funID) { Use(range._lower); Use(range._upper); }
	for (const SClosureCapture& capture : fi._captures) Use(capture._localSlot);
	for (const auto& name : fi._debugVarNames) Use(name.first);
}

static FrameLayout BuildFrameLayout(SFunctions& funs, SFunctionInfo& fi)
{
	FrameLayout layout;
	const int argCount = static_cast<int>(fi._args.size());
	const int localCount = fi._localVarCount;
	const int frameCount = 1 + argCount + localCount + fi._localTempMax;
	layout.localAddCount = frameCount;
	std::vector<StoragePolicy> policy(frameCount, StoragePolicy::Boxed);
	std::vector<u8> temporary(frameCount, 0);
	policy[0] = PolicyOf(fi._returnStorage.kind);
	for (int slot = 1 + argCount + localCount; slot < frameCount; ++slot) temporary[slot] = 1;
	for (const auto& entry : fi._storage)
	{
		if (entry.first <= 0 || entry.first >= COMPILE_STATIC_VAR_BEGIN) continue;
		const int frameSlot = CompileFrameSlot(entry.first, localCount);
		if (frameSlot > 0 && frameSlot < frameCount) policy[frameSlot] = PolicyOf(entry.second.kind);
	}
	// 인자 슬롯의 종류는 서명이 정한다. 저장표에 없더라도 소유 여부를 알 수 있다.
	for (int i = 0; i < argCount && i < static_cast<int>(fi._parameterStorage.size()); ++i)
		if (policy[1 + i] == StoragePolicy::Boxed) policy[1 + i] = PolicyOf(fi._parameterStorage[i].kind);

	std::vector<int> groupOf(frameCount, -1), groupSize;
	std::vector<u8> used(frameCount, 0);
	CollectFrameGroups(funs, fi, groupOf, groupSize, used);

	struct Block { int first; int count; bool inPrefix; int order; };
	std::vector<Block> blocks;
	for (int slot = 1 + argCount; slot < frameCount;)
	{
		Block block;
		block.first = slot;
		block.count = groupOf[slot] >= 0 ? groupSize[groupOf[slot]] : 1;
		if (slot + block.count > frameCount) block.count = frameCount - slot;
		block.inPrefix = false;
		block.order = 16;
		bool keep = false;
		for (int i = 0; i < block.count; ++i)
		{
			keep = keep || !temporary[slot + i] || used[slot + i];
			const StoragePolicy p = policy[slot + i];
			if (p != StoragePolicy::Payload)
			{
				block.inPrefix = true;
				if (PolicyOwns(p)) block.order = (std::min)(block.order, static_cast<int>(p));
			}
		}
		if (keep) blocks.push_back(block);
		slot += block.count;
	}
	// 0178 이미지의 앞 구간에는 두 슬롯 벡터도 들어간다. 참조가 있는 블록부터 배치하면
	// 로더가 정하는 실제 초기화·해제 구간에서 벡터 전용 블록을 제외할 수 있다.
	std::stable_sort(blocks.begin(), blocks.end(), [](const Block& a, const Block& b)
	{
		if (a.inPrefix != b.inPrefix) return a.inPrefix;
		if (a.inPrefix && a.order != b.order) return a.order < b.order;
		return false;
	});

	layout.perm.assign(frameCount, -1);
	layout.slotInfo.assign(frameCount, 0);
	for (int slot = 0; slot <= argCount && slot < frameCount; ++slot)
	{
		layout.perm[slot] = slot;
		layout.slotInfo[slot] = static_cast<u8>(policy[slot]);
	}
	int next = 1 + argCount;
	for (const Block& block : blocks)
	{
		for (int i = 0; i < block.count; ++i)
		{
			const int from = block.first + i;
			layout.perm[from] = next;
			layout.slotInfo[next] = static_cast<u8>(static_cast<u8>(policy[from]) | (temporary[from] ? SLOT_INFO_TEMPORARY : 0));
			++next;
		}
		if (block.inPrefix) layout.ownedCount += block.count;
	}
	// 제거된 임시 슬롯은 세지 않는다. 반환값과 호출 창까지 실제 셀 수를 검사한다.
    CheckCompileRange("function stack slots", next, 1, NeoCore::MaxFrameSlots);
    int cells = next;
    for (int i = 0; i < next; ++i)
        if (SlotInfoPolicy(layout.slotInfo[i]) == StoragePolicy::Vec) ++cells;
    int outgoing = 0;
    for (const auto& call : fi._calls)
    {
        int width = SlotWidth(StorageValueType(call.returnType.kind));
        for (const auto& argument : call.types) width += SlotWidth(StorageValueType(argument.kind));
        outgoing = (std::max)(outgoing, width);
    }
    CheckCompileRange("function frame cells including calls", cells + outgoing, 1, NeoCore::MaxFrameCells);
    fi.frameCells = cells + outgoing;
    layout.localAddCount = next;
	layout.slotInfo.resize(next);
	return layout;
}
struct STempDebug
{
	std::vector<std::string> _globalVars;
};

std::string GetFunctionName(SFunctions& funs, int nID)
{
	auto it = funs._funIDs.find(nID);
	if(it == funs._funIDs.end())
		return "Error";

	return it->second->GetFullName() + " arg:" + std::to_string(it->second->ArgumentCount());
}

static SlotType ConstantStorage(const BoundaryValue& value)
{
    SlotType result;
    switch (value.GetType())
    {
    case VAR_INT: result.kind = SlotKind::Int; result.typeId = static_cast<u32>(NeoCore::TypeKind::Int); break;
    case VAR_FLOAT: result.kind = SlotKind::Float; result.typeId = static_cast<u32>(NeoCore::TypeKind::Float); break;
    case VAR_BOOL: result.kind = SlotKind::Bool; result.typeId = static_cast<u32>(NeoCore::TypeKind::Bool); break;
    case VAR_STRING: result.kind = SlotKind::String; result.typeId = static_cast<u32>(NeoCore::TypeKind::String); break;
    default: break;
    }
    return result;
}

#include "NeoStorageCompiler.inl"
#include "NeoExtendedOperands.inl"

// 내보내기가 종류를 정하지 못해 범용 복사를 남긴 명령 수. 테스트와 진단이 읽는다.
static int g_exportGenericCopies = 0;
int ExportGenericCopyCount() { return g_exportGenericCopies; }

void WriteFun(CArchiveRdWC& arText, CNArchive& ar, SFunctions& funs, SFunctionInfo& fi, SVars& vars, std::map<int, SFunctionTableForWriter>& funPos, const FrameLayout& layout)
{

	SFunctionTableForWriter& fun = funPos.at(fi._funID);
	fun._codePtr = ar.GetBufferOffset() - static_cast<u32>(sizeof(SNeoVMHeader));
	fun._argsCount = CompileShort("function arguments", (int)fi._args.size());
	fun._localTempMax = CompileShort("temporary variables", layout.localAddCount - 1 - fun._argsCount - fi._localVarCount);
	fun._localVarCount = fi._localVarCount;
	fun._funType = fi._funType;
	fun._name = fi._name;
    fun._resultType = fi._returnStorage;
	// 캡처의 두 슬롯은 각각 그 슬롯을 소유한 함수의 배치가 정해질 때 기록한다.
	for (size_t i = 0; i < fi._captures.size(); ++i)
	{
		const auto& capture = fi._captures[i];
		const int local = PermuteFrameSlot(&layout, capture._localSlot);
		fun._captures[i].second = static_cast<short>(capture._readOnly ? -local : local);
	}

	int curFunStatkSize = 1 + fun._argsCount + fun._localVarCount + fun._localTempMax;
	CheckCompileRange("function stack slots", curFunStatkSize, 0, SHRT_MAX);
	for (const auto& entry : fi._storage)
	{
		if (entry.first <= 0 || entry.first >= COMPILE_STATIC_VAR_BEGIN) continue;
		const int frameSlot = CompileFrameSlot(entry.first, fi._localVarCount);
		if (frameSlot < static_cast<int>(layout.perm.size()) && layout.perm[frameSlot] < 0) continue;
		SlotLayout slot;
		slot.slot = PermuteFrameSlot(&layout, frameSlot);
		slot.typeId = entry.second.typeId;
		slot.kind = entry.second.kind;
		fun._storage.push_back(slot);
	}
	std::sort(fun._storage.begin(), fun._storage.end(), [](const SlotLayout& a, const SlotLayout& b) { return a.slot < b.slot; });
	fun._slotInfo = layout.slotInfo;
	fun._ownedCount = layout.ownedCount;
	bool payloadFrame = fi._captures.empty();
	for (std::size_t slot = 1; slot < layout.slotInfo.size(); ++slot)
		if (SlotInfoPolicy(layout.slotInfo[slot]) != StoragePolicy::Payload) payloadFrame = false;


	//if (fi._funType == FUNT_IMPORT)
	//	return;


	int staticCount = (int)funs._staticVars.size();
	int localCount = fi._localVarCount;

	// 호출 창 슬롯의 종류는 호출 계획이 정한다. 계획은 기록된 준비 위치에서 활성화되어 다음 계획까지
	// 유지되므로 호출 뒤의 반환 슬롯 읽기도 같은 계획으로 해석한다. 숫자만 오가는 직접 호출은
	// PREPARE_CALL 명령 없이 계획만 둔다.
	const CompileCallStorage* activeCall = nullptr;
    // 호출 창이 실제로 필요한 명령만 같은 서명끼리 계획을 공유한다.
    std::map<std::pair<u32, std::vector<SlotKind>>, int> plans;
    auto& savedPlans = fun._calls;
	// 옮겨 쓴 루프 조건 때문에 벡터 순서와 위치 순서가 다를 수 있어 위치 순으로 훑는다.
	const std::vector<std::size_t> callOrder = fi.CallPlanOrder();
	std::size_t nextCall = 0;
	auto KindOf = [&](int n) -> SlotKind
	{
		if (n == -1) return SlotKind::Boxed;
		if (n == STACK_POS_RETURN || n == COMPILE_CALLARG_VAR_BEGIN)
			return activeCall ? activeCall->returnType.kind : SlotKind::Boxed;
		if (n > COMPILE_CALLARG_VAR_BEGIN)
		{
			const int argument = n - COMPILE_CALLARG_VAR_BEGIN - 1;
			return activeCall && argument < static_cast<int>(activeCall->types.size()) ? activeCall->types[argument].kind : SlotKind::Boxed;
		}
		if (n <= COMPILE_GLOBAL_VAR_BEGIN)
		{
			const auto found = vars._globalStorage.find(n);
			return found == vars._globalStorage.end() ? SlotKind::Boxed : found->second.kind;
		}
		if (IsCompileConstant(n))
		{
			const int index = StaticPoolIndex(n);
			if (index < 0 || index >= static_cast<int>(funs._staticVars.size())) return SlotKind::Boxed;
			return ConstantStorage(funs._staticVars[index]).kind;
		}
		const auto found = fi._storage.find(n);
		return found == fi._storage.end() ? SlotKind::Boxed : found->second.kind;
	};

	for (int opOffset = 0; opOffset < fi._iCode_Size; ++opOffset)
	{
		SCompileOperation v = fi.body.Data()[opOffset];
		u8 argFlag = v.argFlag;
		while (nextCall < callOrder.size() && fi._calls[callOrder[nextCall]].prepareOffset <= opOffset) activeCall = &fi._calls[callOrder[nextCall++]];
		// 종류는 명령 번호를 바꾸기 전의 컴파일 번호로 찾는다.
		const bool immediateMove = IsImmediateMove(v);
		const bool slotMove = v.op == NOP_MOV && !immediateMove;
		const SlotKind destinationKind = KindOf(v.n1);
		const SlotKind sourceKind = slotMove ? KindOf(v.n2) : SlotKind::Boxed;
		// 호출 창에서 꺼내는 MOV 는 결과(0번)이거나 Out 인자다. 런타임이 그 슬롯을 놓지 않으므로 소유권째 가져온다.
		const bool sourceIsCallResult = slotMove && (v.n2 == STACK_POS_RETURN || v.n2 >= COMPILE_CALLARG_VAR_BEGIN);

		switch (OperandLayoutCode(v))
		{
		case NOP_MOV:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;
		case NOP_LOADK:
		case NOP_LOADG:
		case NOP_STOREG:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			break;
		case NOP_LOG_NOT:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;
		case NOP_VAR_CLEAR:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			break;
		case NOP_COMPARE:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout);
			break;
		case NOP_JMP:
			//ar << optype << v.n1;
			break;
		case NOP_JMP_FALSE:
		case NOP_JMP_TRUE:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;

		case NOP_JMP_COMPARE:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout);

			break;
		case NOP_JMP_FOR:	// 
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout);

			break;
		case NOP_JMP_FOREACH:	//
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout);

			break;
		case NOP_SWITCH:	// n1 = switch table index (변환 금지), n2 = 조건식 위치
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;
		case NOP_STR_ADD:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout);
			break;
		case NOP_TOSTRING:
		case NOP_TOINT:
		case NOP_TOFLOAT:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);

			break;
		case NOP_SLEEP:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;

		case NOP_FMOV1:
		case NOP_FMOV2:
		{
			const int id = v.op == NOP_FMOV1 ? v.n2 : v.n3;
			const SFunctionInfo* child = funs.FindFun(id);
			if (child && !child->_captures.empty())
			{
				auto& saved = funPos.at(id)._captures;
				for (size_t i = 0; i < child->_captures.size(); ++i)
					saved[i].first = static_cast<short>(PermuteFrameSlot(&layout, child->_captures[i]._sourceSlot));
			}
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			if (v.op == NOP_FMOV2)
				argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;
		}

		case NOP_CALL:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			break;
		case NOP_PTRCALL:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;
		case NOP_NATIVECALL:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout);
			break;
		case NOP_RETURN:
			v.n2 = 0; // 반환 시 현재 프레임이 함수 배치를 가리킨다.
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			if((argFlag & NEOS_ARG_N1_LOCAL) && v.n1 == 0)
				argFlag |= NEOS_OP_CALL_NORESULT;
			// void의 사용하지 않는 반환 슬롯은 Boxed다. 인자·지역은 모두 payload이면 빠른 반환이 가능하다.
			{
				const StoragePolicy resultPolicy = PolicyOf(fi._returnStorage.kind);
				const bool payloadResult = resultPolicy == StoragePolicy::Payload ||
					(resultPolicy == StoragePolicy::Boxed && (argFlag & NEOS_OP_CALL_NORESULT));
				v.n3 = static_cast<short>(static_cast<u8>(resultPolicy) |
					(payloadFrame && payloadResult ? RETURN_PAYLOAD_FRAME : 0));
			}
			break;
		//case NOP_FUNEND:
		//	//ar << optype;
		//	break;
		case NOP_CLT_ALLOC:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			break;
		case NOP_CLT_READ:
		case NOP_CLT_MOV:

				argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);

			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);

				argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout);

			break;

		case NOP_YIELD:
			break;
		case NOP_JMP_RANGE:
		{
			// n3는 operand가 아니라 전역 range descriptor index다. 검사 값(n2)만
			// 일반 slot 변환을 하고, descriptor의 lower/upper는 여기서 같은 함수
			// 기준으로 따로 변환한다.
			const u16 rangeIndex = (u16)v.n3;
			if ((size_t)rangeIndex < funs._rangeJumps.size())
			{
				SRangeJumpCompile& range = funs._rangeJumps[rangeIndex];
				if (range._ownerFunction == fi._funID)
				{
					range._flags &= ~(NEOS_RANGE_LOWER_LOCAL | NEOS_RANGE_UPPER_LOCAL);
					if (ChangeRangeOperand(staticCount, localCount, curFunStatkSize, range._lower, &layout))
						range._flags |= NEOS_RANGE_LOWER_LOCAL;
					if (ChangeRangeOperand(staticCount, localCount, curFunStatkSize, range._upper, &layout))
						range._flags |= NEOS_RANGE_UPPER_LOCAL;
				}
			}
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;
		}
		case NOP_CLT_WRITE_REF:
            argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
            argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
            argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout);
            break;
		case NOP_ROW_LOAD:
		case NOP_ROW_STORE:
		case NOP_ROW_UPDATE:
		case NOP_ROW_BOOL:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			// n3는 항상 지역 슬롯이다. 위치 비트를 쓰면 필드 번호나 갱신 종류가 달라진다.
			if (ChangeIndex(staticCount, localCount, curFunStatkSize, v, 3, &layout) != NEOS_ARG_N3_LOCAL)
				throw std::logic_error("row index must be a local slot");
			break;
		case NOP_ROW_LIST:
		{
			// n3는 명령별 표 번호다. 두 첨자도 이 함수의 최종 슬롯 배치를 따른다.
			auto& access = funs._rowListAccesses.at(v.n3);
			if (ChangeRangeOperand(staticCount, localCount, curFunStatkSize, access.row, &layout))
				access.flags |= ROW_LIST_ROW_LOCAL;
			if (ChangeRangeOperand(staticCount, localCount, curFunStatkSize, access.item, &layout))
				access.flags |= ROW_LIST_ITEM_LOCAL;
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 2, &layout);
			break;
		}
		case NOP_PREPARE_CALL:
			{
            activeCall = &fi._calls.at(v.n1);
            std::vector<SlotKind> signature(1, activeCall->returnType.kind);
            for (const auto& type : activeCall->types) signature.push_back(type.kind);
            const auto plan = plans.emplace(std::make_pair(activeCall->outMask, std::move(signature)), static_cast<int>(savedPlans.size()));
            if (plan.second)
            {
                CheckCompileRange("distinct call plans", savedPlans.size() + 1, 1, NeoCore::MaxCallPlans);
                savedPlans.push_back(*activeCall);
            }
            v.n1 = plan.first->second;
        }
			break;
		case NOP_NONE:
			// 피연산자가 없는 빈 명령. 파서는 내지 않지만 로더와 디스어셈블러가 받아들이므로 그대로 쓴다.
			break;
		case NOP_ERROR:
			break;
		case OP_MOV_IMM_INT:
		case OP_MOV_IMM_FLOAT:
			argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, 1, &layout);
			break;
		default:
		{
			const TypedOpInfo* typed = GetTypedOpInfo(v.Code());
			const AggregateOpInfo* aggregate = GetAggregateOpInfo(v.Code());
			if (typed != nullptr || aggregate != nullptr)
			{
				const unsigned slots = typed ? typed->slots : aggregate->Slots();
				for (unsigned n = 0; n < 3; ++n)
					if (slots & (1u << n))
						argFlag |= ChangeIndex(staticCount, localCount, curFunStatkSize, v, static_cast<int>(n + 1), &layout);
			}
			else
			{
				SetCompileError(arText, g_sExportCompileErrors[ECE_INVALID_OPCODE], v.Code());
			}
			break;
		}
		}

		v.argFlag = argFlag;
        if (v.op == NOP_CALL)
        {
            const auto* callee = funs.FindFun(v.n2);
            if (!callee || !activeCall || activeCall->types.size() != callee->ArgumentCount())
                throw CompileLimitError("inconsistent direct call signature");
        }
        PackArithmeticUpdate(v);
		// 저장형은 이름이나 실행 중 태그가 아니라 프런트엔드 계약과 임시 슬롯 배치로 결정한다.
		// 복사·해제 정책은 명령의 하위 4비트에 실어 VM이 실행 중 배치표를 읽지 않게 한다.
		const StoragePolicy destinationPolicy = PolicyOf(destinationKind);
		if (slotMove)
		{
			const StoragePolicy sourcePolicy = PolicyOf(sourceKind);
			if (destinationPolicy != StoragePolicy::Boxed && sourcePolicy == destinationPolicy)
			{
				v.argFlag = static_cast<u8>((v.argFlag & ~NEOS_OP_SUB_MASK) | static_cast<u8>(destinationPolicy));
				// 호출 결과는 창 슬롯에 남지 않는다. 참조 증감 없이 소유권을 옮기고 원본을 비운다.
				if (sourceIsCallResult && PolicyOwns(destinationPolicy)) v.argFlag |= NEOS_OP_MODIFIER;
			}
			else
			{
				v.argFlag = static_cast<u8>((v.argFlag & ~NEOS_OP_SUB_MASK) | MOV_SUB_BOXED);
				++g_exportGenericCopies;
			}
		}
		else if (immediateMove)
		{
			if (destinationPolicy != StoragePolicy::Payload) ++g_exportGenericCopies;
		}
		else if (v.op == NOP_LOADK || v.op == NOP_LOADG || v.op == NOP_STOREG || v.op == NOP_VAR_CLEAR)
		{
			if (destinationPolicy == StoragePolicy::Boxed) ++g_exportGenericCopies;
			v.argFlag = static_cast<u8>((v.argFlag & ~NEOS_OP_SUB_MASK) | static_cast<u8>(destinationPolicy));
		}
		ar << v.Encode();
	}
	// 디버그 변수 이름도 실행 번호를 따른다.
	{
		std::map<int, std::string> names;
        std::vector<DebugLocalScope> scopes;
        auto RuntimeSlot = [&](int compileSlot)
        {
            return compileSlot > 0 && compileSlot < COMPILE_STATIC_VAR_BEGIN
                ? static_cast<int>(PermuteFrameSlot(&layout, CompileFrameSlot(compileSlot, localCount))) : compileSlot;
        };
        std::set<int> declared;
        for (const DebugLocalScope& scope : fi._debugLocalScopes) declared.insert(scope.slot);
		for (const auto& item : fi._debugVarNames)
        {
            const int slot = RuntimeSlot(item.first);
            names[slot] = item.second;
            if (fi._debugLocalScopes.empty() || declared.count(item.first)) continue;
            // 인자와 캡처는 함수 전체에서 보인다. 본문의 안쪽 지역 선언이 같은 이름을 가릴 수 있다.
            const DebugLocalScope scope = {
                slot, 0, fi._iCode_Size, item.first <= fun._argsCount ? 1 : 0, item.second};
            scopes.push_back(scope);
        }
        for (DebugLocalScope scope : fi._debugLocalScopes)
        {
            scope.slot = RuntimeSlot(scope.slot);
            scopes.push_back(scope);
        }
        // 슬롯 순서로 적는다. 한 슬롯을 나눠 쓴 선언은 범위가 시작하는 순서다.
        std::stable_sort(scopes.begin(), scopes.end(), [](const DebugLocalScope& a, const DebugLocalScope& b)
            { return a.slot != b.slot ? a.slot < b.slot : a.beginOp < b.beginOp; });
		fi._debugVarNames.swap(names);
        fi._debugLocalScopes.swap(scopes);
	}
	assert(fi._iCode_Begin + 2 == static_cast<int>(fun._codePtr / sizeof(SVMOperation)));
	fi._localTempMax = fun._localTempMax;
}

static std::string ToPtringString(const std::string & str)
{
	std::string r;

	for (auto it = str.begin(); it != str.end(); it++)
	{
		char c = (*it);
		if (c == '\n')
			r += "\\n";
		else if (c == '\r')
			r += "\\r";
		else if (c == '\t')
			r += "\\t";
		else
			r += c;
	}
	return r;
}
#ifdef NS_SINGLE_PRECISION
#define FLOAT_FORMAT	"%f"
#else
#define FLOAT_FORMAT	"%lf"
#endif
std::string GetValueString(BoundaryValue& vi, std::map<int, std::string>* pFunTable = NULL)
{
	char ch[64] = { 0, };
	switch (vi.GetType())
	{
	case VAR_INT:
		snprintf(ch, _countof(ch), "%lld", (long long)vi._int);
		break;
	case VAR_FLOAT:
		snprintf(ch, _countof(ch), FLOAT_FORMAT, vi._float); // double ?
		break;
	case VAR_BOOL:
		snprintf(ch, _countof(ch), "'%s'", vi._bl ? "true" : "false");
		break;
	case VAR_FUN:
		//snprintf(ch, _countof(ch), "%s", mapFun[vi._fun_index].c_str());
		if(pFunTable == NULL)
			snprintf(ch, _countof(ch), "%d:fun", vi._fun_index);
		else
		{
			auto it = pFunTable->find(vi._fun_index);
			if(it != pFunTable->end())
				snprintf(ch, _countof(ch), "%d:'%s'", vi._fun_index, (*it).second.c_str());
			else
				snprintf(ch, _countof(ch), "%d:fun", vi._fun_index);
		}
		break;
	case VAR_STRING:
		snprintf(ch, _countof(ch), "'%s'", ToPtringString(vi._str->_str).c_str());
		break;
	default:
		snprintf(ch, _countof(ch), "unknown type (%d)", vi.GetType());
		break;
	}
	return ch;
}

std::string GetLog(SFunctions& funs, STempDebug& td, const SVMOperation& op, int argIndex)
{
	char ch[64] = {0,};
	int v = 0;
	const char* c = ""; // N.

	if (argIndex == 1) { v = op.n1; }
	if (argIndex == 2) { v = op.n2; }
	if (argIndex == 3) { v = op.n3; }

	if (argIndex == 1) { c = (op.argFlag & NEOS_ARG_N1_LOCAL) ? "S." : "G."; }
	if (argIndex == 2) { c = (op.argFlag & NEOS_ARG_N2_LOCAL) ? "S." : "G."; }
	if (argIndex == 3) { c = (op.argFlag & NEOS_ARG_N3_LOCAL) ? "S." : "G."; }

	if (c[0] == 'G')
	{
		v = DecodeDirectSlot(v, funs.directConstants);
		if(v >= 0 && v < (int)funs._staticVars.size())
			snprintf(ch, _countof(ch), "[%s%d %s]", c, v, GetValueString(funs._staticVars[v]).c_str());
		else
		{
			if(v <= -2 && -v - 2 < (int)td._globalVars.size())
				snprintf(ch, _countof(ch), "[%s%d %s]", c, v, td._globalVars[-v - 2].c_str());
			else
				snprintf(ch, _countof(ch), "[%s%d ???]", c, v);
		}
	}
	else
	{
		snprintf(ch, _countof(ch), "[%s%d]", c, v);
	}
	return ch;
}

std::string GetFunName(SFunctions& funs, int id)
{
	SFunctionInfo* pFun = funs.FindFun(id);
	if(pFun == NULL)
	{
		char ch[128];
		snprintf(ch, _countof(ch), "fun(%d)'", id);
		return ch;
	}
	return pFun->_name;
}

// opIndex: 점프 대상의 op 인덱스 (= 현재 op 인덱스 + 1 + n1).
std::string JumpMark(std::map<int, int>& sJumpMark, int opIndex)
{
	std::string r;
	auto it = sJumpMark.find(opIndex);
	if (it == sJumpMark.end())
		return r;
	char ch[128];
	snprintf(ch, _countof(ch), " 'go_%d'", (*it).second);
	r = ch;
	return r;
}


void WriteFunLog(CArchiveRdWC& arText, CNArchive& arw, SFunctions& funs, SFunctionInfo& fi, SVars& vars,
	const SNeoVMHeader& header, STempDebug& td)
{
	OutAsm("\n");
	OutAsm(ANSI_COLOR_YELLOW "Fun - %s [T:%d ID:%d] arg:%d var:%d varTemp:%d" ANSI_RESET_ALL "\n", fi.GetFullName().c_str(), fi._funType, fi._funID, (int)fi._args.size(), fi._localVarCount, fi._localTempMax);

	//if (fi._funType == FUNT_IMPORT)
	//	return;

	const auto* code = static_cast<const u8*>(arw.GetData()) + sizeof(SNeoVMHeader);
	auto readOp = [&](int index) {
		SVMOperation op;
		std::memcpy(&op, code + (fi._iCode_Begin + 2 + index) * sizeof(op), sizeof(op));
		return op;
	};
	std::map<int, int> sJumpMark;
	int wide = 0;
	for (int off = 0; off < fi._iCode_Size; ++off)
	{
		const SVMOperation v = readOp(off);
		if (v.op == NOP_LOADG || v.op == NOP_STOREG || v.op == NOP_LOADK) ++wide;
		switch (OperandLayoutCode(v))
		{
		case NOP_JMP:
		case NOP_JMP_FALSE:
		case NOP_JMP_TRUE:
		case NOP_JMP_COMPARE:
		case NOP_JMP_FOR:	// for
		case NOP_JMP_FOREACH:	// foreach
		case NOP_JMP_RANGE:
			// op 인덱스로 기록 (다음 op = off + 1, 거기에 op 단위 상대 offset n1)
			sJumpMark[off + 1 + v.n1] = 0;
			break;
		default:
		{
			const TypedOpInfo* typed = GetTypedOpInfo(v.Code());
			if (typed != nullptr && typed->jump)
				sJumpMark[off + 1 + v.n1] = 0;
			break;
		}
		}
	}
	OutAsm("Frame cells: %d  Instructions: %d  LOADK/LOADG/STOREG: %d\n", fi.frameCells, fi._iCode_Size, wide);
	int idx = 0;
	for (auto it = sJumpMark.begin(); it != sJumpMark.end(); it++)
	{
		(*it).second = idx++;
	}

	for (int off = 0; off < fi._iCode_Size; ++off)
	{
		auto it = sJumpMark.find(off);
		if (it != sJumpMark.end())
		{
			OutAsm("\t\t\t\t\tgo_%d:\n", (*it).second);
		}

		if (arText._debug)
		{
			const int index = fi._iCode_Begin + 2 + off;
			// 줄은 그 파일 안의 줄이다. 첫 파일이 아니면 파일 번호를 함께 찍는다.
			debug_info at;
			const auto* lines = static_cast<const u8*>(arw.GetData()) + header.m_iDebugOffset;
			std::memcpy(&at, lines + index * sizeof(at), sizeof(at));
			if (at._fileseq != 0) OutAsm("%4d %3d:%d : ", index, at._fileseq, at._lineseq);
			else OutAsm("%4d %6d : ", index, at._lineseq);
		}

		const SVMOperation v = readOp(off);

		const int skipByteChars = 12;

		// opcode 표기는 공용 포맷터 한 곳에만 있다(NeoVMProgram.cpp: FormatDebugOperation).
		// 여기서는 컴파일 타임 심볼 표를 resolver 로 공급하고 결과를 콘솔로 내보내기만 한다.
		DebugInstructionFormatContext context;
		context.operation = &v;
		context.opIndex = off;
		context.operand = [&](int argIndex) { return GetLog(funs, td, v, argIndex); };
		context.functionFull = [&](int id) { return GetFunctionName(funs, id); };
		context.functionShort = [&](int id) { return GetFunName(funs, id); };
		context.jumpLabel = [&](int target) { return JumpMark(sJumpMark, target); };

		std::string asmText;
		int byteCount = 0;
		if (false == FormatDebugOperation(context, asmText, &byteCount))
			SetCompileError(arText, g_sExportCompileErrors[ECE_INVALID_OPCODE], v.Code());

		// NOP_ERROR 등 바이트를 안 찍던 op 는 byteCount 가 0 이라 빈 칸으로 나온다(기존과 동일).
        OutBytes((const u8*)&v, byteCount, skipByteChars);
        OutAsm("%s\n", asmText.c_str());
	}
//	OutAsm("Fun End [%s]", fi._name.c_str());
}

static void WriteString(CNArchive& ar, const std::string& str)
{
	short nLen = (short)CheckCompileRange("image string bytes", (int64_t)str.size(), 0, SHRT_MAX);
	ar << nLen;
	ar.Write((char*)str.data(), nLen);
}

// switch/case 테이블 청크 ('SWIT'). debug 여부와 무관하게 저장한다.
static void WriteSwitchTables(CNArchive& ar, SFunctions& funs)
{
	if (funs._switchTables.empty())
		return;

	const u32 magic = 0x54495753; // SWIT
	ar << magic;
	ar.WriteCount((u32)funs._switchTables.size());
	for (size_t t = 0; t < funs._switchTables.size(); ++t)
	{
		const SSwitchTableCompile& tbl = funs._switchTables[t];
		ar.Write(&tbl._defaultOffset, sizeof(tbl._defaultOffset));
		ar.WriteCount((u32)tbl._cases.size());
		for (size_t c = 0; c < tbl._cases.size(); ++c)
		{
			const SSwitchCaseCompile& e = tbl._cases[c];
			u8 keyType = (u8)e._type;
			ar.Write(&keyType, sizeof(keyType));
			switch (e._type)
			{
			case VAR_INT:    ar.Write((void*)&e._int, sizeof(e._int)); break;
			case VAR_STRING: WriteString(ar, e._str); break;
			default: break;
			}
			ar.Write((void*)&e._jumpOffset, sizeof(e._jumpOffset));
		}
	}
}

// range jump descriptor chunk ('RNGE'). n3에는 unsigned short index만 들어가므로
// table 자체도 0~65535개로 제한된다(파서가 생성 시 이미 같은 한계를 검사한다).
static void WriteRangeJumps(CNArchive& ar, const SFunctions& funs)
{
	if (funs._rangeJumps.empty())
		return;

	const u32 magic = 0x45474E52; // RNGE
	ar << magic;
	ar.WriteCount((u32)funs._rangeJumps.size());
	for (size_t i = 0; i < funs._rangeJumps.size(); ++i)
	{
		const SRangeJumpCompile& range = funs._rangeJumps[i];
		ar << CompileShort("range lower", range._lower) << CompileShort("range upper", range._upper) << range._flags;
	}
}

static void WriteDebugVarNames(CNArchive& ar, SFunctions& funs, SVars& vars, int staticVarCount)
{
	const u32 magic = 0x4E445642; // NDVB
	ar << magic;
	u32 debugScopeCount = (u32)funs._funSequence.size();
	if (vars._varsFunction.size() == 1 && vars._varsFunction[0]->_varsLayer.size() == 1)
		++debugScopeCount;
	ar.WriteCount(debugScopeCount);
	if (vars._varsFunction.size() == 1 && vars._varsFunction[0]->_varsLayer.size() == 1)
	{
		SLocalVar* pLocalLayer = vars._varsFunction[0]->_varsLayer[0];
		ar << -1;
		ar.WriteCount((u32)pLocalLayer->_localVars.size());
		for (auto it = pLocalLayer->_localVars.begin(); it != pLocalLayer->_localVars.end(); ++it)
		{
			int idx = it->second;
			ar << idx;
			WriteString(ar, it->first);
		}
	}
	for (auto it = funs._funSequence.begin(); it != funs._funSequence.end(); it++)
	{
		SFunctionInfo& fi = *(*it);
		ar << fi._funID;
		ar.WriteCount((u32)fi._debugVarNames.size());
		for (auto itName = fi._debugVarNames.begin(); itName != fi._debugVarNames.end(); ++itName)
		{
			ar << itName->first;
			WriteString(ar, itName->second);
		}
	}
}

static void WriteDebugGlobalDeclarations(CNArchive& ar, const NeoCore::TypedIR& ir, const SVars& vars)
{
    // IR의 이름 토큰 위치와 백엔드가 이미 정한 전역 슬롯을 연결한다.
    if (ir.globalDeclarationLines.empty()) return;
    ar << DebugGlobalDeclarationsMagic;
    ar.WriteCount(static_cast<u32>(ir.globalDeclarationLines.size()));
    for (const auto& declaration : ir.globalDeclarationLines)
    {
        const int slot = vars.irSlots[declaration.first].slot;
        CheckCompileRange("debug global slot", slot, -vars._globalVarCount - 1, COMPILE_GLOBAL_VAR_BEGIN);
        ar << slot << declaration.second;
    }
}

static void WriteFunctionNames(CNArchive& ar, SFunctions& funs, bool debug)
{
	// 디버그를 끄면 오류 진단에 필요한 도우미 이름만 기존 함수명 청크에 남긴다.
	std::list<SFunctionInfo*> helpers;
	if (!debug)
	{
		for (SFunctionInfo* fun : funs._funSequence)
			if (NeoCore::IdentifyCollectionHelper(fun->_name) != NeoCore::CollectionHelper::None)
				helpers.push_back(fun);
		if (helpers.empty()) return;
	}
	const auto& names = debug ? funs._funSequence : helpers;
	const u32 magic = 0x4E44464E; // NDFN
	ar << magic;
	ar.WriteCount((u32)names.size());
	for (SFunctionInfo* fun : names)
	{
		ar << fun->_funID;
		WriteString(ar, fun->GetFullName());
	}
}

bool Write(CArchiveRdWC& arText, CNArchive& ar, SFunctions& funs, SVars& vars)
{
	const u32 iSaveOffset1 = ar.GetBufferOffset();
	SNeoVMHeader header;
	memset(&header, 0, sizeof(header));
	ar << header;

	header._dwFileType = FILE_NEOS;
	header._dwNeoVersion = NEO_VER;
	header._iFunctionCount = (int)(funs.GetFunCountAll());
	header._dwFlag = arText._debug ? NEO_HEADER_FLAG_DEBUG : 0;
	if (NeoVMSystem::IsSinglePrecision())
		header._dwFlag |= NEO_HEADER_FLAG_SINGLE_PRECISION;
	
	std::map<int, SFunctionTableForWriter> funPos;

	// Main 함수 코드 저장
	header._iMainFunctionOffset = ar.GetBufferOffset();
	//header._iGlobalVarCount = funs._cur->_localVarCount;
	header._iGlobalVarCount = vars._globalVarCount;

	SVMOperation op;
	memset(&op, 0, sizeof(op));
	op.SetCode(NOP_ERROR);
	ar << op;
	op.SetCode(NOP_IDLE);
	ar << op;
    std::unique_ptr<NeoCore::TypeRegistry> inferred;
    if (!arText.m_coreTypedIR) inferred.reset(new NeoCore::TypeRegistry());
    // 변환 전에도 확실한 크기 초과는 먼저 거부한다. 확장한 뒤에는 증가분까지 포함한다.
    const int64_t fixedBytes = sizeof(SNeoVMHeader) + 2 * sizeof(SVMOperation) +
        int64_t(vars._globalVarCount) * NeoCore::GlobalLayoutBytes + int64_t(funs._staticVars.size()) * 2;
    const int64_t bytesPerOp = sizeof(SVMOperation) + (arText._debug ? sizeof(debug_info) : 0);
    auto checkSize = [&]() {
        CheckCompileRange("minimum program image bytes", fixedBytes + funs.codeCount * bytesPerOp, 0, UINT32_MAX);
    };
    checkSize();
    try
    {
        StorageCompiler(funs, vars, inferred.get()).Run();
        ExtendedOperands extended(funs, vars);
        extended.Prepare();
        // 부모와 자식 중 어느 쪽이 먼저 기록되어도 캡처의 반대쪽 슬롯을 보존한다.
        for (const SFunctionInfo* fi : funs._funSequence)
        {
            auto& captures = funPos[fi->_funID]._captures;
            captures.reserve(fi->_captures.size());
            for (const auto& capture : fi->_captures) captures.emplace_back(capture._sourceSlot, 0);
        }

        int emitted = 0;
        for (SFunctionInfo* fi : funs._funSequence)
        {
            extended.Expand(*fi);
            checkSize();
            fi->_iCode_Begin = emitted;
            WriteFun(arText, ar, funs, *fi, vars, funPos, BuildFrameLayout(funs, *fi));
            emitted += fi->_iCode_Size;
            fi->body.Release();
            fi->_storage.clear();
            std::vector<CompileCallStorage>().swap(fi->_calls);
        }
        assert(emitted == funs.codeCount);
    }
    catch (const std::logic_error& error)
    {
        SetCompileError(arText, error.what());
        return false;
    }

	header._iCodeSize = ar.GetBufferOffset() - static_cast<u32>(sizeof(SNeoVMHeader));
	header.m_iDebugCount = arText._debug ? funs.codeCount : 0;

	// 함수 포인터 저장
	if ((int)funPos.size() != header._iFunctionCount)
	{
		SetCompileError(arText, g_sExportCompileErrors[ECE_FUNCTION_COUNT_MISMATCH]);
		return false;
	}

	for (auto it = funPos.begin(); it != funPos.end(); it++)
	{
		int iID = (*it).first;
		const SFunctionTableForWriter& fun = (*it).second;
		ar << iID << fun._codePtr << fun._argsCount << fun._localTempMax << fun._localVarCount << fun._funType;
		const u16 captureCount = (u16)CheckCompileRange("closure captures", (int64_t)fun._captures.size(), 0, NeoCore::MaxLambdaCaptures);
		ar << captureCount;
		for (const auto& capture : fun._captures)
			ar << capture.first << capture.second;
		if (fun._funType != FUNT_NORMAL && fun._funType != FUNT_ANONYMOUS)
		{
			WriteString(ar, fun._name);
		}
	}

	header._iStaticVarCount = (int)funs._staticVars.size();

	if (vars._varsFunction.size() != 1) return false;
	SLayerVar* pLayerVar = vars._varsFunction[0];
	if (pLayerVar->_varsLayer.size() != 1) return false;
	header._iExportVarCount = (int)vars._varsExport.size();
	for(int i = 0; i < header._iExportVarCount; i++)
	{
		int idx = vars._exportSlots.at(vars._varsExport[i]);
		ar << idx;
		WriteString(ar, vars._varsExport[i]);
	}


	// Static 변수 저장

	for (int i = 0; i < header._iStaticVarCount; i++)
	{
		BoundaryValue& vi = funs._staticVars[i];
		ar << vi.GetType();
		switch (vi.GetType())
		{
		case VAR_INT:
			ar.Write((void*)&vi._int, sizeof(vi._int));
			break;
		case VAR_FLOAT:
			ar << vi._float; // double
			break;
		case VAR_BOOL:
			ar << vi._bl;
			break;
		case VAR_STRING:
			WriteString(ar, vi._str->_str);
			break;
		//case VAR_FUN:
		//	ar << vi._fun_index;
		//	break;
		default:
			SetCompileError(arText, g_sExportCompileErrors[ECE_INVALID_VARIABLE_TYPE], vi.GetType());
			return false;
		}
	}

	// Debug 정보 Save
	if (header.m_iDebugCount)
	{
		header.m_iDebugOffset = ar.GetBufferOffset();
		debug_info di(0, 0);
		ar.Write(&di, sizeof(debug_info)); // First Error OPeration Insert
		ar.Write(&di, sizeof(debug_info)); // Second Idle OPeration Insert

		for (SFunctionInfo* fi : funs._funSequence)
		{
			assert(fi->bodyLines.size() == static_cast<size_t>(fi->_iCode_Size));
			ar.Write(fi->bodyLines.data(), sizeof(debug_info) * fi->bodyLines.size());
			std::vector<debug_info>().swap(fi->bodyLines);
		}
		header.m_iDebugCount += 2;
		WriteDebugVarNames(ar, funs, vars, header._iStaticVarCount);
	}
	WriteFunctionNames(ar, funs, header.m_iDebugCount != 0);

	WriteSwitchTables(ar, funs);
	WriteRangeJumps(ar, funs);

    // 이름이나 디버그 정보가 아니라 프런트엔드의 선언 계약을 이미지에 보존한다.
    const u32 storageMagic = 0x544f4c53; // SLOT
    ar << storageMagic;
    ar.WriteCount(static_cast<u32>(funPos.size()));
    for (const auto& item : funPos)
    {
        ar << item.first;
        ar << item.second._resultType.kind;
        ar.WriteCount(static_cast<u32>(item.second._storage.size()));
        for (const SlotLayout& slot : item.second._storage)
            ar << CompileShort("local storage slot", slot.slot) << slot.kind << slot.typeId;
        // 소유 슬롯 수와 슬롯별 정책·임시 표시. 로더는 저장표와 대조해 검증만 한다.
        ar.WriteCount(static_cast<u32>(item.second._ownedCount));
        ar.WriteCount(static_cast<u32>(item.second._slotInfo.size()));
        if (!item.second._slotInfo.empty())
            ar.Write(item.second._slotInfo.data(), static_cast<int>(item.second._slotInfo.size()));
    }
    ar.WriteCount(static_cast<u32>(header._iGlobalVarCount));
    for (int index = -header._iGlobalVarCount - 1; index <= -2; ++index)
    {
        const auto found = vars._globalStorage.find(index);
        const SlotType type = found == vars._globalStorage.end() ? SlotType() : found->second;
        ar << type.kind << type.typeId;
    }

    // 독립 실행에도 필요한 배치만 타입별로 한 번 저장한다. 변수나 원소별 태그는 저장하지 않는다.
    std::set<u32> containers;
    const auto& types = inferred ? *inferred : arText.m_coreTypedIR->types;
    auto collect = [&](u32 id)
    {
        const auto& type = types.Get(id);
        if (type.kind == NeoCore::TypeKind::List || type.kind == NeoCore::TypeKind::Map || type.kind == NeoCore::TypeKind::Struct ||
            type.kind == NeoCore::TypeKind::Array || type.kind == NeoCore::TypeKind::Array32 || type.kind == NeoCore::TypeKind::Set)
            containers.insert(id);
        if (type.kind == NeoCore::TypeKind::List && types.Get(type.element).kind == NeoCore::TypeKind::Struct)
            containers.insert(type.element);
    };
    for (const auto& item : funPos)
        for (const SlotLayout& slot : item.second._storage) collect(slot.typeId);
    for (const auto& item : vars._globalStorage) collect(item.second.typeId);
    for (const auto id : funs._rowTypes) collect(id);
    ar << CollectionLayoutsMagic;
    ar.WriteCount(static_cast<u32>(containers.size()));
    for (const u32 id : containers)
    {
        const auto& type = types.Get(id);
        ar << id;
        if (type.kind == NeoCore::TypeKind::List)
        {
            const u32 record = types.Get(type.element).kind == NeoCore::TypeKind::Struct ? type.element : 0;
            ar << ImageCollection::Sequence << CoreStorageType(types, type.element).kind << record;
        }
        else if (type.kind == NeoCore::TypeKind::Struct)
        {
            ar << ImageCollection::Record;
            ar.WriteCount(static_cast<u32>(type.fields.size()));
            for (const auto& field : type.fields)
            {
                const SlotKind kind = CoreStorageType(types, field.type).kind;
                ar << kind;
                if (kind == SlotKind::List)
                {
                    const auto& item = types.Get(field.type);
                    ar << (item.kind == NeoCore::TypeKind::List ? CoreStorageType(types, item.element).kind : SlotKind::List);
                }
            }
        }
        else if (type.kind == NeoCore::TypeKind::Array || type.kind == NeoCore::TypeKind::Array32)
        {
            const auto layout = DescribeCollection(types, id);
            if (!layout.isArray) throw std::logic_error("invalid array storage type");
            ar << ImageCollection::Array << layout.arrayElement;
        }
        else if (type.kind == NeoCore::TypeKind::Set)
            ar << ImageCollection::Set << CoreStorageType(types, type.element).kind;
        else ar << ImageCollection::Map << CoreStorageType(types, type.key).kind << CoreStorageType(types, type.value).kind;
    }

    if (!funs._rowTypes.empty())
    {
        ar << RowLayoutsMagic;
        ar.WriteCount(static_cast<u32>(funs._rowTypes.size()));
        for (const auto id : funs._rowTypes)
        {
            ScalarRowLayout layout;
            if (!layout.Describe(funs._typedIR->types, id)) throw std::logic_error("invalid row storage type");
            ar << layout.listType;
            ar.Write(layout.fields.data(), static_cast<int>(layout.fields.size()));
        }
    }

    if (!funs._rowListAccesses.empty())
    {
        ar << RowListMagic;
        ar.WriteCount(static_cast<u32>(funs._rowListAccesses.size()));
        for (const auto& access : funs._rowListAccesses)
            ar << access.listType << CompileShort("row", access.row) << CompileShort("item", access.item) << access.field << access.flags;
    }

    const u32 callMagic = 0x4c4c4143; // CALL
    ar << callMagic;
    ar.WriteCount(static_cast<u32>(funPos.size()));
    for (const auto& item : funPos)
    {
        ar << item.first;
        ar.WriteCount(static_cast<u32>(item.second._calls.size()));
        for (const CompileCallStorage& call : item.second._calls)
        {
            ar << call.returnType.kind;
            ar.WriteCount(static_cast<u32>(call.types.size()));
            for (const SlotType& type : call.types) ar << type.kind;
            ar << call.outMask;
        }
    }

    // 구형 로더는 마지막의 선택 청크를 건너뛴다. 범위가 있는 함수만 슬롯 순서로 기록한다.
    if (header.m_iDebugCount)
    {
        u32 scopedFunctions = 0;
        for (const SFunctionInfo* function : funs._funSequence)
            if (!function->_debugLocalScopes.empty()) ++scopedFunctions;
        if (scopedFunctions)
        {
            ar << DebugLocalScopesMagic;
            ar.WriteCount(scopedFunctions);
            for (const SFunctionInfo* function : funs._funSequence)
            {
                if (function->_debugLocalScopes.empty()) continue;
                ar << function->_funID;
                ar.WriteCount(static_cast<u32>(function->_debugLocalScopes.size()));
                for (const DebugLocalScope& scope : function->_debugLocalScopes)
                {
                    ar << scope.slot << scope.beginOp << scope.endOp << scope.depth;
                    WriteString(ar, scope.name);
                }
            }
        }
        if (arText.m_coreTypedIR) WriteDebugGlobalDeclarations(ar, *arText.m_coreTypedIR, vars);
        u32 headers = 0;
        for (const SFunctionInfo* function : funs._funSequence)
            headers += static_cast<u32>(function->_debugSwitchHeaders.size());
        if (headers)
        {
            ar << DebugSwitchHeadersMagic;
            ar.WriteCount(headers);
            for (const SFunctionInfo* function : funs._funSequence)
            {
                const int base = funPos.at(function->_funID)._codePtr / static_cast<int>(sizeof(SVMOperation));
                for (const auto& entry : function->_debugSwitchHeaders)
                    ar << (base + entry.first) << entry.second._data;
            }
        }
    }

	const u32 iSaveOffset2 = ar.GetBufferOffset();
	ar.SetBufferOffset(iSaveOffset1);
	ar << header;
	ar.SetBufferOffset(iSaveOffset2);

	return true;
}


bool WriteLog(CArchiveRdWC& arText, CNArchive& arw, SFunctions& funs, SVars& vars)
{
	SNeoVMHeader header;
	memset(&header, 0, sizeof(header));

	//header._iFunctionCount = (int)(funs._funs.size() + 1);
	//header._iStaticVarCount = (int)funs._staticVars.size();

	arw.SetBufferOffset(0);
	arw >> header;

	SVMOperation op;
	arw >> op;	// NOP_ERROR
	arw >> op;  // NOP_IDLE

	std::map<int, std::string> mapFun;
	for (auto it = funs._funIDs.begin(); it != funs._funIDs.end(); it++)
	{
		//auto it2 = funs._funs.find((*it));
		SFunctionInfo& fi = *(*it).second;
		mapFun[fi._funID] = fi.GetFullName();

		//OutAsm("Fun [%d] %s\n", fi._funID, fi._name.c_str());
	}

	for (auto it = mapFun.begin(); it != mapFun.end(); it++)
	{
		OutAsm("Fun [%d] %s\n", (*it).first, (*it).second.c_str());
	}

	STempDebug td;
	OutAsm("Globals: %d  Constants: %d  Code: %u bytes\n", header._iGlobalVarCount, header._iStaticVarCount, header._iCodeSize);
	// Static 변수
	for (int i = 0; i < header._iStaticVarCount; i++)
	{
		BoundaryValue& vi = funs._staticVars[i];
		OutAsm("Static   [%d] %s\n", i, GetValueString(vi, &mapFun).c_str());
	}

	std::set<int> tempExportVars;
	for (int i = 0; i < header._iExportVarCount; i++)
	{
		tempExportVars.insert(vars._exportSlots.at(vars._varsExport[i]));
	}

	// Global 변수
	if (vars._varsFunction.size() != 1) return false;
	SLayerVar* pLayerVar = vars._varsFunction[0];
	if (pLayerVar->_varsLayer.size() != 1) return false;
	SLocalVar* pLocalLayer = pLayerVar->_varsLayer[0];
	std::map<int, std::string> global;
	for (auto it2 = pLocalLayer->_localVars.begin(); it2 != pLocalLayer->_localVars.end(); it2++)
	{
		int idx = -(*it2).second + COMPILE_GLOBAL_VAR_BEGIN;
		global[idx] = (*it2).first;
	}
	for (auto it2 = global.begin(); it2 != global.end(); it2++)
	{
		int idx = (*it2).first;
		if (tempExportVars.end() == tempExportVars.find(-idx - 2))
			OutAsm("Global   [%d] %s\n", -idx - 2, (*it2).second.c_str());
		else
			OutAsm("Global E [%d] %s\n", -idx - 2, (*it2).second.c_str());
		td._globalVars.push_back((*it2).second);
	}
	// Main 함수 코드 저장
	//WriteFunLog(arText, arw, funs, funs._cur, vars);
	// Sub 함수 코드 저장
	for (auto it = funs._funSequence.begin(); it != funs._funSequence.end(); it++)
	{
		SFunctionInfo& fi = *(*it);
		WriteFunLog(arText, arw, funs, fi, vars, header, td);
	}

	//// 함수 포인터 저장

	return true;
}

};
