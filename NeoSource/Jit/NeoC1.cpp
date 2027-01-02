#include "NeoC1.h"
#include "NeoJitCodeCache.h"
#include "NeoSljit.h"
#include "../NeoVMProgram.h"
#include "../NeoNumeric.h"
#include "../NeoCoreOptions.h"
#include <chrono>
#include <mutex>
#include <atomic>

namespace NeoCore {
namespace Jit {
namespace {

using namespace NeoScript;
using Entry = sljit_sw (*)(void*, void*, void*, JitVM*);
static_assert(sizeof(sljit_sw) == sizeof(VarInfo), "C1 requires 64-bit VM slots");

struct Operand
{
    int kind;
    sljit_sw value;

    bool operator==(Operand rhs) const { return kind == rhs.kind && value == rhs.value; }
};

Operand Slot(short index, bool local)
{
    return {SLJIT_MEM1(local ? SLJIT_S0 : SLJIT_S1), sljit_sw(index) * sljit_sw(sizeof(VarInfo))};
}

VarInfo* FindText(MapInfo* map, StringInfo* key)
{
    return map && key && key->_interned ? map->FindInternedString(key) : nullptr;
}

// 문자열은 목록에서 잠깐 빌려 읽는다. 재진입하거나 워커의 포인터를 생성 코드에 보관하지 않는다.
const VarInfo* TextItem(const ListInfo* list, NS_INT index)
{
    if (!list || list->_layout.element != VAR_STRING || !list->_layout.direct ||
        static_cast<NS_UINT>(index) >= static_cast<unsigned>(list->_itemCount)) return nullptr;
    return list->_Bucket + index;
}

sljit_sw MatchTextItem(const ListInfo* list, NS_INT index, const StringInfo* literal)
{
    const auto* item = TextItem(list, index);
    if (!item) return -1;
    const auto* text = item->_str;
    return text == literal || (text && literal && text->_str == literal->_str);
}

// 반환 명령의 전역 피연산자는 부호 있는 16비트다. 그 밖의 값으로 원래 호출을 요청한다.
sljit_sw TextSwitchSlot(const ListInfo* list, NS_INT index, const ProgramSwitchTable* table,
    const SVMOperation* cases)
{
    const auto* item = TextItem(list, index);
    if (!item) return SHRT_MAX + 1;
    return cases[table->Find(item, SwitchPath::Text)].n1;
}

// 피연산자 검증과 슬롯 재배치가 끝난 함수만 받는다. 두 기준 주소는 호출 시점의 값이다.
class Emitter
{
    sljit_compiler* c;
    const int start;
    std::vector<sljit_label*> labels;
    std::vector<void*> targets;
    std::vector<std::pair<sljit_jump*, int>> jumps;

    const SFunctionTable& caller;
    bool optimize;
    int live = 0;
    bool floating = false;
    sljit_sw offsets[8] = {};

    int Register(int i) const { return (floating ? SLJIT_FR0 : SLJIT_R3) + i; }

    void SelectBank(bool fp)
    {
        // 같은 임시 슬롯을 다른 타입으로 재사용할 수 있어 전환 전에 기록한다.
        if (floating != fp) Flush();
        floating = fp;
    }

    // 산술 직선 구간에서만 지역 슬롯을 보관한다. 분기 합류점과 오류 가능 명령 전에 기록한다.
    Operand Read(Operand slot) const
    {
        if (slot.kind == SLJIT_MEM1(SLJIT_S0))
            for (int i = 0; i < live; ++i)
                if (offsets[i] == slot.value) return {Register(i), 0};
        return slot;
    }

    void Flush()
    {
        for (int i = 0; i < live; ++i)
        {
            if (floating)
                sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_MEM1(SLJIT_S0), offsets[i], Register(i), 0);
            else
                sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), offsets[i], Register(i), 0);
        }
        live = 0;
    }

    Operand Write(Operand slot)
    {
        if (slot.kind != SLJIT_MEM1(SLJIT_S0)) return slot;
        Operand old = Read(slot);
        if (old.kind != slot.kind) return old;
        if (live == (floating ? 8 : 2)) Flush();
        offsets[live] = slot.value;
        return {Register(live++), 0};
    }

    // 인라인 분기와 반환은 바깥 함수의 재개 주소표에 노출하지 않는다.
    struct InlineSite
    {
        const InlineSite* parent = nullptr;
        int depth = 0;
        int pc;
        int entry;
        int count;
        int used = 0;
        std::pair<sljit_jump*, int> edges[SVMOperation::MaxInlineBody];
    };
    InlineSite* site = nullptr;

    bool Jump(sljit_jump* jump, int target)
    {
        if (site)
        {
            const int index = target - site->entry;
            if (!jump || index < 0 || index > site->count || site->used >= site->count) return false;
            site->edges[site->used++] = std::make_pair(jump, index);
            return true;
        }
        const int index = target - start;
        if (!jump || index < 0 || static_cast<std::size_t>(index) >= labels.size()) return false;
        jumps.emplace_back(jump, index);
        return true;
    }

    bool BindHere(sljit_jump* jump)
    {
        sljit_label* label = sljit_emit_label(c);
        if (!jump || !label) return false;
        sljit_set_label(jump, label);
        return true;
    }

    bool Exit(int pc)
    {
        // 호출 위치는 검사 실패 경로에서만 기록한다. 각 위치의 32비트를 모두 보존한다.
        for (const InlineSite* path = site; path; path = path->parent)
            sljit_emit_op1(c, SLJIT_MOV32, SLJIT_MEM1(SLJIT_S3),
                offsetof(JitVM, inlineCalls) + path->depth * sizeof(int), SLJIT_IMM, path->pc);
        return sljit_emit_return(c, SLJIT_MOV, SLJIT_IMM, pc) == SLJIT_SUCCESS;
    }

    int sites = 0;

