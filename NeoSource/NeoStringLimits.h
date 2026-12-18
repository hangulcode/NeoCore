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
// 깊은 오류 스택에서 생략 구간 앞뒤로 각각 보관할 프레임 수다.
// 스냅샷은 간격의 위치를 따로 담지 않는다. 잘린 스냅샷은 앞쪽을 정확히 이 수만큼 채운 뒤에만 건너뛰어야 하며,
// 스택 글을 만드는 쪽(AppendCallStack)은 이 수 바로 뒤를 간격으로 본다. 수집 규칙을 바꾸면 그쪽도 함께 고친다.
enum : size_t { DiagnosticStackFramesPerEnd = 32 };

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

// JSON은 경로와 실패 원인을 따로 받아 원인과 뒤따를 VM 위치가 남도록 경로부터 줄인다.
inline void FormatJsonDiagnostic(char (&message)[DiagnosticCapacity], const char* path, size_t length,
    const char* reason, size_t reasonSize)
{
    const size_t available = MaxDiagnosticReason - 2;
    const size_t pathLimit = available - (reasonSize < available - 3 ? reasonSize : available - 3);
    const bool shorten = length > pathLimit;
    const size_t count = shorten ? DiagnosticPrefix(path, pathLimit - 3) : length;
    const size_t shown = reasonSize < DiagnosticCapacity ? reasonSize : static_cast<size_t>(DiagnosticCapacity);
    AppendDiagnostic(message, MaxDiagnosticReason + 1, 0, "%.*s%s: %.*s",
        static_cast<int>(count), path, shorten ? "..." : "", static_cast<int>(shown), reason);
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

// 글자 수는 바이트 수를 넘지 않는다. 바이트 한도를 먼저 확인해야 int 덧셈도 안전하다.
inline int CheckedConcatChars(size_t leftSize, int leftChars, const char* right, size_t rightSize, int rightChars)
{
	CheckRuntimeStringGrowth(leftSize, rightSize);
	// 이어지는 바이트가 왼쪽의 불완전한 글자와 합쳐질 수 있으면 연결 후 다시 센다.
	if (rightSize && (static_cast<unsigned char>(right[0]) & 0xC0) == 0x80) return -1;
	return leftChars + rightChars;
}
}
