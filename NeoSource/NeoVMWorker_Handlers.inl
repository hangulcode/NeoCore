// NeoVMWorker_Handlers.inl

#pragma once

// --- Instruction Handlers ---
// Return 'true' to exit the RunInternal loop, 'false' to continue.

// 연결 피연산자의 텍스트를 읽는다. 문자열은 그 버퍼를 가리키고, 숫자는 임시 std::string 없이 버퍼에 만든다.
// 포인터·바이트 수·글자 수는 구조체로 묶지 않는다. 묶은 값을 분기마다 골라 복사하면 컴파일러가 나눠 쓴 필드를
// 더 넓게 다시 읽어, 매 연결에서 앞선 쓰기가 끝나기를 기다린다.
NEOS_FORCEINLINE static const char* IntegerText(NS_INT number, char* end, size_t& size, int& chars)
{
    char* begin = end;
    NS_UINT magnitude = number < 0 ? NS_UINT(0) - NS_UINT(number) : NS_UINT(number);
    do { *--begin = char('0' + magnitude % 10); magnitude /= 10; } while (magnitude);
    if (number < 0) *--begin = '-';
    size = static_cast<size_t>(end - begin);
    chars = static_cast<int>(size);
    return begin;
}
NEOS_FORCEINLINE static const char* StringText(const StringInfo* value, size_t& size, int& chars)
{
    if (!value) { size = 4; chars = 4; return "null"; }
    size = value->_str.size();
    chars = value->_StringLen;
    return value->_str.data();
}
NEOS_FORCEINLINE static const char* RealText(NS_FLOAT value, char (&buffer)[64], size_t& size, int& chars)
{
    FormatDisplayNumber(value, buffer);
    size = std::strlen(buffer);
    chars = static_cast<int>(size);
    return buffer;
}
NEOS_FORCEINLINE static const char* BoolText(bool value, size_t& size, int& chars)
{
    size = value ? 4 : 5;
    chars = value ? 4 : 5;
    return value ? "true" : "false";
}
// 목적지가 참조 하나뿐인 일반 문자열이면 그 버퍼를 다시 쓴다. `s = s .. x` 는 뒤에 붙이기만 하므로 반복 누적이
// 길이에 비례하는 복사·할당 없이 끝난다. 오른쪽 피연산자가 목적지 자신이면(`s = x .. s`) 일반 경로로 간다.
// 참조가 둘 이상이거나 정규(인터닝) 문자열이면 다른 소유자가 보고 있으므로 새 문자열을 만든다.
// 제자리 덧붙이기의 용량 확보. reserve(n)은 구현에 따라 정확히 n만 잡으므로(libc++) 누적 덧붙이기가 매번 다시
// 할당된다. 모자랄 때 최소 1.5배로 늘려 어느 표준 라이브러리에서도 분할 상환 선형이 되게 한다.
NEOS_FORCEINLINE void ReserveConcat(std::string& text, size_t needed)
{
    const size_t capacity = text.capacity();
    if (needed > capacity) text.reserve((std::max)(needed, capacity + capacity / 2));
}
NEOS_FORCEINLINE void StoreString(VarInfo* slot, StringInfo* text)
{
    VarInfo source;
    source._str = text;
    CopyKnownStorage<VAR_STRING>(_pVM, slot, &source);
}

NEOS_FORCEINLINE void WriteConcat(VarInfo* result, StringInfo* own, bool append,
    const char* left, size_t leftSize, int leftChars, const char* right, size_t rightSize, int rightChars)
{
    if (!own || own->_refCount != 1 || own->_interned)
    {
        StoreString(result, _pVM->StringConcatAlloc(left, leftSize, leftChars, right, rightSize, rightChars));
        return;
    }
    const int chars = CheckedConcatChars(leftSize, leftChars, right, rightSize, rightChars);
    ReserveConcat(own->_str, leftSize + rightSize);
    if (!append) own->_str.assign(left, leftSize);
    own->_str.append(right, rightSize);
    own->_StringLen = chars >= 0 ? chars : utf_string::UTF8_LENGTH(own->_str);
    own->_hash = 0;
}

NEOS_NOINLINE bool handle_STR_ADD(const SVMOperation& op) {
    VarInfo *dst, *first, *second;
    GetVarRaw123(op, dst, first, second);
    const auto path = static_cast<ConcatPath>(op.argFlag & NEOS_OP_SUB_MASK);
    const bool prepend = path >= ConcatPath::PrependInt;
    const VarInfo* number = prepend ? first : second;
    char buffer[64];
    const char* part;
    size_t partSize;
    int partChars;
    switch (path)
    {
    case ConcatPath::Strings: part = StringText(second->_str, partSize, partChars); break;
    case ConcatPath::AppendInt:
    case ConcatPath::PrependInt: part = IntegerText(number->_int, buffer + sizeof(buffer), partSize, partChars); break;
    case ConcatPath::AppendReal:
    case ConcatPath::PrependReal: part = RealText(number->_float, buffer, partSize, partChars); break;
    case ConcatPath::AppendBool:
    case ConcatPath::PrependBool: part = BoolText(number->_bl, partSize, partChars); break;
    default: SetError(RTE_UNKNOWN_OP); return false;
    }
    StringInfo* own = dst->_str;
    size_t textSize;
    int textChars;
    const char* text = StringText(prepend ? second->_str : first->_str, textSize, textChars);
    if ((prepend || path == ConcatPath::Strings) && second->_str == own) own = nullptr;
    if (prepend) WriteConcat(dst, own, false, part, partSize, partChars, text, textSize, textChars);
    else WriteConcat(dst, own, first->_str == own, text, textSize, textChars, part, partSize, partChars);
    return false;
}

