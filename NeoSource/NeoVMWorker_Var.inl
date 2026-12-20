#pragma once

// INeoVMWorker 의 인라인 정의.
//
// 이 함수들은 VM 내부뿐 아니라 네이티브 라이브러리(NeoLib.cpp 등) 여러 TU 에서 호출된다.
// 따라서 정의가 호출하는 모든 TU 에 보여야 한다 — NeoVMWorker.inl 처럼 한 TU 에서만
// include 하면 inline 함수의 아웃오브라인 실체가 아무 데서도 생기지 않아 링크가 깨진다.
// (MSVC 는 LTCG 가 TU 경계를 넘어 찾아줘서 가려졌고, g++/ld 에서 undefined reference 로 드러났다)
// 그래서 이 파일은 NeoVMWorker.h 끝에서 include 한다.

NEOS_FORCEINLINE float& INeoVMWorker::WritableVectorComponent(ValueRef d, int index)
{
    assert(index >= 0 && index < d.VectorComponentCount());
    return d.Data()[index / 2]._vecXY[index % 2];
}

// 모든 성분을 값 인자로 받은 뒤 쓰므로 목적지와 입력이 같아도 안전하다.
NEOS_FORCEINLINE void INeoVMWorker::StoreVector(ValueRef d, int count, float x, float y, float z, float w)
{
    if (d.IsAllocType()) Var_Release(d);
    d.SetVecType(count);
    d->_vecXY[0] = x;
    d->_vecXY[1] = y;
    if (count > 2)
    {
        d.Data()[1]._vecXY[0] = z;
        d.Data()[1]._vecXY[1] = w;
    }
}

NEOS_FORCEINLINE bool INeoVMWorker::Var_ReleaseStringFast(ValueRef d)
{
	StringInfo* str = d->_str;
	if (str->_refCount <= 1)
		return false;

	--str->_refCount;
	d->_str = nullptr;
	d.ClearType();
	return true;
}

NEOS_FORCEINLINE bool INeoVMWorker::Var_ReleaseListFast(ValueRef d)
{
	ListInfo* list = d->_lst;
	// 컨테이너 자식이 있으면 감소 후 순환 후보 등록이 필요하다.
	if (list->_refCount <= 1 || list->_cycleState._mayContainContainerChild)
		return false;

	--list->_refCount;
	d->_lst = nullptr;
	d.ClearType();
	return true;
}

NEOS_FORCEINLINE bool INeoVMWorker::Var_ReleaseArrayFast(ValueRef d)
{
	ArrayInfo* array = d->_array;
	if (array->_refCount <= 1)
		return false;

	--array->_refCount;
	d->_array = nullptr;
	d.ClearType();
	return true;
}

// 호출자가 alloc 여부로 이미 분기한 자리용. Move/MoveTake/MoveI/MoveF 는 IsAllocType 이
// 참인 가지에서만 해제하므로, Var_Release 로 들어가면 같은 비교를 한 번 더 한다.
NEOS_FORCEINLINE void INeoVMWorker::Var_ReleaseAlloc(ValueRef d)
{
	const VAR_TYPE type = d.GetType();
	if (type == VAR_STRING && Var_ReleaseStringFast(d))
		return;
	if (type == VAR_LIST && Var_ReleaseListFast(d))
		return;
	if (type == VAR_ARRAY && Var_ReleaseArrayFast(d))
		return;

	_pVM->Var_ReleaseInternal(d);
}

NEOS_FORCEINLINE void INeoVMWorker::Var_Release(ValueRef d)
{
	if (d.IsAllocType() == false)
	{
		d.ClearType();
		return;
	}
	Var_ReleaseAlloc(d);
}
NEOS_FORCEINLINE void INeoVMWorker::Var_SetInt(ValueRef d, NS_INT v)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_INT);
	d->_int = v;
}

