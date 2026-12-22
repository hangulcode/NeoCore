#pragma once

NEOS_FORCEINLINE bool CNeoVMWorker::EnsureStackRange(int base, int lastOffset)
{
	// SetVarStackBase 가 유지하는 캐시. 옛 코드는 여기서 m_pVarStack_Base->size() 를
	// 읽어 의존 로드가 두 단이었다 — 호출 빈도가 높아 그 자체로 비용이었다.
	const int stackSize = m_iVarStackSize;
	if (base > stackSize - 1 - lastOffset)
	{
		SetError(RTE_CALL_STACK_OVERFLOW);
		return false;
	}
	return true;
}


// 즉값은 숫자 슬롯에만 쓴다(로더가 검증). payload만 쓴다.
NEOS_FORCEINLINE void CNeoVMWorker::MoveI(VarInfo* v1, int v)
{
	v1->_int = v;
}

NEOS_FORCEINLINE void CNeoVMWorker::MoveF(VarInfo* v1, int bits)
{
	float immediate;
	std::memcpy(&immediate, &bits, sizeof(immediate));
	v1->_float = static_cast<NS_FLOAT>(immediate);
}

bool CNeoVMWorker::ResetVarType(ValueRef p, VAR_TYPE type, int capa)
{
    (void)capa;
    if (type == VAR_FP_NATIVE)
	{
		if (p.IsAllocType())
			Var_Release(p);
		FunctionPropertyInfo* fp = GetVM()->FunctionPropertyAlloc();
		p.SetType(VAR_FP_NATIVE);
		p->_fpNative = fp;
		++fp->_refCount;
		return true;
	}
	else if (type == VAR_NONE)
	{
		Var_Release(p);
		return true;
	}
	return false;
}


NEOS_FORCEINLINE void CNeoVMWorker::Swap(ValueRef v1, ValueRef v2)
{
	ValueRef p = v1;
	v1 = v2;
	v2 = p;
}



NEOS_FORCEINLINE bool CNeoVMWorker::CheckIntegerDivision(NS_INT dividend, NS_INT divisor)
{
	if (divisor == 0)
	{
		SetError(RTE_INTEGER_DIV_ZERO);
		return false;
	}
	return divisor != -1 || CheckIntegerDivisionOverflow(dividend);
}

// 드문 오버플로 검사를 분리하여 최소 정수 상수가 전체 디스패치의 레지스터를 점유하지 않게 한다.
NEOS_NOINLINE bool CNeoVMWorker::CheckIntegerDivisionOverflow(NS_INT dividend)
{
	if (dividend == NS_INT_MIN)
	{
		SetError(RTE_INTEGER_DIV_OVERFLOW);
		return false;
	}
	return true;
}

NEOS_FORCEINLINE bool CNeoVMWorker::CheckShiftCount(NS_INT count)
{
	if (static_cast<NS_UINT>(count) < 64) return true;
	SetError(RTE_INTEGER_SHIFT_RANGE);
	return false;
}

NEOS_NOINLINE bool CNeoVMWorker::TextOrder(VarInfo* a, VarInfo* b, bool inclusive, bool reverse)
{
    if (a->_str && b->_str)
        return inclusive ? a->_str->_str >= b->_str->_str : a->_str->_str > b->_str->_str;
    SetErrorOperator(reverse ? (inclusive ? "<=" : "<") : (inclusive ? ">=" : ">"),
        ValueRef(reverse ? b : a, VAR_STRING), ValueRef(reverse ? a : b, VAR_STRING));
    return false;
}