    void ClearMapCache()
    {
        for (int i = 0; i < sites; ++i)
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_SP), i * 2 * sizeof(sljit_sw), SLJIT_IMM, 0);
    }

    // 반복문에서 읽는 컨테이너 중 최대 둘만 사용한다. 주소는 S4/S5, 길이는 R5/R6이다.
    // 값 자체는 네이티브 호출마다 독립적이고 생성 코드나 공유 테이블에 남지 않는다.
    struct View
    {
        Operand slot{};
        bool array = false;
        int uses = 0;
    };
    View views[2];
    int viewCount = 0;

    void SelectLoopSites(const CNeoVMProgram& program)
    {
        View candidates[8];
        int used = 0, first = caller._endOp;
        for (int pc = caller._endOp - 1; pc >= start; --pc)
        {
            auto op = program.code[pc];
            if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(op)) continue;
            if (op.n1 < 0 && (op.op == NOP_JMP_FOR || op.op == NOP_JMP || op.op == NOP_JMP_TRUE ||
                op.op == NOP_JMP_FALSE || op.op == NOP_JMP_NUM_COMPARE))
                first = (std::min)(first, pc + 1 + op.n1);
            if (pc < first) continue;
            if (op.op == NOP_CALL_L && !op.InlineOffset() && extendedRemaining >= 3)
                ReserveLoopChain(program, op, pc);
            if (!optimize && canOptimize) continue;
            const bool array = op.op == NOP_ARRAY_I64_GET || op.op == NOP_ARRAY_F64_GET || op.op == NOP_ARRAY_BOOL_GET;
            if (!array && op.op != NOP_LIST_NUMBER_LOAD && op.op != NOP_LIST_BOOL_LOAD &&
                op.op != NOP_LIST_I64_LOAD_ADD && op.op != NOP_LIST_F64_LOAD_ADD) continue;
            const bool local = (op.argFlag & NEOS_ARG_N2_LOCAL) != 0;
            const Operand slot = Slot(op.n2, local);
            int i = 0;
            while (i < used && !(candidates[i].slot == slot)) ++i;
            if (i == used)
            {
                if (used == 8) continue;
                // 호출 창이나 스칼라 임시와 겹치지 않는 소유 슬롯만 선택한다.
                const auto& owned = local ? caller.ownedCells : program.globalOwned;
                const auto policy = array ? StoragePolicy::Array : StoragePolicy::List;
                bool found = false;
                for (const auto& cell : owned)
                    if (cell.offset == op.n2 && cell.policy == policy) { found = true; break; }
                if (!found) continue;
                canOptimize = true;
                if (!optimize) continue;
                candidates[i].slot = slot;
                candidates[i].array = array;
                ++used;
            }
            ++candidates[i].uses;
        }
        for (; viewCount < used && viewCount < 2; ++viewCount)
        {
            int best = 0;
            for (int i = 1; i < used; ++i)
                if (candidates[i].uses > candidates[best].uses) best = i;
            views[viewCount] = candidates[best];
            candidates[best].uses = 0;
        }
    }

    void ClearViews()
    {
        for (int i = 0; i < viewCount; ++i)
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_S4 - i, 0, SLJIT_IMM, 0);
    }

    // 별칭을 통한 크기 변경, 재진입, 스택 이동 및 호출 규약의 임시 레지스터 파괴를 모두 포함한다.
    void Call(int signature, int source, sljit_sw address)
    {
        ClearViews();
        sljit_emit_icall(c, SLJIT_CALL, signature, source, address);
    }

    // S0은 현재 프레임, S1은 전역, S2는 재개 주소, S3은 워커별 실행 상태다.
    bool Invoke(unsigned code, int pc, int target = -1)
    {
        // 간접 목록 읽기만 원래 프레임에서 처리할 수 있다.
        if (site) return (code == NOP_LIST_NUMBER_LOAD || code == NOP_LIST_BOOL_LOAD) && Exit(pc);
        const auto service = JitVM::ServiceFor(code);
        if (!service) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S3, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, pc);
        Call(SLJIT_ARGS2(W, P, W), SLJIT_IMM, SLJIT_FUNC_ADDR(service));
        if (code == NOP_RETURN || code == NOP_RETURN_L)
            return sljit_emit_return(c, SLJIT_MOV, SLJIT_R0, 0) == SLJIT_SUCCESS;

        if (code == NOP_SWITCH)
        {
            // VM이 고른 목적지를 같은 버전의 레이블로 옮긴다. 예외·오류 상태는 음수다.
            sljit_emit_op2(c, SLJIT_SUB, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_IMM, start);
            auto* valid = sljit_emit_cmp(c, SLJIT_LESS, SLJIT_R0, 0, SLJIT_IMM, targets.size());
            if (!Exit(Redispatch) || !BindHere(valid)) return false;
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, reinterpret_cast<sljit_sw>(targets.data()));
            return sljit_emit_ijump(c, SLJIT_JUMP, SLJIT_MEM2(SLJIT_R1, SLJIT_R0), 3) == SLJIT_SUCCESS;
        }
        if (code == NOP_CALL || code == NOP_CALL_L)
        {
            auto* ready = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
            if (!Exit(Redispatch) || !BindHere(ready)) return false;
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R4, 0, SLJIT_R0, 0);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_S3), 0);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_S1, 0);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM, 0);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R3, 0, SLJIT_S3, 0);
            Call(SLJIT_ARGS4(W, P, P, P, P), SLJIT_R4, 0);
        }
        if (target >= 0 && !Jump(sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, Taken), target))
            return false;
        // 중단·오류·코루틴 전환은 모든 네이티브 프레임을 빠져나간다.
        auto* next = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, Returned);
        if (sljit_emit_return(c, SLJIT_MOV, SLJIT_R0, 0) || !BindHere(next)) return false;
        // 호출 계획 선택은 프레임을 이동하거나 맵을 수정하지 않는다.
        if (code == NOP_PREPARE_CALL) return true;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_S0, 0, SLJIT_MEM1(SLJIT_S3), 0);
        ClearMapCache();
        return true;
    }

    bool StoreBool(sljit_jump* yes, Operand dst)
    {
        if (!yes) return false;
        sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, SLJIT_IMM, 0);
        sljit_jump* done = sljit_emit_jump(c, SLJIT_JUMP);
        if (!BindHere(yes)) return false;
        sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, SLJIT_IMM, 1);
        return BindHere(done);
    }

    bool Integer(ArithmeticOp op, Operand dst, Operand a, Operand b, int pc)
    {
        int code;
        switch (op)
        {
        case ArithmeticOp::Add: code = SLJIT_ADD; break;
        case ArithmeticOp::Sub: code = SLJIT_SUB; break;
        case ArithmeticOp::Mul: code = SLJIT_MUL; break;
        case ArithmeticOp::Div:
        case ArithmeticOp::Mod:
        {
            // 쓰기 전에 위험한 입력을 원래 명령으로 돌려보내 VM의 오류 위치와 정리 규칙을 유지한다.
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, a.kind, a.value);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, b.kind, b.value);
            auto* nonzero = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, 0);
            if (!Exit(pc) || !BindHere(nonzero)) return false;
            auto* safe = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R1, 0, SLJIT_IMM, -1);
            auto* regular = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, NS_INT_MIN);
            if (!Exit(pc) || !BindHere(safe) || !BindHere(regular)) return false;
            sljit_emit_op0(c, SLJIT_DIVMOD_SW);
            return sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value,
                op == ArithmeticOp::Div ? SLJIT_R0 : SLJIT_R1, 0) == SLJIT_SUCCESS;
        }
        case ArithmeticOp::BitAnd: code = SLJIT_AND; break;
        case ArithmeticOp::BitOr: code = SLJIT_OR; break;
        case ArithmeticOp::BitXor: code = SLJIT_XOR; break;
        case ArithmeticOp::ShiftLeft:
        case ArithmeticOp::ShiftRight:
            if (b.kind != SLJIT_IMM)
            {
                auto* valid = sljit_emit_cmp(c, SLJIT_LESS, b.kind, b.value, SLJIT_IMM, 64);
                if (!Exit(pc) || !BindHere(valid)) return false;
            }
            code = op == ArithmeticOp::ShiftLeft ? SLJIT_SHL : SLJIT_ASHR;
            break;
        case ArithmeticOp::Neg:
            return sljit_emit_op2(c, SLJIT_SUB, dst.kind, dst.value, SLJIT_IMM, 0, a.kind, a.value) == SLJIT_SUCCESS;
        default: return false;
        }
        return sljit_emit_op2(c, code, dst.kind, dst.value, a.kind, a.value, b.kind, b.value) == SLJIT_SUCCESS;
    }

    bool Floating(ArithmeticOp op, Operand dst, Operand a, Operand b)
    {
        int code;
        switch (op)
        {
        case ArithmeticOp::Add: code = SLJIT_ADD_F64; break;
        case ArithmeticOp::Sub: code = SLJIT_SUB_F64; break;
        case ArithmeticOp::Mul: code = SLJIT_MUL_F64; break;
        case ArithmeticOp::Div: code = SLJIT_DIV_F64; break;
        case ArithmeticOp::Neg:
            return sljit_emit_fop1(c, SLJIT_NEG_F64, dst.kind, dst.value, a.kind, a.value) == SLJIT_SUCCESS;
        default: return false;
        }
        return sljit_emit_fop2(c, code, dst.kind, dst.value, a.kind, a.value, b.kind, b.value) == SLJIT_SUCCESS;
    }

    // 첫 접근 때만 헤더를 읽는다. 길이가 0인 경우도 매번 부호 없는 범위 검사를 거친다.
    bool Buffer(eNOperation code, Operand receiver, Operand index, int pc, sljit_sw count,
        sljit_sw data, sljit_sw direct, int& address, sljit_jump*& done)
    {
        int length = SLJIT_R2;
        address = SLJIT_R0;
        sljit_jump* cached = nullptr;
        for (int i = 0; i < viewCount; ++i)
        {
            if (!(views[i].slot == receiver) || views[i].array != (direct < 0)) continue;
            address = SLJIT_S4 - i;
            length = SLJIT_R5 + i;
            cached = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, address, 0, SLJIT_IMM, 0);
            break;
        }
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, receiver.kind, receiver.value);
        auto* valid = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(valid)) return false;
        if (direct >= 0)
        {
            // 간접 목록은 원래 처리기가 읽거나 쓴다. 직접 배치일 때만 주소를 보관한다.
            sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), direct);
            auto* flat = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0, SLJIT_IMM, 0);
            if (!Invoke(code, pc)) return false;
            done = sljit_emit_jump(c, SLJIT_JUMP);
            if (!BindHere(flat)) return false;
        }
        sljit_emit_op1(c, SLJIT_MOV_U32, length, 0, SLJIT_MEM1(SLJIT_R0), count);
        sljit_emit_op1(c, SLJIT_MOV, address, 0, SLJIT_MEM1(SLJIT_R0), data);
        if (cached && !BindHere(cached)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, index.kind, index.value);
        auto* inside = sljit_emit_cmp(c, SLJIT_LESS, SLJIT_R1, 0, length, 0);
        return Exit(pc) && BindHere(inside);
    }

    bool Array(eNOperation code, Operand receiver, Operand index, Operand value, int pc)
    {
        // 실제 헤더에서 오프셋을 구한다. null과 음수까지 포함한 범위 오류는 원래 명령이 보고한다.
        ArrayInfo layout{};
        const char* base = reinterpret_cast<const char*>(&layout);
        const auto count = reinterpret_cast<const char*>(&layout._count) - base;
        const auto data = reinterpret_cast<const char*>(&layout._data) - base;
        int address;
        sljit_jump* done = nullptr;
        if (!Buffer(code, receiver, index, pc, count, data, -1, address, done)) return false;
        if (code == NOP_ARRAY_BOOL_GET)
        {
            // 한 바이트에 여덟 개의 논리값이 들어 있다.
            sljit_emit_op2(c, SLJIT_LSHR, SLJIT_R2, 0, SLJIT_R1, 0, SLJIT_IMM, 3);
            sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, SLJIT_MEM2(address, SLJIT_R2), 0);
            sljit_emit_op2(c, SLJIT_AND, SLJIT_R1, 0, SLJIT_R1, 0, SLJIT_IMM, 7);
            sljit_emit_op2(c, SLJIT_LSHR, SLJIT_R0, 0, SLJIT_R0, 0, SLJIT_R1, 0);
            return sljit_emit_op2(c, SLJIT_AND, value.kind, value.value, SLJIT_R0, 0, SLJIT_IMM, 1) == SLJIT_SUCCESS;
        }
        const int element = SLJIT_MEM2(address, SLJIT_R1);
        const bool store = code == NOP_ARRAY_I64_STORE || code == NOP_ARRAY_F64_STORE;
        if (code == NOP_ARRAY_F64_GET && optimize)
        {
            SelectBank(true);
            Operand dst = Write(value);
            return sljit_emit_fop1(c, SLJIT_MOV_F64, dst.kind, dst.value, element, 3) == SLJIT_SUCCESS;
        }
        return (store ? sljit_emit_op1(c, SLJIT_MOV, element, 3, value.kind, value.value)
                      : sljit_emit_op1(c, SLJIT_MOV, value.kind, value.value, element, 3)) == SLJIT_SUCCESS;
    }

    int mapSites = 0;

    // 호출이나 쓰기가 주소를 무효화할 수 있어 처리기 복귀 시 캐시를 비운다.
    bool MapRead(const CNeoVMProgram& program, SVMOperation op, Operand d, Operand a, Operand b, int pc)
    {
        const int keyIndex = op.n3 + program.globalBias;
        if (!sites || (op.argFlag & NEOS_ARG_N3_LOCAL) || keyIndex < 0 ||
            static_cast<size_t>(keyIndex) >= program.staticValues.size() ||
            program.staticValues[keyIndex]._type != VAR_STRING) return Invoke(op.op, pc);
        const int base = mapSites++ * 2 * sizeof(sljit_sw);
        const int stack = SLJIT_MEM1(SLJIT_SP);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, a.kind, a.value);
        auto* nonnull = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(nonnull)) return false;
        auto* cached = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, stack, base);
        sljit_emit_op1(c, SLJIT_MOV, stack, base, SLJIT_R0, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, b.kind, b.value);
        Call(SLJIT_ARGS2(P, P, P), SLJIT_IMM, SLJIT_FUNC_ADDR(FindText));
        auto* hit = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Invoke(op.op, pc)) return false;
        auto* done = sljit_emit_jump(c, SLJIT_JUMP);
        if (!BindHere(hit)) return false;
        sljit_emit_op1(c, SLJIT_MOV, stack, base + sizeof(sljit_sw), SLJIT_R0, 0);
        if (!BindHere(cached)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, stack, base + sizeof(sljit_sw));
        const Operand value{SLJIT_MEM1(SLJIT_R0), 0};
        if (op.op == NOP_MAP_STR_I64_LOAD_ADD) sljit_emit_op2(c, SLJIT_ADD, d.kind, d.value, d.kind, d.value, value.kind, 0);
        else if (op.op == NOP_MAP_STR_F64_LOAD_ADD) sljit_emit_fop2(c, SLJIT_ADD_F64, d.kind, d.value, d.kind, d.value, value.kind, 0);
        else sljit_emit_op1(c, SLJIT_MOV, d.kind, d.value, value.kind, 0);
        return BindHere(done);
    }

    // 승격된 직선 구간에서만 R0(행 데이터), R2(슬롯 수), R1(직전 읽기)을 재사용한다.
    // 명령 사이에 실행되는 검사와 슬롯 저장은 이 세 레지스터를 덮어쓰지 않는다.
    struct RowState
    {
        Operand list{}, index{}, loaded{};
        int field = -1;
        bool boolean = false;

        void Overwrite(Operand dst)
        {
            if (dst == list || dst == index) field = -1;
        }
    };
    RowState row;

    bool Row(SVMOperation op, Operand payload, Operand rows, int pc)
    {
        const int field = op.argFlag & RowFieldMask(op.op);
        const Operand index = Slot(op.n3, true);
        const bool reuse = row.field >= 0 && rows == row.list && index == row.index;
        if (!reuse)
        {
            ListInfo layout{};
            const char* base = reinterpret_cast<const char*>(&layout);
            const auto count = reinterpret_cast<const char*>(&layout._itemCount) - base;
            const auto bucket = reinterpret_cast<const char*>(&layout._Bucket) - base;
            const auto slots = reinterpret_cast<const char*>(&layout._layout.rowSlots) - base;
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, rows.kind, rows.value);
            auto* valid = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
            if (!Exit(pc) || !BindHere(valid)) return false;
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, index.kind, index.value);
            sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), count);
            auto* inside = sljit_emit_cmp(c, SLJIT_LESS, SLJIT_R1, 0, SLJIT_R2, 0);
            if (!Exit(pc) || !BindHere(inside)) return false;
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), bucket);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM2(SLJIT_R0, SLJIT_R1), 3);
            auto* found = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
            if (!Exit(pc) || !BindHere(found)) return false;
            sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), slots);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), bucket);
        }
        if (!reuse || field > row.field)
        {
            auto* present = sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R2, 0, SLJIT_IMM, field);
            if (!Exit(pc) || !BindHere(present)) return false;
        }
        if (optimize && !site)
        {
            row.list = rows;
            row.index = index;
            if (!reuse || field > row.field) row.field = field;
        }
        const Operand cell{SLJIT_MEM1(SLJIT_R0), field * static_cast<sljit_sw>(sizeof(VarInfo))};
        if (op.op == NOP_ROW_UPDATE)
        {
            const auto kind = (op.argFlag & ROW_UPDATE_SUB) ? ArithmeticOp::Sub : ArithmeticOp::Add;
            return (op.argFlag & ROW_UPDATE_FLOAT) ? Floating(kind, cell, cell, payload)
                                                   : Integer(kind, cell, cell, payload, pc);
        }
        const bool store = op.op == NOP_ROW_STORE || (op.op == NOP_ROW_BOOL && (op.argFlag & ROW_BOOL_STORE));
        if (optimize && !site && !store)
        {
            row.Overwrite(payload);
            row.loaded = payload;
            row.boolean = op.op == NOP_ROW_BOOL;
        }
        const Operand src = store ? payload : cell, dst = store ? cell : payload;
        sljit_emit_op1(c, op.op == NOP_ROW_BOOL ? SLJIT_MOV_U8 : SLJIT_MOV, SLJIT_R1, 0, src.kind, src.value);
        return sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, SLJIT_R1, 0) == SLJIT_SUCCESS;
    }

    bool List(SVMOperation op, Operand d, Operand a, Operand b, int pc)
    {
        const bool store = op.op == NOP_LIST_NUMBER_STORE || op.op == NOP_LIST_BOOL_STORE;
        const Operand receiver = store ? d : a, index = store ? a : b;
        // VM의 ScalarListSlot과 같은 직접 배치만 처리하고 간접 필드는 VM에 맡긴다.
        ListInfo layout{};
        const char* base = reinterpret_cast<const char*>(&layout);
        const auto count = reinterpret_cast<const char*>(&layout._itemCount) - base;
        const auto bucket = reinterpret_cast<const char*>(&layout._Bucket) - base;
        const auto direct = reinterpret_cast<const char*>(&layout._layout.direct) - base;
        int address;
        sljit_jump* done = nullptr;
        if (!Buffer(op.op, receiver, index, pc, count, bucket, direct, address, done)) return false;
        const Operand element{SLJIT_MEM2(address, SLJIT_R1), 3};
        if (op.op == NOP_LIST_BOOL_LOAD || op.op == NOP_LIST_BOOL_STORE)
        {
            const Operand src = store ? b : element, dst = store ? element : d;
            sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R2, 0, src.kind, src.value);
            sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, SLJIT_R2, 0);
        }
        else if (store) sljit_emit_op1(c, SLJIT_MOV, element.kind, 3, b.kind, b.value);
        else if (op.op == NOP_LIST_I64_LOAD_ADD) sljit_emit_op2(c, SLJIT_ADD, d.kind, d.value, d.kind, d.value, element.kind, 3);
        else if (op.op == NOP_LIST_F64_LOAD_ADD) sljit_emit_fop2(c, SLJIT_ADD_F64, d.kind, d.value, d.kind, d.value, element.kind, 3);
        else sljit_emit_op1(c, SLJIT_MOV, d.kind, d.value, element.kind, 3);
        return BindHere(done);
    }

    // 이미 사용한 깊이까지는 비교만 한다. 새로 도달한 깊이에서만 스택을 늘리고 S0을 갱신한다.
    bool ReserveInline(int pc, int slots)
    {
        auto* ready = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_MEM1(SLJIT_S3),
            offsetof(JitVM, reserved), SLJIT_IMM, slots);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S3, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, SLJIT_IMM, pc);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM, slots);
        Call(SLJIT_ARGS3(P, P, W, W), SLJIT_IMM, SLJIT_FUNC_ADDR(JitVM::ReserveInline));
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_S0, 0, SLJIT_R0, 0);
        auto* ok = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_S0, 0, SLJIT_IMM, 0);
        return Exit(Redispatch) && BindHere(ok) && BindHere(ready);
    }

    int inlineRemaining = SVMOperation::MaxInlineOffset;
    int extendedRemaining = 0;

    using InlineBody = SVMOperation[SVMOperation::MaxInlineBody];

    // 호출 창으로 재배치한 본문을 번역한다. 분기는 모두 앞으로만 진행한다.
    bool InlineLeaf(const CNeoVMProgram& program, const SVMOperation& call, int pc, const SFunctionTable& fun,
        const SVMOperation* body, const InlineBody* children = nullptr, int slots = 0,
        int prefix = 0, int tests = 0)
    {
        InlineSite* parent = site;
        InlineSite leaf;
        leaf.parent = parent;
        leaf.depth = parent ? parent->depth + 1 : 0;
        leaf.pc = pc;
        leaf.entry = fun._entryOp;
        leaf.count = prefix ? prefix : fun._endOp - fun._entryOp;
        if (leaf.count <= 0 || leaf.count > SVMOperation::MaxInlineBody ||
            (!parent && !ReserveInline(pc, slots ? slots : fun._stackSlotCount))) return false;
        const Operand dst = Slot(call.n1, true);
        site = &leaf;
        for (int i = tests; i <= leaf.count; ++i)
        {
            for (int j = 0; j < leaf.used; ++j)
            {
                if (leaf.edges[j].second != i) continue;
                Flush();
                if (!BindHere(leaf.edges[j].first)) return false;
            }
            if (i == leaf.count) break;
            if (body[i].op == NOP_CALL_L)
            {
                Flush();
                if (!children || leaf.depth + 1 >= JitVM::MaxInlineDepth ||
                    !InlineLeaf(program, body[i], leaf.entry + i, program.functions[body[i].n23],
                        *children, children + 1)) return false;
                continue;
            }
            if (body[i].op != NOP_RETURN_L && body[i].op != NOP_RETURN)
            {
                if (!Instruction(program, body[i], leaf.entry + i)) return false;
                continue;
            }
            // 반환값 이외의 임시 슬롯은 더 이상 관측되지 않는다.
            const Operand src = Read(Slot(body[i].n1, body[i].op == NOP_RETURN_L));
            if (floating && !SLJIT_IS_MEM(src.kind))
                sljit_emit_fop1(c, SLJIT_MOV_F64, dst.kind, dst.value, src.kind, src.value);
            else
                sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, src.kind, src.value);
            live = 0;
            if (i + 1 < leaf.count && !Jump(sljit_emit_jump(c, SLJIT_JUMP), leaf.entry + leaf.count)) return false;
        }
        site = parent;
        return true;
    }

    struct MathCall
    {
        // Windows x64에서도 저장·복원이 필요 없는 실수 레지스터만 쓴다.
        static constexpr int MaxSteps = 5;
        CNeoVM::ScalarMath target;
        SVMOperation steps[MaxSteps];
        int count;
        int length;
        int next;
    };

    // 인자는 순서대로 한 번씩 채운다. 호출 창을 읽거나 분기·갱신·다른 호출이 끼면 원래 경로를 쓴다.
    bool MatchMath(const CNeoVMProgram& program, const SFunctionTable& fun, int pc, MathCall& math)
    {
        const auto& prepare = program.code[pc];
        if (prepare.op != NOP_PREPARE_CALL || prepare.TableIndex() >= fun._calls.size()) return false;
        const auto& plan = fun._calls[prepare.TableIndex()];
        if (plan.types.size() < 2 || plan.types.size() > 4) return false;
        math.count = static_cast<int>(plan.types.size()) - 1;
        int filled = 0;
        math.length = 0;
        while (filled < math.count)
        {
            if (math.length == MathCall::MaxSteps || ++pc >= fun._endOp) return false;
            auto& op = math.steps[math.length++];
            op = program.code[pc];
            if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(op)) return false;
            if (!(op.argFlag & NEOS_ARG_N1_LOCAL)) return false;
            if (op.n1 == fun.frameCells + 1 + filled) ++filled;
            else if (op.op != NOP_F64_ARITH || op.n1 <= fun._argsCount || op.n1 >= fun.frameCells) return false;

            const unsigned sub = op.argFlag & NEOS_OP_SUB_MASK;
            if (op.op == NOP_MOV && sub == MOV_SUB_IMMEDIATE_FLOAT) continue;
            if ((op.argFlag & NEOS_ARG_N2_LOCAL) && op.n2 >= fun.frameCells) return false;
            if (op.op == NOP_MOV && sub == static_cast<unsigned>(StoragePolicy::Payload)) continue;
            if (op.op != NOP_F64_ARITH || IsArithmeticUpdate(op) ||
                ((op.argFlag & NEOS_ARG_N3_LOCAL) && op.n3 >= fun.frameCells)) return false;
        }
        if (fun._endOp - pc < 3) return false;
        math.next = pc + 2;
        const auto& call = program.code[pc + 1];
        return call.Code() == OP_NATIVECALL_LINKED && call.n2 == math.count &&
            !(call.argFlag & NEOS_OP_CALL_NORESULT) && (call.argFlag & NEOS_ARG_N3_LOCAL) &&
            call.n3 < fun.frameCells && CNeoVM::ResolveScalarMath(call.n1, plan, math.target);
    }

    // 앞 레지스터는 인자, 뒤 레지스터는 중간 계산에 쓴다. 결과 슬롯은 호출이 끝나야 덮어쓴다.
    bool EmitMath(const MathCall& math, int base, int frameCells, Operand dst)
    {
        Flush();
        short locals[MathCall::MaxSteps];
        int next = math.count;
        const auto input = [&](short slot, bool local) -> Operand {
            if (!local) return Slot(slot, false);
            for (int i = next - 1; i >= math.count; --i)
                if (locals[i] == slot) return {SLJIT_FR0 + i, 0};
            return Slot(static_cast<short>(base + slot), true);
        };
        for (int i = 0; i < math.length; ++i)
        {
            const auto& op = math.steps[i];
            const bool intermediate = op.n1 < frameCells;
            const Operand reg{SLJIT_FR0 + (intermediate ? next : op.n1 - frameCells - 1), 0};
            const unsigned sub = op.argFlag & NEOS_OP_SUB_MASK;
            if (op.op == NOP_MOV && sub == MOV_SUB_IMMEDIATE_FLOAT)
            {
                float small;
                std::memcpy(&small, &op.n23, sizeof(small));
                sljit_emit_fset64(c, reg.kind, small);
                continue;
            }
            const Operand a = input(op.n2, op.argFlag & NEOS_ARG_N2_LOCAL);
            if (op.op == NOP_MOV)
                sljit_emit_fop1(c, SLJIT_MOV_F64, reg.kind, 0, a.kind, a.value);
            else
            {
                const Operand b = input(op.n3, op.argFlag & NEOS_ARG_N3_LOCAL);
                if (!Floating(static_cast<ArithmeticOp>(sub), reg, a, b)) return false;
                if (intermediate)
                {
                    // 호출 뒤에도 읽힐 수 있는 지역 슬롯은 기록하고 다음 연산에는 레지스터를 넘긴다.
                    locals[next++] = op.n1;
                    const Operand slot = Slot(static_cast<short>(base + op.n1), true);
                    sljit_emit_fop1(c, SLJIT_MOV_F64, slot.kind, slot.value, reg.kind, 0);
                }
            }
        }
        if (math.count == 1)
            Call(SLJIT_ARGS1(F64, F64), SLJIT_IMM, SLJIT_FUNC_ADDR(math.target.unary));
        else if (math.count == 2)
            Call(SLJIT_ARGS2(F64, F64, F64), SLJIT_IMM, SLJIT_FUNC_ADDR(math.target.binary));
        else
            Call(SLJIT_ARGS3(F64, F64, F64, F64), SLJIT_IMM, SLJIT_FUNC_ADDR(math.target.ternary));
        return sljit_emit_fop1(c, SLJIT_MOV_F64, dst.kind, dst.value, SLJIT_FR0, 0) == SLJIT_SUCCESS;
    }

    // 인자와 전역만 읽는 첫 조건은 실패해도 호출 창을 바꾸지 않는다.
    bool EntryTest(const SFunctionTable& fun, SVMOperation& op)
    {
        auto test = op;
        if (IsRuntimeOpcode(test.op) && !NormalizeRuntimeOp(test)) return false;
        if (test.op != NOP_JMP_NUM_COMPARE && test.op != NOP_JMP_TRUE && test.op != NOP_JMP_FALSE) return false;
        const auto relocate = [&](short& slot) {
            if (slot < 1 || slot > fun._argsCount || slot > SHRT_MAX - caller.frameCells) return false;
            slot = static_cast<short>(caller.frameCells + slot);
            return true;
        };
        if ((op.argFlag & NEOS_ARG_N2_LOCAL) && !relocate(op.n2)) return false;
        return test.op != NOP_JMP_NUM_COMPARE || IsImmediateRuntimeOp(PairFirstRuntimeOpcode(op)) ||
            !(op.argFlag & NEOS_ARG_N3_LOCAL) || relocate(op.n3);
    }

    sljit_jump* EmitEntryTest(const CNeoVMProgram& program, const SVMOperation& op)
    {
        InlineSite test;
        test.entry = 0;
        test.count = op.n1 + 1;
        test.pc = 0;
        site = &test;
        const bool ok = Instruction(program, op, 0);
        site = nullptr;
        return ok && test.used == 1 ? test.edges[0].first : nullptr;
    }

    // 짧은 조기 반환만 펼친다. 반대 경로는 이미 평가한 인자로 원래 JIT 함수를 호출한다.
    bool PartialCall(const CNeoVMProgram& program, const SVMOperation& call, int pc, const SFunctionTable& fun,
        SVMOperation (&body)[SVMOperation::MaxInlineBody])
    {
        const int count = 1 + program.code[fun._entryOp].n1;
        if (count < 2 || count >= fun._endOp - fun._entryOp ||
            count > extendedRemaining || count > SVMOperation::MaxInlineBody) return Invoke(call.op, pc);

        // 실패 지점이 같은 연속 조건만 묶는다. 어느 조건에서 빠져도 인자는 그대로다.
        constexpr int maxTests = 3;
        int tests = 0;
        while (tests < maxTests && tests + 1 < count)
        {
            auto test = program.code[fun._entryOp + tests];
            if (tests + 1 + test.n1 != count || !EntryTest(fun, test)) break;
            body[tests++] = test;
        }
        if (!tests || !program.PrepareInlineBody(caller.frameCells, call, body, true, nullptr, count, tests))
            return Invoke(call.op, pc);
        extendedRemaining -= count;
        sljit_jump* miss[maxTests];
        for (int i = 0; i < tests; ++i)
        {
            miss[i] = EmitEntryTest(program, body[i]);
            if (!miss[i]) return false;
        }
        if (!InlineLeaf(program, call, pc, fun, body, nullptr, 0, count, tests)) return false;
        auto* done = sljit_emit_jump(c, SLJIT_JUMP);
        for (int i = 0; i < tests; ++i)
            if (!BindHere(miss[i])) return false;
        return Invoke(call.op, pc) && BindHere(done);
    }

    // 문자열 임시 슬롯은 한 개만 허용한다. 모든 경로에서 즉시 비교한 뒤 버려야 한다.
    static bool TextRead(const SFunctionTable& fun, const SVMOperation& op)
    {
        return op.op == NOP_CLT_READ && op.argFlag == (NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL |
            static_cast<unsigned>(AccessPath::SequenceOwned)) && op.n2 > 0 && op.n2 <= fun._argsCount &&
            fun.resultPolicy == StoragePolicy::Payload && fun._captures.empty() && fun._calls.empty() &&
            fun.frameCells == fun._localAddCount && fun.ownedCells.size() == 1 &&
            fun.ownedCells[0].policy == StoragePolicy::String && fun.ownedCells[0].offset == op.n3 &&
            op.n3 > fun._argsCount;
    }

    static bool GlobalReturn(const SVMOperation& op)
    {
        // 원본은 문자열 슬롯을 정리하는 프레임이다. 빌려 읽는 경로에서는 그 슬롯을 만들지 않는다.
        return op.op == NOP_RETURN && op.n3 == static_cast<short>(StoragePolicy::Payload) &&
            !(op.argFlag & (NEOS_ARG_N1_LOCAL | NEOS_OP_CALL_NORESULT));
    }

    struct TextSelection
    {
        int first, tail, cost, slots;
        SVMOperation test;
        const ProgramSwitchTable* table = nullptr;
        const SVMOperation* cases = nullptr;
    };

    // switch의 모든 목적지가 바로 상수 또는 전역값을 반환하는지 확인한다.
    static bool MatchTextSwitch(const CNeoVMProgram& program, const SFunctionTable& fun, TextSelection& match)
    {
        const int start = fun._entryOp;
        if (fun._endOp - start < 3 || !TextRead(fun, program.code[start])) return false;
        const auto& op = program.code[start + 1];
        if (op.op != NOP_SWITCH || op.argFlag != (NEOS_ARG_N2_LOCAL | static_cast<unsigned>(SwitchPath::Text)) ||
            op.n2 != program.code[start].n3) return false;
        match.table = &program.switchTables[op.TableIndex()];
        match.cases = program.code.data() + start + 2;
        const auto valid = [&](int offset) {
            return offset >= 0 && offset < fun._endOp - start - 2 && GlobalReturn(match.cases[offset]);
        };
        if (!valid(match.table->defaultOffset)) return false;
        for (const auto& entry : match.table->entries) if (!valid(entry.jumpOffset)) return false;
        return true;
    }

    bool MatchSelection(const CNeoVMProgram& program, const SFunctionTable& fun, TextSelection& match)
    {
        const auto& code = program.code;
        match.cost = fun._endOp - fun._entryOp;
        match.slots = fun._stackSlotCount;
        match.first = match.tail = fun._entryOp;
        if (MatchTextSwitch(program, fun, match)) return true;
        match.test = code[match.first];
        if (EntryTest(fun, match.test)) ++match.first;
        if (fun._endOp - match.first < 4 || !TextRead(fun, code[match.first])) return false;
        const auto& read = code[match.first];
        int i = match.first;
        // 같은 원소와 문자열 리터럴의 동등 비교가 이어지는 구간이다.
        while (fun._endOp - i >= 4 && code[i].op == NOP_CLT_READ)
        {
            const auto& cmp = code[i + 1];
            const int key = cmp.n3 + program.globalBias;
            if (code[i].n1 != read.n1 || code[i].n2 != read.n2 || !TextRead(fun, code[i]) ||
                cmp.op != NOP_JMP_COMPARE || cmp.n1 != 1 || cmp.n2 != read.n3 ||
                cmp.argFlag != (NEOS_ARG_N2_LOCAL | NEOS_OP_COMPARE_INVERT | static_cast<unsigned>(EqualityPath::Text)) ||
                static_cast<size_t>(key) >= program.staticValues.size() || program.staticValues[key]._type != VAR_STRING ||
                !GlobalReturn(code[i + 2])) return false;
            i += 3;
        }
        match.tail = i;
        if (i == match.first || (match.first != fun._entryOp && match.test.n1 != i - match.first)) return false;
        if (fun._endOp - i == 1) return GlobalReturn(code[i]);

        // 기본 경로가 같은 목록의 같은 색인을 받는 switch 함수일 수도 있다.
        if (fun._endOp - i != 3) return false;
        auto move = code[i];
        const auto& call = code[i + 1];
        const auto& ret = code[i + 2];
        if (IsRuntimeOpcode(move.op) && !NormalizeRuntimeOp(move)) return false;
        if (move.op != NOP_MOV || move.argFlag != (NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL) ||
            move.n1 != fun.frameCells + 1 || move.n2 != read.n2 || call.op != NOP_CALL_L ||
            ret.op != NOP_RETURN_L || ret.n3 != static_cast<short>(StoragePolicy::Payload) || ret.n1 != call.n1) return false;
        const auto& child = program.functions[call.n23];
        const int count = child._endOp - child._entryOp;
        if (child._argsCount != 1 || count > SVMOperation::MaxInlineBody || count > extendedRemaining - match.cost ||
            !MatchTextSwitch(program, child, match) || code[child._entryOp].n1 != read.n1) return false;
        match.cost += count;
        match.slots = (std::max)(match.slots, fun.frameCells + child._stackSlotCount);
        return true;
    }

    bool TextCall(const CNeoVMProgram& program, const SVMOperation& call, int pc, const SFunctionTable& fun)
    {
        TextSelection match;
        if (call.n1 >= caller.frameCells || !MatchSelection(program, fun, match) ||
            caller.frameCells > SHRT_MAX - match.slots) return Invoke(call.op, pc);
        extendedRemaining -= match.cost;
        if (!ReserveInline(pc, match.slots)) return false;
        const auto& read = program.code[match.first];
        const Operand list = Slot(read.n1, false);
        const Operand index = Slot(static_cast<short>(caller.frameCells + read.n2), true);
        const Operand dst = Slot(call.n1, true);
        const auto args = [&]() {
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, list.kind, list.value);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, index.kind, index.value);
        };
        sljit_jump* invalid[SVMOperation::MaxInlineBody / 3 + 1];
        int used = 0;
        const bool guarded = match.first != fun._entryOp;
        auto* skip = guarded ? EmitEntryTest(program, match.test) : nullptr;
        for (int i = match.first; i < match.tail; i += 3)
        {
            args();
            const Operand key = Slot(program.code[i + 1].n3, false);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, key.kind, key.value);
            Call(SLJIT_ARGS3(W, P, W, P), SLJIT_IMM, SLJIT_FUNC_ADDR(MatchTextItem));
            invalid[used++] = sljit_emit_cmp(c, SLJIT_SIG_LESS, SLJIT_R0, 0, SLJIT_IMM, 0);
            auto* next = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
            const Operand result = Slot(program.code[i + 2].n1, false);
            sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, result.kind, result.value);
            if (!Jump(sljit_emit_jump(c, SLJIT_JUMP), pc + 1) || !BindHere(next)) return false;
        }
        if (guarded && !BindHere(skip)) return false;
        if (match.table)
        {
            args();
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R2, 0, SLJIT_IMM, reinterpret_cast<sljit_sw>(match.table));
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R3, 0, SLJIT_IMM, reinterpret_cast<sljit_sw>(match.cases));
            Call(SLJIT_ARGS4(W, P, W, P, P), SLJIT_IMM, SLJIT_FUNC_ADDR(TextSwitchSlot));
            invalid[used++] = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, SHRT_MAX + 1);
            sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, SLJIT_MEM2(SLJIT_S1, SLJIT_R0), 3);
        }
        else
        {
            const Operand result = Slot(program.code[match.tail].n1, false);
            sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, result.kind, result.value);
        }
        // 읽기 실패 전까지 결과 슬롯과 인자 창을 건드리지 않아 원래 JIT 호출로 오류를 처리할 수 있다.
        auto* done = sljit_emit_jump(c, SLJIT_JUMP);
        for (int i = 0; i < used; ++i) if (!BindHere(invalid[i])) return false;
        return Invoke(call.op, pc) && BindHere(done);
    }

    struct InlineChain
    {
        InlineBody children[JitVM::MaxInlineDepth - 1];
        int slots = 0;
    };

    // 한 단계에 호출 한 개만 허용한다. 각 호출 창은 바로 위 함수의 지역 슬롯 뒤에서 시작한다.
    int PrepareChain(const CNeoVMProgram& program, const SVMOperation& call, InlineBody& body,
        InlineChain& chain, int budget) const
    {
        int base = caller.frameCells;
        int cost = 0;
        const SVMOperation* next = &call;
        for (int depth = 0; depth < JitVM::MaxInlineDepth; ++depth)
        {
            const auto& fun = program.functions[next->n23];
            const int length = fun._endOp - fun._entryOp;
            if (length <= 0 || length > budget - cost) return 0;
            InlineBody* current = depth ? &chain.children[depth - 1] : &body;
            int index = -1;
            if (!program.PrepareInlineBody(base, *next, *current, true,
                depth + 1 < JitVM::MaxInlineDepth ? &index : nullptr)) return 0;
            cost += length;
            chain.slots = (std::max)(chain.slots, base - caller.frameCells + fun._stackSlotCount);
            if (index < 0) return depth && fun._stackSlotCount == fun.frameCells ? cost : 0;
            base += fun.frameCells;
            next = *current + index;
        }
        return 0;
    }

    // 바깥 호출과 반환, 안쪽 반환을 합쳐 최소 세 명령이다. 역순으로 예약하고 생성 순서로 꺼낸다.
    int loopChains[SVMOperation::MaxInlineOffset / 3];
    int loopChainCount = 0;
    void ReserveLoopChain(const CNeoVMProgram& program, const SVMOperation& call, int pc)
    {
        const auto& fun = program.functions[call.n23];
        if (fun._stackSlotCount == fun.frameCells || !fun._calls.empty() || !fun.ownedCells.empty()) return;
        InlineBody body;
        InlineChain chain;
        const int cost = PrepareChain(program, call, body, chain, extendedRemaining);
        if (!cost) return;
        extendedRemaining -= cost;
        loopChains[loopChainCount++] = pc;
    }

    bool ExtendedCall(const CNeoVMProgram& program, const SVMOperation& call, int pc, const SFunctionTable& fun,
        SVMOperation (&body)[SVMOperation::MaxInlineBody])
    {
        if (loopChainCount && loopChains[loopChainCount - 1] == pc)
        {
            --loopChainCount;
            InlineChain chain;
            return PrepareChain(program, call, body, chain, SVMOperation::MaxInlineOffset) &&
                InlineLeaf(program, call, pc, fun, body, chain.children, chain.slots);
        }
        const int count = fun._endOp - fun._entryOp;
        if (count <= 0 || extendedRemaining <= 0) return Invoke(call.op, pc);
        if (count > extendedRemaining || count > SVMOperation::MaxInlineBody)
            return PartialCall(program, call, pc, fun, body);
        if (!fun.ownedCells.empty()) return TextCall(program, call, pc, fun);
        if (!fun._calls.empty())
        {
            // 순수 수학 호출의 결과를 그대로 반환하는 짧은 함수다.
            MathCall math;
            const auto& ret = program.code[fun._endOp - 1];
            if (fun.resultPolicy != StoragePolicy::Payload || !fun._captures.empty() || !fun.ownedCells.empty() ||
                call.n1 >= caller.frameCells || caller.frameCells > SHRT_MAX - fun._stackSlotCount ||
                ret.op != NOP_RETURN_L || !(ret.n3 & RETURN_PAYLOAD_FRAME) ||
                !MatchMath(program, fun, fun._entryOp, math) || math.next != fun._endOp - 1 ||
                program.code[math.next - 1].n3 != ret.n1) return PartialCall(program, call, pc, fun, body);
            extendedRemaining -= count;
            return ReserveInline(pc, fun._stackSlotCount) && EmitMath(math, caller.frameCells, fun.frameCells, Slot(call.n1, true));
        }

        InlineChain chain;
        const int cost = PrepareChain(program, call, body, chain, extendedRemaining);
        if (!cost) return PartialCall(program, call, pc, fun, body);
        extendedRemaining -= cost;
        return InlineLeaf(program, call, pc, fun, body, chain.children, chain.slots);
    }

    bool ScriptCall(const CNeoVMProgram& program, const SVMOperation& call, int pc)
    {
        if (call.op != NOP_CALL_L || call.n23 <= 0 ||
            static_cast<size_t>(call.n23) >= program.functions.size()) return Invoke(call.op, pc);
        const auto& fun = program.functions[call.n23];
        const auto general = [&]() {
            if (call.InlineOffset())
                return InlineLeaf(program, call, pc, fun,
                    program.inlineCode.data() + caller.inlineBase + call.InlineOffset() - 1);
            // 추가 후보는 컴파일할 때만 검사한다. 공유 프로그램과 인터프리터의 호출 위치는 바뀌지 않는다.
            const int count = fun._endOp - fun._entryOp;
            SVMOperation body[SVMOperation::MaxInlineBody];
            if (count <= inlineRemaining && program.PrepareInlineBody(caller.frameCells, call, body, true))
            {
                inlineRemaining -= count;
                return InlineLeaf(program, call, pc, fun, body);
            }
            return ExtendedCall(program, call, pc, fun, body);
        };
        // 인자 하나와 상수만 쓰는 두 명령은 임시 슬롯을 거치지 않고 결과를 바로 쓴다.
        if (!caller._calls.empty() || fun._argsCount != 1 || !fun._captures.empty() ||
            !fun.ownedCells.empty() || fun.resultPolicy != StoragePolicy::Payload ||
            caller.frameCells + 1 >= caller._stackSlotCount || caller.frameCells >= 32767) return general();
        if (fun._endOp - fun._entryOp < 2) return general();
        auto op = program.code[fun._entryOp];
        const auto ret = program.code[fun._entryOp + 1];
        // 직접 재귀에서 첫 조건이 성립하면 인자 자체를 반환하는 경로다.
        if (&caller == &fun && op.op == NOP_RT_JMP_I64_LT_IMM && (op.argFlag & NEOS_OP_COMPARE_INVERT) &&
            (op.argFlag & NEOS_ARG_N2_LOCAL) && op.n2 == 1 && op.n1 == 1 && ret.op == NOP_RETURN_L && ret.n1 == 1)
        {
            const Operand arg = Slot(static_cast<short>(caller.frameCells + 1), true);
            const Operand dst = Slot(call.n1, true);
            auto* recurse = sljit_emit_cmp(c, SLJIT_SIG_GREATER_EQUAL, arg.kind, arg.value, SLJIT_IMM, op.n3);
            sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, arg.kind, arg.value);
            auto* done = sljit_emit_jump(c, SLJIT_JUMP);
            return BindHere(recurse) && Invoke(call.op, pc) && BindHere(done);
        }
        if (fun._endOp - fun._entryOp != 2) return general();
        const bool imm = IsImmediateRuntimeOp(PairFirstRuntimeOpcode(op));
        if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(op)) return general();
        if (op.op != NOP_I64_ARITH || IsArithmeticUpdate(op) || !(op.argFlag & NEOS_ARG_N1_LOCAL) ||
            !(op.argFlag & NEOS_ARG_N2_LOCAL) || op.n2 != 1 || (op.argFlag & NEOS_ARG_N3_LOCAL) ||
            (!imm && op.n3 < 0) || ret.op != NOP_RETURN_L || ret.n1 != op.n1) return general();
        const auto kind = static_cast<ArithmeticOp>(op.argFlag & NEOS_OP_SUB_MASK);
        if (kind != ArithmeticOp::Add && kind != ArithmeticOp::Sub && kind != ArithmeticOp::Mul) return general();
        const Operand rhs = imm ? Operand{SLJIT_IMM, op.n3} : Slot(op.n3, false);
        return Integer(kind, Slot(call.n1, true), Slot(static_cast<short>(caller.frameCells + 1), true), rhs, pc);
    }

    // 로더가 확인한 값 복사와 직접 호출 사이에는 소유권 정리나 재진입이 없다.
    bool PlainWindow(const CNeoVMProgram& program, const SVMOperation& prepare, int pc) const
    {
        const auto& plan = caller._calls[prepare.TableIndex()];
        if (prepare.n3 || prepare.n2 < 0 || plan.types.size() != static_cast<size_t>(prepare.n2) + 1 ||
            plan.keepMask || plan.zeroFirst != plan.zeroEnd || caller._endOp - pc <= prepare.n2 + 1) return false;
        const auto code = program.code[pc + prepare.n2 + 1].op;
        return code == NOP_CALL || code == NOP_CALL_L;
    }

    // 인자가 없는 내장 길이 조회만 처리한다. null은 원래 호출 위치에서 같은 오류를 내야 한다.
    bool Length(const CNeoVMProgram& program, const SVMOperation& prepare, int pc)
    {
        const auto& call = program.code[pc + 1];
        const auto& plan = caller._calls[prepare.TableIndex()];
        if (call.n3 != 0 || plan.types.size() != 1 || plan.types[0] != VAR_INT ||
            plan.zeroFirst != plan.zeroEnd || plan.keepMask || caller.frameCells >= caller._stackSlotCount)
            return Invoke(prepare.op, pc);
        static const int listLength = CNeoVM::FindApiIndex("list.len");
        static const int arrayLength = CNeoVM::FindApiIndex("array.len");
        const auto path = static_cast<ReceiverPath>(call.argFlag & NEOS_OP_SUB_MASK);
        sljit_sw offset;
        if (path == ReceiverPath::List && call.n2 == listLength)
        {
            ListInfo layout{};
            offset = reinterpret_cast<const char*>(&layout._itemCount) - reinterpret_cast<const char*>(&layout);
        }
        else if (path == ReceiverPath::Array && call.n2 == arrayLength)
        {
            ArrayInfo layout{};
            offset = reinterpret_cast<const char*>(&layout._count) - reinterpret_cast<const char*>(&layout);
        }
        else return Invoke(prepare.op, pc);
        const Operand receiver = Slot(call.n1, call.argFlag & NEOS_ARG_N1_LOCAL);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, receiver.kind, receiver.value);
        auto* missing = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!(call.argFlag & NEOS_OP_CALL_NORESULT))
        {
            // 길이는 32비트지만 앞선 호출의 주소가 남을 수 있어 결과 슬롯 전체를 쓴다.
            sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R1, 0, SLJIT_MEM1(SLJIT_R0), offset);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_S0), caller.frameCells * sizeof(VarInfo), SLJIT_R1, 0);
        }
        return Jump(sljit_emit_jump(c, SLJIT_JUMP), pc + 2) && BindHere(missing) && Invoke(prepare.op, pc);
    }

    bool Instruction(const CNeoVMProgram& program, SVMOperation op, int pc)
    {
        // 묶음의 뒤 명령도 독립된 분기 대상이므로 한 명령씩 복원해 번역한다.
        const bool intRange = op.op == NOP_RT_JMP_I64_RANGE_INSIDE || op.op == NOP_RT_JMP_I64_RANGE_OUTSIDE;
        const bool floatRange = op.op == NOP_RT_JMP_F64_RANGE_INSIDE || op.op == NOP_RT_JMP_F64_RANGE_OUTSIDE;
        const bool immediate = IsImmediateRuntimeOp(PairFirstRuntimeOpcode(op));
        if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(op)) return false;
        const unsigned sub = op.argFlag & NEOS_OP_SUB_MASK;
        const Operand d = Slot(op.n1, op.argFlag & NEOS_ARG_N1_LOCAL);
        Operand a = Slot(op.n2, op.argFlag & NEOS_ARG_N2_LOCAL);
        Operand b = immediate ? Operand{SLJIT_IMM, op.n3} : Slot(op.n3, op.argFlag & NEOS_ARG_N3_LOCAL);
        const int target = pc + 1 + op.n1;
        const Operand loaded = row.loaded;
        row.loaded = {};
        if (!IsRowOperation(op.op))
        {
            // 큰 필드의 읽기와 쓰기 사이에 있는 덧셈·뺄셈만 행 주소를 보존한다.
            if ((op.op == NOP_I64_ARITH || op.op == NOP_F64_ARITH) &&
                (sub == static_cast<unsigned>(ArithmeticOp::Add) || sub == static_cast<unsigned>(ArithmeticOp::Sub)))
                row.Overwrite(d);
            // 비교 분기의 다음 명령은 R0과 R2를 이어 쓴다. 점프 대상은 합류점에서 초기화한다.
            else if (op.op != NOP_JMP_NUM_COMPARE && op.op != NOP_JMP_TRUE && op.op != NOP_JMP_FALSE)
                row.field = -1;
        }
        if (optimize && (op.op == NOP_I64_ARITH || op.op == NOP_F64_ARITH))
        {
            const auto kind = static_cast<ArithmeticOp>(sub);
            const bool fp = op.op == NOP_F64_ARITH;
            if (fp || kind == ArithmeticOp::Add || kind == ArithmeticOp::Sub || kind == ArithmeticOp::Mul ||
                kind == ArithmeticOp::BitAnd || kind == ArithmeticOp::BitOr || kind == ArithmeticOp::BitXor)
            {
                SelectBank(fp);
                const bool update = IsArithmeticUpdate(op);
                const Operand lhs = Read(update ? d : a), rhs = Read(update ? a : b);
                const Operand dst = Write(d);
                return fp ? Floating(kind, dst, lhs, rhs) : Integer(kind, dst, lhs, rhs, pc);
            }
        }
        // 정수 원본은 실수 레지스터로 전환해도 값이 남는다. 변환 직후 산술에 그대로 넘긴다.
        if (optimize && op.Code() == OP_I64_TO_F64)
        {
            const Operand src = floating ? a : Read(a);
            if (floating && Read(a).kind != a.kind) Flush();
            SelectBank(true);
            const Operand dst = Write(d);
            return sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_SW, dst.kind, dst.value, src.kind, src.value) == SLJIT_SUCCESS;
        }
        // 분기 양쪽에 필요한 슬롯은 그대로 기록하고 비교 자체에는 살아 있는 값을 쓴다.
        if (optimize && op.op == NOP_JMP_NUM_COMPARE && floating == ((sub & 8) != 0))
        {
            a = Read(a);
            b = Read(b);
        }
        Flush();
        switch (op.op)
        {
        case NOP_MOV:
            if (sub == static_cast<unsigned>(StoragePolicy::Payload))
                return sljit_emit_op1(c, SLJIT_MOV, d.kind, d.value, a.kind, a.value) == SLJIT_SUCCESS;
            if (sub == MOV_SUB_IMMEDIATE_INT)
                return sljit_emit_op1(c, SLJIT_MOV, d.kind, d.value, SLJIT_IMM, op.n23) == SLJIT_SUCCESS;
            if (sub == MOV_SUB_IMMEDIATE_FLOAT)
            {
                float small;
                std::memcpy(&small, &op.n23, sizeof(small));
                const double value = small;
                sljit_sw bits;
                std::memcpy(&bits, &value, sizeof(bits));
                return sljit_emit_op1(c, SLJIT_MOV, d.kind, d.value, SLJIT_IMM, bits) == SLJIT_SUCCESS;
            }
            return Invoke(op.op, pc);
        case NOP_LOG_NOT:
            sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, a.kind, a.value);
            return StoreBool(sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0), d);
        case NOP_JMP: return Jump(sljit_emit_jump(c, SLJIT_JUMP), target);
        case NOP_JMP_FALSE:
        case NOP_JMP_TRUE:
        {
            const bool reuse = row.boolean && loaded == a;
            if (!reuse) sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R1, 0, a.kind, a.value);
            return Jump(sljit_emit_cmp(c, op.op == NOP_JMP_TRUE ? SLJIT_NOT_EQUAL : SLJIT_EQUAL,
                SLJIT_R1, 0, SLJIT_IMM, 0), target);
        }
        case NOP_JMP_COMPARE: return Invoke(op.op, pc, target);
        case NOP_JMP_FOR:
            sljit_emit_op2(c, SLJIT_ADD, SLJIT_R0, 0, a.kind, a.value, SLJIT_IMM, 1);
            sljit_emit_op1(c, SLJIT_MOV, a.kind, a.value, SLJIT_R0, 0);
            return Jump(sljit_emit_cmp(c, SLJIT_SIG_LESS, SLJIT_R0, 0, a.kind, a.value + sizeof(VarInfo)), target);
        case NOP_JMP_FOREACH: return Invoke(op.op, pc, target);
        case NOP_CALL:
        case NOP_CALL_L:
            return ScriptCall(program, op, pc);
        case NOP_JMP_RANGE:
        {
            if (!floatRange && !intRange) return Invoke(op.op, pc, target);
            const auto& range = program.rangeJumps[static_cast<u16>(op.n3)];
            const Operand lo = Slot(range.lower, range.flags & NEOS_RANGE_LOWER_LOCAL);
            const Operand hi = Slot(range.upper, range.flags & NEOS_RANGE_UPPER_LOCAL);
            const bool inside = op.Code() == OP_JMP_RANGE_INSIDE;
            if (intRange)
            {
                auto* low = sljit_emit_cmp(c, range.flags & NEOS_RANGE_LOWER_INCLUSIVE ? SLJIT_SIG_GREATER : SLJIT_SIG_GREATER_EQUAL,
                    lo.kind, lo.value, a.kind, a.value);
                auto* high = sljit_emit_cmp(c, range.flags & NEOS_RANGE_UPPER_INCLUSIVE ? SLJIT_SIG_GREATER : SLJIT_SIG_GREATER_EQUAL,
                    a.kind, a.value, hi.kind, hi.value);
                if (!inside) return Jump(low, target) && Jump(high, target);
                return Jump(sljit_emit_jump(c, SLJIT_JUMP), target) && BindHere(low) && BindHere(high);
            }
            const int greater = inside ? SLJIT_ORDERED_GREATER : SLJIT_UNORDERED_OR_GREATER;
            const int ge = inside ? SLJIT_ORDERED_GREATER_EQUAL : SLJIT_UNORDERED_OR_GREATER_EQUAL;
            auto* low = sljit_emit_fcmp(c, range.flags & NEOS_RANGE_LOWER_INCLUSIVE ? greater : ge,
                lo.kind, lo.value, a.kind, a.value);
            auto* high = sljit_emit_fcmp(c, range.flags & NEOS_RANGE_UPPER_INCLUSIVE ? greater : ge,
                a.kind, a.value, hi.kind, hi.value);
            if (!inside) return Jump(low, target) && Jump(high, target);
            return Jump(sljit_emit_jump(c, SLJIT_JUMP), target) && BindHere(low) && BindHere(high);
        }
        case NOP_I64_ARITH:
        case NOP_F64_ARITH:
        {
            const bool update = IsArithmeticUpdate(op);
            const auto kind = static_cast<ArithmeticOp>(sub);
            return op.op == NOP_I64_ARITH ? Integer(kind, d, update ? d : a, update ? a : b, pc)
                                          : Floating(kind, d, update ? d : a, update ? a : b);
        }
        case NOP_NUM_CONVERT:
            if (op.Code() == OP_I64_TO_F64)
                return sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_SW, d.kind, d.value, a.kind, a.value) == SLJIT_SUCCESS;
            if (op.Code() != OP_F64_TO_I64) return false;
        {
            // x64는 변환 실패와 최솟값이 같은 결과다. 이때만 공통 변환기로 원래 값을 확인한다.
            sljit_emit_fop1(c, SLJIT_CONV_SW_FROM_F64, SLJIT_R0, 0, a.kind, a.value);
#if SLJIT_CONV_NAN_FLOAT != SLJIT_CONV_RESULT_ZERO || SLJIT_CONV_MAX_FLOAT != SLJIT_CONV_RESULT_MAX_INT
            auto* regular = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, NS_INT_MIN);
            sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, a.kind, a.value);
            const auto convert = static_cast<NS_INT (*)(double)>(&NeoFloatToInt);
            Call(SLJIT_ARGS1(W, F64), SLJIT_IMM, SLJIT_FUNC_ADDR(convert));
            if (!BindHere(regular)) return false;
