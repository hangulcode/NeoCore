#pragma once

// 정적 프런트엔드가 입력 저장형을 확정한다. 실행 중에는 타입을 다시 고르지 않고
// 알려진 페이로드를 읽으며, 결과 슬롯의 기존 참조와 배열 범위 검사는 유지한다.
// 피연산자는 payload 포인터(GetVarRaw*)로 받고, 컬렉션 원소처럼 태그가 있는 값이나
// 선언 타입이 필요한 저장만 경계 뷰(GetVarPtr*)를 만든다.
NEOS_NOINLINE void StoreMapReference(ValueRef result, ValueRef found)
{
    // 목적지를 해제하면서 원본 맵까지 사라질 수 있으므로 값과 소유권을 먼저 보존한다.
    BoundaryValue value = *found;
    Var_AddRef(&value);
    Var_Release(result);
    *result = value;
}

// 키가 없을 때의 오류 문자열 생성은 드문 경로다. 핫 핸들러에 std::string 임시와 그 해제 코드를 남기지 않는다.
NEOS_NOINLINE void MapKeyNotFound(VarInfo* key, VAR_TYPE keyType)
{
    if (keyType == VAR_STRING)
        SetErrorFormat("map key not found: %s", key->_str ? key->_str->_str.c_str() : "null");
    else
        SetErrorFormat("map key not found: %lld", static_cast<long long>(key->_int));
}

template<bool StringKey>
NEOS_FORCEINLINE void TypedMapRead(const SVMOperation& op)
{
    VarInfo* receiver = GetVarRaw2(op);
    VarInfo* key = GetVarRaw3(op);
    // 스칼라 읽기와 키 검색·오류 처리를 공유한다. 찾은 원소만 소유권 처리용 뷰로 만든다.
    VarInfo* item = ScalarContainerElement<StringKey ? 2 : 1>(receiver, key, false);
    if (item)
    {
        // 고정 벡터 맵은 태그와 참조를 처리할 필요가 없다. 경계 맵은 실제 태그를 읽는다.
        const VAR_TYPE value = receiver->_tbl->_layout.value;
        ValueRef result = GetVarPtr1(op);
        if (result.DeclaredType() == value && receiver->_tbl->_layout.Fixed())
        {
            if (value == VAR_VEC) { *result.Data() = *item; return; }
            if (IsWideVector(value)) { CopyWide(result.Data(), item); return; }
        }
        ValueRef found = receiver->_tbl->ValueSlot(item);
        // 두 값 모두 비참조형이면 소유권 분기·해제 없이 슬롯만 복사한다.
        if (!found.IsAllocType() && !result.IsAllocType()) *result = *found;
        else StoreMapReference(result, found);
    }
}

template<int Dimension>
static NEOS_FORCEINLINE void ReadTypedVector(const VarInfo* value, float* components)
{
    if (Dimension == 2)
    {
        components[0] = value->_vecXY[0];
        components[1] = value->_vecXY[1];
        components[2] = 0.0f;
        components[3] = 0.0f;
    }
    else
    {
        std::memcpy(components, value, sizeof(float) * 4);
    }
}

template<int Dimension>
NEOS_NOINLINE void TypedVectorMake(const SVMOperation& op)
{
    float components[4] = {};
    if (Dimension == 2)
    {
        components[0] = NeoNarrowFloat32(GetVarRaw2(op)->_float);
        components[1] = NeoNarrowFloat32(GetVarRaw3(op)->_float);
    }
    else
    {
        const VarInfo* arguments = GetVarRaw_L(op.n2);
        for (int i = 0; i < Dimension; ++i)
            components[i] = NeoNarrowFloat32(arguments[i]._float);
    }
    // 로더가 목적지의 형식과 폭을 확인했다. 고정 슬롯에는 태그나 참조 갱신이 없다.
    std::memcpy(static_cast<void*>(GetVarRawF1(op)), components, Dimension == 2 ? 8 : 16);
}

template<int Dimension, VectorOp Operation>
NEOS_NOINLINE void TypedVectorArithmetic(const SVMOperation& op)
{
    float left[4], right[4];
    ReadTypedVector<Dimension>(GetVarRaw2(op), left);
    if (Operation == VectorOp::Add || Operation == VectorOp::Sub)
        ReadTypedVector<Dimension>(GetVarRaw3(op), right);
    else
    {
        const float scalar = NeoNarrowFloat32(GetVarRaw3(op)->_float);
        for (int i = 0; i < Dimension; ++i) right[i] = scalar;
    }
    // 목적지가 입력과 같아도 모든 입력 성분을 먼저 읽은 뒤 결과를 쓴다.
    for (int i = 0; i < Dimension; ++i)
        left[i] = Operation == VectorOp::Add ? left[i] + right[i] : Operation == VectorOp::Sub ? left[i] - right[i]
            : Operation == VectorOp::Mul ? left[i] * right[i] : left[i] / right[i];
    std::memcpy(static_cast<void*>(GetVarRawF1(op)), left, Dimension == 2 ? 8 : 16);
}

NEOS_FORCEINLINE void TypedVectorGet(const SVMOperation& op)
{
    // 성분 번호의 상위 비트는 슬롯, 하위 비트는 슬롯 안의 성분을 고른다.
    const float component = GetVarRaw2(op)[op.n3 >> 1]._vecXY[op.n3 & 1];
    StoreNumberFloat(GetVarRawF1(op), static_cast<NS_FLOAT>(component));
}

template<int Dimension>
NEOS_FORCEINLINE void TypedVectorSet(const SVMOperation& op)
{
    const VarInfo* arguments = GetVarRaw_L(op.n2);
    const float component = NeoNarrowFloat32(arguments[Dimension == 2 ? 1 : 2]._float);
    VarInfo* target = GetVarRawF1(op);
    if (Dimension == 2) *target = *arguments;
    else CopyWide(target, arguments);
    target[op.n3 >> 1]._vecXY[op.n3 & 1] = component;
}

NEOS_NOINLINE void TypedCellNew(const SVMOperation& op)
{
    ValueRef value = GetVarPtr2(op);
    ListInfo* cell = GetVM()->ListAlloc(1, ListLayout(ListRole::Cell, value.DeclaredType()));
    // 셀 안 값의 참조·순환 추적은 유지한다. 이 검사는 연산자 타입 선택이 아니다.
    if (value.IsContainerType()) cell->MarkContainerChild();
    Move(cell->CellValue(), value);
    Var_SetList(GetVarPtr1(op), cell);
}