NEOS_NOINLINE bool handle_TOSTRING(const SVMOperation& op) {
    VarInfo* src = GetVarRaw2(op);
    char buffer[64];
    const char* text;
    size_t size;
    int chars;
    switch (static_cast<ConvertPath>(op.argFlag & NEOS_OP_SUB_MASK))
    {
    case ConvertPath::Text: text = StringText(src->_str, size, chars); break;
    case ConvertPath::Integer: text = IntegerText(src->_int, buffer + sizeof(buffer), size, chars); break;
    case ConvertPath::Real: text = RealText(src->_float, buffer, size, chars); break;
    case ConvertPath::Boolean: text = BoolText(src->_bl, size, chars); break;
    default: SetError(RTE_UNKNOWN_OP); return false;
    }
    StoreString(GetVarRawF1(op), _pVM->StringAlloc(std::string(text, size)));
    return false;
}

// 숫자 변환은 로드 때 확정한 연산을 실행한다. 문자열은 파싱이 성공한 뒤에만 대입한다.
NEOS_FORCEINLINE bool handle_TOINT(const SVMOperation& op) {
    VarInfo* dst = GetVarRawF1(op);
    VarInfo* src = GetVarRaw2(op);
    switch (static_cast<ConvertPath>(op.argFlag & NEOS_OP_SUB_MASK))
    {
    case ConvertPath::Text: ConvertToIntSlow(dst, src->_str); break;
    case ConvertPath::Integer: dst->_int = src->_int; break;
    case ConvertPath::Real: dst->_int = NeoFloatToInt(src->_float); break;
    case ConvertPath::Boolean: dst->_int = src->_bl; break;
    }
    return false;
}

NEOS_FORCEINLINE bool handle_TOINT_L(const SVMOperation& op) {
    ConvertToIntSlow(GetVarRaw_L(op.n1), GetVarRaw_L(op.n2)->_str);
    return false;
}

NEOS_FORCEINLINE bool handle_TOFLOAT(const SVMOperation& op) {
    VarInfo* dst = GetVarRawF1(op);
    VarInfo* src = GetVarRaw2(op);
    switch (static_cast<ConvertPath>(op.argFlag & NEOS_OP_SUB_MASK))
    {
    case ConvertPath::Text: ConvertToFloatSlow(dst, src->_str); break;
    case ConvertPath::Integer: dst->_float = static_cast<NS_FLOAT>(src->_int); break;
    case ConvertPath::Real: dst->_float = src->_float; break;
    case ConvertPath::Boolean: dst->_float = src->_bl; break;
    }
    return false;
}

NEOS_NOINLINE bool handle_SLEEP(const SVMOperation& OP) {
	if (m_iNativeScriptCallDepth > 0) {
		SetErrorFormat(RTE_NESTED_NOT_ALLOWED, "sleep");
		return false;
	}
    int r = Sleep(m_iTimeout, GetVarRaw2(OP), static_cast<ConvertPath>(OP.argFlag & NEOS_OP_SUB_MASK));
    if (r == 0) {
        return true; // Exit RunInternal
    }
    else if (r == 2) {
        m_op_process = 0;
    }
    return false; // Continue RunInternal
}

// 캡처 closure 생성(할당 + 캡처 복사 루프)은 함수값 대입에서만 실행되는 드문 경로다.
// FORCEINLINE으로 두면 FMOV1/FMOV2 두 곳에 전개돼 디스패치 루프의 인라인 크기만 키우므로
// 드문 경로의 본문은 별도 헬퍼로 분리하여 RunInternal의 크기를 줄인다.
NEOS_NOINLINE void set_script_closure_value(VarInfo* dst, int functionIndex) {
    const SFunctionTable& fun = Functions()[functionIndex];
    ClosureInfo* closure = GetVM()->ClosureAlloc(functionIndex, fun._captureLayout);
    closure->_ownerWorkerId = GetWorkerID();
    for (size_t i = 0; i < fun._captures.size(); ++i)
    {
        VarInfo* source = m_pVarStack_Pointer + m_pFunction->cells[fun._captures[i].first];
        CopyByPolicy(closure->Capture(i), source, fun._captureLayout->policies[i]);
    }

    // f = fun() { return f; } 처럼 목적지와 캡처 원본이 같은 경우가 있다.
    // 캡처를 먼저 복사해야 기존 alloc 값을 지우고 난 뒤 null을 보관하지 않는다.
    ReleaseByPolicy(dst, StoragePolicy::Callable);
    dst->_closure = closure;
    ++closure->_refCount;
}

