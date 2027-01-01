namespace NeoScript {

// 생성 코드에 연결할 처리기를 명령마다 한 번 특수화한다. VM 명령 루프와 별개다.
template<int Code>
bool CNeoVMWorker::ExecuteService(const SVMOperation& OP)
{
    switch (Code)
    {
    case NOP_MOV: handle_MOV(OP); break;
    case NOP_LOADK:
    case NOP_LOADG: handle_LOADK_cold(OP); break;
    case NOP_STOREG:
        CopyByPolicy(ConstantOrigin() + OP.n23, GetVarRawF1(OP), static_cast<StoragePolicy>(OP.argFlag & NEOS_OP_SUB_MASK));
        break;
    case NOP_VAR_CLEAR: handle_VAR_CLEAR(OP); break;
    case NOP_COMPARE: handle_COMPARE(OP); break;
    case NOP_JMP_COMPARE: handle_JMP_COMPARE(OP); break;
    case NOP_JMP_FOREACH: if (ForEach(OP)) SetCodeIncPtr(OP.n1); break;
    case NOP_SWITCH: handle_SWITCH(OP); break;
    case NOP_STR_ADD: handle_STR_ADD(OP); break;
    case NOP_TOSTRING: handle_TOSTRING(OP); break;
    case NOP_TOINT: handle_TOINT(OP); break;
    case NOP_TOINT_L: handle_TOINT_L(OP); break;
    case NOP_TOFLOAT: handle_TOFLOAT(OP); break;
    case NOP_SLEEP: return handle_SLEEP(OP);
    case NOP_FMOV1: handle_FMOV1(OP); break;
    case NOP_PTRCALL: handle_PTRCALL(OP); break;
    case NOP_NATIVECALL: handle_NATIVECALL(OP); break;
    case NOP_APICALL:
        // 길이 조회는 JIT에서만 별도 처리하고 일반 VM의 수신자 경로를 유지한다.
        if ((OP.argFlag & NEOS_OP_SUB_MASK) == static_cast<unsigned>(ReceiverPath::Text) && OP.n3 == 0)
        {
            static const int length = CNeoVM::FindApiIndex("string.len");
            if (OP.n2 == length && _activePlan && _activePlan->types.size() == 1 && _activePlan->types[0] == VAR_INT)
            {
                if (!ReserveCallSlots(1)) break;
                if (const auto* text = GetVarRawF1(OP)->_str)
                {
                    VarInfo* window = m_pVarStackData + _iSP_VarsMax;
                    window->_int = text->_StringLen;
                    ReleaseCallWindow(*_activePlan, window, (OP.argFlag & NEOS_OP_CALL_NORESULT) != 0);
                    _activePlan = nullptr;
                    break;
                }
            }
        }
        handle_APICALL(OP);
        break;
    case NOP_CLT_ALLOC: handle_CLT_ALLOC(OP); break;
    case NOP_CLT_READ: handle_CLT_READ(OP); break;
    case NOP_CLT_MOV: handle_CLT_MOV(OP); break;
    case NOP_YIELD: return handle_YIELD(OP);
    case NOP_IDLE: return handle_IDLE(OP);
    case NOP_JMP_RANGE:
        if (OP.Code() == OP_JMP_RANGE_INSIDE ? IsRangeInside<true>(OP) : !IsRangeInside(OP))
            SetComparisonJump(OP.n1);
        break;
    case NOP_I64_ARITH:
    {
        // 검사 실패 경로다. 원래 피연산자로 오류만 기록하고 연산은 반복하지 않는다.
        auto op = OP;
        if (IsRuntimeOpcode(op.op)) NormalizeRuntimeOp(op);
        const auto kind = static_cast<ArithmeticOp>(op.argFlag & NEOS_OP_SUB_MASK);
        if (kind == ArithmeticOp::ShiftLeft || kind == ArithmeticOp::ShiftRight)
            SetError(RTE_INTEGER_SHIFT_RANGE);
        else
            CheckIntegerDivision(IsArithmeticUpdate(op) ? GetVarRawF1(op)->_int : GetVarRaw2(op)->_int,
                IsArithmeticUpdate(op) ? GetVarRaw2(op)->_int : GetVarRaw3(op)->_int);
        break;
    }
    case NOP_V2: DispatchVector<2>(OP); break;
    case NOP_V3: DispatchVector<3>(OP); break;
    case NOP_V4: DispatchVector<4>(OP); break;
    case NOP_QUAT_MAKE: TypedVectorMake<4>(OP); break;
    case NOP_CELL_NEW: TypedCellNew(OP); break;
    case NOP_CELL_GET: TypedCellGet(OP); break;
    case NOP_CELL_SET: TypedCellSet(OP); break;
    case NOP_ARRAY_NEW: DispatchArray<true>(OP); break;
    NEOCORE_SCALAR_ARRAY_ACCESS(BOOL, Bool)
    NEOCORE_SCALAR_ARRAY_ACCESS(I64, Int)
    NEOCORE_SCALAR_ARRAY_ACCESS(F64, Float)
    NEOCORE_ARRAY_ACCESS_DISPATCH(V2, Vector2)
    NEOCORE_ARRAY_ACCESS_DISPATCH(V3, Vector3)
    NEOCORE_ARRAY_ACCESS_DISPATCH(V4, Vector4)
    NEOCORE_ARRAY_ACCESS_DISPATCH(QUAT, Quaternion)
    NEOCORE_ARRAY_ACCESS_DISPATCH(I32, Int32)
    NEOCORE_ARRAY_ACCESS_DISPATCH(F32, Float32)
    case NOP_ARRAY_SET: DispatchArray<false>(OP); break;
    case NOP_MAP_I64_READ: TypedMapRead<false>(OP); break;
    case NOP_MAP_STRING_READ: TypedMapRead<true>(OP); break;
    case NOP_ROW_LOAD: ScalarRowAccess<NOP_ROW_LOAD>(OP); break;
    case NOP_ROW_STORE: ScalarRowAccess<NOP_ROW_STORE>(OP); break;
    case NOP_ROW_UPDATE: ScalarRowAccess<NOP_ROW_UPDATE>(OP); break;
    case NOP_ROW_BOOL: ScalarRowAccess<NOP_ROW_BOOL>(OP); break;
    case NOP_ROW_LIST: NumericRowListAccess(OP); break;
    NEOCORE_SCALAR_OWNERS(NEOCORE_SCALAR_OWNER_DISPATCH)
    NEOCORE_SCALAR_ARRAY_STORE(I64, Int)
    NEOCORE_SCALAR_ARRAY_STORE(F64, Float)
    NEOCORE_SCALAR_ARRAY_STORE(BOOL, Bool)
    NEOCORE_SCALAR_ARRAY_STORE(I32, Int32)
    NEOCORE_SCALAR_ARRAY_STORE(F32, Float32)
    default: SetError(RTE_UNKNOWN_OP); break;
    }
    return false;
}

// C++ 예외는 생성 코드의 프레임을 건너지 않는다. 진입한 워커에서 다시 던진다.
template<int Code>
std::intptr_t CNeoVMWorker::CompiledService(NeoCore::Jit::JitVM* ctx, std::intptr_t pc)
{
    using namespace NeoCore::Jit;
    CNeoVMWorker& w = *ctx->worker;
    const bool call = Code == NOP_CALL || Code == NOP_CALL_L;
    try
    {
        w.SetOpIndex(static_cast<int>(pc) + 1);
        const SVMOperation& op = w._pCodeBegin[pc];
        const auto* current = w.m_pCur;
        if (call)
        {
            if (Code == NOP_CALL_L) w.handle_CALL_L<false>(op, false);
            else w.handle_CALL<false>(op, false);
            // 깊은 재귀는 VM 프레임을 그대로 두고 네이티브 스택만 비운다.
            if (w.IsErrorTrap() || ctx->depth >= 32) return 0;
            // PushScriptFrame이 계획을 소비했다. 갱신된 프레임과 실제 여유만 전달한다.
            ctx->frame = w.m_pVarStack_Pointer;
            ctx->reserved = w._iSP_Vars_Max2 - w._iSP_VarsMax;
            const auto target = ctx->Target(w._functionIndex);
            if (target) ++ctx->depth;
            return target;
        }
        if (Code == NOP_RETURN || Code == NOP_RETURN_L)
        {
            const bool done = Code == NOP_RETURN_L ? w.handle_RETURN_L<false>(op, false)
                                                    : w.handle_RETURN<false>(op, false);
            if (done) return Stopped;
            if (!ctx->depth || w.m_pCur != current) return Redispatch;
            --ctx->depth;
            // 복귀한 프레임을 바로 전달한다. 소유 슬롯과 클로저 정리는 위의 반환 처리기가 끝냈다.
            ctx->frame = w.m_pVarStack_Pointer;
            ctx->reserved = w._activePlan ? 0 : w._iSP_Vars_Max2 - w._iSP_VarsMax;
            return Returned;
        }
        else if (Code == NOP_PREPARE_CALL)
        {
            w.SelectCallPlan(op.TableIndex());
            ctx->reserved = 0;
            return Returned;
        }
        else
        {
            if (w.ExecuteService<Code>(op)) return Stopped;
            if (Code == NOP_SWITCH) return w.CurrentOpIndex();
            if (Code == NOP_JMP_COMPARE || Code == NOP_JMP_RANGE || Code == NOP_JMP_FOREACH)
            {
                if (w.IsErrorTrap()) return Redispatch;
                return w.CurrentOpIndex() == pc + 1 ? Returned : Taken;
            }
            if (w.m_pCur != current || w.CurrentOpIndex() != pc + 1) return Redispatch;
        }
        ctx->RefreshFrame();
        return Returned;
    }
    catch (...)
    {
        ctx->exception = std::current_exception();
        return call ? 0 : Redispatch;
    }
}

} // namespace NeoScript

