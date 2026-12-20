#pragma once

namespace NeoScript
{
class CNeoVMWorker;
class CNeoVM;

// 키와 값은 메타데이터 배열 밖의 VM 풀 객체다. 충돌 체인을 훑을 때는
// hash/next/data 포인터만 읽고, 실제 키 비교가 필요한 경우에만 MapData로 간다.
struct MapLayout
{
	VAR_TYPE key, value;
	MapLayout(VAR_TYPE k = VAR_NONE, VAR_TYPE v = VAR_NONE) : key(k), value(v) {}
	bool Fixed() const { return key != VAR_NONE && value != VAR_NONE; }
};
struct MapData
{
	VarInfo key;
	VarInfo value;
};
static_assert(sizeof(MapData) == 16 && offsetof(MapData, value) == 8, "Map payload layout");
// 숫자 맵의 크기를 유지하고 값이 두 슬롯인 맵만 추가 공간을 쓴다.
struct WideMapData : MapData
{
	VarInfo upper;
};
static_assert(sizeof(WideMapData) == 24, "Wide map payload layout");
struct TaggedMapData : WideMapData
{
	VAR_TYPE keyTag = VAR_NONE;
	VAR_TYPE valueTag = VAR_NONE;
};

struct MapNode
{
	u32		hash;
	int		next; // 같은 연속 노드 배열 안의 다음 슬롯. -1=끝, -2=빈 슬롯
	MapData*	data;
};

static const int MAP_NODE_END = -1;
static const int MAP_NODE_EMPTY = -2;

inline bool IsMapNodeUsed(const MapNode& node)
{
	return node.next != MAP_NODE_EMPTY;
}

struct MapSortInfo
{
	CNeoVMWorker*	_pN;
	int				_compareFunction;
};

struct AllocBase
{
	int _refCount;
};

struct MapInfo : AllocBase
{
	// Lua식 hash part: 주 버킷 자체가 연속 MapNode 배열의 슬롯이다.
	// 버킷당 체인 헤드 포인터를 따로 두지 않고 충돌은 next 인덱스로 연결한다.
	MapNode*	_Bucket;

	CNeoVM*	_pVM;
	int	_HashBase;
	int _BucketCapa;
	// Former _TableID slot (never used): next collision-node candidate. It moves
	// only downward; -1 means exhausted. Reusing the slot preserves MapInfo's
	// hot-member layout.
	int	_lastFree;
	int _itemCount;
	u32 _mutationVersion;
	MapLayout _layout;

	VAR_TYPE KeyType(const MapData* data) const
	{
		return _layout.Fixed() ? _layout.key : static_cast<const TaggedMapData*>(data)->keyTag;
	}
	ValueRef Key(MapData* data) const
	{
		if (_layout.Fixed()) return ValueRef(&data->key, _layout.key);
		return ValueRef::Tagged(&data->key, &static_cast<TaggedMapData*>(data)->keyTag);
	}
	ValueRef Value(MapData* data) const
	{
		if (_layout.Fixed()) return ValueRef(&data->value, _layout.value);
		return ValueRef::Tagged(&data->value, &static_cast<TaggedMapData*>(data)->valueTag);
	}
	ValueRef ValueSlot(VarInfo* payload) const
	{
		return Value(reinterpret_cast<MapData*>(reinterpret_cast<char*>(payload) - offsetof(MapData, value)));
	}

	// 살아있는 객체 추적용 intrusive 이중연결 리스트 (std::map 레지스트리 대체)
	MapInfo* _liveNext;
	MapInfo* _livePrev;

	void Free();
	void Clear();

	void Reserve(int sz);
	ValueRef Insert(ValueRef pKey);
	bool Insert(const std::string& pKey, ValueRef pValue);
	bool Insert(const std::string& pKey, NS_FLOAT value);
	bool Insert(ValueRef pKey, ValueRef pValue);
	void Insert(ValueRef pKey, NS_INT v);
	void Insert(NS_INT Key, ValueRef pValue);
	void Insert(NS_INT Key, NS_INT v);
	void Remove(ValueRef pKey);
	ValueRef Find(ValueRef pKey);
	ValueRef Find(const std::string& key);
	ValueRef FindString(StringInfo* pKeyStr); // 문자열 키 전용 fast path (NeoVMInternal.h 에 인라인 정의)
	// 정규화된(인터닝된) 키 전용. 뷰 없이 값 노드 포인터를 돌려주고 없으면 nullptr다(NeoVMInternal.h 에 인라인 정의).
	VarInfo* FindInternedString(StringInfo* pKeyStr);
	ValueRef FindInt(NS_INT key);                // 정수 키 전용 fast path (NeoVMInternal.h 에 인라인 정의)

	CollectionIterator FirstNode();
	bool NextNode(CollectionIterator&);

	bool ToListKeys(std::vector<ValueRef>& lst);
	bool ToListValues(std::vector<ValueRef>& lst);
	inline int		GetCount() { return _itemCount; }
	// 비워지기 전까지 컨테이너 자식이 있을 수 있다.
	NEOS_FORCEINLINE void MarkContainerChild() { _cycleState._mayContainContainerChild = true; }

	// 파괴 재진입 방지와 순환 후보 intrusive FIFO 링크. 구조체 끝에 둬 hot field
	// 배치를 건드리지 않는다.
	CycleState<MapInfo> _cycleState;

private:
	friend class CNeoVM;
	void ClearNode(MapNode& node);
	MapData* AllocNodeData();
	void FreeNodeData(MapData* data);
	template<bool Tagged> void Recycle(MapData* data, bool ownKey, bool ownValue);
	template<bool Tagged, bool OwnKey, bool OwnValue> void ReleaseEntries(bool clear);
	void ReleaseEntries(bool clear);
	int FindNodeIndex(ValueRef pKey, u32 hash, int* pPrevious = nullptr) const;
	int FindFreeNodeIndex();
	int InsertNewNode(u32 hash);
	bool ReMap(int minCapacity = 0);
};

};