// 캡처 없는 함수값 대입(대부분의 FMOV)만 인라인에 남긴다.
NEOS_FORCEINLINE void set_script_function_value(VarInfo* dst, int functionIndex) {
    if (Functions()[functionIndex]._captures.empty()) {
        ReleaseByPolicy(dst, StoragePolicy::Callable);
        dst->_int = static_cast<NS_INT>((NS_UINT(functionIndex) << 1) | 1);
        return;
    }
    set_script_closure_value(dst, functionIndex);
}

NEOS_NOINLINE bool handle_FMOV1(const SVMOperation& OP) {
    set_script_function_value(GetVarRawF1(OP), OP.n2);
    return false;
}

NEOS_NOINLINE bool handle_FMOV2(const SVMOperation& OP) {
    VarInfo fun;
    set_script_function_value(&fun, OP.n3);
    CollectionAccess<true>(OP, &fun);
    ReleaseByPolicy(&fun, StoragePolicy::Callable);
    return false;
}

NEOS_FORCEINLINE int GetCallReturnValueIndex(const SVMOperation& OP) {
    // NORESULT는 결과를 쓰지 않는 문장 호출이다(파서가 붙인다). 결과를 창 0번에 남기면 가져가는 명령이 없고,
    // 다음 PREPARE_CALL이 그 슬롯을 해제 없이 비워 소유 결과(문자열·벡터·컬렉션)가 호출마다 하나씩 샌다.
    // 함수값 호출과 같이 RETURN_DISCARD로 넘겨 피호출자의 프레임 정리가 결과를 해제하게 한다.
    // -1(창 0번에 남김)은 네이티브·호스트가 결과 슬롯을 직접 읽는 호출만 쓴다.
    if (OP.argFlag & NEOS_OP_CALL_NORESULT)
        return RETURN_DISCARD;
    if (OP.argFlag & NEOS_ARG_N3_LOCAL)
        return _iSP_Vars + OP.n3;
    // 전역 목적지는 opcode와 같은 음수 오프셋을 저장한다. 기준점은 상수 0이다.
    return OP.n3;
}

template<bool CHECK_PROFILE>
NEOS_FORCEINLINE bool handle_CALL(const SVMOperation& OP, bool profileEnabled) {
    Call<CHECK_PROFILE>(OP.n1, OP.n2, GetCallReturnValueIndex(OP), profileEnabled);
    return false;
}

template<bool CHECK_PROFILE>
NEOS_FORCEINLINE bool handle_CALL_L(const SVMOperation& OP, bool profileEnabled) {
    // NORESULT 면 반환 슬롯 자체를 안 뽑으므로 PatchLocalOps 가 _L 로 바꾸지 않는다.
    Call<CHECK_PROFILE>(OP.n1, OP.n2, _iSP_Vars + OP.n3, profileEnabled);
    return false;
}

// 함수값 호출(n2=-1)에는 이름 슬롯이 없다. 호스트 멤버 호출에서만 이름을 읽는다.
NEOS_NOINLINE bool handle_PTRCALL_native(const SVMOperation& op) {
    StringInfo* name = GetVarRaw2(op)->_str;
    FunctionPropertyInfo* receiver = GetVarRawF1(op)->_fpNative;
    if (!name) SetErrorUnsupport(g_sNeoRuntimeErrors[RTE_CALL_VALUE], ValueRef(GetVarRawF1(op), VAR_FP_NATIVE));
    else if (!receiver) SetErrorFormat(RTE_CALL_NULL_RECEIVER, name->_str.c_str());
    else CallNative(receiver->_fun, receiver->_pUserData, name, op.n3, nullptr, !(op.argFlag & NEOS_OP_CALL_NORESULT));
    return false;
}

NEOS_FORCEINLINE bool handle_PTRCALL(const SVMOperation& op) {
    if ((op.argFlag & NEOS_ARG_N2_LOCAL) || op.n2 != -1) return handle_PTRCALL_native(op);
    const int discard = (op.argFlag & NEOS_OP_CALL_NORESULT) ? RETURN_DISCARD : -1;
    VarInfo* target = GetVarRawF1(op);
    if (target->_int & 1) CallFunctionValue(static_cast<int>(NS_UINT(target->_int) >> 1), op.n3, discard);
    else if (target->_closure) Call(target->_closure, op.n3, discard);
    else SetErrorUnsupport(g_sNeoRuntimeErrors[RTE_CALL_VALUE], ValueRef(target, VAR_NONE));
    return false;
}

NEOS_FORCEINLINE bool handle_NATIVECALL(const SVMOperation& OP) {
    assert(OP.Code() == OP_NATIVECALL_LINKED);
    short n2 = OP.n2;
    // 수신자가 없는 호출은 포인터만 넘긴다. 빈 뷰의 타입 주소를 디스패치 루프에 유지할 필요가 없다.
    CallApi(OP.n1, nullptr, n2, (OP.argFlag & NEOS_OP_CALL_NORESULT) ? nullptr : GetVarRaw3(OP), false);

    if (_iSP_Vars_Max2 < _iSP_VarsMax + (1 + n2))
        _iSP_Vars_Max2 = _iSP_VarsMax + (1 + n2);
    return false;
}

