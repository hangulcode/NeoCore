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
using Entry = sljit_sw (*)(void*, void*);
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

sljit_sw ConvertInteger(double value) { return NeoFloatToInt(value); }

// 피연산자 검증과 슬롯 재배치가 끝난 함수만 받는다. 두 기준 주소는 호출 시점의 값이다.
class Emitter
{
    sljit_compiler* c;
    const int start;
    std::vector<sljit_label*> labels;
    std::vector<std::pair<sljit_jump*, int>> jumps;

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

    bool Instruction(SVMOperation op, int pc)
    {
        // 묶음의 뒤 명령도 독립된 분기 대상이므로 한 명령씩 복원해 번역한다.
        const bool immediate = IsImmediateRuntimeOp(PairFirstRuntimeOpcode(op));
        if (IsRuntimeOpcode(op.op) && !NormalizeRuntimeOp(op)) return false;
        const unsigned sub = op.argFlag & NEOS_OP_SUB_MASK;
        const Operand d = Slot(op.n1, op.argFlag & NEOS_ARG_N1_LOCAL);
        const Operand a = Slot(op.n2, op.argFlag & NEOS_ARG_N2_LOCAL);
        const Operand b = immediate ? Operand{SLJIT_IMM, op.n3} : Slot(op.n3, op.argFlag & NEOS_ARG_N3_LOCAL);
        const int target = pc + 1 + op.n1;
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
            return false;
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
        case NOP_RETURN:
        case NOP_RETURN_L:
            return (op.n3 & RETURN_PAYLOAD_FRAME) && Exit(pc);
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
            // NaN과 범위 밖의 실수도 인터프리터와 같은 규칙으로 변환한다.
            sljit_emit_fop1(c, SLJIT_MOV_F64, SLJIT_FR0, 0, a.kind, a.value);
            sljit_emit_icall(c, SLJIT_CALL, SLJIT_ARGS1(W, F64), SLJIT_IMM, SLJIT_FUNC_ADDR(ConvertInteger));
            return sljit_emit_op1(c, SLJIT_MOV, d.kind, d.value, SLJIT_R0, 0) == SLJIT_SUCCESS;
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
    Emitter(sljit_compiler* compiler, const SFunctionTable& fun)
        : c(compiler), start(fun._entryOp), labels(fun._endOp - start) {}

    bool Build(const CNeoVMProgram& program)
    {
        if (sljit_emit_enter(c, 0, SLJIT_ARGS2(W, P, P), 3 | SLJIT_ENTER_FLOAT(2), 2, 0)) return false;
        for (std::size_t i = 0; i < labels.size(); ++i)
        {
            const int pc = start + static_cast<int>(i);
            labels[i] = sljit_emit_label(c);
            if (!labels[i] || !Instruction(program.code[pc], pc)) return false;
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
    std::unique_ptr<std::atomic<Entry>[]> entries;
    std::atomic<std::uint64_t> nativeCalls{0};
    static sljit_sw Unsupported(void*, void*) { return -1; }
    JitStats stats;

    bool Compile(const CNeoVMProgram& program, int id)
    {
        const SFunctionTable& fun = program.functions[id];
        const int count = fun._endOp - fun._entryOp;
        if (count <= 1 || count > 4096 || !fun._captures.empty() || !fun._calls.empty() ||
            !fun.ownedCells.empty() || fun.resultPolicy != StoragePolicy::Payload) return false;
        const auto last = program.code[fun._endOp - 1].op;
        if (last != NOP_RETURN && last != NOP_RETURN_L) return false;
        std::unique_ptr<sljit_compiler, decltype(&sljit_free_compiler)> compiler(
            sljit_create_compiler(nullptr), sljit_free_compiler);
        if (!compiler || !Emitter(compiler.get(), fun).Build(program)) return false;
        if (!cache.Begin(static_cast<std::size_t>(count) * 64)) return false;
        if (!cache.Emit(id, compiler.get()) || !cache.Publish())
        {
            cache.Discard();
            return false;
        }
        ++stats.compiledFunctions;
        stats.codeBytes = cache.MappedBytes();
        return true;
    }

public:
    explicit C1State(std::size_t count) : entries(new std::atomic<Entry>[count])
    {
        for (std::size_t i = 0; i < count; ++i)
            std::atomic_init(&entries[i], static_cast<Entry>(nullptr));
    }

    Entry Lookup(const CNeoVMProgram& program, int id)
    {
        Entry entry = entries[id].load(std::memory_order_acquire);
        if (!entry)
        {
            std::lock_guard<std::mutex> guard(lock);
            entry = entries[id].load(std::memory_order_relaxed);
            if (!entry)
            {
                entry = Compile(program, id) ? reinterpret_cast<Entry>(cache.Find(id)) : Unsupported;
                entries[id].store(entry, std::memory_order_release);
            }
        }
        if (entry == Unsupported) return nullptr;
        nativeCalls.fetch_add(1, std::memory_order_relaxed);
        return entry;
    }

    JitStats Stats()
    {
        std::lock_guard<std::mutex> guard(lock);
        stats.nativeCalls = nativeCalls.load(std::memory_order_relaxed);
        return stats;
    }
};

void Destroy(C1State* state) { delete state; }

int Execute(NeoScript::CNeoVMProgram& program, int id, NeoScript::VarInfo* frame, NeoScript::VarInfo* globals)
{
    Entry entry;
    try
    {
        auto state = program.jitState.load(std::memory_order_acquire);
        if (!state)
        {
            std::unique_ptr<C1State> created(new C1State(program.functions.size()));
            if (program.jitState.compare_exchange_strong(state, created.get())) state = created.release();
        }
        entry = state->Lookup(program, id);
    }
    catch (const std::bad_alloc&) { return -1; }
    // 실행 중에는 잠금을 보유하지 않는다. 워커가 보유한 프로그램이 코드 수명을 보장한다.
    return entry ? static_cast<int>(entry(frame, globals)) : -1;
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
