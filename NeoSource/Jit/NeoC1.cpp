#include "NeoC1.h"
#include "NeoJitCodeCache.h"
#include "NeoSljit.h"
#include "../NeoVMProgram.h"
#include "../NeoNumeric.h"
#include "../NeoCoreOptions.h"
#include <mutex>
#include <atomic>

namespace NeoCore {
namespace Jit {
namespace {

using namespace NeoScript;
using Entry = sljit_sw (*)(void*, void*, sljit_sw, sljit_sw*);
static_assert(sizeof(sljit_sw) == sizeof(VarInfo), "C1 requires 64-bit VM slots");

struct Operand
{
    int kind;
    sljit_sw value;
};

Operand Slot(short index, bool local)
{
    return {SLJIT_MEM1(local ? SLJIT_S0 : SLJIT_S1), sljit_sw(index) * sljit_sw(sizeof(VarInfo))};
}

VarInfo* FindText(MapInfo* map, StringInfo* key)
{
    return map && key && key->_interned ? map->FindInternedString(key) : nullptr;
}

// 피연산자 검증과 슬롯 재배치가 끝난 함수만 받는다. 두 기준 주소는 호출 시점의 값이다.
class Emitter
{
    sljit_compiler* c;
    const int start;
    std::vector<sljit_label*> labels;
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

    // 재진입 지점이 많은 함수에서도 선형 탐색을 피한다. 등록 외 위치는 VM에서 이어간다.
    bool Dispatch(const std::vector<int>& entries, int first, int end)
    {
        if (end - first <= 4)
        {
            for (int i = first; i < end; ++i)
                if (!Jump(sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_S2, 0, SLJIT_IMM, entries[i]), entries[i])) return false;
            return Exit(-1);
        }
        const int middle = first + (end - first) / 2;
        auto* upper = sljit_emit_cmp(c, SLJIT_GREATER_EQUAL, SLJIT_S2, 0, SLJIT_IMM, entries[middle]);
        return Dispatch(entries, first, middle) && BindHere(upper) && Dispatch(entries, middle, end);
    }