// 메서드형 내장 API. 수신자는 호출자 프레임이나 전역의 슬롯 그대로이고 인자만 창에 있다. 결과는 창 0번에 남겨
// 뒤따르는 MOV 가 가져가며, 결과를 쓰지 않는 호출문(NORESULT)은 창과 함께 놓는다.
NEOS_FORCEINLINE bool handle_APICALL(const SVMOperation& OP) {
    short n3 = OP.n3;
    static const VAR_TYPE receivers[] = { VAR_STRING, VAR_ARRAY, VAR_MAP, VAR_LIST, VAR_SET, VAR_FP_NATIVE,
        VAR_COROUTINE, VAR_ASYNC, VAR_VEC, VAR_VEC3, VAR_VEC4, ValueRef::ObjectIdStorageType(), VAR_INT, VAR_FLOAT, VAR_BOOL, VAR_SET };
    const unsigned path = OP.argFlag & NEOS_OP_SUB_MASK;
    VarInfo* owner = GetVarRawF1(OP);
    // 로더가 결과와 키의 타입까지 확인한 호출이다. 사용자 코드로 재진입하지 않으며 null은 공통 오류 처리를 거친다.
    if (path == static_cast<unsigned>(ReceiverPath::SetContains) && owner->_set)
    {
        assert(_activePlan && _activePlan->types.size() == 2 && _activePlan->types[0] == VAR_BOOL &&
            _activePlan->types[1] == owner->_set->_element);
        if (!EnsureStackRange(_iSP_VarsMax, 1)) return false;
        VarInfo* window = m_pVarStackData + _iSP_VarsMax;
        if (_iSP_Vars_Max2 < _iSP_VarsMax + 2) _iSP_Vars_Max2 = _iSP_VarsMax + 2;
        const bool found = owner->_set->Contains(window + 1);
        StoreNumberBool(window, found);
        ReleaseCallWindow(*_activePlan, window, (OP.argFlag & NEOS_OP_CALL_NORESULT) != 0);
        _activePlan = nullptr;
        return false;
    }
    const ValueRef receiver(owner, receivers[path]);
    CallApi(OP.n2, std::addressof(receiver), n3, nullptr, (OP.argFlag & NEOS_OP_CALL_NORESULT) == 0);

    if (_iSP_Vars_Max2 < _iSP_VarsMax + (1 + n3))
        _iSP_Vars_Max2 = _iSP_VarsMax + (1 + n3);
    return false;
}

// 반환값을 목적지로 옮긴다. 지역 원본은 소유권을 넘기고(참조 증감 없음), 전역 원본은 복사한다.
NEOS_FORCEINLINE void StoreReturnValue(VarInfo* destination, VarInfo* source, bool sourceLocal, StoragePolicy policy) {
    if (source == nullptr) return;
    if (policy == StoragePolicy::Vec) { CopyWide(destination, source); return; }
    if (!PolicyOwns(policy)) { destination->_int = source->_int; return; }
    if (sourceLocal) TakeByPolicy(destination, source, policy);
    else CopyByPolicy(destination, source, policy);
}

// 본문 공용. pSrc = 반환값 슬롯(NORESULT 면 nullptr). 결과를 먼저 옮긴 뒤 프레임의 소유 슬롯을 해제한다.
template <bool PayloadFrame, bool CHECK_PROFILE>
NEOS_FORCEINLINE bool handle_RETURN_impl(VarInfo* pSrc, bool sourceLocal, int functionIndex, u16 control, bool profileEnabled) {
    // 반환 명령의 함수 번호는 현재 프레임과 같다. 함수 표를 다시 찾지 않고 프레임 기록을 쓴다.
    assert(functionIndex == _functionIndex);
    (void)functionIndex;
    const SFunctionTable& fun = *m_pFunction;
    const StoragePolicy resultPolicy = PayloadFrame ? StoragePolicy::Payload
        : static_cast<StoragePolicy>(control & SLOT_INFO_POLICY_MASK);
    if (m_iBreakingCallStack == (int)m_pCallStack->size())
    {
		// 최상위/코루틴 시작 closure는 호출 프레임이 없으므로 active 상태로 판별한다.
		if (!PayloadFrame && m_pActiveClosure != nullptr)
			FinishClosureReturn(pSrc);

        StoreReturnValue(m_pVarStack_Pointer, pSrc, sourceLocal, resultPolicy);
        if (!PayloadFrame) LeaveFrame(fun, _iSP_Vars);
        // 호스트는 반환 슬롯 타입을 함수의 반환 타입으로 읽어야 한다. 남은 창 계획은 없어야 한다.
        _activePlan = nullptr;

        if (m_iBreakingCallStack == 0 && !IsNativeScriptCallActive() && IsMainCoroutine(m_pCur) == false)
        {
            if (StopCoroutine(true) == true) // Other Coroutine Active (No Stop)
                return false; // break, continue loop
        }
        _iSP_VarsMax = _iSP_Vars;
        return true; // exit RunInternal
    }

    const SCallStack callStack = m_pCallStack->pop_back();
	const u32 returnIP = callStack._ReturnIP;
	if (!PayloadFrame && m_pActiveClosure != nullptr)
		FinishClosureReturn(pSrc);

	// 목적지가 호출자의 캡처 슬롯일 수 있으므로 복원 뒤에 반환값을 기록한다.
	if (returnIP & FLAG_CLOSURE)
		RestoreCallerClosure();

    // 지역 결과를 받는 보통 호출은 스택 위치 확인 한 번으로 끝낸다.
    const int target = callStack._iReturnValueIndex;
    if (target >= 0)
        StoreReturnValue(m_pVarStackData + target, pSrc, sourceLocal, resultPolicy);
    else if (target == RETURN_DISCARD)
    {
        // 지역 결과는 프레임 정리가 맡지만 바로 전달한 호출 창 결과는 그 범위 밖이다.
        if (!PayloadFrame && sourceLocal && pSrc && pSrc >= m_pVarStack_Pointer + fun.frameCells && PolicyOwns(resultPolicy))
            ReleaseByPolicy(pSrc, resultPolicy);
    }
    else
        StoreReturnValue(target == -1 ? m_pVarStack_Pointer : m_pVarGlobal_Pointer + target,
            pSrc, sourceLocal, resultPolicy);

    if (!PayloadFrame) LeaveFrame(fun, _iSP_Vars);

	// 디버거용 원래 복귀 주소는 프레임에 유지하고 콜백 반환만 완료 처리기로 돌린다.
	SetCodePtr((returnIP & FLAG_ASYNCWAIT) ? (int)sizeof(SVMOperation) : (int)(returnIP & IP_MASK));
	// 끝나는 프레임의 기준이 호출자의 프레임 끝이다(호출 기록에 따로 두지 않는다).
	_iSP_VarsMax = _iSP_Vars;
	_iSP_Vars = callStack._iSP_Vars;
	SetStackPointer(_iSP_Vars);
	SelectFunction<CHECK_PROFILE>(callStack._functionIndex, profileEnabled);
    return false; // break, continue loop
}

