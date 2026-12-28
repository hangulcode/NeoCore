#pragma once

// CNeoVMWorker::Move is used by NeoLib.cpp as well as the interpreter TU.
// Its definition must therefore be visible from NeoVMWorker.h; placing it only
// in NeoVMWorker.cpp works accidentally with MSVC LTCG but is invalid without
// cross-TU optimization on GCC/Clang.
NEOS_FORCEINLINE void CNeoVMWorker::Move(ValueRef v1, ValueRef v2)
{
	if (v1.IsAllocType())
	{
		if (v1 == v2)
			return;
		Var_ReleaseAlloc(v1);
	}
	if (v2.IsAllocType() == false)
		*v1 = *v2;
	else
		Move_DestNoRelease(v1, v2);
}

// 현재 컨텍스트에 호출 프레임이나 인자 창을 확보하고 최고 사용 위치에 반영한다. 최고 사용 위치는 항상 확보된
// 크기 이하이므로, 이미 도달한 깊이의 호출은 비교 한 번으로 끝난다.
NEOS_FORCEINLINE bool CNeoVMWorker::ReserveCallSlots(int slots)
{
	assert(_iSP_Vars_Max2 <= m_iVarStackSize);
	// 두 위치는 모두 0 이상이다. 차이는 int 범위에 들어가고, 반복 호출은 여기서 끝난다.
	if (slots <= _iSP_Vars_Max2 - _iSP_VarsMax) return true;
	const long long end = ValueStackEnd(_iSP_VarsMax, slots);
	if (end > m_iVarStackSize && !GrowValueStack(end)) return false;
	_iSP_Vars_Max2 = static_cast<int>(end);
	return true;
}

// 일반 호출과 클로저 호출이 같은 복귀 오프셋과 호출자 상태를 기록한다.
// 호출자는 ReserveCallSlots로 프레임 전체를 먼저 확보한다.
template<bool CHECK_PROFILE>
NEOS_FORCEINLINE void CNeoVMWorker::PushScriptFrame(int functionIndex, const SFunctionTable& fun, int returnValueIndex, bool profileEnabled)
{
	SCallStack& callStack = m_pCallStack->push_back();
	callStack._ReturnIP = CurrentByteOffset();
	callStack._iSP_Vars = _iSP_Vars;
	callStack._iReturnValueIndex = returnValueIndex;
	callStack._functionIndex = _functionIndex;
	if (m_pActiveClosure != nullptr)
	{
		callStack._ReturnIP |= FLAG_CLOSURE;
		SaveCallerClosure();
	}

	SetOpIndex(fun._entryOp);
	_iSP_Vars = _iSP_VarsMax;
	SetStackPointer(_iSP_Vars);
	// 인자는 호출자가 창에 넣었고 이제 피호출자 프레임의 것이다. 창 계획은 소비됐다.
	EnterFrame<CHECK_PROFILE>(functionIndex, fun, _iSP_Vars, profileEnabled);
	_activePlan = nullptr;
	_iSP_VarsMax = _iSP_Vars + fun.frameCells;
}

// [핫패스] 스크립트 함수 호출. 측정상 호출 비용의 78%가 이 프레임 push/pop 에 있어
// (bench_call.ns: 프레임 6.80ns / 반환 0.40ns / 인자 1.50ns) 인라인 대상으로 옮겼다.
// Move 와 같은 이유로 .cpp 가 아니라 헤더에서 보이는 .inl 에 둔다.
template<bool CHECK_PROFILE>
NEOS_FORCEINLINE void CNeoVMWorker::CallScript(int functionIndex, int returnValueIndex, bool profileEnabled)
{
	const SFunctionTable& fun = Functions()[functionIndex];
	// 호출 스택을 push하거나 현재 프레임을 변경하기 전에 새 프레임 전체를 검증한다.
	if (!ReserveCallSlots(fun._stackSlotCount))
		return;
	PushScriptFrame<CHECK_PROFILE>(functionIndex, fun, returnValueIndex, profileEnabled);
}

// 함수값 등 공용 호출 경계. 직접 CALL은 루프 진입 시 읽은 설정을 전달한다.
NEOS_FORCEINLINE void CNeoVMWorker::CallScript(int functionIndex, int returnValueIndex)
{
	CallScript<true>(functionIndex, returnValueIndex, IsProfilingEnabled());
}
