#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace NeoScript
{
// 실패하면 offset은 잘못된 시퀀스의 첫 바이트에 남는다.
template<class Size>
inline bool DecodeUTF8CodePoint(const unsigned char* bytes, Size length, Size& offset, std::uint32_t& codePoint)
{
	if (offset >= length)
		return false;

	const unsigned char first = bytes[offset];
	Size sequenceLength = 0;
	std::uint32_t value = 0;
	std::uint32_t minimumValue = 0;
	if (first <= 0x7F)
	{
		codePoint = first;
		++offset;
		return true;
	}
	if (first >= 0xC2 && first <= 0xDF)
	{
		sequenceLength = 2;
		value = first & 0x1F;
		minimumValue = 0x80;
	}
	else if (first >= 0xE0 && first <= 0xEF)
	{
		sequenceLength = 3;
		value = first & 0x0F;
		minimumValue = 0x800;
	}
	else if (first >= 0xF0 && first <= 0xF4)
	{
		sequenceLength = 4;
		value = first & 0x07;
		minimumValue = 0x10000;
	}
	else
	{
		return false;
	}

	if (length - offset < sequenceLength)
		return false;
	for (Size i = 1; i < sequenceLength; ++i)
	{
		const unsigned char next = bytes[offset + i];
		if ((next & 0xC0) != 0x80)
			return false;
		value = (value << 6) | (next & 0x3F);
	}

	if (value < minimumValue || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF))
		return false;

	codePoint = value;
	offset += sequenceLength;
	return true;
}

// NUL은 올바른 UTF-8이지만 스크립트 원문에서는 허용하지 않는다. 첫 오류의 바이트 위치를 반환한다.
inline std::size_t ValidUTF8Prefix(const std::string& text, bool rejectNul = false)
{
	const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
	std::size_t offset = 0;
	while (offset < text.size())
	{
		if (bytes[offset] < 0x80)
		{
			if (rejectNul && bytes[offset] == 0) break;
			++offset;
			continue;
		}
		std::uint32_t point;
		if (!DecodeUTF8CodePoint(bytes, text.size(), offset, point)) break;
	}
	return offset;
}
}