NEOS_NOINLINE void TypedCellGet(const SVMOperation& op)
{
    // 결과 임시가 셀 자체를 보유할 수 있어 셀 해제 전에 원소의 소유권을 확보한다.
    BoundaryValue value = GetVarRaw2(op)->_lst->CellValue();
    Var_AddRef(&value);
    ValueRef result = GetVarPtr1(op);
    Var_Release(result);
    *result = value;
}

NEOS_NOINLINE void TypedCellSet(const SVMOperation& op)
{
    BoundaryValue value = *GetVarPtr2(op);
    Var_AddRef(&value);
    ListInfo* cell = GetVarRaw3(op)->_lst;
    if (value.IsContainerType()) cell->MarkContainerChild();
    Move(cell->CellValue(), &value);
    ValueRef result = GetVarPtr1(op);
    Var_Release(result);
    *result = value;
}

template<NeoArrayElementType Element>
NEOS_FORCEINLINE void ReadTypedArrayValue(ArrayInfo* array, int index, VarInfo* result)
{
    if (Element == NeoArrayElementType::Bool)
        StoreNumberBool(result, array->GetBool(index));
    else if (Element == NeoArrayElementType::Int)
        StoreNumberInt(result, array->IntData()[index]);
    else if (Element == NeoArrayElementType::Float)
        StoreNumberFloat(result, array->FloatData()[index]);
    else if (Element == NeoArrayElementType::Int32)
        StoreNumberInt(result, array->Int32Data()[index]);
    else if (Element == NeoArrayElementType::Float32)
        StoreNumberFloat(result, array->Float32Data()[index]);
    else if (Element == NeoArrayElementType::Vector2) *result = array->VectorValues()[index];
    else CopyWide(result, array->VectorAt(index).Data());
}

template<NeoArrayElementType Element>
NEOS_FORCEINLINE void WriteTypedArrayValue(ArrayInfo* array, int index, const VarInfo* value)
{
    if (Element == NeoArrayElementType::Bool) array->SetBool(index, value->_bl);
    else if (Element == NeoArrayElementType::Int) array->IntData()[index] = value->_int;
    else if (Element == NeoArrayElementType::Float) array->FloatData()[index] = value->_float;
    else if (Element == NeoArrayElementType::Int32) array->Int32Data()[index] = static_cast<std::int32_t>(value->_int);
    else if (Element == NeoArrayElementType::Float32) array->Float32Data()[index] = NeoNarrowFloat32(value->_float);
    else if (Element == NeoArrayElementType::Vector3 || Element == NeoArrayElementType::Vector4)
    {
        CopyWide(array->VectorAt(index).Data(), value);
    }
    else array->VectorValues()[index] = *value;
}

template<NeoArrayElementType Element>
NEOS_FORCEINLINE bool CheckTypedArrayValue(const VarInfo* value)
{
    // 정적 타입이 int64여도 32비트 저장 범위는 실제 값으로 검사한다. 변경 전에 호출한다.
    // 32비트로 줄였다 늘린 값과 비교한다. 두 끝값과 비교하면 디스패치 루프에 64비트 상수 둘이 남는다.
    if (Element == NeoArrayElementType::Int32 && value->_int != static_cast<NS_INT>(static_cast<std::int32_t>(value->_int)))
    {
        SetError("int32 array value out of range");
        return false;
    }
    return true;
}

NEOS_FORCEINLINE bool CheckTypedArrayReceiver(const VarInfo* value)
{
    // 참조 타입은 null일 수 있다. 배열 슬롯의 payload가 0이면 null이다.
    if (value->_array != nullptr) return true;
    SetError("cannot access a null array");
    return false;
}

template<NeoArrayElementType Element>
NEOS_NOINLINE void TypedArrayNew(const SVMOperation& op)
{
    const NS_INT size = GetVarRaw2(op)->_int;
    if (size < 0 || size > INT32_MAX)
    {
        SetError(size < 0 ? RTE_ARRAY_NEGATIVE_LENGTH : RTE_ARRAY_LENGTH_LIMIT);
        return;
    }
    ValueRef initial = GetVarPtr3(op);
    if (!CheckTypedArrayValue<Element>(initial.Data())) return;
    ArrayInfo* array = GetVM()->ArrayAlloc(Element, static_cast<int>(size), BoundaryValue(initial));
    if (!array)
    {
        SetError(RTE_ARRAY_ALLOCATION);
        return;
    }
    Var_SetArray(GetVarPtr1(op), array);
}

template<NeoArrayElementType Element>
NEOS_NOINLINE void TypedArrayGet(const SVMOperation& op)
{
    const VarInfo* owner = GetVarRaw2(op);
    if (!CheckTypedArrayReceiver(owner)) return;
    ArrayInfo* array = owner->_array;
    const NS_INT index = GetVarRaw3(op)->_int;
    if (!array->IsValidIndex(index))
    {
        SetError(RTE_ARRAY_INDEX_READ);
        return;
    }
    ReadTypedArrayValue<Element>(array, static_cast<int>(index), GetVarRawF1(op));
}

template<NeoArrayElementType Element>
NEOS_NOINLINE void TypedArraySet(const SVMOperation& op)
{
    const VarInfo* arguments = GetVarRaw_L(op.n2);
    const int owner = Element == NeoArrayElementType::Vector3 || Element == NeoArrayElementType::Vector4 ? 2 : 1;
    if (!CheckTypedArrayReceiver(&arguments[owner])) return;
    ArrayInfo* array = arguments[owner]._array;
    const NS_INT index = arguments[owner + 1]._int;
    if (!array->IsValidIndex(index))
    {
        SetError(RTE_ARRAY_INDEX_WRITE);
        return;
    }
    if (!CheckTypedArrayValue<Element>(&arguments[0])) return;
    WriteTypedArrayValue<Element>(array, static_cast<int>(index), &arguments[0]);
    ReadTypedArrayValue<Element>(array, static_cast<int>(index), GetVarRawF1(op));
}