    bool Jump(sljit_jump* jump, int target)
    {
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
        return sljit_emit_return(c, SLJIT_MOV, SLJIT_IMM, pc) == SLJIT_SUCCESS;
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

    bool Array(bool store, bool real, Operand receiver, Operand index, Operand value, int pc)
    {
        // 실제 헤더에서 오프셋을 구한다. null과 음수까지 포함한 범위 오류는 원래 명령이 보고한다.
        ArrayInfo layout{};
        const char* base = reinterpret_cast<const char*>(&layout);
        const auto count = reinterpret_cast<const char*>(&layout._count) - base;
        const auto data = reinterpret_cast<const char*>(&layout._data) - base;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, receiver.kind, receiver.value);
        auto* valid = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(valid)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, index.kind, index.value);
        sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), count);
        auto* inside = sljit_emit_cmp(c, SLJIT_LESS, SLJIT_R1, 0, SLJIT_R2, 0);
        if (!Exit(pc) || !BindHere(inside)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), data);
        const int element = SLJIT_MEM2(SLJIT_R0, SLJIT_R1);
        if (!store && real && optimize)
        {
            SelectBank(true);
            Operand dst = Write(value);
            return sljit_emit_fop1(c, SLJIT_MOV_F64, dst.kind, dst.value, element, 3) == SLJIT_SUCCESS;
        }
        return (store ? sljit_emit_op1(c, SLJIT_MOV, element, 3, value.kind, value.value)
                      : sljit_emit_op1(c, SLJIT_MOV, value.kind, value.value, element, 3)) == SLJIT_SUCCESS;
    }

    int mapSites = 0;

    // 쓰기와 외부 호출은 VM으로 나가므로 조회 주소는 현재 네이티브 구간 안에서만 유효하다.
    bool MapRead(const CNeoVMProgram& program, SVMOperation op, Operand d, Operand a, Operand b, int pc)
    {
        const int keyIndex = op.n3 + program.globalBias;
        if ((op.argFlag & NEOS_ARG_N3_LOCAL) || keyIndex < 0 ||
            static_cast<size_t>(keyIndex) >= program.staticValues.size() ||
            program.staticValues[keyIndex]._type != VAR_STRING) return false;
        const int base = mapSites++ * 2 * sizeof(sljit_sw);
        const int stack = SLJIT_MEM1(SLJIT_SP);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, a.kind, a.value);
        auto* nonnull = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(nonnull)) return false;
        auto* cached = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, stack, base);
        sljit_emit_op1(c, SLJIT_MOV, stack, base, SLJIT_R0, 0);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, b.kind, b.value);
        sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS2(P, P, P), SLJIT_IMM, SLJIT_FUNC_ADDR(FindText));
        auto* hit = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(hit)) return false;
        sljit_emit_op1(c, SLJIT_MOV, stack, base + sizeof(sljit_sw), SLJIT_R0, 0);
        if (!BindHere(cached)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, stack, base + sizeof(sljit_sw));
        const Operand value{SLJIT_MEM1(SLJIT_R0), 0};
        if (op.op == NOP_MAP_STR_I64_LOAD_ADD) return Integer(ArithmeticOp::Add, d, d, value, pc);
        if (op.op == NOP_MAP_STR_F64_LOAD_ADD) return Floating(ArithmeticOp::Add, d, d, value);
        return sljit_emit_op1(c, SLJIT_MOV, d.kind, d.value, value.kind, 0) == SLJIT_SUCCESS;
    }

    // 행의 물리 슬롯은 로더가 정했다. 참조를 보관하지 않고 한 명령에서만 빌린다.
    bool Row(SVMOperation op, Operand payload, Operand rows, int pc)
    {
        ListInfo layout{};
        const char* base = reinterpret_cast<const char*>(&layout);
        const auto count = reinterpret_cast<const char*>(&layout._itemCount) - base;
        const auto bucket = reinterpret_cast<const char*>(&layout._Bucket) - base;
        const auto slots = reinterpret_cast<const char*>(&layout._layout.rowSlots) - base;
        const int field = op.argFlag & RowFieldMask(op.op);
        const Operand index = Slot(op.n3, true);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, rows.kind, rows.value);
        auto* valid = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(valid)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, index.kind, index.value);
        sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), count);
        auto* inside = sljit_emit_cmp(c, SLJIT_LESS, SLJIT_R1, 0, SLJIT_R2, 0);
        if (!Exit(pc) || !BindHere(inside)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), bucket);
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM2(SLJIT_R0, SLJIT_R1), 3);
        auto* row = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(row)) return false;
        sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), slots);
        auto* present = sljit_emit_cmp(c, SLJIT_GREATER, SLJIT_R2, 0, SLJIT_IMM, field);
        if (!Exit(pc) || !BindHere(present)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), bucket);
        const Operand cell{SLJIT_MEM1(SLJIT_R0), field * static_cast<sljit_sw>(sizeof(VarInfo))};
        if (op.op == NOP_ROW_UPDATE)
        {
            const auto kind = (op.argFlag & ROW_UPDATE_SUB) ? ArithmeticOp::Sub : ArithmeticOp::Add;
            return (op.argFlag & ROW_UPDATE_FLOAT) ? Floating(kind, cell, cell, payload)
                                                   : Integer(kind, cell, cell, payload, pc);
        }
        const bool store = op.op == NOP_ROW_STORE || (op.op == NOP_ROW_BOOL && (op.argFlag & ROW_BOOL_STORE));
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
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, receiver.kind, receiver.value);
        auto* valid = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(valid)) return false;
        sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), direct);
        auto* flat = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R2, 0, SLJIT_IMM, 0);
        if (!Exit(pc) || !BindHere(flat)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R1, 0, index.kind, index.value);
        sljit_emit_op1(c, SLJIT_MOV_U32, SLJIT_R2, 0, SLJIT_MEM1(SLJIT_R0), count);
        auto* inside = sljit_emit_cmp(c, SLJIT_LESS, SLJIT_R1, 0, SLJIT_R2, 0);
        if (!Exit(pc) || !BindHere(inside)) return false;
        sljit_emit_op1(c, SLJIT_MOV, SLJIT_R0, 0, SLJIT_MEM1(SLJIT_R0), bucket);
        const Operand element{SLJIT_MEM2(SLJIT_R0, SLJIT_R1), 3};
        if (op.op == NOP_LIST_BOOL_LOAD || op.op == NOP_LIST_BOOL_STORE)
        {
            const Operand src = store ? b : element, dst = store ? element : d;
            sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R2, 0, src.kind, src.value);
            return sljit_emit_op1(c, SLJIT_MOV, dst.kind, dst.value, SLJIT_R2, 0) == SLJIT_SUCCESS;
        }
        if (store) return sljit_emit_op1(c, SLJIT_MOV, element.kind, 3, b.kind, b.value) == SLJIT_SUCCESS;
        if (op.op == NOP_LIST_I64_LOAD_ADD) return Integer(ArithmeticOp::Add, d, d, element, pc);
        if (op.op == NOP_LIST_F64_LOAD_ADD) return Floating(ArithmeticOp::Add, d, d, element);
        return sljit_emit_op1(c, SLJIT_MOV, d.kind, d.value, element.kind, 3) == SLJIT_SUCCESS;
    }

    // 호출 창에 놓인 인자 하나와 상수만 읽고 계산 결과를 바로 반환하는 경우다.
    bool InlineArithmetic(const CNeoVMProgram& program, const SVMOperation& call, int pc)
    {
        if (!caller._calls.empty() || call.op != NOP_CALL_L || call.n23 <= 0 ||
            static_cast<size_t>(call.n23) >= program.functions.size()) return Exit(pc);
        const auto& fun = program.functions[call.n23];
        if (fun._endOp - fun._entryOp != 2 || fun._argsCount != 1 || !fun._captures.empty() ||
            !fun.ownedCells.empty() || fun.resultPolicy != StoragePolicy::Payload ||
            caller.frameCells + 1 >= caller._stackSlotCount || caller.frameCells >= 32767) return Exit(pc);
        auto op = program.code[fun._entryOp];
        const auto ret = program.code[fun._entryOp + 1];
        const bool imm = IsImmediateRuntimeOp(PairFirstRuntimeOpcode(op));
        if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(op)) return Exit(pc);
        if (op.op != NOP_I64_ARITH || IsArithmeticUpdate(op) || !(op.argFlag & NEOS_ARG_N1_LOCAL) ||
            !(op.argFlag & NEOS_ARG_N2_LOCAL) || op.n2 != 1 || (op.argFlag & NEOS_ARG_N3_LOCAL) ||
            (!imm && op.n3 < 0) || ret.op != NOP_RETURN_L || ret.n1 != op.n1) return Exit(pc);
        const auto kind = static_cast<ArithmeticOp>(op.argFlag & NEOS_OP_SUB_MASK);
        if (kind != ArithmeticOp::Add && kind != ArithmeticOp::Sub && kind != ArithmeticOp::Mul) return Exit(pc);
        const Operand rhs = imm ? Operand{SLJIT_IMM, op.n3} : Slot(op.n3, false);
        return Integer(kind, Slot(call.n1, true), Slot(static_cast<short>(caller.frameCells + 1), true), rhs, pc);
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
        const Operand a = Slot(op.n2, op.argFlag & NEOS_ARG_N2_LOCAL);
        const Operand b = immediate ? Operand{SLJIT_IMM, op.n3} : Slot(op.n3, op.argFlag & NEOS_ARG_N3_LOCAL);
        const int target = pc + 1 + op.n1;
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
        Flush();
        // 첫 단계의 뒤쪽 분기 실행량을 누적한다. 승격 뒤에는 계측하지 않는다.
        if (!optimize && canOptimize && op.n1 < 0 && (op.op == NOP_JMP_FOR || op.op == NOP_JMP ||
            op.op == NOP_JMP_TRUE || op.op == NOP_JMP_FALSE || op.op == NOP_JMP_NUM_COMPARE))
            sljit_emit_op2(c, SLJIT_ADD, SLJIT_MEM1(SLJIT_S3), 0, SLJIT_MEM1(SLJIT_S3), 0, SLJIT_IMM, 1);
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
            return (sub == static_cast<unsigned>(StoragePolicy::List) || sub == static_cast<unsigned>(StoragePolicy::String)) && Exit(pc);
        case NOP_LOG_NOT:
            sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, a.kind, a.value);
            return StoreBool(sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, 0), d);
        case NOP_JMP: return Jump(sljit_emit_jump(c, SLJIT_JUMP), target);
        case NOP_JMP_TRUE:
        case NOP_JMP_FALSE:
            sljit_emit_op1(c, SLJIT_MOV_U8, SLJIT_R0, 0, a.kind, a.value);
            return Jump(sljit_emit_cmp(c, op.op == NOP_JMP_TRUE ? SLJIT_NOT_EQUAL : SLJIT_EQUAL,
                SLJIT_R0, 0, SLJIT_IMM, 0), target);
        case NOP_JMP_FOR:
            sljit_emit_op2(c, SLJIT_ADD, a.kind, a.value, a.kind, a.value, SLJIT_IMM, 1);
            return Jump(sljit_emit_cmp(c, SLJIT_SIG_LESS, a.kind, a.value, a.kind, a.value + sizeof(VarInfo)), target);
        case NOP_CALL:
        case NOP_CALL_L:
            return InlineArithmetic(program, op, pc);
        case NOP_NATIVECALL:
        case NOP_APICALL:
        case NOP_CLT_READ:
        case NOP_CLT_ALLOC:
        case NOP_PREPARE_CALL:
        case NOP_ARRAY_NEW:
            return Exit(pc);
        case NOP_V2:
            if (sub != static_cast<unsigned>(VectorOp::Get)) return Exit(pc);
            if (op.n3 < 0 || op.n3 > 1) return false;
            return sljit_emit_fop1(c, SLJIT_CONV_F64_FROM_F32, d.kind, d.value,
                a.kind, a.value + op.n3 * static_cast<sljit_sw>(sizeof(float))) == SLJIT_SUCCESS;
        case NOP_JMP_RANGE:
        {
            if (!floatRange && !intRange) return false;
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
        case NOP_MAP_STR_NUMBER_STORE: return Exit(pc);
        case NOP_MAP_STR_NUMBER_LOAD:
        case NOP_MAP_STR_I64_LOAD_ADD:
        case NOP_MAP_STR_F64_LOAD_ADD:
            return MapRead(program, op, d, a, b, pc);
        case NOP_ARRAY_I64_GET:
        case NOP_ARRAY_F64_GET:
            return Array(false, op.op == NOP_ARRAY_F64_GET, a, b, d, pc);
        case NOP_ARRAY_I64_STORE:
        case NOP_ARRAY_F64_STORE:
            return Array(true, false, d, a, b, pc);
        case NOP_RETURN:
        case NOP_RETURN_L:
            return Exit(pc);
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
            // x64는 변환 실패와 최솟값이 같은 결과다. 이때만 원래 피연산자를 VM에 넘긴다.
            sljit_emit_fop1(c, SLJIT_CONV_SW_FROM_F64, SLJIT_R0, 0, a.kind, a.value);
#if SLJIT_CONV_NAN_FLOAT != SLJIT_CONV_RESULT_ZERO || SLJIT_CONV_MAX_FLOAT != SLJIT_CONV_RESULT_MAX_INT
            auto* regular = sljit_emit_cmp(c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, SLJIT_IMM, NS_INT_MIN);
            if (!Exit(pc) || !BindHere(regular)) return false;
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
            const unsigned index = sub & 7;
            if (index >= 6) return false;
            const int test = (fp ? doubles[index] : integers[index]) ^ ((op.argFlag & NEOS_OP_COMPARE_INVERT) != 0);
            auto* yes = fp ? sljit_emit_fcmp(c, test, a.kind, a.value, b.kind, b.value)
                           : sljit_emit_cmp(c, test, a.kind, a.value, b.kind, b.value);
            return op.op == NOP_NUM_COMPARE ? StoreBool(yes, d) : Jump(yes, target);
        }
        default: return false;
        }
    }