namespace NeoCore {
namespace Jit {

// 프레임 이동과 스택 재할당 후에만 갱신한다. 준비된 호출 계획은 첫 진입에서 소비한다.
void JitVM::RefreshFrame()
{
    frame = worker->m_pVarStack_Pointer;
    reserved = worker->_activePlan ? 0 : worker->_iSP_Vars_Max2 - worker->_iSP_VarsMax;
}

NeoScript::VarInfo* JitVM::ReserveInline(JitVM* ctx, std::intptr_t pc, std::intptr_t slots)
{
    auto& w = *ctx->worker;
    try
    {
        w.SetOpIndex(static_cast<int>(pc) + 1);
        // 중첩 호출이 실행되지 않을 수도 있다. 두 프레임을 합쳐야만 스택이 늘어나는 경우에는
        // 바깥 함수부터 JIT로 진입해 실제 분기에 도달할 때 내부 프레임을 확보한다.
        if (slots > w.m_iVarStackSize - w._iSP_VarsMax)
        {
            const auto& call = w._pCodeBegin[pc];
            if (slots > w.Functions()[call.n23]._stackSlotCount)
            {
                w.handle_CALL_L<false>(call, false);
                return nullptr;
            }
        }
        if (!w.ReserveCallSlots(static_cast<int>(slots))) return nullptr;
        w._activePlan = nullptr;
        ctx->RefreshFrame();
        return ctx->frame;
    }
    catch (...)
    {
        ctx->exception = std::current_exception();
        return nullptr;
    }
}

// 이 표는 코드 생성 시에만 조회한다. 생성한 호출에는 처리기 주소가 고정된다.
Service JitVM::ServiceFor(unsigned code)
{
    using namespace NeoScript;
    switch (code)
    {
#define SERVICE(OP) case OP: return &CNeoVMWorker::CompiledService<OP>;
    SERVICE(NOP_MOV)
    SERVICE(NOP_LOADK)
    SERVICE(NOP_LOADG)
    SERVICE(NOP_STOREG)
    SERVICE(NOP_VAR_CLEAR)
    SERVICE(NOP_COMPARE)
    SERVICE(NOP_JMP_COMPARE)
    SERVICE(NOP_JMP_FOREACH)
    SERVICE(NOP_SWITCH)
    SERVICE(NOP_STR_ADD)
    SERVICE(NOP_TOSTRING)
    SERVICE(NOP_TOINT)
    SERVICE(NOP_TOINT_L)
    SERVICE(NOP_TOFLOAT)
    SERVICE(NOP_SLEEP)
    SERVICE(NOP_FMOV1)
    SERVICE(NOP_CALL)
    SERVICE(NOP_CALL_L)
    SERVICE(NOP_PTRCALL)
    SERVICE(NOP_NATIVECALL)
    SERVICE(NOP_APICALL)
    SERVICE(NOP_RETURN)
    SERVICE(NOP_RETURN_L)
    SERVICE(NOP_CLT_ALLOC)
    SERVICE(NOP_CLT_READ)
    SERVICE(NOP_CLT_MOV)
    SERVICE(NOP_YIELD)
    SERVICE(NOP_IDLE)
    SERVICE(NOP_JMP_RANGE)
    SERVICE(NOP_I64_ARITH)
    SERVICE(NOP_V2)
    SERVICE(NOP_V3)
    SERVICE(NOP_V4)
    SERVICE(NOP_QUAT_MAKE)
#define AGGREGATE(OP, NAME, SUFFIX, ARITY, SHAPE, DIMENSION, CONTROL) SERVICE(OP)
    NEOCORE_CELL_OPS(AGGREGATE)
    SERVICE(NOP_ARRAY_NEW)
#define ARRAY_GET(T, E, S, D, V) SERVICE(NOP_ARRAY_##T##_GET)
    NEOCORE_ARRAY_ELEMENTS(ARRAY_GET)
#undef ARRAY_GET
    SERVICE(NOP_ARRAY_SET)
    NEOCORE_IDENTITY_OPS(AGGREGATE)
    SERVICE(NOP_ROW_LOAD)
    SERVICE(NOP_ROW_STORE)
    SERVICE(NOP_ROW_UPDATE)
    SERVICE(NOP_ROW_BOOL)
    SERVICE(NOP_ROW_LIST)
#define OWNER(O, I, S) \
    SERVICE(NOP_##O##_NUMBER_LOAD) SERVICE(NOP_##O##_NUMBER_STORE) \
    SERVICE(NOP_##O##_BOOL_LOAD) SERVICE(NOP_##O##_BOOL_STORE) \
    SERVICE(NOP_##O##_I64_LOAD_ADD) SERVICE(NOP_##O##_F64_LOAD_ADD)
    NEOCORE_SCALAR_OWNERS(OWNER)
#undef OWNER
    NEOCORE_ARRAY_STORE_OPS(AGGREGATE)
#undef AGGREGATE
    SERVICE(NOP_PREPARE_CALL)
#undef SERVICE
    default: return nullptr;
    }
}
} // namespace Jit
} // namespace NeoCore
