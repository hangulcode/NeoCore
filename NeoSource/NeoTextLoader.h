#pragma once

#include "NeoConfig.h"
#include "NeoCompileLimits.h"
#include "NeoVM.h" // NeoCompileDefines (스크립트 const 테이블 소유용)
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace NeoScript
{

struct NeoGlobalSymbolTable;

#define FILE_UNICODE_HEADER_LE	u16(0xFEFF)
#define FILE_UNICODE_HEADER_BE	u16(0xFFFE)
#define FILE_UTF8_HEADER		u16(0xBBEF)

#define FILE_UTF8_SUB			(u8)(0xBF)


enum TK_TYPE
{
	TK_UNUSED,

	TK_NONE,
	TK_STRING,
	TK_VAR,
	TK_FUN,
	TK_IMPORT,
	TK_EXPORT,
	TK_PUBLIC,

	TK_TOSTRING,
	TK_TOINT,
	TK_TOFLOAT,
	TK_SLEEP,

	TK_RETURN,
	TK_BREAK,
	TK_CONTINUE,
	TK_IF,
	TK_ELSE,
	TK_FOR,
	TK_FOREACH,
	TK_WHILE,
	TK_TRUE,
	TK_FALSE,
	TK_NULL,

	TK_PLUS2, // ++
	TK_MINUS2, // --

	TK_PLUS, // +
	TK_PLUS_EQ, // +=
	TK_MINUS, // -
	TK_MINUS_EQ, // -=
	TK_MUL, // *
	TK_MUL_EQ, // *=
	TK_DIV, // /
	TK_DIV_EQ, // /=
	TK_PERCENT, // %
	TK_PERCENT_EQ, // %=
	TK_NOT,		// ~ TILDE
	TK_XOR,		// ^ CIRCUMFLEX
	TK_XOR_EQ,	// ^=
	TK_EQUAL, // =
	TK_EQUAL_EQ, // ==
	TK_EQUAL_NOT, // !=

	TK_LSHIFT, // <<
	TK_LSHIFT_EQ, // <<=
	TK_RSHIFT, // >>
	TK_RSHIFT_EQ, // >>=

	TK_AND,		// &
	TK_AND_EQ,	// &=
	TK_AND2,	// &&
	TK_OR,		// |
	TK_OR_EQ,	// |=
	TK_OR2,		// ||

	TK_L_SMALL, // (
	TK_R_SMALL, // )
	TK_L_MIDDLE, // {
	TK_R_MIDDLE, // }
	TK_L_ARRAY, // [
	TK_R_ARRAY, // ]

	TK_GREAT,		// >
	TK_GREAT_EQ,	// >=
	TK_LESS,		// <
	TK_LESS_EQ,		// <=

	TK_COLON, // :
	TK_SEMICOLON, // ;
	TK_COMMA, // ,
	TK_DOT, // .
	TK_DOT2, // ..
	TK_QUOTE2, // "
	TK_QUOTE1, // '
	TK_LOGIC_NOT, // !

	TK_YIELD,

	TK_CONST,			// const (스크립트 컴파일타임 상수 선언)
	TK_STRING_LITERAL,	// define/const 치환으로 만들어진 완성된 문자열 리터럴 (tk = 내용)

	TK_SWITCH,
	TK_CASE,
	TK_DEFAULT,

	TK_MAX
};

struct SToken
{
	TK_TYPE			_type;
	std::string		_tk;
};

// 되돌려 둔 토큰. 마지막에 넣은 것이 먼저 나온다(앞에 넣는 큐). 토큰마다 리스트 노드를 만들지 않도록
// 벡터의 끝을 큐의 앞으로 쓴다. 순회는 큐의 앞에서 뒤로 간다.
class STokenQueue
{
public:
	bool empty() const { return items_.empty(); }
	std::size_t size() const { return items_.size(); }
	SToken& front() { return items_.back(); }
	const SToken& front() const { return items_.back(); }
	void push_front(SToken&& token) { items_.push_back(std::move(token)); }
	void pop_front() { items_.pop_back(); }
	void clear() { items_.clear(); }
	std::vector<SToken>::const_reverse_iterator begin() const { return items_.rbegin(); }
	std::vector<SToken>::const_reverse_iterator end() const { return items_.rend(); }
private:
	std::vector<SToken> items_;
};

class CArchiveRdWC
{
private:
	// Parser source is always UTF-16 code units.  wchar_t is deliberately not
	// used here: it is UTF-16 on Windows but usually UTF-32 on Linux.
	std::u16string m_source;
	int		m_iOffset;
	int		m_iSize;

	int		m_iCurLine;
	int		m_iCurCol;
public:
	bool	_allowGlobalInitLogic = true;
	bool	_debug = false;

	int		_iTableDeep = 0;
	int _parserDepth = 0;
	// 한도 예외가 발생한 식 또는 문장의 시작 위치를 보존한다.
	std::size_t m_expressionIndex = static_cast<std::size_t>(-1);
	int m_statementEnd = 0;

	// 백엔드의 UTF-16 커서를 원본 매핑의 UTF-8 오프셋으로 바꾸는 작업은 오류 시에만 한다.
	std::size_t StatementByteOffset() const
	{
		std::size_t bytes = 0;
		for (int i = 0; i < m_statementEnd; ++i)
		{
			const char16_t c = m_source[i];
			bytes += c < 0x80 ? 1 : c < 0x800 || (c >= 0xd800 && c <= 0xdfff) ? 2 : 3;
		}
		return bytes;
	}

	STokenQueue m_sTokenQueue;
	std::string m_sErrorString;
	std::string m_sSourceName;
	std::string m_coreIntrinsicPrefix; // 현재 소스에만 허용하며 import로 전파하지 않는다.
	const NeoCore::TypedIR* m_coreTypedIR = nullptr;
    u32 m_coreExpectedType = 0;
    // 조각 전체가 호출식 하나다. 그 호출의 결과 타입이 m_coreExpectedType이다.
    bool m_coreFragmentCall = false;
    // 조각 전체가 맵 리터럴 하나다. 조각의 첫 리터럴이 그것이므로 그 리터럴이 읽고 지운다.
    bool m_coreFragmentMap = false;
	const std::vector<unsigned char>* m_coreIREffects = nullptr;
	NeoCompileDiagnostic m_errorLocation;
//	std::set<std::string> m_sImports; // Document Load State
	std::string	m_sModuleName;
	u16 m_iFileSeq = 0;
	std::vector<std::string>* m_pDebugSourceFiles = nullptr;
	// 이 소스의 줄(1부터)마다 디버그 정보에 적을 (파일, 줄). import 한 다른 파일에는 전달하지 않는다.
	const debug_info* m_pDebugLines = nullptr;
	int m_iDebugLineCount = 0;
	const NeoCompileDefines* m_pDefines = nullptr;
	NeoCompileDefines m_sScriptDefines;      // 스크립트 내부 const 선언 (모듈-로컬, import 시 전파 안 함)
	// 동기적으로 파싱하는 표현식 조각만 부모를 빌린다. import에는 전달하지 않는다.
	const CArchiveRdWC* m_pScriptDefineParent = nullptr;
	bool m_bSuppressDefines = false;         // const 이름 토큰을 raw 로 읽기 위한 치환 억제 플래그
	const NeoGlobalSymbolTable* m_pGlobalSymbols = nullptr;
	INeoLoader* m_pLoader = nullptr;          // import 해석 loader: param→top archive 세팅, 중첩 모듈로 전파

	CArchiveRdWC()
	{
		m_iOffset = 0;
		m_iSize = 0;
		m_iCurLine = 1;
		m_iCurCol = 1;
	}
	const NeoCompileDefineToken* FindScriptDefine(const std::string& name) const
	{
		for (const CArchiveRdWC* scope = this; scope; scope = scope->m_pScriptDefineParent)
		{
			// 조각 파서처럼 define 이 없는 범위는 이름을 해시하지 않고 지나간다.
			if (scope->m_sScriptDefines.values.empty()) continue;
			const auto it = scope->m_sScriptDefines.values.find(name);
			if (it != scope->m_sScriptDefines.values.end()) return &it->second;
		}
		return nullptr;
	}
	void SetData(std::u16string source)
	{
		CheckCompileRange("source code units", (int64_t)source.size(), 0, INT_MAX - 1);
		m_source = std::move(source);
		m_iOffset = 0;
		m_iSize = static_cast<int>(m_source.size());
		m_iCurLine = 1;
		m_iCurCol = 1;
	}

	inline bool IsEOF()
	{
		return (m_iOffset >= m_iSize);
	}

	u16 GetData(bool offsetMove = true)
	{
		if (IsEOF())
			return 0;

		u16 r = static_cast<u16>(m_source[m_iOffset]);
		if (offsetMove)
		{
			m_iOffset++;
			m_iCurCol++;
		}
		return r;
	}
	// 현재 위치에서 ahead 칸 앞 문자 미리보기(소비/컬럼 이동 없음). 범위 밖이면 0.
	u16 PeekData(int ahead)
	{
		int idx = m_iOffset + ahead;
		if (idx < 0 || idx >= m_iSize)
			return 0;
		return static_cast<u16>(m_source[idx]);
	}
	void AddLine()
	{
		m_iCurLine++;
		m_iCurCol = 1;
	}

	u16		CurFile() { return m_iFileSeq; }
	int		CurLine() { return m_iCurLine; }
	int		CurCol() { return m_iCurCol; }


	inline int GetBufferOffset()
	{
		return m_iOffset;
	}
	inline void SetBufferOffset(int off)
	{
		m_iOffset = off;
	}
	inline int GetBufferSize()
	{
		return m_iSize;
	}

    struct Cursor
    {
        int offset, line, column;
        STokenQueue tokens;
        std::string error;
        NeoCompileDiagnostic location;
    };
    Cursor SaveCursor() const { return {m_iOffset, m_iCurLine, m_iCurCol, m_sTokenQueue, m_sErrorString, m_errorLocation}; }
    void RestoreCursor(Cursor&& cursor)
    {
        m_iOffset = cursor.offset; m_iCurLine = cursor.line; m_iCurCol = cursor.column;
        m_sTokenQueue = std::move(cursor.tokens);
        m_sErrorString = std::move(cursor.error); m_errorLocation = std::move(cursor.location);
    }

	void PushToken(TK_TYPE tk, const std::string& str)
	{
		SToken st;
		st._type = tk;
		st._tk = str;
		m_sTokenQueue.push_front(std::move(st));
	}
	void CopyErrorFrom(const CArchiveRdWC& other)
	{
		if (m_sErrorString.empty())
		{
			m_sErrorString = other.m_sErrorString;
			m_errorLocation = other.m_errorLocation;
		}
	}

protected:

};


bool	ToArchiveRdWC(const char* pBuffer, int iBufferSize, CArchiveRdWC& ar);

// 문자열을 만드는 쪽과 내보내는 쪽을 나눈다.
// 디스어셈블 결과는 콘솔로 찍기도 하고(컴파일 리스팅) 에디터로 넘기기도 하므로(디버거
// 어셈블리 뷰), 만드는 코드를 한 벌만 두고 목적지는 호출자가 정하게 한다.
std::string	FormatAsm(const char* lpszString, ...);
// 바이트 덤프 문자열. iMaxCount 칸을 "%02X " 3문자씩 채우고, iCount 를 넘는 칸은 공백이다.
std::string	FormatBytes(const u8* pBuffer, int iCount, int iMaxCount);

void	OutAsm(const char* lpszString, ...);
void	OutString(const char* lpszString);
void	OutBytes(const u8* pBuffer, int iCount, int iMaxCount);

bool	StringToDouble(double& r, const char *p);
bool	StringToDoubleLow(double& r, const char *p);

// 숫자 리터럴 파싱 결과: 정수/실수를 명시적으로 구분한다. 정수 리터럴은 double 을 거치지 않고
// int64로 정확히 파싱하므로 0xffffffffffffffff는 -1로 보존된다.
struct ParsedNumber
{
	enum class Type { Int, Float };
	Type    type;
	NS_INT intValue;    // type == Int 일 때 유효(정확한 64비트 값). Float values store zero here.
	double  floatValue;  // 항상 채움(정수 리터럴의 크기 = (double)magnitude). Float 일 때 실제 값.
};
// 토큰 문자열을 ParsedNumber 로 파싱. 잘못된 형식이면 false.
bool	StringToNumber(ParsedNumber& out, const char *p, bool allowMinMagnitude = false);

};