// 소유권·캡처 정리가 있는 본문은 디스패치 루프 밖에 두고 프로파일 정책별로 한 번만 생성한다.
template<bool CHECK_PROFILE>
NEOS_NOINLINE bool handle_RETURN_owned(VarInfo* source, bool sourceLocal, int functionIndex, u16 control, bool profileEnabled) {
    return handle_RETURN_impl<false, CHECK_PROFILE>(source, sourceLocal, functionIndex, control, profileEnabled);
}

template<bool CHECK_PROFILE>
NEOS_FORCEINLINE bool handle_RETURN(const SVMOperation& OP, bool profileEnabled) {
    VarInfo* source = (OP.argFlag & NEOS_OP_CALL_NORESULT) ? nullptr : GetVarRawF1(OP);
    const bool sourceLocal = (OP.argFlag & NEOS_ARG_N1_LOCAL) != 0;
    if (OP.n3 & RETURN_PAYLOAD_FRAME)
        return handle_RETURN_impl<true, CHECK_PROFILE>(source, sourceLocal, OP.n2, static_cast<u16>(OP.n3), profileEnabled);
    return handle_RETURN_owned<CHECK_PROFILE>(source, sourceLocal, OP.n2, static_cast<u16>(OP.n3), profileEnabled);
}

template<bool CHECK_PROFILE>
NEOS_FORCEINLINE bool handle_RETURN_L(const SVMOperation& OP, bool profileEnabled) {
    // NORESULT 면 슬롯을 안 뽑으므로 PatchLocalOps 가 _L 로 바꾸지 않는다.
    if (OP.n3 & RETURN_PAYLOAD_FRAME)
        return handle_RETURN_impl<true, CHECK_PROFILE>(GetVarRaw_L(OP.n1), true, OP.n2, static_cast<u16>(OP.n3), profileEnabled);
    return handle_RETURN_owned<CHECK_PROFILE>(GetVarRaw_L(OP.n1), true, OP.n2, static_cast<u16>(OP.n3), profileEnabled);
}

// 할당 크기와 타입은 로드 때 연결한 계획에서 함께 읽는다.
NEOS_NOINLINE void handle_CLT_ALLOC(const SVMOperation& OP) {
    VarInfo* target = GetVarRawF1(OP);
    const auto& plan = _pProgram->Allocation(OP);
    VarInfo source;
    if (OP.Code() == OP_TABLE_ALLOC)
    {
        source._tbl = GetVM()->TableAlloc(plan.count, plan.layout->map);
        CopyKnownStorage<VAR_MAP>(_pVM, target, &source);
    }
    else
    {
        source._lst = GetVM()->ListAlloc(plan.count, plan.layout->list);
        CopyKnownStorage<VAR_LIST>(_pVM, target, &source);
    }
}