#endif
            SelectBank(false);
            const Operand dst = optimize ? Write(d) : d;
            return sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, SLJIT_R0, 0) == SLJIT_SUCCESS;
        }
        case NOP_NUM_COMPARE:
        case NOP_JMP_NUM_COMPARE:
        {
            // ComparisonOp 순서다. 반전은 NaN도 포함한 전체 조건에 적용한다.
            static const int integers[] = {SLJIT_EQUAL, SLJIT_SIG_LESS, SLJIT_SIG_LESS_EQUAL,
                SLJIT_NOT_EQUAL, SLJIT_SIG_GREATER, SLJIT_SIG_GREATER_EQUAL};
            static const int doubles[] = {SLJIT_ORDERED_EQUAL, SLJIT_ORDERED_LESS, SLJIT_ORDERED_LESS_EQUAL,
                SLJIT_UNORDERED_OR_NOT_EQUAL, SLJIT_ORDERED_GREATER, SLJIT_ORDERED_GREATER_EQUAL};
            const bool fp = (sub & 8) != 0;
            if (loaded.kind && !row.boolean && (loaded == a || loaded == b))
            {
                if (fp) sljit_emit_fcopy(c, SLJIT_COPY_TO_F64, SLJIT_FR0, SLJIT_R1);
                const Operand value{fp ? SLJIT_FR0 : SLJIT_R1, 0};
                if (loaded == a) a = value;
                if (loaded == b) b = value;
            }
            const unsigned index = sub & 7;
            if (index >= 6) return false;
            const int test = (fp ? doubles[index] : integers[index]) ^ ((op.argFlag & NEOS_OP_COMPARE_INVERT) != 0);
            auto* yes = fp ? sljit_emit_fcmp(c, test, a.kind, a.value, b.kind, b.value)
                           : sljit_emit_cmp(c, test, a.kind, a.value, b.kind, b.value);
            return op.op == NOP_NUM_COMPARE ? StoreBool(yes, d) : Jump(yes, target);
        }
        case NOP_V2:
            if (sub != static_cast<unsigned>(VectorOp::Get)) return Invoke(op.op, pc);
            if (op.n3 < 0 || op.n3 > 1) return false;
            return sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_F32, d.kind, d.value,
                a.kind, a.value + op.n3 * static_cast<sljit_sw>(sizeof(float))) == SLJIT_SUCCESS;
        case NOP_ARRAY_BOOL_GET:
        case NOP_ARRAY_I64_GET:
        case NOP_ARRAY_F64_GET:
            return Array(op.op, a, b, d, pc);
        case NOP_ROW_LOAD:
        case NOP_ROW_STORE:
        case NOP_ROW_UPDATE:
        case NOP_ROW_BOOL:
            return Row(op, d, a, pc);
        case NOP_LIST_NUMBER_LOAD:
        case NOP_LIST_NUMBER_STORE:
        case NOP_LIST_BOOL_LOAD:
        case NOP_LIST_BOOL_STORE:
        case NOP_LIST_I64_LOAD_ADD:
        case NOP_LIST_F64_LOAD_ADD:
            return List(op, d, a, b, pc);
        case NOP_MAP_STR_NUMBER_LOAD:
        case NOP_MAP_STR_I64_LOAD_ADD:
        case NOP_MAP_STR_F64_LOAD_ADD:
            return MapRead(program, op, d, a, b, pc);
        case NOP_ARRAY_I64_STORE:
        case NOP_ARRAY_F64_STORE:
            return Array(op.op, d, a, b, pc);
        case NOP_PREPARE_CALL:
        {
            if (op.TableIndex() >= caller._calls.size()) return false;
            if (PlainWindow(program, op, pc)) return true;
            if (caller._endOp - pc > 2 && program.code[pc + 1].op == NOP_APICALL)
                return Length(program, op, pc);
            MathCall math;
            if (!MatchMath(program, caller, pc, math)) return Invoke(op.op, pc);
            // 중간 위치에서 재개할 때 쓸 원본 레이블과 처리기는 유지한다.
            const auto& call = program.code[math.next - 1];
            return EmitMath(math, 0, caller.frameCells, Slot(call.n3, true)) && Jump(sljit_emit_jump(c, SLJIT_JUMP), math.next);
        }
        default: return Invoke(op.op, pc);
        }
    }