NEOS_FORCEINLINE bool CNeoVMWorker::For(VarInfo* slots)
{
    // 범위 반복의 네 슬롯은 컴파일러가 int로 확정한다. 핫패스에서는 페이로드만 접근한다.
    slots[0]._int = slots[1]._int;
    const NS_INT step = slots[3]._int;
    if (step == 1)
    {
        if (slots[0]._int >= slots[2]._int) return false;
        // 현재 값이 끝값보다 작으므로 증가가 정수 범위를 넘지 않는다.
        ++slots[1]._int;
        return true;
    }
    return ForRare(slots, step);
}
// 드문 경로: step<0(역방향) 과 step==0(에러). 인라인하지 않아 For 의 hot path 를 작게 유지한다.
NEOS_NOINLINE bool CNeoVMWorker::ForRare(VarInfo* pCur, NS_INT step)
{
	if (step == 0)
	{
		SetErrorFormat(RTE_FOR_STEP_ZERO);   // step==0 은 영원히 끝나지 않는다
		return false;
	}
	if (step > 0)
	{
		if (pCur->_int < pCur[2]._int)
		{
			const NS_INT next = pCur[1]._int > NS_INT_MAX - step ? NS_INT_MAX : pCur[1]._int + step;
			pCur[1]._int = next >= pCur[2]._int ? pCur[2]._int : next;
			return true;
		}
		return false;
	}
	if (pCur->_int > pCur[2]._int)           // 역방향은 비교 방향이 반대
	{
		const NS_INT next = pCur[1]._int < NS_INT_MIN - step ? NS_INT_MIN : pCur[1]._int + step;
		pCur[1]._int = next <= pCur[2]._int ? pCur[2]._int : next;
		return true;
	}
	return false;
}
// foreach 의 드문 컨테이너. string/set 순회는 스크립트에서 거의 안 쓰이는데 본문이 커서
// 디스패치 루프만 키운다 — CltInsert/PTRCALL 과 같은 fast/rare 분리다.
// 반복자·버전 슬롯은 소유권이 없는 payload다. 컴파일러가 key 뒤에 value/iterator/version을 연속 배치한다.
NEOS_NOINLINE bool CNeoVMWorker::ForEachRare(ForEachPath path, VarInfo* pClt, VarInfo* pKey, bool bTwoVar)
{
	VarInfo* pIterator = pKey + 2;
	VarInfo* pMutationVersion = pKey + 3;

	switch (path)
	{
	case ForEachPath::Text:
	{
		if (bTwoVar)
		{
			pIterator->_int = 0;
			SetError(RTE_FOREACH_STRING_TWOVAR);
			return false;
		}
		std::string* str = &pClt->_str->_str;
		if (pMutationVersion->_int == -1)
		{
			if (0 < (int)str->length())
			{
				pIterator->_int = 0;
				pIterator->_it._iStringOffset = 0;
				pMutationVersion->_int = 0;
			}
			else
				return false;
		}

		if (pIterator->_it._iStringOffset < (int)str->length())
		{
			StoreString(pKey, _pVM->StringAlloc(utf_string::UTF8_ONE(*str, pIterator->_it._iStringOffset)));
			return true;
		}
		else
		{
			pIterator->_int = 0;
			return false;
		}
		break;
	}
	case ForEachPath::Set:
	{
		// set 도 값만 순회한다. foreach(var k, v in set) 는 미지원.
		if (bTwoVar)
		{
			pIterator->_int = 0;
			SetError(RTE_FOREACH_SET_TWOVAR);
			return false;
		}
		SetInfo* set = pClt->_set;
		if (pMutationVersion->_int == -1)
		{
			if (0 < set->GetCount())
			{
				pIterator->_it = set->FirstNode();
				pMutationVersion->_int = static_cast<NS_INT>(set->_mutationVersion);
			}
			else
				return false;
		}
		else
		{
			if ((u32)pMutationVersion->_int != set->_mutationVersion)
			{
				pIterator->_int = 0;
				SetError(RTE_FOREACH_MODIFIED);
				return false;
			}
			set->NextNode(pIterator->_it);
		}

		SetNode* n = pIterator->_it._pSetNode;
		if (n)
		{
			CopyByPolicy(pKey, &n->data->key, PolicyOfType(set->_element));
			return true;
		}
		else
		{
			pIterator->_int = 0;
			return false;
		}
		break;
	}
	default:
		break;
	}
	assert(false);
	return false;
}