public:
    Emitter(sljit_compiler* compiler, const SFunctionTable& fun, bool hot)
        : c(compiler), start(fun._entryOp), labels(fun._endOp - start), caller(fun), optimize(hot) {}

    bool canOptimize = false;

    bool Build(const CNeoVMProgram& program)
    {
        int sites = 0;
        for (int pc = start; pc < caller._endOp; ++pc)
        {
            const auto code = PairFirstRuntimeOpcode(program.code[pc]);
            if (code == NOP_MAP_STR_NUMBER_LOAD || code == NOP_MAP_STR_I64_LOAD_ADD ||
                code == NOP_MAP_STR_F64_LOAD_ADD) ++sites;
        }
        if (sites > 32) return false;
        if (sljit_emit_enter(c, 0, SLJIT_ARGS4(W, P, P, W, P), (optimize ? 5 : 3) | SLJIT_ENTER_FLOAT((optimize ? 8 : 2)), 4, sites * 2 * sizeof(sljit_sw))) return false;
        for (int i = 0; i < sites; ++i)
            sljit_emit_op1(c, SLJIT_MOV, SLJIT_MEM1(SLJIT_SP), i * 2 * sizeof(sljit_sw), SLJIT_IMM, 0);
        std::vector<bool> join(labels.size());
        std::vector<int> resumes;
        bool mixed = false, loop = false;
        eNOperation previous = NOP_NONE;
        for (int i = 0; i < static_cast<int>(labels.size()); ++i)
        {
            auto op = program.code[start + i];
            if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(op)) return false;
            const bool arithmetic = op.op == NOP_I64_ARITH || op.op == NOP_F64_ARITH;
            if (arithmetic && previous == op.op) canOptimize = true;
            previous = arithmetic && (op.argFlag & NEOS_ARG_N1_LOCAL) ? op.op : NOP_NONE;
            if (op.op == NOP_JMP || op.op == NOP_JMP_TRUE || op.op == NOP_JMP_FALSE ||
                op.op == NOP_JMP_FOR || op.op == NOP_JMP_NUM_COMPARE || op.op == NOP_JMP_RANGE)
            {
                const int target = i + 1 + op.n1;
                if (target < 0 || target >= static_cast<int>(labels.size())) return false;
                join[target] = true;
                loop |= target <= i;
            }
            // VM이 소유권과 호출 창을 정리한 직후의 위치만 재진입점으로 허용한다.
            if (op.op == NOP_CALL || op.op == NOP_CALL_L || op.op == NOP_ARRAY_NEW ||
                op.op == NOP_APICALL || op.op == NOP_NATIVECALL || op.op == NOP_CLT_READ ||
                (op.op == NOP_V2 && (op.argFlag & NEOS_OP_SUB_MASK) != static_cast<unsigned>(VectorOp::Get)) ||
                (op.op == NOP_MAP_STR_NUMBER_STORE && sites && program.code[start+i+1].op != NOP_MAP_STR_NUMBER_STORE))
            {
                mixed = true;
                const int resume = start + i + 1;
                resumes.push_back(resume);
                join[i + 1] = true;
            }
        }
        if (mixed && !loop) return false;
        auto* initial = sljit_emit_cmp(c, SLJIT_EQUAL, SLJIT_S2, 0, SLJIT_IMM, start);
        if (!Dispatch(resumes, 0, static_cast<int>(resumes.size())) || !BindHere(initial)) return false;
        for (std::size_t i = 0; i < labels.size(); ++i)
        {
            const int pc = start + static_cast<int>(i);
            if (join[i]) Flush();
            labels[i] = sljit_emit_label(c);
            if (!labels[i] || !Instruction(program, program.code[pc], pc)) return false;
        }
        for (const auto& edge : jumps) sljit_set_label(edge.first, labels[edge.second]);
        return sljit_get_compiler_error(c) == SLJIT_SUCCESS;
    }
};

} // namespace