public:
    Emitter(sljit_compiler* compiler, const SFunctionTable& fun, bool hot)
        : c(compiler), start(fun._entryOp), labels(fun._endOp - start), caller(fun), optimize(hot) {}

    bool canOptimize = false;

    void SaveTargets(std::vector<void*>& published)
    {
        for (std::size_t i = 0; i < targets.size(); ++i)
            targets[i] = reinterpret_cast<void*>(sljit_get_label_addr(labels[i]));
        published.swap(targets);
    }

    bool Build(const CNeoVMProgram& program)
    {
        for (int pc = start; pc < caller._endOp; ++pc)
        {
            const auto& op = program.code[pc];
            // 로더가 이미 선택한 호출을 먼저 확보하고 남은 용량만 새 후보에 쓴다.
            if (op.op == NOP_CALL_L && op.InlineOffset())
            {
                const auto& fun = program.functions[op.n23];
                inlineRemaining -= fun._endOp - fun._entryOp;
            }
            const auto code = PairFirstRuntimeOpcode(op);
            if (code == NOP_MAP_STR_NUMBER_LOAD || code == NOP_MAP_STR_I64_LOAD_ADD ||
                code == NOP_MAP_STR_F64_LOAD_ADD) ++sites;
        }
        if (sites > 32) sites = 0;
        extendedRemaining = inlineRemaining;
        std::vector<bool> join(labels.size());
        bool hasSwitch = false, hasLoop = false;
        SVMOperation previous{};
        for (int i = 0; i < static_cast<int>(labels.size()); ++i)
        {
            auto op = program.code[start + i];
            // 기존 단일 함수 인라인을 밀어내지 않도록 중첩 호출과 수학 호출의 예산을 따로 계산한다.
            if (op.op == NOP_CALL_L && !op.InlineOffset() && extendedRemaining > 0)
            {
                const auto& fun = program.functions[op.n23];
                const int count = fun._endOp - fun._entryOp;
                SVMOperation body[SVMOperation::MaxInlineBody];
                if (count <= extendedRemaining && program.PrepareInlineBody(caller.frameCells, op, body, true))
                    extendedRemaining -= count;
            }
            if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(op)) return false;
            const bool arithmetic = op.op == NOP_I64_ARITH || op.op == NOP_F64_ARITH;
            const bool result = (previous.op == NOP_I64_ARITH || previous.op == NOP_F64_ARITH) &&
                (previous.argFlag & NEOS_ARG_N1_LOCAL);
            const bool sameRow = IsRowOperation(previous.op) && IsRowOperation(op.op) &&
                previous.n2 == op.n2 && previous.n3 == op.n3 &&
                !((previous.argFlag ^ op.argFlag) & NEOS_ARG_N2_LOCAL);
            const bool wideUpdate = previous.op == NOP_ROW_LOAD && arithmetic && start + i + 1 < caller._endOp &&
                program.code[start + i + 1].op == NOP_ROW_STORE;
            if (sameRow || wideUpdate || (result && (previous.op == op.op || op.op == NOP_JMP_NUM_COMPARE)) ||
                (previous.op == NOP_ROW_LOAD && (op.op == NOP_NUM_COMPARE || op.op == NOP_JMP_NUM_COMPARE)) ||
                (previous.op == NOP_ROW_BOOL && (op.op == NOP_JMP_FALSE || op.op == NOP_JMP_TRUE))) canOptimize = true;
            previous = op;
            if (op.op == NOP_SWITCH)
            {
                hasSwitch = true;
                const auto& table = program.switchTables[static_cast<u16>(op.n1)];
                const auto mark = [&](int delta) {
                    const auto target = static_cast<std::int64_t>(i) + 1 + delta;
                    if (target < 0 || static_cast<std::size_t>(target) >= join.size()) return false;
                    join[static_cast<std::size_t>(target)] = true;
                    return true;
                };
                if (!mark(table.defaultOffset)) return false;
                for (const auto& entry : table.entries)
                    if (!mark(entry.jumpOffset)) return false;
            }
            if (op.op == NOP_JMP || op.op == NOP_JMP_TRUE || op.op == NOP_JMP_FALSE ||
                op.op == NOP_JMP_FOR || op.op == NOP_JMP_NUM_COMPARE || op.op == NOP_JMP_RANGE ||
                op.op == NOP_JMP_COMPARE || op.op == NOP_JMP_FOREACH)
            {
                const int target = i + 1 + op.n1;
                if (target < 0 || target >= static_cast<int>(labels.size())) return false;
                join[target] = true;
                if (target <= i) hasLoop = true;
            }
        }
        if (hasLoop && (optimize || !canOptimize || extendedRemaining >= 3)) SelectLoopSites(program);
        if (sljit_emit_enter(c, 0, SLJIT_ARGS4(W, P, P, P, P), (5 + viewCount) | SLJIT_ENTER_FLOAT((optimize ? 8 : MathCall::MaxSteps)),
            4 + viewCount, sites * 2 * sizeof(sljit_sw))) return false;
        ClearViews();
        ClearMapCache();
        // 생성 코드가 표의 주소를 사용하므로 크기는 여기에서 확정하고 발행할 때 소유권만 옮긴다.
        if (!optimize || hasSwitch) targets.resize(labels.size());
        // 중간 위치는 항상 기준 코드에서만 재개한다. 최적화 코드의 레지스터 상태는 복원하지 않는다.
        if (!optimize)
        {
            auto* initial = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_S2, 0, SLJIT_IMM, 0);
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_S2, 0);
            sljit_emit_ijump(c, SLJIT_JUMP, SLJIT_R0, 0);
            if (!BindHere(initial)) return false;
        }
        for (std::size_t i = 0; i < labels.size(); ++i)
        {
            const int pc = start + static_cast<int>(i);
            if (join[i])
            {
                row = RowState{};
                Flush();
            }
            labels[i] = sljit_emit_label(c);
            if (!labels[i] || !Instruction(program, program.code[pc], pc)) return false;
        }
        if (!Exit(CompileFailed)) return false;
        for (const auto& edge : jumps) sljit_set_label(edge.first, labels[edge.second]);
        return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
};

} // namespace