NEOS_FORCEINLINE void INeoVMWorker::Var_SetFloat(ValueRef d, NS_FLOAT v)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_FLOAT);
	d->_float = v;
}
NEOS_FORCEINLINE void INeoVMWorker::Var_SetNone(ValueRef d)
{
	if (d.GetType() != VAR_NONE)
	{
		if (d.IsAllocType())
			Var_Release(d);

		d.ClearType();
	}
}

NEOS_FORCEINLINE void INeoVMWorker::Var_SetBool(ValueRef d, bool v)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_BOOL);
	d->_bl = v;
}
NEOS_FORCEINLINE void INeoVMWorker::Var_SetFun(ValueRef d, int fun_index)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetFunctionIndex(fun_index);
}
inline void INeoVMWorker::Var_SetCoroutine(ValueRef d, CoroutineInfo* p)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_COROUTINE);
	d->_cor = p;
	++d->_cor->_refCount;
}
NEOS_FORCEINLINE void INeoVMWorker::Var_SetString(ValueRef d, const char* str)
{
	Var_SetStringA(d, str);
}

NEOS_FORCEINLINE void INeoVMWorker::Var_SetStringA(ValueRef d, const std::string& str)
{
	// Keep aliased input and the old destination intact until allocation succeeds.
	StringInfo* value = _pVM->StringAlloc(str);
	++value->_refCount;
	if (d.IsAllocType())
		Var_Release(d);
	d.SetType(VAR_STRING);
	d->_str = value;
}
NEOS_FORCEINLINE void INeoVMWorker::Var_SetTable(ValueRef d, MapInfo* p)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_MAP);
	d->_tbl = p;
	++p->_refCount;
}
NEOS_FORCEINLINE void INeoVMWorker::Var_SetList(ValueRef d, ListInfo* p)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_LIST);
	d->_lst = p;
	++p->_refCount;
}
NEOS_FORCEINLINE void INeoVMWorker::Var_SetArray(ValueRef d, ArrayInfo* p)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_ARRAY);
	d->_array = p;
	++p->_refCount;
}
NEOS_FORCEINLINE void INeoVMWorker::Var_SetSet(ValueRef d, SetInfo* p)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_SET);
	d->_set = p;
	++p->_refCount;
}
inline void INeoVMWorker::Var_SetAsync(ValueRef d, AsyncInfo* p)
{
	if (d.IsAllocType())
		Var_Release(d);

	d.SetType(VAR_ASYNC);
	d->_async = p;
	++p->_refCount;
}

inline bool INeoVMWorker::GetArg_StlString(int idx, std::string& r)
{
	ValueRef p = GetStackVar(idx);
	if (p == nullptr) return false;
	switch (p.GetType())
	{
	case VAR_STRING:
		r = p->_str->_str;
		return true;
	default:
		break;
	}
	return false;
}
inline bool INeoVMWorker::GetArg_Int(int idx, NS_INT& r)
{
	ValueRef p = GetStackVar(idx);
	if (p == nullptr) return false;
	switch (p.GetType())
	{
	case VAR_INT:
		r = p->_int;
		return true;
	case VAR_FLOAT:
		r = (int)p->_float;
		return true;
	default:
		break;
	}
	return false;
}
inline bool INeoVMWorker::GetArg_Float(int idx, NS_FLOAT& r)
{
	ValueRef p = GetStackVar(idx);
	if (p == nullptr) return false;
	switch (p.GetType())
	{
	case VAR_INT:
		r = (NS_FLOAT)p->_int;
		return true;
	case VAR_FLOAT:
		r = (NS_FLOAT)p->_float;
		return true;
	default:
		break;
	}
	return false;
}
inline bool INeoVMWorker::GetArg_Bool(int idx, bool& r)
{
	ValueRef p = GetStackVar(idx);
	if (p == nullptr) return false;
	if (p.GetType() == VAR_BOOL)
	{
		r = p->_bl;
		return true;
	}
	return false;
}