// 프로퍼티에만 C++ 경계 서명이 필요하다. 나머지는 실제 값 주소와 로더가 정한 연산으로 처리한다.
template<bool Write>
NEOS_NOINLINE void CollectionAccess(const SVMOperation& op, VarInfo* supplied = nullptr)
{
    const auto path = static_cast<AccessPath>(op.argFlag & NEOS_OP_SUB_MASK);
    VarInfo* owner = GetVarRawF1(op);
    if (path == AccessPath::Property || path == AccessPath::Record)
    {
        const auto& binding = _pProgram->properties[op.n23];
        VarInfo* target = supplied ? supplied : (op.argFlag & NEOS_ARG_N3_LOCAL) ? GetVarRaw_L(binding.target) : GetVarRaw_G(binding.target);
        if (path == AccessPath::Record)
        {
            ListInfo* list = owner->_lst;
            if (!list) { SetErrorFormat(Write ? RTE_INDEX_WRITE : RTE_INDEX_READ, "null"); return; }
            const auto& record = list->_layout.record;
            if (!record || binding.offset + SlotWidth(binding.value) > record->cells)
            { SetError(Write ? RTE_LIST_INDEX_WRITE : RTE_LIST_INDEX_READ); return; }
            if (Write && ValueRef::MayStoreContainer(binding.value)) list->MarkContainerChild();
            VarInfo* item = list->_Bucket + binding.offset;
            VarInfo* dst = Write ? item : target;
            VarInfo* src = Write ? target : item;
            if (binding.policy == StoragePolicy::Vec) CopyWide(dst, src);
            else if (binding.policy == StoragePolicy::Payload) *dst = *src;
            else CopyByPolicy(dst, src, binding.policy);
            return;
        }
        FunctionPropertyInfo* property = owner->_fpNative;
        if (!property) { SetErrorFormat(Write ? RTE_INDEX_WRITE : RTE_INDEX_READ, "null"); return; }
        StringInfo* key = ((op.argFlag & NEOS_ARG_N2_LOCAL) ? GetVarRaw_L(binding.key) : GetVarRaw_G(binding.key))->_str;
        PropertyNative(property->_fun, property->_pUserData, key, ValueRef(target, binding.value), !Write);
        return;
    }
    VarInfo* key = GetVarRaw2(op);
    VarInfo* value = supplied ? supplied : GetVarRaw3(op);
    if (path >= AccessPath::XY && path <= AccessPath::XYZWInt)
    {
        const bool integer = path >= AccessPath::XYInt;
        const unsigned dimension = 2 + static_cast<unsigned>(path) - static_cast<unsigned>(integer ? AccessPath::XYInt : AccessPath::XY);
        if (static_cast<NS_UINT>(key->_int) >= dimension)
        { SetError(Write ? RTE_VECTOR_INDEX_WRITE : RTE_VECTOR_INDEX_READ); return; }
        float& component = owner[key->_int >> 1]._vecXY[key->_int & 1];
        if (!Write) value->_float = component;
        else
        {
            component = NeoNarrowFloat32(integer ? static_cast<NS_FLOAT>(value->_int) : value->_float);
            if (op.argFlag & NEOS_OP_REF_WRITE) CollectionAccess<true>(_pCodeCurrent[-2], owner);
        }
        return;
    }
    if (!owner->_int) { SetErrorFormat(Write ? RTE_INDEX_WRITE : RTE_INDEX_READ, "null"); return; }
    if (path == AccessPath::Map)
    {
        MapInfo* map = owner->_tbl;
        ValueRef k(key, map->_layout.key);
        if (Write)
        {
            if (!key->_int && IsOwnedType(map->_layout.key)) { SetError("map key cannot be null"); return; }
            if (!value->_int && IsOwnedType(map->_layout.value)) map->Remove(k);
            else map->Insert(k, ValueRef(value, map->_layout.value));
        }
        else
        {
            const ValueRef item = map->Find(k);
            const auto policy = map->_layout.valuePolicy;
            if (item) CopyByPolicy(value, item.Data(), policy);
            else { ReleaseByPolicy(value, policy); value->_int = 0; if (policy == StoragePolicy::Vec) value[1]._int = 0; }
        }
        return;
    }
    if (path == AccessPath::Array)
    {
        ArrayInfo* array = owner->_array;
        if (!array->IsValidIndex(key->_int))
        { SetError(Write ? RTE_ARRAY_INDEX_WRITE : RTE_ARRAY_INDEX_READ); return; }
        const int index = static_cast<int>(key->_int);
        switch (array->_elementType)
        {
#define NEOCORE_FIXED_ACCESS(T, E, S, D, V) \
        case NeoArrayElementType::E: \
            if (Write) { if (CheckTypedArrayValue<NeoArrayElementType::E>(value)) WriteTypedArrayValue<NeoArrayElementType::E>(array, index, value); } \
            else ReadTypedArrayValue<NeoArrayElementType::E>(array, index, value); \
            break;
        NEOCORE_ARRAY_ELEMENTS(NEOCORE_FIXED_ACCESS)
#undef NEOCORE_FIXED_ACCESS
        }
        return;
    }
    ListInfo* list = owner->_lst;
    int index;
    if (path == AccessPath::Fields)
    {
        if (!list->_pIndexer || !list->_pIndexer->TryGetValue(key->_str, &index))
        { SetErrorFormat(Write ? RTE_INDEX_WRITE : RTE_INDEX_READ, "list"); return; }
    }
    else
    {
        if (static_cast<NS_UINT>(key->_int) >= static_cast<unsigned>(list->_itemCount))
        { SetError(Write ? RTE_LIST_INDEX_WRITE : RTE_LIST_INDEX_READ); return; }
        index = static_cast<int>(key->_int);
    }
    if (path == AccessPath::SequenceWide)
    {
        VarInfo* item = list->_Bucket + static_cast<size_t>(index) * 2;
        CopyWide(Write ? item : value, Write ? value : item);
        return;
    }
    if (path == AccessPath::Sequence)
    {
        if (Write) list->_Bucket[index] = *value;
        else *value = list->_Bucket[index];
        return;
    }
    if (path == AccessPath::SequenceOwned)
    {
        if (Write && ValueRef::MayStoreContainer(list->_layout.element)) list->MarkContainerChild();
        VarInfo* item = list->_Bucket + index;
        CopyByPolicy(Write ? item : value, Write ? value : item, list->_layout.elementPolicy);
        return;
    }
    VarInfo* item = list->DataAt(index);
    const ListLayout& layout = list->_layout;
    const VAR_TYPE storage = layout.record ? layout.record->fields[index] : layout.element;
    if (Write && ValueRef::MayStoreContainer(storage)) list->MarkContainerChild();
    const StoragePolicy policy = layout.record ? PolicyOfType(storage) : layout.elementPolicy;
    CopyByPolicy(Write ? item : value, Write ? value : item, policy);
}