class C1State
{
    friend struct JitVM;
    CodeCache cache;
    // 발행 후에는 진입점과 재개 표가 바뀌지 않는다. 실행 통계만 동기화한다.
    struct Tier
    {
        Entry entry = nullptr;
        Entry base = nullptr;
        std::vector<void*> targets;
        std::vector<void*> optimizedTargets;
    };
    std::unique_ptr<Tier[]> entries;
    std::mutex statsLock;
    JitStats stats;

    static std::uint32_t Key(int id, bool hot)
    {
        return static_cast<std::uint32_t>(id) | (hot ? 0x80000000u : 0u);
    }

    bool Emit(const CNeoVMProgram& program, int id, bool hot, bool* eligible = nullptr)
    {
        const SFunctionTable& fun = program.functions[id];
        std::unique_ptr<sljit_compiler, decltype(&sljit_free_compiler)> compiler(
            sljit_create_compiler(nullptr), sljit_free_compiler);
        if (!compiler) return false;
        Emitter emitter(compiler.get(), fun, hot);
        if (!emitter.Build(program)) return false;
        if (!cache.Append(Key(id, hot), compiler.get())) return false;
        emitter.SaveTargets(hot ? entries[id].optimizedTargets : entries[id].targets);
        if (eligible) *eligible = emitter.canOptimize;
        return true;
    }