NEOS_FORCEINLINE bool CNeoVMWorker::ForEach(const SVMOperation& op)
{
	const auto path = static_cast<ForEachPath>(op.argFlag & NEOS_OP_SUB_MASK & ~FOREACH_WIDE_VALUE);
	const bool pair = (op.argFlag & NEOS_OP_FOREACH_TWOVAR) != 0;
	VarInfo* collection = GetVarRaw2(op);
    if (!collection->_int)
    {
        if (!TryReportNullCollectionOperand(true)) SetErrorFormat(RTE_FOREACH_UNSUPPORTED, GetDataType(VAR_NONE).c_str());
        return false;
    }
    if (path == ForEachPath::Text || path == ForEachPath::Set)
        return ForEachRare(path, collection, GetVarRaw3(op), pair);

	// 키·값·반복자·버전은 연속 슬롯이다. 숫자 경로에서는 타입 뷰를 만들지 않는다.
	VarInfo* key = GetVarRaw3(op);
	const int span = (op.argFlag & FOREACH_WIDE_VALUE) ? 3 : 2;
	VarInfo& iterator = key[span];
	NS_INT& version = key[span + 1]._int;
	if (path == ForEachPath::Map || path == ForEachPath::MapScalar)
	{
		MapInfo* map = collection->_tbl;
		if (version == -1)
		{
			if (!map->GetCount()) return false;
			iterator._it = map->FirstNode();
			version = map->_mutationVersion;
		}
		else
		{
			if (static_cast<u32>(version) != map->_mutationVersion)
			{
				iterator._int = 0;
				SetError(RTE_FOREACH_MODIFIED);
				return false;
			}
			map->NextNode(iterator._it);
		}
		MapNode* node = iterator._it._pTableNode;
		if (!node) { iterator._int = 0; return false; }
		if (path == ForEachPath::MapScalar)
		{
			key[0] = static_cast<const VarInfo&>(node->data->key);
			key[1] = static_cast<const VarInfo&>(node->data->value);
		}
		else
		{
            CopyByPolicy(key, &node->data->key, PolicyOfType(map->_layout.key));
            CopyByPolicy(key + 1, &node->data->value, PolicyOfType(map->_layout.value));
		}
		return true;
	}

	const bool list = path == ForEachPath::List || path == ForEachPath::ListScalar;
	if (pair)
	{
		iterator._int = 0;
		SetError(list ? RTE_FOREACH_LIST_TWOVAR : RTE_FOREACH_ARRAY_TWOVAR);
		return false;
	}
	const u32 current = list ? collection->_lst->_mutationVersion : collection->_array->_mutationVersion;
	if (version == -1) { version = current; iterator._int = 0; }
	else if (static_cast<u32>(version) != current)
	{
		iterator._int = 0;
		SetError(RTE_FOREACH_MODIFIED);
		return false;
	}
	else ++iterator._it._iListOffset;

	const int index = iterator._it._iListOffset;
	if (index >= (list ? collection->_lst->_itemCount : collection->_array->_count))
	{ iterator._int = 0; return false; }
	if (list)
	{
		if (path == ForEachPath::ListScalar) *key = *ScalarListSlot(collection->_lst, index);
		else CopyByPolicy(key, collection->_lst->DataAt(index), PolicyOfType(collection->_lst->_layout.element));
		return true;
	}
	ArrayInfo* array = collection->_array;
	if (path == ForEachPath::ArrayScalar)
	{
		// array와 array32의 선언 슬롯은 같다. 실제 버퍼 폭에 맞춰 읽을 때만 확장한다.
		switch (array->_elementType)
		{
		case NeoArrayElementType::Bool: key->_int = 0; key->_bl = array->GetBool(index); return true;
		case NeoArrayElementType::Int: key->_int = array->IntData()[index]; return true;
		case NeoArrayElementType::Float: key->_float = array->FloatData()[index]; return true;
		case NeoArrayElementType::Int32: key->_int = array->Int32Data()[index]; return true;
		case NeoArrayElementType::Float32: key->_float = array->Float32Data()[index]; return true;
		default: break;
		}
	}
	if (span == 3) CopyWide(key, array->VectorAt(index).Data());
	else *key = array->VectorValues()[index];
	return true;
}
