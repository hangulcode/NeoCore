#pragma once

namespace NeoScript
{
class CNeoVM;
class CNeoVMWorker;

// 같은 수명 관리 규칙을 쓰지만 일반 목록만 길이를 바꿀 수 있다.
enum class ListRole : u8 { Unbound, Sequence, Record, Cell };
// 구조체마다 한 번 만들고 원본 프로그램을 벗어난 값도 배치표를 보유한다.
struct RecordLayout
{
	std::vector<VAR_TYPE> fields;
	std::vector<int> offsets;
	int cells = 0;
	// 논리 필드 수를 넘는 슬롯 수가 곧 두 슬롯짜리 벡터 수다.
	int SingleSlots() const
	{
		const int count = static_cast<int>(fields.size());
		return count - (cells - count);
	}
	std::vector<int> owned;
	std::vector<int> cycleFields;
};
struct ListLayout
{
	ListRole role;
	VAR_TYPE element;
	// 논리 인덱스와 슬롯 번호가 같은지 배치를 만들 때 한 번만 결정한다.
	bool direct;
	bool acyclic = false; // 타입 전체가 순환을 만들 수 없다고 증명된 경우에만 설정한다.
	StoragePolicy elementPolicy; // 구조체는 실행 중 선택한 필드의 정책을 사용한다.
	int rowSlots = 0;
	std::shared_ptr<const RecordLayout> record;
	ListLayout(ListRole r = ListRole::Unbound, VAR_TYPE t = VAR_NONE)
		: role(r), element(t), direct(t != VAR_NONE && !IsWideVector(t)), elementPolicy(PolicyOfType(t)) {}
	explicit ListLayout(std::shared_ptr<const RecordLayout> fields)
		: role(ListRole::Record), element(VAR_NONE), direct(fields->offsets.empty()),
		  elementPolicy(StoragePolicy::Boxed), rowSlots(fields->SingleSlots()), record(std::move(fields)) {}
};

// 작은 리스트 인라인 버킷(SBO): 원소 수가 이 값 이하면 힙 할당 없이 struct 내부에 담는다.
// 게임 벡터 리터럴 [x,y,z](3), [u,v](2), 쿼터니언 [qw,qx,qy,qz](4) 를 모두 커버.
#define NEOS_LIST_INLINE_CAP 4

struct ListInfo : CycleAllocBase
{
	VarInfo* _Bucket;

	CNeoVM*	_pVM;


	int _itemCount;
	u32 _mutationVersion;
	ListLayout _layout;
	bool IsCell() const { return _layout.role == ListRole::Cell; }
	bool FixedSize() const { return IsCell() || _layout.role == ListRole::Record; }
	// 가변 길이 목록의 폭이다. 구조체는 InitRecord에서 전체 슬롯 수를 사용한다.
	int Stride() const { return _layout.direct ? 1 : 2; }
	// 저장소의 물리 위치를 사용하므로 벡터가 앞에 있어도 읽기와 쓰기가 같은 필드를 가리킨다.
	unsigned GlobalField(const VarInfo* slot) const
	{
		if (!_layout.record) return 0;
		const auto offset = slot - _Bucket;
		return offset >= 0 && offset < CycleFlags::MaxField ? static_cast<unsigned>(offset + 1) : 0;
	}
	VarInfo* DataAt(int i) const
	{
		if (_layout.direct) return _Bucket + i;
		return _Bucket + (_layout.record ? static_cast<size_t>(_layout.record->offsets[i]) :
			static_cast<size_t>(i) * 2);
	}
	ValueRef At(int i) const
	{
		if (_layout.record) return ValueRef(DataAt(i), _layout.record->fields[i]);
		return ValueRef(DataAt(i), _layout.element);
	}
	bool Accepts(int i, VAR_TYPE type) const
	{
		return ValueRef::AcceptsStorage(_layout.record ? _layout.record->fields[i] : _layout.element, type);
	}
	// 원소 해제 여부와 복사 폭은 별개다. 벡터는 소유 참조 없이 한 칸 또는 두 칸을 차지한다.
	bool PlainElements() const { return (_layout.element <= VAR_BOOL || IsVectorType(_layout.element)); }
	void CopyPlain(int i, ValueRef value)
	{
		assert(PlainElements() && value.GetType() == _layout.element);
		if (IsWideVector(_layout.element)) CopyWide(DataAt(i), value.Data());
		else _Bucket[i] = *value.Data();
	}

	int _BucketCapa;
	// 분할 해제가 배치표를 놓은 뒤에도 반환 시점까지 분류를 유지한다.
	bool _plainRecord = false;

	// 살아있는 객체 추적용 intrusive 이중연결 리스트 (std::map 레지스트리 대체)
	ListInfo* _liveNext;
	ListInfo* _livePrev;

	// SBO 인라인 버킷. 작은 리스트는 _Bucket 이 여기를 가리킨다(_Bucket == _inlineBucket).
	VarInfo _inlineBucket[NEOS_LIST_INLINE_CAP];

	NEOS_FORCEINLINE bool IsInlineBucket() { return _Bucket == _inlineBucket; }
	NEOS_FORCEINLINE void InitInlineBucket()
	{
		_Bucket = _inlineBucket;
		_BucketCapa = NEOS_LIST_INLINE_CAP / Stride();
		_itemCount = 0;
		for (int i = 0; i < NEOS_LIST_INLINE_CAP; i++)
		{
			_inlineBucket[i]._int = 0;
		}
	}

	void InitRecord();
	void Free();
	void Resize(int size);
	bool ResizeFilled(int size, ValueRef fill);
	void Reserve(int capa);


//	CollectionIterator FirstNode();
//	bool NextNode(CollectionIterator&);

	inline int		GetCount() { return _itemCount; }
	// 비워지기 전까지 컨테이너 자식이 있을 수 있다.
	NEOS_FORCEINLINE void MarkContainerChild() { _cycleState._mayContainContainerChild = true; }
	ValueRef GetValue(int idx);
	bool SetValue(int idx, ValueRef pValue);

	bool Insert(int idx, ValueRef pValue);
	bool Remove(int idx);
	bool InsertLast(ValueRef pValue);
	bool InsertLast(const std::string& str);


	// 파괴 재진입 방지와 순환 후보 intrusive FIFO 링크.
	CycleState<ListInfo> _cycleState;
private:
};

};