// 생성과 값 반환 쓰기의 하위 비트는 이미지 로드 때 검증된 원소형이다.
template<bool Create>
NEOS_FORCEINLINE void DispatchArray(const SVMOperation& op)
{
    switch (static_cast<NeoArrayElementType>(op.argFlag & NEOS_OP_SUB_MASK))
    {
#define NEOCORE_DISPATCH_ARRAY(T, E, S, D, V) \
    case NeoArrayElementType::E: \
        if (Create) TypedArrayNew<NeoArrayElementType::E>(op); \
        else TypedArraySet<NeoArrayElementType::E>(op); \
        break;
    NEOCORE_ARRAY_ELEMENTS(NEOCORE_DISPATCH_ARRAY)
#undef NEOCORE_DISPATCH_ARRAY
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}

NEOS_NOINLINE void TypedIntegerRemainder(const SVMOperation& op)
{
    const NS_INT left = GetVarRaw2(op)->_int, right = GetVarRaw3(op)->_int;
    if (CheckIntegerDivision(left, right)) StoreNumberInt(GetVarRawF1(op), left % right);
}

template<bool Left>
NEOS_NOINLINE void TypedIntegerShift(const SVMOperation& op)
{
    const NS_INT value = GetVarRaw2(op)->_int, count = GetVarRaw3(op)->_int;
    if (CheckShiftCount(count))
        StoreNumberInt(GetVarRawF1(op), Left ? NeoShiftLeft(value, count) : NeoShiftRight(value, count));
}

// 문자열 키 맵의 드문 경로: null 키, 아직 정규화되지 않은 키, 없는 키. 핫 핸들러 안에 호출이 남으면
// 컴파일러가 디스패치 루프의 레지스터 상수를 핸들러 끝에서 다시 적재하므로 본문을 루프 밖에 둔다.
template<bool Write>
NEOS_NOINLINE VarInfo* ScalarMapStringRare(MapInfo* table, VarInfo* key)
{
    StringInfo* name = key->_str;
    if (name == nullptr)
    {
        if (Write) SetError("map key cannot be null");
        else MapKeyNotFound(key, VAR_STRING);
        return nullptr;
    }
    if (!name->_interned) name = FindCanonicalString(GetVM(), name);
    VarInfo* found = name != nullptr ? table->FindInternedString(name) : nullptr;
    if (found == nullptr && !Write) MapKeyNotFound(key, VAR_STRING);
    return found;
}

// 두 칸짜리 값이 있는 구조체와 독립 바이트코드의 태그 저장소는 일반 주소 계산을 쓴다.
static NEOS_NOINLINE VarInfo* GeneralListSlot(ListInfo* list, int index)
{
    return list->DataAt(index);
}

// 호출자가 범위를 확인했다. 일반 숫자 목록과 구조체의 개별 필드에 사용한다.
static NEOS_FORCEINLINE VarInfo* ScalarListSlot(ListInfo* list, NS_UINT index)
{
    if (list->_layout.direct) return list->_Bucket + index;
    return GeneralListSlot(list, static_cast<int>(index));
}

// Owner: 0은 목록, 1은 정수 키 맵, 2는 문자열 키 맵이다. 값의 타입은 템플릿으로 고정한다.
// 스칼라 경로는 값 주소만 얻고 태그가 필요한 경계 연산에서만 뷰를 만든다.
template<int Owner>
NEOS_FORCEINLINE VarInfo* ScalarContainerElement(VarInfo* receiver, VarInfo* key, bool write)
{
    if (Owner == 0 ? !receiver->_lst : !receiver->_tbl)
    {
        SetError(Owner == 0 ? "cannot access a null list" : "cannot access a null map");
        return nullptr;
    }
    if (Owner == 0)
    {
        const NS_UINT index = static_cast<NS_UINT>(key->_int);
        if (index >= static_cast<NS_UINT>(receiver->_lst->_itemCount))
        {
            SetError(write ? RTE_LIST_INDEX_WRITE : RTE_LIST_INDEX_READ);
            return nullptr;
        }
        return ScalarListSlot(receiver->_lst, index);
    }
    if (Owner == 2)
    {
        // 정규화된 키의 적중이 핫 경로다. 리터럴 키는 상수 풀에서 인터닝되어 있다.
        StringInfo* name = key->_str;
        if (name != nullptr && name->_interned)
            if (VarInfo* found = receiver->_tbl->FindInternedString(name)) return found;
        return write ? ScalarMapStringRare<true>(receiver->_tbl, key) : ScalarMapStringRare<false>(receiver->_tbl, key);
    }
    ValueRef found = receiver->_tbl->FindInt(key->_int);
    if (!found && !write)
        MapKeyNotFound(key, VAR_INT);
    return found.Data();
}

template<int Owner>
NEOS_FORCEINLINE ValueRef ScalarSlot(VarInfo* owner, VarInfo* key, VarInfo* item)
{
    return Owner == 0 ? owner->_lst->At(static_cast<int>(key->_int)) : owner->_tbl->ValueSlot(item);
}

// `x += c[k];` 문장의 결합 명령. 읽기와 제자리 덧셈 사이의 디스패치와 임시 슬롯이 사라진다.
// 정수 덧셈은 제자리 I64_ADD2 와 같이 감싼다(NeoIntAdd).
template<int Owner, VAR_TYPE Value>
NEOS_FORCEINLINE void ScalarContainerLoadAdd(VarInfo* accumulator, VarInfo* receiver, VarInfo* key)
{
    VarInfo* found = ScalarContainerElement<Owner>(receiver, key, false);
    if (found == nullptr) return;
    assert(ScalarSlot<Owner>(receiver, key, found).GetType() == Value);
    if (Value == VAR_INT) accumulator->_int = NeoIntAdd(accumulator->_int, found->_int);
    else accumulator->_float += found->_float;
}

// 쌍마다 오류 메시지 조립 코드가 반복되지 않도록 디스패치 루프 밖에 둔다.
NEOS_NOINLINE void ScalarRowAccessError(bool nullList)
{
    if (nullList) SetErrorFormat(RTE_INDEX_READ, GetDataType(VAR_NONE).c_str());
    else SetError(RTE_LIST_INDEX_READ);
}

template<eNOperation Op>
NEOS_FORCEINLINE void ApplyScalarRowField(VarInfo* member, const SVMOperation& op)
{
    // 로더가 숫자 읽기의 결과를 지역 슬롯 또는 호출 인자 창으로 제한한다.
    VarInfo* payload = Op == NOP_ROW_LOAD ? GetVarRaw_L(op.n1) : GetVarRawF1(op);
    if (Op == NOP_ROW_LOAD) *payload = *member;
    else if (Op == NOP_ROW_STORE) *member = *payload;
    else if (Op == NOP_ROW_BOOL)
    {
        if (op.argFlag & ROW_BOOL_STORE) StoreNumberBool(member, payload->_bl);
        else StoreNumberBool(payload, member->_bl);
    }
    else if (op.argFlag & ROW_UPDATE_FLOAT)
        member->_float = (op.argFlag & ROW_UPDATE_SUB) ? member->_float - payload->_float : member->_float + payload->_float;
    else
        member->_int = (op.argFlag & ROW_UPDATE_SUB) ? NeoIntSub(member->_int, payload->_int) : NeoIntAdd(member->_int, payload->_int);
}

// 태그 목록의 행 참조는 두 슬롯 간격이다. 패치된 피연산자는 원래 필드 번호로 되돌린다.
template<eNOperation Op>
NEOS_NOINLINE bool GeneralScalarRowAccess(const SVMOperation& op)
{
    ListInfo* list = GetVarRaw2(op)->_lst;
    const NS_UINT index = static_cast<NS_UINT>(GetVarRaw_L(op.n3)->_int);
    if (!list || index >= static_cast<NS_UINT>(list->_itemCount)) { ScalarRowAccessError(!list); return false; }
    const ValueRef entry = list->At(static_cast<int>(index));
    ListInfo* row = entry.GetType() == VAR_LIST ? entry->_lst : nullptr;
    const unsigned field = _pProgram->LogicalRowField(static_cast<int>(&op - _pProgram->code.data()), op.argFlag & RowFieldMask(Op));
    if (!row || field >= static_cast<unsigned>(row->_itemCount)) { ScalarRowAccessError(false); return false; }
    const ValueRef member = row->At(static_cast<int>(field));
    if (Op == NOP_ROW_BOOL ? member.GetType() != VAR_BOOL :
        member.GetType() != VAR_INT && member.GetType() != VAR_FLOAT) { ScalarRowAccessError(false); return false; }
    ApplyScalarRowField<Op>(member.Data(), op);
    return true;
}

// 행 포인터는 현재 명령 또는 같은 행의 연속 읽기 두 개에서만 빌린다.
NEOS_FORCEINLINE ListInfo* ResolveScalarRow(const SVMOperation& op)
{
    ListInfo* list = GetVarRaw2(op)->_lst;
    const NS_UINT index = static_cast<NS_UINT>(GetVarRaw_L(op.n3)->_int);
    if (!list || index >= static_cast<NS_UINT>(list->_itemCount & list->_layout.rowMask)) return nullptr;
    return list->_Bucket[index]._lst;
}

template<eNOperation Op>
NEOS_FORCEINLINE bool ScalarRowField(ListInfo* row, const SVMOperation& op)
{
    const unsigned slot = op.argFlag & RowFieldMask(Op);
    if (!row || slot >= static_cast<unsigned>(row->_layout.rowSlots)) return GeneralScalarRowAccess<Op>(op);
    assert(row->_Bucket + slot == row->DataAt(_pProgram->LogicalRowField(
        static_cast<int>(&op - _pProgram->code.data()), slot)));
    ApplyScalarRowField<Op>(row->_Bucket + slot, op);
    return true;
}

template<eNOperation Op>
NEOS_FORCEINLINE bool ScalarRowAccess(const SVMOperation& op)
{
    return ScalarRowField<Op>(ResolveScalarRow(op), op);
}

// 행과 목록은 이 명령 안에서만 빌린다. 안쪽 첨자 오류는 단순 저장만 쓰기 오류이고 복합 대입은 읽기 오류다.
NEOS_NOINLINE void NumericRowListAccess(const SVMOperation& op)
{
    const auto& access = _pProgram->rowListAccesses[op.n3];
    ListInfo* list = GetVarRaw2(op)->_lst;
    const VarInfo* rowIndex = (access.flags & ROW_LIST_ROW_LOCAL) ? GetVarRaw_L(access.row) : GetVarRaw_G(access.row);
    const NS_UINT index = static_cast<NS_UINT>(rowIndex->_int);
    if (!list || index >= static_cast<NS_UINT>(list->_itemCount)) { ScalarRowAccessError(!list); return; }
    // 독립 바이트코드에는 구조체의 전체 타입 표가 없으므로 다른 종류의 값을 포인터로 해석하지 않는다.
    const ValueRef entry = list->At(static_cast<int>(index));
    ListInfo* row = entry.GetType() == VAR_LIST ? entry->_lst : nullptr;
    if (!row || access.field >= row->_itemCount) { SetError(RTE_LIST_INDEX_READ); return; }
    ValueRef field = row->At(access.field);
    if (field.GetType() != VAR_LIST) { SetError("cannot access a null list"); return; }

    const RowListOp mode = static_cast<RowListOp>(op.argFlag & NEOS_OP_SUB_MASK);
    VarInfo* item = (access.flags & ROW_LIST_ITEM_LOCAL) ? GetVarRaw_L(access.item) : GetVarRaw_G(access.item);
    VarInfo* element = ScalarContainerElement<0>(field.Data(), item, mode == RowListOp::Store);
    if (!element) return;
    if (field->_lst->At(static_cast<int>(item->_int)).GetType() != ((access.flags & ROW_LIST_FLOAT) ? VAR_FLOAT : VAR_INT))
    { SetError("invalid row list element type"); return; }
    VarInfo* payload = GetVarRawF1(op);
    VarInfo* target = element;
    if (mode == RowListOp::Load) *payload = *target;
    else if (mode == RowListOp::Store) *target = *payload;
    else if (access.flags & ROW_LIST_FLOAT)
        target->_float = mode == RowListOp::Sub ? target->_float - payload->_float : target->_float + payload->_float;
    else
        target->_int = mode == RowListOp::Sub ? NeoIntSub(target->_int, payload->_int) : NeoIntAdd(target->_int, payload->_int);
}

template<int Owner, bool Boolean>
NEOS_FORCEINLINE void ScalarContainerLoad(VarInfo* result, VarInfo* receiver, VarInfo* key, const SVMOperation& op)
{
    VarInfo* found = ScalarContainerElement<Owner>(receiver, key, false);
    if (found == nullptr) return;
    // 숫자는 int와 float 모두 8바이트다. 원소형은 디버그 검사에서만 구분한다.
    assert(ScalarSlot<Owner>(receiver, key, found).GetType() == (Boolean ? VAR_BOOL : ((op.argFlag & NEOS_OP_SUB_MASK) ? VAR_FLOAT : VAR_INT)));
    (void)op;
    if (Boolean) { result->_int = 0; result->_bl = found->_bl; }
    else *result = static_cast<const VarInfo&>(*found);
}

template<int Owner, VAR_TYPE Value>
NEOS_FORCEINLINE void ScalarContainerStore(VarInfo* receiver, VarInfo* key, VarInfo* value)
{
    VarInfo* target = ScalarContainerElement<Owner>(receiver, key, true);
    if (target == nullptr)
    {
        // 목록은 nullptr가 곧 오류다. 맵은 오류가 아니면 키가 없는 것이라 새 항목을 넣는다.
        if (Owner != 0 && !IsErrorTrap())
            receiver->_tbl->Insert(ValueRef(key, Owner == 1 ? VAR_INT : VAR_STRING), ValueRef(value, Value));
        return;
    }
    // 고정 원소는 이미 숫자 슬롯이다. 경계 값만 태그를 갱신한다.
    if (Owner == 0 ? receiver->_lst->_tags != nullptr : !receiver->_tbl->_layout.Fixed())
    {
        ValueRef slot = ScalarSlot<Owner>(receiver, key, target);
        if (slot.IsAllocType()) ReleaseBeforeNumber(slot);
        slot.SetType(Value);
    }
    if (Value == VAR_INT) target->_int = value->_int;
    else if (Value == VAR_FLOAT) target->_float = value->_float;
    else { target->_int = 0; target->_bl = value->_bl; }
}

// 스칼라 배열 접근 실패의 드문 경로. 디스패치 루프 안의 인라인 본문마다 오류 호출을 두지 않으려고 밖에 둔다.
// null 배열을 먼저 알리고, 아니면 색인 오류다.
NEOS_NOINLINE void ScalarArrayAccessError(const VarInfo* receiver, bool write)
{
    if (receiver->_array == nullptr) SetError("cannot access a null array");
    else SetError(write ? RTE_ARRAY_INDEX_WRITE : RTE_ARRAY_INDEX_READ);
}

// 실패하면(오류 트랩을 세우면) false를 돌려준다. 쌍 명령의 첫 명령으로 쓰일 때 둘째를 건너뛰는 근거다.
template<NeoArrayElementType Element>
NEOS_FORCEINLINE bool ScalarArrayStore(VarInfo* receiver, VarInfo* key, VarInfo* value)
{
    ArrayInfo* array = receiver->_array;
    const NS_INT index = key->_int;
    if (array == nullptr || !array->IsValidIndex(index)) { ScalarArrayAccessError(receiver, true); return false; }
    if (!CheckTypedArrayValue<Element>(value)) return false;
    WriteTypedArrayValue<Element>(array, static_cast<int>(index), value);
    return true;
}

// 스칼라 배열 읽기의 인라인 경로. 모듈 수준 배열을 쓰는 스크립트에서 가장 잦은 명령이라 디스패치 루프 안에서
// 호출 없이 끝낸다(TypedArrayGet은 루프 밖 함수다). 색인은 결과를 쓰기 전에 읽는다(`i = a[i]`).
// 실패하면(오류 트랩을 세우면) false를 돌려준다.
template<NeoArrayElementType Element>
NEOS_FORCEINLINE bool ScalarArrayLoad(VarInfo* result, const VarInfo* receiver, const VarInfo* key)
{
    ArrayInfo* array = receiver->_array;
    const NS_INT index = key->_int;
    if (array == nullptr || !array->IsValidIndex(index)) { ScalarArrayAccessError(receiver, false); return false; }
    ReadTypedArrayValue<Element>(array, static_cast<int>(index), result);
    return true;
}

// VM은 기본 opcode로 분기하고, 계열별 함수가 하위 비트의 세부 연산을 처리한다.
inline void handle_COMPARE(const SVMOperation& OP)
{
    switch (static_cast<ComparisonOp>(OP.argFlag & NEOS_OP_SUB_MASK))
    {
    case ComparisonOp::Equal: handle_EQUAL2_cold(OP); break;
    case ComparisonOp::Less: handle_LESS_cold(OP); break;
    case ComparisonOp::LessEqual: handle_LESS_EQ_cold(OP); break;
    case ComparisonOp::NotEqual: handle_NEQUAL_cold(OP); break;
    case ComparisonOp::Greater: handle_GREAT_cold(OP); break;
    case ComparisonOp::GreaterEqual: handle_GREAT_EQ_cold(OP); break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}

// 범용 비교 점프는 문자열 비교 등 타입이 필요하므로 경계 뷰로 넘긴다.
inline void handle_JMP_COMPARE(const SVMOperation& OP)
{
    switch (static_cast<ComparisonOp>(OP.argFlag & NEOS_OP_SUB_MASK))
    {
    case ComparisonOp::Equal: if (true == CompareEQ(GetVarPtr2(OP), GetVarPtr3(OP))) SetCodeIncPtr(OP.n1); break;
    case ComparisonOp::Less: if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareGR(GetVarPtr3(OP), GetVarPtr2(OP), true)) SetComparisonJump(OP.n1); break;
    case ComparisonOp::LessEqual: if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareGE(GetVarPtr3(OP), GetVarPtr2(OP), true)) SetComparisonJump(OP.n1); break;
    case ComparisonOp::NotEqual: if (false == CompareEQ(GetVarPtr2(OP), GetVarPtr3(OP))) SetCodeIncPtr(OP.n1); break;
    case ComparisonOp::Greater: if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareGR(GetVarPtr2(OP), GetVarPtr3(OP))) SetComparisonJump(OP.n1); break;
    case ComparisonOp::GreaterEqual: if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareGE(GetVarPtr2(OP), GetVarPtr3(OP))) SetComparisonJump(OP.n1); break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}