NEOS_FORCEINLINE bool handle_CLT_READ(const SVMOperation& op) { CollectionAccess<false>(op); return false; }
NEOS_FORCEINLINE bool handle_CLT_MOV(const SVMOperation& op) { CollectionAccess<true>(op); return false; }

NEOS_NOINLINE void handle_CLT_WRITE_REF(const SVMOperation& op) {
    // 다음 명령의 성분 쓰기가 끝나면 원래 소유자에 반영한다. 이미 읽은 값은 다시 조회하지 않는다.
    if (!(op.argFlag & NEOS_OP_REF_LOADED)) CollectionAccess<false>(op);
}

NEOS_NOINLINE bool handle_YIELD(const SVMOperation& OP) {
	if (m_iNativeScriptCallDepth > 0) {
		SetErrorFormat(RTE_NESTED_NOT_ALLOWED, "yield");
		return false;
	}
	// 재개자가 없는 컨텍스트(메인 실행, 잡 워커 export)에는 돌아갈 곳이 없다.
	// 남은 문장을 버린 채 완료로 끝내지 않고 오류로 중단한다.
	if (m_pCur == nullptr || m_sCoroutines.empty()) {
		SetError(RTE_YIELD_OUTSIDE_COROUTINE);
		return false;
	}
    if (StopCoroutine(false) == false)
        return true; // Exit RunInternal
    return false; // Continue RunInternal
}

NEOS_NOINLINE bool handle_IDLE(const SVMOperation& OP) {
    if (m_pCur == nullptr || m_pCur->m_sAsyncResumeCodePtrs.empty())
    {
        SetError(RTE_ASYNC_RESUME_STATE);
        return false;
    }

    AsyncResumeInfo& resume = m_pCur->m_sAsyncResumeCodePtrs.back();
    if (!resume.through && resume.pReturnValue != nullptr)
    {
        assert(resume.pReturnValue.GetType() == VAR_BOOL);
        resume.returnValue = resume.pReturnValue->_bl;
    }
    SetCodePtr(resume.codePtr);
    AsyncInfo* p = GetVM()->Pop_AsyncInfo(this, resume.through);
    if (p == nullptr)
    {
        // 콜백 창이 덮은 wait() 결과는 전체 묶음이 끝날 때 한 번만 복원한다.
        if (resume.pReturnValue != nullptr) Var_SetBool(resume.pReturnValue, resume.returnValue);
        m_pCur->m_sAsyncResumeCodePtrs.pop_back();
        return false;
    }

    // 한 번에 한 프레임만 준비한다. 반환 후 같은 대기 기록으로 다음 건을 처리한다.
    auto finish = [this](AsyncInfo* request) { GetVM()->FinishAsync(request); };
    std::unique_ptr<AsyncInfo, decltype(finish)> completion(p, finish);
    if (!EnsureStackRange(_iSP_VarsMax, 2)) return false;
    VarInfo* window = GetStackFromBase(_iSP_VarsMax);
    for (int i = 0; i < 3; ++i) window[i]._int = 0;
    const BoundaryValue& callback = p->_callback;
    const int callStackSize = m_pCallStack->size();
    if (callback.GetType() == VAR_CLOSURE)
        Call(callback._closure, 2, RETURN_DISCARD);
    else
        Call(callback._fun_index, 2, RETURN_DISCARD);
    if (m_pCallStack->size() != callStackSize + 1) return false;
    (*m_pCallStack)[callStackSize]._ReturnIP |= FLAG_ASYNCWAIT;
    // 프레임 진입 성공 후에만 문자열을 만들면 오류 정리 시에도 소유자가 항상 존재한다.
    window[1]._bl = p->_success;
    StoreString(window + 2, _pVM->StringAlloc(p->_resultValue));
    return false;
}

