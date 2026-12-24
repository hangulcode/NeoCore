#pragma once 

#include "NeoConfig.h"
#include "NeoCompileLimits.h"
#include <algorithm>
#include <memory>
#include <string>

namespace NeoScript
{

class CNArchive
{
private:
	u8*	m_lpBufStart;
    u32 m_iOffset;
    u32 m_iSize;
    u32 m_iMaxSize;
    bool m_bAlloc;
public:
    explicit CNArchive(int64_t limit = UINT32_MAX)
        : m_lpBufStart(nullptr), m_iOffset(0), m_iSize(0),
          m_iMaxSize(static_cast<u32>(CheckCompileRange("archive capacity", limit, 1, UINT32_MAX))), m_bAlloc(true)
    {
        m_iSize = (std::min)(10u * 1024, m_iMaxSize);
        m_lpBufStart = new u8[m_iSize];
    }
    CNArchive(void* buffer, int64_t size, int64_t limit = UINT32_MAX)
        : m_lpBufStart(static_cast<u8*>(buffer)), m_iOffset(0),
          m_iSize(static_cast<u32>(CheckCompileRange("archive size", size, 0, UINT32_MAX))),
          m_iMaxSize(static_cast<u32>(CheckCompileRange("archive capacity", limit, m_iSize, UINT32_MAX))), m_bAlloc(false)
    {
    }
    CNArchive(const CNArchive&) = delete;
    CNArchive& operator=(const CNArchive&) = delete;
    ~CNArchive()
    {
        if (m_bAlloc) delete[] m_lpBufStart;
    }

    void*   GetData()
    {
        return (void*)m_lpBufStart;
    }

    u32 GetBufferOffset() const { return m_iOffset; }
    u32 GetBufferSize() const { return m_iSize; }
    void SetBufferOffset(int64_t offset)
    {
        m_iOffset = offset <= 0 ? 0 : offset >= m_iSize ? m_iSize : static_cast<u32>(offset);
    }
    void operator+=(int length)
    {
        if (length >= 0 && static_cast<u32>(length) <= m_iSize - m_iOffset)
            m_iOffset += static_cast<u32>(length);
    }
    u32 SetPointer(int64_t distance, int method)
    {
        const int64_t base = method == SEEK_CUR ? m_iOffset : method == SEEK_END ? m_iSize : 0;
        SetBufferOffset(distance >= m_iSize - base ? m_iSize : base + distance);
        return m_iOffset;
    }

	template<class T>
	CNArchive& operator<<(const T& t)
	{
		Write(&t,sizeof(T));
		return *this;
	}
	bool Alloc(u32 iSize)
	{
		if (iSize == 0 || iSize > m_iMaxSize) return false;
		const u32 capacity = static_cast<u32>((std::min)(int64_t(m_iMaxSize), int64_t(iSize) * 2));
		std::unique_ptr<u8[]> buffer(new u8[capacity]);
		if (m_iOffset > 0) memcpy(buffer.get(), m_lpBufStart, m_iOffset);
		if (m_bAlloc) delete[] m_lpBufStart;
		m_lpBufStart = buffer.release();
		m_iSize = capacity;
		m_bAlloc = true;
		return true;
	}
	u32 Write(const void* lpBuf, int64_t nMax)
	{
		// 기록이 실패하면 잘린 이미지를 반환하지 않고 컴파일을 중단한다.
		CheckCompileRange("archive write size", nMax, 0, UINT32_MAX);
		const u32 end = (u32)CheckCompileRange("script image/code bytes",
			(int64_t)m_iOffset + nMax, 0, m_iMaxSize);
		if (nMax == 0) return 0;
		if (end > m_iSize && !Alloc(end))
			throw CompileLimitError("script image/code bytes", end, 0, m_iMaxSize);
		memcpy(m_lpBufStart + m_iOffset, lpBuf, static_cast<size_t>(nMax));
		m_iOffset = end;
		return (u32)nMax;
	}
	void WriteCount(u32 dwCount)
	{
		u16 wCount;
		if (dwCount < 0xFFFF)
		{
			wCount = (u16)dwCount;
			*this << wCount;
		}
		else
		{
			wCount = 0xFFFF;
			*this << wCount;
			*this << dwCount;
		}
	}
	template<class T>
	CNArchive& operator>>(T& t)
	{
		Read(&t, sizeof(T));
		return *this;
	}

	u32 Read(void* lpBuf, int64_t nMax)
	{
		if (nMax == 0)
			return 0;

		if (nMax < 0 || nMax > m_iSize - m_iOffset)
			return 0;
		memcpy(lpBuf, m_lpBufStart + m_iOffset, static_cast<size_t>(nMax));
		m_iOffset += static_cast<u32>(nMax);
		return static_cast<u32>(nMax);
	}

	CNArchive& operator << (const char* lpszString)
	{
		std::string str = lpszString;
		*this << str;

		return *this;
	}
	CNArchive& operator << (const char16_t* lpszString)
	{
		std::u16string str = lpszString ? lpszString : u"";
		*this << str;

		return *this;
	}
	// wchar_t has a platform-dependent width.  Do not let the generic template
	// serialize a pointer/std::wstring object by mistake after moving to UTF-16.
	CNArchive& operator << (const wchar_t*) = delete;
	CNArchive& operator << (const std::wstring&) = delete;
	CNArchive& operator << (std::string& strString)
	{
		int nLen = (int)CheckCompileRange("archive string bytes", (int64_t)strString.size(), 0, INT_MAX);
		*this << nLen;

		Write((char*)strString.data(), nLen);
		return *this;
	}
	CNArchive& operator << (const std::u16string& strString)
	{
		u32 nLen = (u32)CheckCompileRange("archive UTF-16 units", (int64_t)strString.size(), 0, INT_MAX / 2);
		*this << nLen;

		Write(strString.data(), static_cast<int>(nLen * sizeof(char16_t)));
		return *this;
	}


protected:

};

};

