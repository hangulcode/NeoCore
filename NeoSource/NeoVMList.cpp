#include <math.h>
#include <stdlib.h>
#include <thread>
#include <chrono>
#include <algorithm>

#include "NeoVMInternal.h"
#include "NeoVMWorker.h"
#include "NeoVMList.h"

namespace NeoScript
{

// 레코드는 길이와 해제할 필드가 고정이다. 네 칸을 넘을 때만 정확한 크기로 할당한다.
void ListInfo::InitRecord()
{
	assert(_layout.record && IsInlineBucket());
	const int count = static_cast<int>(_layout.record->fields.size());
	const int cells = _layout.record->cells;
	_plainRecord = _layout.record->owned.empty();
	if (cells > NEOS_LIST_INLINE_CAP)
	{
		EnsureMemoryHeadroom(sizeof(VarInfo) * cells);
		_Bucket = new VarInfo[cells];
	}
	_BucketCapa = _itemCount = count;
}

void ListInfo::Free()
{
	if (_layout.record)
	{
		for (int i : _layout.record->owned) _pVM->Var_Release(At(i));
	}
	else if (!PlainElements())
		for (int i = 0; i < _itemCount; ++i) _pVM->Var_Release(At(i));
	if (!IsInlineBucket())
	{
		delete[] _Bucket;
	}
	_Bucket = _inlineBucket;
	_BucketCapa = 0;
	_itemCount = 0;
}

void ListInfo::Resize(int size)
{
	if (size < 0) size = 0;
	if (FixedSize() && (_layout.record || _itemCount) && size != _itemCount)
		throw std::logic_error("cannot resize fixed storage");
	if (size != _itemCount)
		++_mutationVersion;
	if (PlainElements())
	{
		if (size < _itemCount) std::fill(DataAt(size), DataAt(_itemCount), VarInfo());
	}
	else if (size < _itemCount)
	{
		const auto policy = _layout.elementPolicy;
		for (int i = size; i < _itemCount; ++i)
		{
			_pVM->DetachGlobalChild(*this, DataAt(i), policy);
			_pVM->Var_Release(At(i));
		}
	}
	Reserve(size);
	_itemCount = size;
	_pVM->ForgetEmptyContainer(VAR_LIST, this);
}
bool ListInfo::ResizeFilled(int size, ValueRef fill)
{
	if (FixedSize() || !Accepts(_itemCount, fill.GetType())) return false;
	const int previous = _itemCount;
	if (size <= previous) { Resize(size); return true; }
	// 재할당으로 원소의 주소가 바뀔 수 있어 채울 값은 먼저 복사한다.
	BoundaryValue value(fill);
	Reserve(size);
	if (PlainElements())
	{
		if (IsWideVector(_layout.element))
		{
			VarInfo* target = DataAt(previous);
			for (int i = previous; i < size; ++i, target += 2) CopyWide(target, std::addressof(value));
		}
		else std::fill_n(_Bucket + previous, size - previous, static_cast<const VarInfo&>(value));
	}
	else
	{
		if (value.IsContainerType()) MarkContainerChild();
		for (int i = previous; i < size; ++i) Move_DestNoRelease(At(i), &value);
	}
	_itemCount = size;
	++_mutationVersion;
	return true;
}

void ListInfo::Reserve(int capa)
{
	if (capa < 0) capa = 0;

	if (_BucketCapa >= capa) return;
	if (FixedSize()) throw std::logic_error("cannot grow fixed storage");
	const size_t cells = static_cast<size_t>(capa) * Stride();
	EnsureMemoryHeadroom(sizeof(VarInfo) * cells);
	// 할당에 성공한 뒤에만 소유권을 넘긴다. 새 칸은 0 또는 null이다.
	std::unique_ptr<VarInfo[]> values(new VarInfo[cells]);
	std::copy_n(_Bucket, static_cast<size_t>(_itemCount) * Stride(), values.get());
	if (!IsInlineBucket())
	{
		delete[] _Bucket;
	}
	_Bucket = values.release();
	_BucketCapa = capa;
}
ValueRef ListInfo::GetValue(int idx)
{
	if (idx < 0 || idx >= _itemCount)
		return nullptr;
	return At(idx);
}


bool ListInfo::SetValue(int idx, ValueRef pValue)
{
	if (idx < 0 || idx >= _itemCount || !Accepts(idx, pValue.GetType()))
		return false;
	if (PlainElements())
	{
		CopyPlain(idx, pValue);
		return true;
	}
	ValueRef item = At(idx);
	const auto policy = _layout.record ? PolicyOfType(item.DeclaredType()) : _layout.elementPolicy;
	if (policy < StoragePolicy::Map) { _pVM->Move(item, pValue); return true; }
	if (pValue.IsContainerType()) MarkContainerChild();
	const unsigned field = GlobalField(item.Data());
	if (item->_int && item->_int != pValue->_int)
		_pVM->DetachGlobalChild(*this, item.Data(), policy, field);
	_pVM->Move(item, pValue);
	_pVM->ObserveStoredChild(*this, item.Data(), policy, field);
	return true;
}
bool ListInfo::Insert(int idx, ValueRef pValue)
{
	if (idx < 0 || idx > _itemCount)
		return false;
	if (idx == _itemCount)
		return InsertLast(pValue);

	if (!InsertLast(pValue)) return false;
	const int count = _itemCount - idx - 1;
	const int width = Stride();
	VarInfo tmp[2];
	std::copy_n(DataAt(_itemCount - 1), width, tmp);
	memmove(DataAt(idx + 1), DataAt(idx), sizeof(VarInfo) * width * count);
	std::copy_n(tmp, width, DataAt(idx));
	return true;
}
bool ListInfo::Remove(int idx)
{
	if (FixedSize()) return false;
	if (idx < 0 || idx >= _itemCount) return false;
	if (!PlainElements())
	{
		_pVM->DetachGlobalChild(*this, DataAt(idx), _layout.elementPolicy);
		_pVM->Var_Release(At(idx));
	}
	// Transfer ownership while closing the gap. The duplicate tail does not
	// own an extra reference and must be cleared without releasing it again.
	const int count = _itemCount - idx - 1;
	memmove(DataAt(idx), DataAt(idx + 1), sizeof(VarInfo) * Stride() * count);
	At(--_itemCount).ClearType();
	_pVM->ForgetEmptyContainer(VAR_LIST, this);
	++_mutationVersion;
	return true;
}

bool ListInfo::InsertLast(ValueRef pValue)
{
	if (FixedSize() || !Accepts(_itemCount, pValue.GetType())) return false;
	if (_itemCount == INT32_MAX)
		throw std::length_error("collection capacity exceeds limit");
	BoundaryValue saved;
	if (_itemCount >= _BucketCapa)
	{
		const int capacity = _BucketCapa == 0 ? 2 :
			_BucketCapa > INT32_MAX / 2 ? INT32_MAX : _BucketCapa * 2;
		// 원본이 이 목록의 원소이면 재할당 전에 값을 보관한다.
		saved = BoundaryValue(pValue);
		pValue = &saved;
		Reserve(capacity);
	}
	if (PlainElements()) CopyPlain(_itemCount++, pValue);
	else
	{
		if (pValue.IsContainerType()) MarkContainerChild();
		const auto item = At(_itemCount++);
		_pVM->Move(item, pValue);
		if (_layout.elementPolicy == StoragePolicy::List)
			_pVM->ObserveStoredChild(*this, item.Data(), _layout.elementPolicy);
	}
	++_mutationVersion;
	return true;
}
bool ListInfo::InsertLast(const std::string& str)
{
	if (FixedSize() || !Accepts(_itemCount, VAR_STRING)) return false;
	if (_itemCount == INT32_MAX)
		throw std::length_error("collection capacity exceeds limit");
	if (_itemCount >= _BucketCapa)
	{
		const int capacity = _BucketCapa == 0 ? 2 :
			_BucketCapa > INT32_MAX / 2 ? INT32_MAX : _BucketCapa * 2;
		Reserve(capacity);
	}
	_pVM->Var_SetStringA(At(_itemCount++), str);
	++_mutationVersion;
	return true;
}

};