    void Optimize(const CNeoVMProgram& program, const std::vector<int>& candidates)
    {
        // 필수 코드는 이미 발행했다. 추가 할당 실패 시 완성된 블록만 사용한다.
        try
        {
            for (int id : candidates)
                if (!Emit(program, id, true)) break;
            if (cache.HasPending() && !cache.Publish()) cache.Discard();
        }
        catch (const std::bad_alloc&) { cache.Discard(); }

        for (int id : candidates)
        {
            Tier& tier = entries[id];
            if (void* code = cache.Find(Key(id, true)))
            {
                tier.entry = reinterpret_cast<Entry>(code);
                ++stats.optimizedFunctions;
            }
            else std::vector<void*>().swap(tier.optimizedTargets);
        }
    }

public:
    C1State(std::size_t count, std::size_t byteLimit) : cache(byteLimit), entries(new Tier[count]) {}

    bool CompileAll(const CNeoVMProgram& program, std::string* error, std::chrono::steady_clock::time_point start)
    {
        const auto& ids = program.FunctionIdsInCodeOrder();
        std::vector<int> candidates;
        for (int id : ids)
        {
            bool eligible;
            if (!Emit(program, id, false, &eligible))
            {
                if (error) *error = "JIT compilation failed at function #" + std::to_string(id) +
                    " (code cache limit, executable memory or unsupported function)";
                return false;
            }
            if (eligible) candidates.push_back(id);
        }
        if (!cache.Publish())
        {
            if (error) *error = "JIT baseline code publication failed";
            return false;
        }
        for (int id : ids)
        {
            auto& tier = entries[id];
            tier.entry = tier.base = reinterpret_cast<Entry>(cache.Find(id));
            if (!tier.base)
            {
                if (error) *error = "Missing JIT baseline entry";
                return false;
            }
        }
        stats.compiledFunctions = ids.size();
        Optimize(program, candidates);
        stats.codeBytes = cache.MappedBytes();
        // 실행 중에는 함수 ID로 배열을 직접 읽는다.
        cache.ReleaseIndex();
        stats.prepareNanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
        return true;
    }