inline void handle_JMP_COMPARE_L(const SVMOperation& OP)
{
    switch (static_cast<ComparisonOp>(OP.argFlag & NEOS_OP_SUB_MASK))
    {
    case ComparisonOp::Equal: if (true == CompareEQ(GetVarPtr_L(OP.n2), GetVarPtr_L(OP.n3))) SetCodeIncPtr(OP.n1); break;
    case ComparisonOp::Less: if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareGR(GetVarPtr_L(OP.n3), GetVarPtr_L(OP.n2), true)) SetComparisonJump(OP.n1); break;
    case ComparisonOp::LessEqual: if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareGE(GetVarPtr_L(OP.n3), GetVarPtr_L(OP.n2), true)) SetComparisonJump(OP.n1); break;
    case ComparisonOp::NotEqual: if (false == CompareEQ(GetVarPtr_L(OP.n2), GetVarPtr_L(OP.n3))) SetCodeIncPtr(OP.n1); break;
    case ComparisonOp::Greater: if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareGR(GetVarPtr_L(OP.n2), GetVarPtr_L(OP.n3))) SetComparisonJump(OP.n1); break;
    case ComparisonOp::GreaterEqual: if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareGE(GetVarPtr_L(OP.n2), GetVarPtr_L(OP.n3))) SetComparisonJump(OP.n1); break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}

