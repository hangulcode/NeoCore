#pragma once

#include <new>
#include <stdexcept>

namespace NeoScript
{
extern u32 GetHashCode(const std::string& str);

// 연속 키의 가까운 배치를 유지하면서 정렬된 ID와 압축 좌표를 섞는다.
// 상위 워드에 홀수를 곱해 행을 2의 거듭제곱 버킷에 분산하고,
// 같은 행에는 고정 XOR를 적용해 연속된 하위 워드의 지역성을 보존한다.
NEOS_FORCEINLINE u32 HashIntegerKey(NS_INT key)
{
	const u32 h = static_cast<u32>(key);
	return h ^ ((h >> 16) * 0x9e3779b9U) ^ (u32)((NS_UINT)key >> 32) * 0x85ebca6bU;
}

constexpr int MAX_HASH_CAPACITY = 1 << 30;
constexpr int MAX_HASH_ITEMS = (MAX_HASH_CAPACITY / 4) * 3;

inline int GrowHashCapacity(int current)
{
	if (current <= 0) return 2;
	if (current > MAX_HASH_CAPACITY / 2)
		throw std::length_error("collection capacity exceeds limit");
	return current * 2;
}

inline int HashCapacityForItems(int count)
{
	if (count > MAX_HASH_ITEMS)
		throw std::length_error("collection capacity exceeds limit");
	int capacity = 2;
	while (static_cast<long long>(capacity) * 3 < static_cast<long long>(count) * 4)
		capacity = GrowHashCapacity(capacity);
	return capacity;
}

// 작은 표는 반복해서 비우고 채울 때 버킷을 재사용한다. 삭제가 끝난 뒤 사용률이 1/8 이하일 때만
// 남은 수의 두 배 이상인 2의 거듭제곱으로 줄인다. 다시 늘리는 기준(3/4)과 간격을 둔다.
constexpr int HASH_REUSE_CAPACITY = 32;
inline int HashCapacityAfterRemoval(int capacity, int remaining)
{
	if (capacity <= HASH_REUSE_CAPACITY || remaining > capacity / 8) return capacity;
	if (remaining == 0) return 0;
	int target = HASH_REUSE_CAPACITY;
	while (target < remaining * 2) target *= 2;
	return target;
}

template<typename Node>
inline Node* AllocateHashBuckets(int oldCapacity, int newCapacity)
{
	// 축소는 이미 성공한 삭제의 후처리다. 추가 메모리가 없으면 기존 표를 그대로 사용한다.
	if (newCapacity < oldCapacity) return new (std::nothrow) Node[newCapacity];
	EnsureMemoryHeadroom(sizeof(Node) * (size_t)newCapacity);
	return new Node[newCapacity];
}

struct AllocBase
{
	int _refCount;
};

// 직접 가리키는 전역 슬롯의 수만 센다. 참조 수에 이미 포함된 소유권이므로
// 이 값 자체는 수명을 늘리지 않는다. 문자열이나 숫자 배열에는 필요 없다.
struct CycleAllocBase : AllocBase
{
	int _globalOwners = 0;
	// 전역에서 읽거나 필드 대입으로 확인한 경로만 표시한다. 부모 주소나 추가 참조를 보관하지 않는다.
	std::uint32_t _globalPathSlot = 0;

	void ResetGlobalOwners()
	{
		_globalOwners = 0;
		_globalPathSlot = 0;
	}
};

// 참조 수 뒤와 플래그 뒤에 두 위치를 나누어 두면 64비트의 기존 정렬 공간에 들어간다.
// 바이트 위치는 버퍼 주소가 아니며 문자열을 바꾸거나 풀에서 재사용할 때 함께 초기화한다.
struct VMString : AllocBase
{
	int _cursorIndex;
	std::string _str;
	int _StringLen;

	// _hash 는 FNV-1a 누적 뒤 avalanche까지 끝난 문자열 내용 해시다.
	// Map/Set/인터너가 같은 해시를 공유한다.
	mutable u32	_hash;
	// 일반 문자열은 생성 비용을 줄이기 위해 인터닝하지 않는다. 프로그램 상수와
	// Map/Set 키만 정규 문자열이며, 이 플래그가 포인터 비교의 전제다.
	bool		_interned;
	bool		_validUtf8;
	int			_cursorByte;

	NEOS_FORCEINLINE u32 GetHash() const
	{
		if (_hash != 0) return _hash;
		_hash = GetHashCode(_str);
		return _hash;
	}
};

};
