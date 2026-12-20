#include <math.h>
#include <stdlib.h>
#include <thread>
#include <chrono>
#include <algorithm>

#include "NeoVMInternal.h"
#include "NeoVMWorker.h"
#include "NeoVMMap.h"

namespace NeoScript
{

extern u32 GetHashCode(const std::string& str);
extern u32 GetHashCode(u8 *buffer, int len);
extern u32 GetHashCode(ValueRef p);

static u32 GetMapKeyHash(ValueRef pKey)
{
	return pKey.GetType() == VAR_STRING ? pKey->_str->GetHash() : GetHashCode(pKey);
}

static ValueRef NormalizeMapStringKey(CNeoVM* vm, ValueRef pKey, BoundaryValue& normalized, bool forInsert)
{
	if (pKey.GetType() != VAR_STRING || pKey->_str->_interned)
		return pKey;

	StringInfo* canonical = forInsert
		? vm->StringIntern(pKey->_str->_str)
		: vm->StringFind(pKey->_str);
	if (canonical == nullptr)
		return nullptr;

	normalized = *pKey;
	normalized._str = canonical;
	return &normalized;
}

void MapInfo::ClearNode(MapNode& node)
{
	node.hash = 0;
	node.next = MAP_NODE_EMPTY;
	node.data = nullptr;
}

MapData* MapInfo::AllocNodeData()
{
	// 선언이 없는 호스트 값과 독립 이미지에만 원소별 태그가 필요하다.
	if (!_layout.Fixed()) return new (_pVM->m_sPool_TaggedMapData.Receive()) TaggedMapData;
	if (IsWideVector(_layout.value)) return new (_pVM->m_sPool_WideMapData.Receive()) WideMapData;
	return new (_pVM->m_sPool_TableData.Receive()) MapData;
}

void MapInfo::Clear()
{
	if (_itemCount == 0) return;
	++_mutationVersion;
	_itemCount = 0;
	_lastFree = _BucketCapa - 1;
	ReleaseEntries(true);
	_pVM->ForgetEmptyContainer(VAR_MAP, this);
}

template<bool Tagged>
NEOS_FORCEINLINE void MapInfo::Recycle(MapData* data, bool ownKey, bool ownValue)
{
	if (Tagged)
	{
		auto* tagged = static_cast<TaggedMapData*>(data);
		_pVM->Var_Release(ValueRef::Tagged(&data->key, &tagged->keyTag));
		_pVM->Var_Release(ValueRef::Tagged(&data->value, &tagged->valueTag));
		_pVM->m_sPool_TaggedMapData.Confer(tagged);
		return;
	}
	if (ownKey) _pVM->Var_Release(ValueRef(&data->key, _layout.key));
	if (ownValue) _pVM->Var_Release(ValueRef(&data->value, _layout.value));
	if (IsWideVector(_layout.value)) _pVM->m_sPool_WideMapData.Confer(static_cast<WideMapData*>(data));
	else _pVM->m_sPool_TableData.Confer(data);
}

void MapInfo::FreeNodeData(MapData* data)
{
	if (!data) return;
	if (_layout.Fixed()) Recycle<false>(data, PolicyOwns(PolicyOfType(_layout.key)), PolicyOwns(PolicyOfType(_layout.value)));
	else Recycle<true>(data, true, true);
}

// 일괄 해제는 소유 정책을 버킷 순회 전에 결정한다. 숫자 슬롯은 풀에 바로 돌려준다.
template<bool Tagged, bool OwnKey, bool OwnValue>
void MapInfo::ReleaseEntries(bool clear)
{
	for (int i = 0; i < _BucketCapa; ++i)
	{
		auto* data = _Bucket[i].data;
		if (!data) continue;
		// 재사용할 버킷은 순환 참조를 끊기 전에 분리한다.
		if (clear) ClearNode(_Bucket[i]);
		Recycle<Tagged>(data, OwnKey, OwnValue);
	}
}

void MapInfo::ReleaseEntries(bool clear)
{
	if (!_layout.Fixed()) return ReleaseEntries<true, true, true>(clear);
	if (PolicyOwns(PolicyOfType(_layout.key)))
	{
		if (PolicyOwns(PolicyOfType(_layout.value))) ReleaseEntries<false, true, true>(clear);
		else ReleaseEntries<false, true, false>(clear);
	}
	else if (PolicyOwns(PolicyOfType(_layout.value))) ReleaseEntries<false, false, true>(clear);
	else ReleaseEntries<false, false, false>(clear);
}

static bool MapKeyEquals(const MapInfo& owner, MapNode& node, ValueRef pKey, u32 hash)
{
	MapData* data = node.data;
	if (node.hash != hash || data == nullptr || owner.KeyType(data) != pKey.GetType())
		return false;

	switch (pKey.GetType())
	{
	case VAR_INT:       return data->key._int == pKey->_int;
	case VAR_FLOAT:     return data->key._float == pKey->_float;
	case VAR_BOOL:      return data->key._bl == pKey->_bl;
	case VAR_NONE:      return true;
	case VAR_VEC:       return VectorValuesEqual(owner.Key(data), pKey);
	case VAR_STRING:
		return data->key._str == pKey->_str;
	case VAR_VEC3:
	case VAR_VEC4:       return VectorValuesEqual(owner.Key(data), pKey);
	default:           return ReferenceEquals(owner.Key(data), pKey);
	}
}

int MapInfo::FindNodeIndex(ValueRef pKey, u32 hash, int* pPrevious) const
{
	if (pPrevious) *pPrevious = MAP_NODE_END;
	if (_BucketCapa <= 0)
		return MAP_NODE_END;

	const int main = (int)(hash & _HashBase);
	if (_layout.Fixed())
	{
		if (_layout.key == VAR_INT)
			return pKey.GetType() == VAR_INT ? FindFixedKeyIndex(_Bucket, main, pKey->_int, pPrevious) : MAP_NODE_END;
		if (_layout.key == VAR_STRING)
			return pKey.GetType() == VAR_STRING ? FindFixedKeyIndex(_Bucket, main, pKey->_str, pPrevious) : MAP_NODE_END;
	}
	if (!IsMapNodeUsed(_Bucket[main]))
		return MAP_NODE_END;

	int previous = MAP_NODE_END;
	for (int index = main; index != MAP_NODE_END; index = _Bucket[index].next)
	{
		if (MapKeyEquals(*this, _Bucket[index], pKey, hash))
		{
			if (pPrevious) *pPrevious = previous;
			return index;
		}
		previous = index;
	}
	return MAP_NODE_END;
}

int MapInfo::FindFreeNodeIndex()
{
	// A slot is examined at most once between rehashes. Direct placements can
	// occupy slots above this cursor; they are skipped once when reached.
	while (_lastFree >= 0)
	{
		const int index = _lastFree--;
		if (!IsMapNodeUsed(_Bucket[index]))
			return index;
	}
	return MAP_NODE_END;
}

// A primary slot always remains the head for its own collision chain.
// If it holds a displaced node, move that node to a free slot first.
// This is the essential chained-scatter/Brent invariant used by Lua tables.
int MapInfo::InsertNewNode(u32 hash)
{
	const int main = (int)(hash & _HashBase);
	if (!IsMapNodeUsed(_Bucket[main]))
	{
		_Bucket[main].next = MAP_NODE_END;
		return main;
	}

	const int freeIndex = FindFreeNodeIndex();
	if (freeIndex == MAP_NODE_END)
		return MAP_NODE_END;

	const int occupiedMain = (int)(_Bucket[main].hash & _HashBase);
	if (occupiedMain != main)
	{
		// The resident node belongs to another chain. Preserve that chain by
		// relinking its predecessor, then use the freed primary slot.
		int previous = occupiedMain;
		while (_Bucket[previous].next != main)
			previous = _Bucket[previous].next;

		_Bucket[freeIndex] = _Bucket[main];
		_Bucket[previous].next = freeIndex;
		ClearNode(_Bucket[main]);
		_Bucket[main].next = MAP_NODE_END;
		return main;
	}

	// This is the primary chain; link the new node immediately after its head.
	_Bucket[freeIndex].next = _Bucket[main].next;
	_Bucket[main].next = freeIndex;
	return freeIndex;
}

bool MapInfo::ReMap(int minCapacity)
{
	int newCapacity = _BucketCapa > 0 ? _BucketCapa : 2;
	if (minCapacity <= 0)
		minCapacity = GrowHashCapacity(newCapacity);
	while (newCapacity < minCapacity)
		newCapacity = GrowHashCapacity(newCapacity);

	MapNode* oldBucket = _Bucket;
	const int oldCapacity = _BucketCapa;
	const int oldHashBase = _HashBase;
	const int oldLastFree = _lastFree;

	_Bucket = new MapNode[newCapacity];
	_BucketCapa = newCapacity;
	_HashBase = newCapacity - 1;
	_lastFree = newCapacity - 1;
	for (int i = 0; i < newCapacity; ++i)
		ClearNode(_Bucket[i]);

	for (int i = 0; i < oldCapacity; ++i)
	{
		if (!IsMapNodeUsed(oldBucket[i]))
			continue;

		const int target = InsertNewNode(oldBucket[i].hash);
		if (target == MAP_NODE_END)
		{
			// A failed transfer must be transactional: dropping this node would
			// lose its key/value while leaving _itemCount and refcounts stale.
			delete[] _Bucket;
			_Bucket = oldBucket;
			_BucketCapa = oldCapacity;
			_HashBase = oldHashBase;
			_lastFree = oldLastFree;
			return false;
		}
		const int next = _Bucket[target].next;
		_Bucket[target].data = oldBucket[i].data;
		_Bucket[target].hash = oldBucket[i].hash;
		_Bucket[target].next = next;
	}

	delete[] oldBucket;

	// 노드가 연속 배열로 옮겨가면서 CollectionIterator 가 배열 내부 생 포인터를 들게 됐다.
	// 재할당으로 옛 배열이 사라지므로 순회 중 여기 오면 그 포인터는 dangling 이다.
	// 버전을 올려 foreach 가 다음 스텝에서 "순회 중 변경" 으로 막게 한다
	// (Insert/Remove 와 동일한 계약). 올리지 않으면 해제된 주소로 포인터 산술을 한다.
	++_mutationVersion;
	return true;
}

CollectionIterator MapInfo::FirstNode()
{
	CollectionIterator r;
	for (int i = 0; i < _BucketCapa; ++i)
	{
		if (IsMapNodeUsed(_Bucket[i]))
		{
			r._pTableNode = &_Bucket[i];
			return r;
		}
	}
	r._pTableNode = nullptr;
	return r;
}

bool MapInfo::NextNode(CollectionIterator& r)
{
	if (r._pTableNode == nullptr || _BucketCapa <= 0)
		return false;

	const ptrdiff_t current = r._pTableNode - _Bucket;
	for (int i = (int)current + 1; i < _BucketCapa; ++i)
	{
		if (IsMapNodeUsed(_Bucket[i]))
		{
			r._pTableNode = &_Bucket[i];
			return true;
		}
	}
	r._pTableNode = nullptr;
	return false;
}

void MapInfo::Free()
{
	if (_itemCount) ReleaseEntries(false);
	delete[] _Bucket;
	_Bucket = nullptr;
	_BucketCapa = _HashBase = 0;
	_lastFree = -1;
	_itemCount = 0;
}

void MapInfo::Reserve(int sz)
{
	if (sz < 0) sz = 0;
	const int minCapacity = HashCapacityForItems(sz);
	// Keep the same maximum load as Insert. Nodes live directly in this array,
	// so a full table makes collision-chain lookup depend on key placement.
	if (minCapacity > _BucketCapa)
		ReMap(minCapacity);
}

ValueRef MapInfo::Insert(ValueRef pKey)
{
	if (pKey.GetType() == VAR_NONE || (_layout.Fixed() && _layout.key != pKey.GetType())) return nullptr;
	if (pKey.IsContainerType())
		MarkContainerChild();

	BoundaryValue normalizedKey;
	PendingInternedKey pendingKey(_pVM, normalizedKey);
	pKey = NormalizeMapStringKey(_pVM, pKey, normalizedKey, true);
	if (pKey == nullptr)
		return nullptr;

	u32 hash = GetMapKeyHash(pKey);
	const int found = FindNodeIndex(pKey, hash);
	if (found != MAP_NODE_END)
		return Value(_Bucket[found].data);

	if (_BucketCapa == 0
		|| (long long)(_itemCount + 1) * 4 > (long long)_BucketCapa * 3)
	{
		if (!ReMap(GrowHashCapacity(_BucketCapa)))
			return nullptr;
	}

	// 실패할 수 있는 할당을 마친 뒤에만 충돌 체인을 수정한다.
	auto discard = [this](MapData* p) { FreeNodeData(p); };
	std::unique_ptr<MapData, decltype(discard)> pending(AllocNodeData(), discard);
	int index = InsertNewNode(hash);
	if (index == MAP_NODE_END)
	{
		// _lastFree does not move back after removals. Rebuild at the same
		// capacity to recover those holes; grow only when the table is full.
		const int minCapacity = _itemCount + 1 >= _BucketCapa
			? GrowHashCapacity(_BucketCapa)
			: _BucketCapa;
		if (!ReMap(minCapacity))
			return nullptr;
		index = InsertNewNode(hash);
	}
	if (index == MAP_NODE_END)
		return nullptr;

	MapNode& node = _Bucket[index];
	node.data = pending.release();
	Move_DestNoRelease(Key(node.data), pKey);
	node.hash = hash;
	++_itemCount;
	++_mutationVersion;
	return Value(node.data);
}

bool MapInfo::Insert(const std::string& key, ValueRef value)
{
	if ((_layout.Fixed() && _layout.key != VAR_STRING) || !ValueRef::AcceptsStorage(_layout.value, value.GetType()))
		return false;
	BoundaryValue var(VAR_STRING);
	var._str = _pVM->StringIntern(key);
	PendingInternedKey pending(_pVM, var);
	return Insert(&var, value);
}

bool MapInfo::Insert(const std::string& key, NS_FLOAT value)
{
	BoundaryValue item(VAR_FLOAT);
	item._float = value;
	return Insert(key, &item);
}

bool MapInfo::Insert(ValueRef pKey, ValueRef pValue)
{
	if (!ValueRef::AcceptsStorage(_layout.value, pValue.GetType())) return false;
	ValueRef dest = Insert(pKey);
	if (!dest) return false;
	if (pValue.IsContainerType()) MarkContainerChild();
	_pVM->Move(dest, pValue);
	return true;
}

void MapInfo::Insert(ValueRef pKey, NS_INT v)
{
	BoundaryValue item(v);
	Insert(pKey, &item);
}

void MapInfo::Insert(NS_INT Key, ValueRef pValue)
{
	BoundaryValue var;
	var.SetType(VAR_INT);
	var._int = Key;
	Insert(&var, pValue);
}

void MapInfo::Insert(NS_INT Key, NS_INT v)
{
	BoundaryValue var;
	var.SetType(VAR_INT);
	var._int = Key;
	Insert(&var, v);
}

void MapInfo::Remove(ValueRef pKey)
{
	if (_BucketCapa <= 0)
		return;
	BoundaryValue normalizedKey;
	pKey = NormalizeMapStringKey(_pVM, pKey, normalizedKey, false);
	if (pKey == nullptr)
		return;

	const u32 hash = GetMapKeyHash(pKey);
	int previous = MAP_NODE_END;
	const int index = FindNodeIndex(pKey, hash, &previous);
	if (index == MAP_NODE_END)
		return;

	MapNode& node = _Bucket[index];
	MapData* removedData = node.data;

	if (previous != MAP_NODE_END)
	{
		_Bucket[previous].next = node.next;
		ClearNode(node);
	}
	else if (node.next == MAP_NODE_END)
	{
		ClearNode(node);
	}
	else
	{
		// Move the next node into the head slot to retain the primary-slot invariant.
		const int next = node.next;
		const MapNode moved = _Bucket[next];
		node = moved;
		ClearNode(_Bucket[next]);
	}
	FreeNodeData(removedData);

	--_itemCount;
	_pVM->ForgetEmptyContainer(VAR_MAP, this);
	++_mutationVersion;
}

ValueRef MapInfo::Find(ValueRef pKey)
{
	if (pKey.GetType() == VAR_STRING)
		return FindString(pKey->_str);

	const int index = FindNodeIndex(pKey, GetMapKeyHash(pKey));
	return index == MAP_NODE_END ? nullptr : Value(_Bucket[index].data);
}

ValueRef MapInfo::Find(const std::string& key)
{
	StringInfo* pKey = _pVM->StringFind(key);
	return pKey ? FindString(pKey) : nullptr;
}

bool MapInfo::ToListKeys(std::vector<ValueRef>& lst)
{
	lst.resize(_itemCount);
	int cnt = 0;
	for (int i = 0; i < _BucketCapa; ++i)
	{
		if (IsMapNodeUsed(_Bucket[i]))
			lst[cnt++] = Key(_Bucket[i].data);
	}
	return cnt == _itemCount;
}

bool MapInfo::ToListValues(std::vector<ValueRef>& lst)
{
	lst.resize(_itemCount);
	int cnt = 0;
	for (int i = 0; i < _BucketCapa; ++i)
	{
		if (IsMapNodeUsed(_Bucket[i]))
			lst[cnt++] = Value(_Bucket[i].data);
	}
	return cnt == _itemCount;
}


};
