#pragma once

#include <climits>
#include <cstddef>
#include <stdexcept>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace NeoScript
{
// NUL을 포함한 전체 크기. 오류 원인 뒤에 IP와 줄 번호를 붙일 공간을 남긴다.
enum : size_t { DiagnosticCapacity = 1024, MaxDiagnosticReason = DiagnosticCapacity - 1 - 64 };

// limit 위치의 바이트를 읽을 수 있을 때만 호출한다.
inline size_t DiagnosticPrefix(const char* text, size_t limit)
{
	while (limit && (static_cast<unsigned char>(text[limit]) & 0xc0) == 0x80) --limit;
	return limit;
}

inline void AssignDiagnosticReason(std::string& out, const char* text, size_t size)
{
	if (size <= MaxDiagnosticReason) { out.assign(text, size); return; }
	const size_t cut = DiagnosticPrefix(text, MaxDiagnosticReason - 3);
	out.reserve(cut + 3);
	out.assign(text, cut);
	out.append("...");
}

// 잘리면 capacity를 돌려주어 이후 호출이 생략 표시 뒤에 덧붙이지 않게 한다.
inline size_t AppendDiagnostic(char* buffer, size_t capacity, size_t used, const char* format, ...)
{
	if (used >= capacity) return capacity;
	va_list args;
	va_start(args, format);
	const int n = std::vsnprintf(buffer + used, capacity - used, format, args);
	va_end(args);
	if (n < 0) { buffer[used] = 0; return used; }
	if (static_cast<size_t>(n) < capacity - used) return used + static_cast<size_t>(n);
	const size_t cut = DiagnosticPrefix(buffer, capacity - sizeof("..."));
	std::memcpy(buffer + cut, "...", sizeof("..."));
	return capacity;
}

inline void CheckRuntimeStringSize(size_t size)
{
	if (size > static_cast<size_t>(INT_MAX))
		throw std::length_error("string byte length exceeds limit");
}

inline void CheckRuntimeStringGrowth(size_t current, size_t additional)
{
	CheckRuntimeStringSize(current);
	if (additional > static_cast<size_t>(INT_MAX) - current)
		throw std::length_error("string byte length exceeds limit");
}
}