    JitStats Stats()
    {
        std::lock_guard<std::mutex> guard(statsLock);
        return stats;
    }
};

bool PrepareProgram(CNeoVMProgram& program, std::string* error, std::size_t byteLimit)
{
    if (program.jitState.load(std::memory_order_acquire)) return true;
    std::call_once(program.jitPrepare, [&]() {
        try
        {
            // PrepareJit의 최초 코드 생성만 잰다. 다른 스레드의 대기와 캐시 조회는 제외한다.
            const auto start = std::chrono::steady_clock::now();
            std::unique_ptr<C1State> state(new C1State(program.functions.size(), byteLimit));
            if (state->CompileAll(program, error, start))
                program.jitState.store(state.release(), std::memory_order_release);
        }
        catch (const std::bad_alloc&)
        {
            if (error) *error = "JIT compilation failed: out of memory";
        }
    });
    if (program.jitState.load(std::memory_order_acquire)) return true;
    if (error && error->empty()) *error = "JIT program preparation failed";
    return false;
}

void Destroy(C1State* state) { delete state; }

JitVM::JitVM(NeoScript::CNeoVMWorker& vm, NeoScript::CNeoVMProgram& image)
    : worker(&vm), program(&image), state(image.jitState.load(std::memory_order_acquire))
{
}

