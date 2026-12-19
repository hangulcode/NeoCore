#pragma once

namespace NeoScript
{

// Set의 키도 메타데이터 배열 밖의 VM 풀 객체다. hash/next/data만으로
// 충돌 체인을 훑고, 실제 키 비교가 필요한 경우에만 SetData로 간다.
struct SetData
{
	VarInfo key;
};
static_assert(sizeof(SetData) == 8, "Set payload layout");
struct TaggedSetData : SetData
{
	VAR_TYPE keyTag = VAR_NONE;
};

struct SetNode
{
	u32		hash;
	int		next; // index in the contiguous node array; -1=end, -2=empty
	SetData*	data;
};

static const int SET_NODE_END = -1;
static const int SET_NODE_EMPTY = -2;

inline bool IsSetNodeUsed(const SetNode& node)
{
	return node.next != SET_NODE_EMPTY;
}

struct SetSortInfo
{
	CNeoVMWorker*	_pN;
	int				_compareFunction;
};

class CNeoVM;
class CNeoVMWorker;
struct SetInfo : AllocBase
{
	// Lua-style hash part: each primary bucket is a slot in this node array.
	SetNode*	_Bucket;

	CNeoVM*	_pVM;

	int	_HashBase;
	int _BucketCapa;

	// Former _SetID slot (never used): descending free-slot cursor.
	int	_lastFree;
	int _itemCount;
	u32 _mutationVersion;
	VAR_TYPE _element;
	bool _inferElement;
	ValueRef Key(SetData* data) const
	{
		if (_element != VAR_NONE) return ValueRef(&data->key, _element);
		return ValueRef::Tagged(&data->key, &static_cast<TaggedSetData*>(data)->keyTag);
	}

	// 살아있는 객체 추적용 intrusive 이중연결 리스트 (std::map 레지스트리 대체)
	SetInfo* _liveNext;
	SetInfo* _livePrev;

	void Free();
	void Clear();

	void Reserve(int sz);
	bool Insert(ValueRef pKey);
	void Insert(std::string& pKey);
	void Insert(NS_INT Key);
	void Remove(ValueRef pKey);

	bool Find(ValueRef pKey);
	bool Find(std::string& key);

	CollectionIterator FirstNode();
	bool NextNode(CollectionIterator&);

	bool ToList(std::vector<ValueRef>& lst);
	inline int		GetCount() { return _itemCount; }
	// 비워지기 전까지 컨테이너 자식이 있을 수 있다.
	NEOS_FORCEINLINE void MarkContainerChild() { _cycleState._mayContainContainerChild = true; }

	// 파괴 재진입 방지와 순환 후보 intrusive FIFO 링크.
	CycleState<SetInfo> _cycleState;

private:
	friend class CNeoVM;
	void ClearNode(SetNode& node);
	SetData* AllocNodeData();
	void FreeNodeData(SetData* data);
	template<bool Tagged> void Recycle(SetData* data, bool ownKey);
	template<bool Tagged, bool OwnKey> void ReleaseEntries(bool clear);
	void ReleaseEntries(bool clear);
	int FindNodeIndex(ValueRef pKey, u32 hash, int* pPrevious = nullptr) const;
	int FindFreeNodeIndex();
	int InsertNewNode(u32 hash);
	bool ReMap(int minCapacity = 0);
};

};