// switch: n1 = table index, n2 = 조건식 위치. 매칭 실패/지원 외 타입이면 default 로.
// 점프는 op 단위 상대(다음 op 기준)라 기존 JMP 계열과 동일하다.
NEOS_NOINLINE bool handle_SWITCH(const SVMOperation& OP) {
    int jumpOffset = 0;
    if (false == TryGetSwitchJumpOffset((u16)OP.n1, GetVarRaw2(OP), static_cast<SwitchPath>(OP.argFlag & NEOS_OP_SUB_MASK), jumpOffset))
    {   // 정상 컴파일 결과에서는 발생하지 않는다 (손상된 이미지 등)
        SetError(RTE_SWITCH_TABLE);
        return false;
    }
    SetCodeIncPtr(jumpOffset);
    return false;
}

NEOS_FORCEINLINE bool handle_NONE(const SVMOperation& OP) {
    // No operation
    return false;
}

NEOS_NOINLINE bool handle_ERROR(const SVMOperation& OP) {
    if (m_jobCancelled) return true;
    const int actualIndex = _isErrorOPIndex;
    char detail[DiagnosticCapacity];
    FormatErrorDetail(actualIndex, detail);
    if (GetVM()->_sErrorMsgDetail.empty())
        GetVM()->_sErrorMsgDetail.assign(detail);
    if (NeoVMSystem::m_pFunError)
        NeoVMSystem::m_pFunError(detail);

    if (DebugStopsOnError())
    {
        if (actualIndex >= 0 && actualIndex < (int)DebugData().size())
            StopDebug(actualIndex, NEO_DEBUG_STOP_EXCEPTION, DebugData()[actualIndex]);
        return true;
    }

    _isErrorOPIndex = 0;
	// 오류 unwind는 정상 return을 거치지 않는다. 현재 closure의 캡처 슬롯을
	// 먼저 동기화하고 실행 보유분을 모두 놓은 뒤, 모든 프레임의 소유 슬롯을 정책으로 해제한다.
	UnwindActiveClosures();
    _iSP_Vars = 0;
    SetStackPointer(_iSP_Vars);

    return true; // Exit RunInternal
}

// 정책이 실린 복사. 하위 4비트가 정책 또는 즉값 종류다. 호출 결과는 MODIFIER로 소유권만 옮긴다.
NEOS_FORCEINLINE void handle_MOV(const SVMOperation& OP) {
    const unsigned sub = OP.argFlag & NEOS_OP_SUB_MASK;
    VarInfo* target = GetVarRawF1(OP);
    switch (sub)
    {
    case static_cast<unsigned>(StoragePolicy::Payload):
        target->_int = GetVarRaw2(OP)->_int;
        return;
    case static_cast<unsigned>(StoragePolicy::Vec):
        CopyWide(target, GetVarRaw2(OP));
        return;
    case MOV_SUB_IMMEDIATE_INT:
        target->_int = OP.n23;
        return;
    case MOV_SUB_IMMEDIATE_FLOAT:
        MoveF(target, OP.n23);
        return;
    default:
        if (OP.argFlag & NEOS_OP_MODIFIER) TakeByPolicy(target, GetVarRaw2(OP), static_cast<StoragePolicy>(sub));
        else CopyByPolicy(target, GetVarRaw2(OP), static_cast<StoragePolicy>(sub));
        return;
    }
}

// 실행 빈도가 낮은 opcode 의 핸들러. 디스패치 루프(RunInternal)는 일반·제어 공용·디버그 공용 세 벌이며 한 벌이
// 50 KB 를 넘어 uop 캐시를 벗어나므로, 드문 핸들러는 본문을 밖으로 빼 핫 루프를 작게 유지한다.
// 선정 근거: 벤치·smoke 의 동적 opcode 계측과 게임 프로젝트 스크립트 101개의 정적 opcode 빈도(둘 다 0.1% 미만인 것만).
// 비트·시프트 연산과 2-피연산자 산술은 계측에서는 드물었지만 xorshift 류 난수·해시 코드가 op 마다 호출을
// 치러 느려졌으므로(실측) 루프 안으로 되돌렸다. 여기 남은 것은 비교→bool, 논리 점프, LOADK 류다.
// 상수 복사. 목적지 정책이 하위 4비트에 있다. 문자열 상수는 참조를 나눠 가진다.
NEOS_NOINLINE void handle_LOADK_cold(const SVMOperation& OP) {
    const StoragePolicy policy = static_cast<StoragePolicy>(OP.argFlag & NEOS_OP_SUB_MASK);
    CopyByPolicy(GetVarRawF1(OP), m_pVarGlobal_Pointer + OP.n23, policy);
}
// 참조 슬롯 비우기. 정책이 하위 4비트에 있다.
NEOS_FORCEINLINE void handle_VAR_CLEAR(const SVMOperation& OP) {
    const StoragePolicy policy = static_cast<StoragePolicy>(OP.argFlag & NEOS_OP_SUB_MASK);
    VarInfo* slot = GetVarRawF1(OP);
    ReleaseByPolicy(slot, policy);
    slot->_int = 0;
    if (policy == StoragePolicy::Vec) slot[1]._int = 0;
}
NEOS_NOINLINE void handle_LOG_NOT_cold(const SVMOperation& OP) { StoreNumberBool(GetVarRawF1(OP), !GetVarRaw2(OP)->_bl); }