JitVM::~JitVM()
{
    if (!state) return;
    std::lock_guard<std::mutex> guard(state->statsLock);
    state->stats.nativeCalls += calls;
    state->stats.directCalls += direct;
    state->stats.resumedEntries += resumes;
    state->stats.guardFailures += guardFailed;
    state->stats.compileFailures += compileFailed;
}

std::intptr_t JitVM::Target(int id)
{
    ++calls;
    ++direct;
    return reinterpret_cast<std::intptr_t>(state->entries[id].entry);
}

int JitVM::Enter(int id, int pc)
{
    if (!state || id < 0 || static_cast<size_t>(id) >= program->functions.size()) return CompileFailed;
    const auto& fun = program->functions[id];
    if (pc < fun._entryOp || pc >= fun._endOp) return CompileFailed;
    const auto& tier = state->entries[id];
    Entry entry = tier.entry;
    void* resume = nullptr;
    if (pc == fun._entryOp) ++calls;
    else
    {
        entry = tier.base;
        resume = tier.targets[pc - fun._entryOp];
        ++resumes;
    }
    return static_cast<int>(entry(frame, globals, resume, this));
}

JitStats ReadStats(const NeoScript::CNeoVMProgram& program)
{
    const auto state = program.jitState.load(std::memory_order_acquire);
    JitStats stats = state ? state->Stats() : JitStats();
    stats.available = true;
    return stats;
}

} // namespace Jit
} // namespace NeoCore