class C1State
{
    std::mutex lock;
    CodeCache cache{8u * 1024 * 1024};
    // 실행을 요청한 프로그램만 함수별 진입점 하나를 할당한다. nullptr는 아직 검사하지 않은 함수다.
    static constexpr unsigned threshold = 16;
    struct Tier
    {
        std::atomic<Entry> entry{nullptr};
        std::atomic<unsigned> warmup{0};
    };
    std::unique_ptr<Tier[]> entries;
    std::atomic<std::uint64_t> nativeCalls{0};
    static sljit_sw Unsupported(void*, void*, sljit_sw, sljit_sw*) { return -1; }
    JitStats stats;

    bool Compile(const CNeoVMProgram& program, int id, bool hot)
    {
        const SFunctionTable& fun = program.functions[id];
        const int count = fun._endOp - fun._entryOp;
        if (count <= 1 || count > 4096 || !fun._captures.empty() ||
            (fun.resultPolicy != StoragePolicy::Payload && fun.resultPolicy != StoragePolicy::List &&
             !(fun.resultPolicy == StoragePolicy::Boxed && fun._resultType == VAR_NONE))) return false;
        const auto last = program.code[fun._endOp - 1].op;
        if (last != NOP_RETURN && last != NOP_RETURN_L) return false;
        std::unique_ptr<sljit_compiler, decltype(&sljit_free_compiler)> compiler(
            sljit_create_compiler(nullptr), sljit_free_compiler);
        if (!compiler) return false;
        Emitter emitter(compiler.get(), fun, hot);
        if (!emitter.Build(program)) return false;
        if (!hot && !emitter.canOptimize) entries[id].warmup.store(threshold, std::memory_order_relaxed);
        if (!cache.Begin(static_cast<std::size_t>(count) * 64)) return false;
        if (!cache.Emit(Key(id, hot), compiler.get()) || !cache.Publish())
        {
            cache.Discard();
            return false;
        }
        if (hot) ++stats.optimizedFunctions;
        else ++stats.compiledFunctions;
        stats.codeBytes = cache.MappedBytes();
        return true;
    }

public:
    static std::uint32_t Key(int id, bool hot)
    {
        return static_cast<std::uint32_t>(id) | (hot ? 0x80000000u : 0u);
    }