// 입력과 목적지가 같은 숫자 슬롯이므로 payload만 갱신한다.
inline void UpdateIntegerArithmetic(const SVMOperation& OP)
{
    VarInfo* value = GetVarRawF1(OP);
    const VarInfo* right = GetVarRaw2(OP);
    const NS_INT a = value->_int, b = right->_int;
    switch (static_cast<ArithmeticOp>(OP.argFlag & NEOS_OP_SUB_MASK))
    {
    case ArithmeticOp::Add: value->_int = NeoIntAdd(a, b); break;
    case ArithmeticOp::Sub: value->_int = NeoIntSub(a, b); break;
    case ArithmeticOp::Mul: value->_int = NeoIntMul(a, b); break;
    case ArithmeticOp::Div: if (CheckIntegerDivision(a, b)) value->_int = a / b; break;
    case ArithmeticOp::Mod: if (CheckIntegerDivision(a, b)) value->_int = a % b; break;
    case ArithmeticOp::BitAnd: value->_int = a & b; break;
    case ArithmeticOp::BitOr: value->_int = a | b; break;
    case ArithmeticOp::BitXor: value->_int = a ^ b; break;
    case ArithmeticOp::ShiftLeft: if (CheckShiftCount(b)) value->_int = NeoShiftLeft(a, b); break;
    case ArithmeticOp::ShiftRight: if (CheckShiftCount(b)) value->_int = NeoShiftRight(a, b); break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}
inline void UpdateFloatArithmetic(const SVMOperation& OP)
{
    VarInfo* value = GetVarRawF1(OP);
    const VarInfo* right = GetVarRaw2(OP);
    const NS_FLOAT a = value->_float, b = right->_float;
    switch (static_cast<ArithmeticOp>(OP.argFlag & NEOS_OP_SUB_MASK))
    {
    case ArithmeticOp::Add: value->_float = a + b; break;
    case ArithmeticOp::Sub: value->_float = a - b; break;
    case ArithmeticOp::Mul: value->_float = a * b; break;
    case ArithmeticOp::Div: value->_float = a / b; break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}

// 숫자 산술의 한 단계. 세부 연산이 템플릿 인자라 분기가 접힌다. 검사에 실패하면 오류를 올리고 false.
// 디스패치 루프의 런타임 opcode 핸들러와 퓨전 실행기가 같은 본문을 쓴다.
template<ArithmeticOp Sub>
NEOS_FORCEINLINE bool IntegerStep(VarInfo* value, NS_INT a, NS_INT b)
{
    switch (Sub)
    {
    case ArithmeticOp::Add: value->_int = NeoIntAdd(a, b); return true;
    case ArithmeticOp::Sub: value->_int = NeoIntSub(a, b); return true;
    case ArithmeticOp::Mul: value->_int = NeoIntMul(a, b); return true;
    case ArithmeticOp::Div: if (!CheckIntegerDivision(a, b)) return false; value->_int = a / b; return true;
    case ArithmeticOp::Mod: if (!CheckIntegerDivision(a, b)) return false; value->_int = a % b; return true;
    case ArithmeticOp::BitAnd: value->_int = a & b; return true;
    case ArithmeticOp::BitOr: value->_int = a | b; return true;
    case ArithmeticOp::BitXor: value->_int = a ^ b; return true;
    case ArithmeticOp::ShiftLeft: if (!CheckShiftCount(b)) return false; value->_int = NeoShiftLeft(a, b); return true;
    case ArithmeticOp::ShiftRight: if (!CheckShiftCount(b)) return false; value->_int = NeoShiftRight(a, b); return true;
    case ArithmeticOp::Neg: value->_int = NeoIntNeg(a); return true;
    }
    SetError(RTE_UNKNOWN_OP);
    return false;
}
template<ArithmeticOp Sub>
NEOS_FORCEINLINE bool FloatStep(VarInfo* value, NS_FLOAT a, NS_FLOAT b)
{
    switch (Sub)
    {
    case ArithmeticOp::Add: value->_float = a + b; return true;
    case ArithmeticOp::Sub: value->_float = a - b; return true;
    case ArithmeticOp::Mul: value->_float = a * b; return true;
    case ArithmeticOp::Div: value->_float = a / b; return true;
    case ArithmeticOp::Neg: value->_float = -a; return true;
    default: break;
    }
    SetError(RTE_UNKNOWN_OP);
    return false;
}
template<ComparisonOp Sub, typename Number>
NEOS_FORCEINLINE static bool CompareStep(Number a, Number b)
{
    switch (Sub)
    {
    case ComparisonOp::Equal: return a == b;
    case ComparisonOp::Less: return a < b;
    case ComparisonOp::LessEqual: return a <= b;
    case ComparisonOp::NotEqual: return a != b;
    case ComparisonOp::Greater: return a > b;
    case ComparisonOp::GreaterEqual: return a >= b;
    }
    return false;
}
NEOS_FORCEINLINE static bool IntegerStepCanFail(ArithmeticOp sub)
{
    return sub == ArithmeticOp::Div || sub == ArithmeticOp::Mod ||
        sub == ArithmeticOp::ShiftLeft || sub == ArithmeticOp::ShiftRight;
}

// 런타임 opcode 핸들러. 피연산자를 읽어 한 단계를 실행한다. 제자리 형식은 n1이 왼쪽 입력이고 n2가 오른쪽이다.
// 쓰는 피연산자가 모두 지역이면 프레임 기준 하나로 읽는다. 피연산자마다 위치 비트를 보고 지역·전역 기준을
// 다시 읽는 일반 경로보다 명령이 짧다. 루프 상수는 hoisting으로 지역이 되므로 반복 안의 연산 대부분이 여기로 온다.
template<ArithmeticOp Sub, bool Update>
NEOS_FORCEINLINE static unsigned ArithmeticLocalMask()
{
    return NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL | ((Update || Sub == ArithmeticOp::Neg) ? 0u : static_cast<unsigned>(NEOS_ARG_N3_LOCAL));
}
template<ArithmeticOp Sub, bool Update>
NEOS_FORCEINLINE void I64ArithmeticRT(const SVMOperation& OP)
{
    const unsigned local = ArithmeticLocalMask<Sub, Update>();
    if ((OP.argFlag & local) == local)
    {
        VarInfo* const frame = m_pVarStack_Pointer;
        VarInfo* value = frame + OP.n1;
        const NS_INT a = Update ? value->_int : frame[OP.n2]._int;
        const NS_INT b = Sub == ArithmeticOp::Neg ? 0 : (Update ? frame[OP.n2]._int : frame[OP.n3]._int);
        IntegerStep<Sub>(value, a, b);
        return;
    }
    VarInfo* value = GetVarRawF1(OP);
    const NS_INT a = Update ? value->_int : GetVarRaw2(OP)->_int;
    const NS_INT b = Sub == ArithmeticOp::Neg ? 0 : (Update ? GetVarRaw2(OP)->_int : GetVarRaw3(OP)->_int);
    IntegerStep<Sub>(value, a, b);
}
template<ArithmeticOp Sub, bool Update>
NEOS_FORCEINLINE void F64ArithmeticRT(const SVMOperation& OP)
{
    const unsigned local = ArithmeticLocalMask<Sub, Update>();
    if ((OP.argFlag & local) == local)
    {
        VarInfo* const frame = m_pVarStack_Pointer;
        VarInfo* value = frame + OP.n1;
        const NS_FLOAT a = Update ? value->_float : frame[OP.n2]._float;
        const NS_FLOAT b = Sub == ArithmeticOp::Neg ? 0 : (Update ? frame[OP.n2]._float : frame[OP.n3]._float);
        FloatStep<Sub>(value, a, b);
        return;
    }
    VarInfo* value = GetVarRawF1(OP);
    const NS_FLOAT a = Update ? value->_float : GetVarRaw2(OP)->_float;
    const NS_FLOAT b = Sub == ArithmeticOp::Neg ? 0 : (Update ? GetVarRaw2(OP)->_float : GetVarRaw3(OP)->_float);
    FloatStep<Sub>(value, a, b);
}
template<ComparisonOp Sub>
NEOS_FORCEINLINE void I64CompareRT(const SVMOperation& OP)
{
    VarInfo *d, *a, *b;
    GetVarRaw123(OP, d, a, b);
    StoreNumberBool(d, ((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareStep<Sub>(a->_int, b->_int));
}
template<ComparisonOp Sub>
NEOS_FORCEINLINE void F64CompareRT(const SVMOperation& OP)
{
    VarInfo *d, *a, *b;
    GetVarRaw123(OP, d, a, b);
    StoreNumberBool(d, ((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareStep<Sub>(a->_float, b->_float));
}
// 비교 점프의 n1은 점프 거리다. 두 입력이 지역이면 프레임 기준 하나로 읽는다.
template<ComparisonOp Sub>
NEOS_FORCEINLINE void I64JumpCompareRT(const SVMOperation& OP)
{
    if ((OP.argFlag & (NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL)) == (NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL))
    {
        const VarInfo* const frame = m_pVarStack_Pointer;
        if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareStep<Sub>(frame[OP.n2]._int, frame[OP.n3]._int)) SetCodeIncPtr(OP.n1);
        return;
    }
    if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareStep<Sub>(GetVarRaw2(OP)->_int, GetVarRaw3(OP)->_int)) SetComparisonJump(OP.n1);
}
template<ComparisonOp Sub>
NEOS_FORCEINLINE void F64JumpCompareRT(const SVMOperation& OP)
{
    if ((OP.argFlag & (NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL)) == (NEOS_ARG_N2_LOCAL | NEOS_ARG_N3_LOCAL))
    {
        const VarInfo* const frame = m_pVarStack_Pointer;
        if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareStep<Sub>(frame[OP.n2]._float, frame[OP.n3]._float)) SetCodeIncPtr(OP.n1);
        return;
    }
    if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareStep<Sub>(GetVarRaw2(OP)->_float, GetVarRaw3(OP)->_float)) SetComparisonJump(OP.n1);
}

// 즉값 형식. n3가 16비트 정수 상수이고 로드가 범위를 확인했으므로 시프트 검사는 실패하지 않는다.
template<ArithmeticOp Sub>
NEOS_FORCEINLINE void I64ArithmeticImmRT(const SVMOperation& OP)
{
    const NS_INT b = static_cast<NS_INT>(OP.n3);
    if ((OP.argFlag & (NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL)) == (NEOS_ARG_N1_LOCAL | NEOS_ARG_N2_LOCAL))
    {
        VarInfo* const frame = m_pVarStack_Pointer;
        IntegerStep<Sub>(frame + OP.n1, frame[OP.n2]._int, b);
        return;
    }
    IntegerStep<Sub>(GetVarRawF1(OP), GetVarRaw2(OP)->_int, b);
}
template<ComparisonOp Sub>
NEOS_FORCEINLINE void I64JumpCompareImmRT(const SVMOperation& OP)
{
    const NS_INT a = (OP.argFlag & NEOS_ARG_N2_LOCAL) ? m_pVarStack_Pointer[OP.n2]._int : GetVarRaw2(OP)->_int;
    if (((OP.argFlag & NEOS_OP_COMPARE_INVERT) == 0) == CompareStep<Sub>(a, static_cast<NS_INT>(OP.n3))) SetCodeIncPtr(OP.n1);
}

inline void handle_I64_ARITH(const SVMOperation& OP)
{
    if (OP.argFlag & NEOS_OP_ARITH_UPDATE) { UpdateIntegerArithmetic(OP); return; }
    switch (static_cast<ArithmeticOp>(OP.argFlag & NEOS_OP_SUB_MASK))
    {
    case ArithmeticOp::Add: StoreNumberInt(GetVarRawF1(OP), NeoIntAdd(GetVarRaw2(OP)->_int, GetVarRaw3(OP)->_int)); break;
    case ArithmeticOp::Sub: StoreNumberInt(GetVarRawF1(OP), NeoIntSub(GetVarRaw2(OP)->_int, GetVarRaw3(OP)->_int)); break;
    case ArithmeticOp::Mul: StoreNumberInt(GetVarRawF1(OP), NeoIntMul(GetVarRaw2(OP)->_int, GetVarRaw3(OP)->_int)); break;
    case ArithmeticOp::Div:
        if (CheckIntegerDivision(GetVarRaw2(OP)->_int, GetVarRaw3(OP)->_int))
            StoreNumberInt(GetVarRawF1(OP), GetVarRaw2(OP)->_int / GetVarRaw3(OP)->_int);
        break;
    case ArithmeticOp::Mod:
        if (CheckIntegerDivision(GetVarRaw2(OP)->_int, GetVarRaw3(OP)->_int))
            StoreNumberInt(GetVarRawF1(OP), GetVarRaw2(OP)->_int % GetVarRaw3(OP)->_int);
        break;
    case ArithmeticOp::BitAnd: StoreNumberInt(GetVarRawF1(OP), GetVarRaw2(OP)->_int & GetVarRaw3(OP)->_int); break;
    case ArithmeticOp::BitOr: StoreNumberInt(GetVarRawF1(OP), GetVarRaw2(OP)->_int | GetVarRaw3(OP)->_int); break;
    case ArithmeticOp::BitXor: StoreNumberInt(GetVarRawF1(OP), GetVarRaw2(OP)->_int ^ GetVarRaw3(OP)->_int); break;
    case ArithmeticOp::ShiftLeft:
        if (CheckShiftCount(GetVarRaw3(OP)->_int))
            StoreNumberInt(GetVarRawF1(OP), NeoShiftLeft(GetVarRaw2(OP)->_int, GetVarRaw3(OP)->_int));
        break;
    case ArithmeticOp::ShiftRight:
        if (CheckShiftCount(GetVarRaw3(OP)->_int))
            StoreNumberInt(GetVarRawF1(OP), NeoShiftRight(GetVarRaw2(OP)->_int, GetVarRaw3(OP)->_int));
        break;
    case ArithmeticOp::Neg: StoreNumberInt(GetVarRawF1(OP), NeoIntNeg(GetVarRaw2(OP)->_int)); break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}

inline void handle_F64_ARITH(const SVMOperation& OP)
{
    if (OP.argFlag & NEOS_OP_ARITH_UPDATE) { UpdateFloatArithmetic(OP); return; }
    switch (static_cast<ArithmeticOp>(OP.argFlag & NEOS_OP_SUB_MASK))
    {
    case ArithmeticOp::Add: StoreNumberFloat(GetVarRawF1(OP), GetVarRaw2(OP)->_float + GetVarRaw3(OP)->_float); break;
    case ArithmeticOp::Sub: StoreNumberFloat(GetVarRawF1(OP), GetVarRaw2(OP)->_float - GetVarRaw3(OP)->_float); break;
    case ArithmeticOp::Mul: StoreNumberFloat(GetVarRawF1(OP), GetVarRaw2(OP)->_float * GetVarRaw3(OP)->_float); break;
    case ArithmeticOp::Div: StoreNumberFloat(GetVarRawF1(OP), GetVarRaw2(OP)->_float / GetVarRaw3(OP)->_float); break;
    case ArithmeticOp::Neg: StoreNumberFloat(GetVarRawF1(OP), -GetVarRaw2(OP)->_float); break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}

inline void handle_NUM_CONVERT(const SVMOperation& OP)
{
    switch (static_cast<ConversionOp>(OP.argFlag & NEOS_OP_SUB_MASK))
    {
    case ConversionOp::IntToFloat: StoreNumberFloat(GetVarRawF1(OP), static_cast<NS_FLOAT>(GetVarRaw2(OP)->_int)); break;
    case ConversionOp::FloatToInt: StoreNumberInt(GetVarRawF1(OP), NeoFloatToInt(GetVarRaw2(OP)->_float)); break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}

// 숫자 비교를 실행 전용 명령으로 펼치지 못한 경우에만 하위 비트로 조건을 고른다.
template<bool Jump, typename Number>
inline void CompareNumbers(const SVMOperation& op, Number a, Number b)
{
    bool result;
    switch (static_cast<ComparisonOp>(op.argFlag & NUM_COMPARE_RELATION_MASK))
    {
    case ComparisonOp::Equal: result = a == b; break;
    case ComparisonOp::Less: result = a < b; break;
    case ComparisonOp::LessEqual: result = a <= b; break;
    case ComparisonOp::NotEqual: result = a != b; break;
    case ComparisonOp::Greater: result = a > b; break;
    case ComparisonOp::GreaterEqual: result = a >= b; break;
    default: SetError(RTE_UNKNOWN_OP); return;
    }
    if (op.argFlag & NEOS_OP_COMPARE_INVERT) result = !result;
    if (!Jump) StoreNumberBool(GetVarRawF1(op), result);
    else if (result) SetComparisonJump(op.n1);
}

template<bool Jump>
inline void DispatchNumberComparison(const SVMOperation& op)
{
    if (op.argFlag & NUM_COMPARE_FLOAT)
        CompareNumbers<Jump>(op, GetVarRaw2(op)->_float, GetVarRaw3(op)->_float);
    else
        CompareNumbers<Jump>(op, GetVarRaw2(op)->_int, GetVarRaw3(op)->_int);
}

// 차원은 바깥 switch에서 확정한다. 개별 연산은 기존의 차원별 구현을 사용한다.
template<int Dimension>
inline void DispatchVector(const SVMOperation& op)
{
    switch (static_cast<VectorOp>(op.argFlag & NEOS_OP_SUB_MASK))
    {
    case VectorOp::Add: TypedVectorArithmetic<Dimension, VectorOp::Add>(op); break;
    case VectorOp::Sub: TypedVectorArithmetic<Dimension, VectorOp::Sub>(op); break;
    case VectorOp::Mul: TypedVectorArithmetic<Dimension, VectorOp::Mul>(op); break;
    case VectorOp::Div: TypedVectorArithmetic<Dimension, VectorOp::Div>(op); break;
    case VectorOp::Make: TypedVectorMake<Dimension>(op); break;
    case VectorOp::Get: TypedVectorGet(op); break;
    case VectorOp::Set: TypedVectorSet<Dimension>(op); break;
    default: SetError(RTE_UNKNOWN_OP); break;
    }
}
