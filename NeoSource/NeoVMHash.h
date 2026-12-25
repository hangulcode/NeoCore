#pragma once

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

struct AllocBase
{
	int _refCount;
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


template <typename T>
class SimpleVector
{
	T* _buffer = nullptr;
	int _cnt = 0;
	int _capa = 0;
public:
	SimpleVector()
	{
//		Alloc(2);
	}
	~SimpleVector()
	{
		if(_buffer)
			delete [] _buffer;
		_buffer = nullptr;
		_capa = 0;
		_cnt = 0;
	}
	void Alloc(int size)
	{
		if(size <= _capa) return;

		T* p = new T[size];
		for(int i = 0; i < _capa; i++)
			p[i] = _buffer[i];
		if(_buffer)
			delete[] _buffer;

		_buffer = p;
		_capa = size;
	}
	NEOS_FORCEINLINE int calc_capa(int cnt)
	{
		int new_capa = _capa;
		if(new_capa <= 0) new_capa = 1;

		while (cnt > new_capa)
		{
			if (new_capa >= 128)
				new_capa = new_capa + 128;
			else
				new_capa = new_capa << 1; // * 2
		}
		return new_capa;
	}
	NEOS_FORCEINLINE T& push_back()
	{
		if (_cnt >= _capa)
		{
			if (_capa >= 128)
				Alloc(_capa + 128);
			else
				Alloc(_capa > 0 ? (_capa << 1) : 1); // * 2
		}
		return _buffer[_cnt++];
	}
	NEOS_FORCEINLINE T& pop_back()
	{
		return _buffer[--_cnt];
	}
	NEOS_FORCEINLINE int size() { return _cnt; }
	NEOS_FORCEINLINE int capacity() const { return _capa; }
	NEOS_FORCEINLINE T& operator[](const int idx)
	{
		return _buffer[idx];
	}
	void reserve(int cnt)
	{
		Alloc(calc_capa(cnt));
	}
	NEOS_FORCEINLINE void clear()
	{
		_cnt = 0;
	}
};

};