    explicit C1State(std::size_t count) : entries(new Tier[count]) {}

    Entry Lookup(const CNeoVMProgram& program, int id, bool initial)
    {
        auto& tier = entries[id];
        Entry entry = tier.entry.load(std::memory_order_acquire);
        if (!initial && !entry) return nullptr;
        if (!entry)
        {
            std::lock_guard<std::mutex> guard(lock);
            entry = tier.entry.load(std::memory_order_relaxed);
            if (!entry)
            {
                entry = Compile(program, id, false) ? reinterpret_cast<Entry>(cache.Find(id)) : Unsupported;
                tier.entry.store(entry, std::memory_order_release);
            }
        }
        if (entry == Unsupported) return nullptr;
        // 승격은 한 스레드만 시도한다. 실패하거나 컴파일 중이면 기존 코드를 유지한다.
        if (initial && tier.warmup.load(std::memory_order_relaxed) < threshold &&
            tier.warmup.fetch_add(1, std::memory_order_relaxed) == threshold - 1)
        {
            std::lock_guard<std::mutex> guard(lock);
            if (Compile(program, id, true))
            {
                entry = reinterpret_cast<Entry>(cache.Find(Key(id, true)));
                tier.entry.store(entry, std::memory_order_release);
            }
        }
        if (initial) nativeCalls.fetch_add(1, std::memory_order_relaxed);
        return entry;
    }

    void ObserveLoop(int id)
    {
        auto& warm = entries[id].warmup;
        unsigned old = warm.load(std::memory_order_relaxed);
        while (old < threshold - 1 && !warm.compare_exchange_weak(old, threshold - 1, std::memory_order_relaxed)) {}
    }

    JitStats Stats()
    {
        std::lock_guard<std::mutex> guard(lock);
        stats.nativeCalls = nativeCalls.load(std::memory_order_relaxed);
        return stats;
    }
};

void Destroy(C1State* state) { delete state; }

int Execute(NeoScript::CNeoVMProgram& program, int id, int pc, NeoScript::VarInfo* frame, NeoScript::VarInfo* globals)
{
    Entry entry;
    C1State* state;
    try
    {
        state = program.jitState.load(std::memory_order_acquire);
        if (!state)
        {
            std::unique_ptr<C1State> created(new C1State(program.functions.size()));
            if (program.jitState.compare_exchange_strong(state, created.get())) state = created.release();
        }
        entry = state->Lookup(program, id, pc == program.functions[id]._entryOp);
    }
    catch (const std::bad_alloc&) { return -1; }
    // 실행 중에는 잠금을 보유하지 않는다. 워커가 보유한 프로그램이 코드 수명을 보장한다.
    if (!entry) return -1;
    sljit_sw loopTests = 0;
    const int next = static_cast<int>(entry(frame, globals, pc, &loopTests));
    if (loopTests >= 1024) state->ObserveLoop(id);
    return next;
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
