#include <cassert>
#include <math.h>
#include <stdlib.h>
#include <iostream>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <iomanip>
#include <locale>
#include <limits>
#include <new>
#include <sstream>
#include <stdexcept>
#include <iterator>

#include "NeoVMInternal.h"
#include "NeoVMWorker.h"
#include "NeoArchive.h"
#include "NeoJson.h"
#include "NeoStringLimits.h"
#include "NeoNumberFormat.h"
#include "NeoTime.h"
#include "NeoJobLibrary.h"
#include "NeoCoreApi.h"
#include "UTFString.h"
#include <chrono>

#define MATH_PI				3.14159265358979323846 // 원주율은 스칼라 정밀도를 따른다.
NeoScript::NeoVMSystem::IO_Print NeoScript::NeoVMSystem::m_pFunPrint = nullptr;
NeoScript::NeoVMSystem::IO_Print NeoScript::NeoVMSystem::m_pFunError = nullptr;

namespace NeoScript
{



struct neo_libs
{
	// 프런트엔드가 float 인자를 double로 변환한다. 호스트용 범용 변환기는 거치지 않는다.
	static NEOS_FORCEINLINE NS_FLOAT FloatArgument(CNeoVMWorker* worker, int index)
	{
		ValueRef value = worker->GetStack(index);
		assert(value.GetType() == VAR_FLOAT);
		return value->_float;
	}

	// VM values are not C++ smart pointers. Hold references across callbacks,
	// return-slot replacement and exceptions, then release them on every exit.
	struct HeldValue
	{
		CNeoVMWorker* worker;
		BoundaryValue value;
		HeldValue(CNeoVMWorker* w, ValueRef source) : worker(w)
		{ Move_DestNoRelease(&value, source); }
		~HeldValue() { worker->Var_Release(&value); }
		HeldValue(const HeldValue&) = delete;
		HeldValue& operator=(const HeldValue&) = delete;
	};

	static bool Str_sub(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_STRING);
		assert(args == 2 && pN->GetStack(1).GetType() == VAR_INT && pN->GetStack(2).GetType() == VAR_INT);

		int len = pVar->_str->_StringLen;
		std::string* p = &pVar->_str->_str;
		int p1 = NeoNarrowInt(pN->GetStack(1)->_int);
		int p2 = NeoNarrowInt(pN->GetStack(2)->_int);

		// Character offsets are clamped; empty input and non-positive counts
		// produce an empty string without making a normal boundary an error.
		p1 = std::max(0, std::min(p1, len));
		if (p1 == len || p2 <= 0)
		{
			pN->ReturnValue("");
			return true;
		}

		p1 = utf_string::UTF8_OFFSET(*p, 0, p1);
		p2 = utf_string::UTF8_OFFSET(*p, p1, p2) - p1;

		pN->Var_SetStringA(pN->GetReturnVar(), p->substr(p1, p2));
		return true;
	}
	static bool Str_len(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_STRING);
		assert(args == 0);

		pN->ReturnValue(pVar->_str->_StringLen);
		return true;
	}
    static bool Str_codepoint(CNeoVMWorker* pN, ValueRef pVar, short args)
    {
        assert(pVar.GetType() == VAR_STRING && args == 1);
        ValueRef index = pN->GetStack(1);
        assert(index.GetType() == VAR_INT);
        pN->ReturnValue(utf_string::CodePointAt(pVar->_str->_str, NeoNarrowInt(index->_int)));
        return true;
    }
	static bool Str_find(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_STRING);
		assert(args == 1);

		std::string* p = &pVar->_str->_str;
		ValueRef needle = pN->GetStack(1);
		assert(needle.GetType() == VAR_STRING || needle.GetType() == VAR_NONE);
		if (needle.GetType() == VAR_NONE) return pN->NullArgumentError("string.find", "text");
		const size_t found = p->find(needle->_str->_str);
		int iFind = found == std::string::npos ? -1 : utf_string::UTF8_INDEX2OFFSET(*p, (int)found);
		pN->ReturnValue((int)iFind);
		return true;
	}
	static bool Str_upper(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_STRING);
		assert(args == 0);

		std::string str = pVar->_str->_str;
		for (char& c : str)
			if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
		pN->Var_SetStringA(pN->GetReturnVar(), str);
		return true;
	}
	static bool Str_lower(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_STRING);
		assert(args == 0);

		std::string str = pVar->_str->_str;
		for (char& c : str)
			if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
		pN->Var_SetStringA(pN->GetReturnVar(), str);
		return true;
	}
	// ASCII 공백 여섯 종류만 제거한다. UTF-8 다중 바이트와 문자열 안의 NUL은 그대로 둔다.
	static bool IsTrimSpace(char c)
	{
		return c == ' ' || (c >= '\t' && c <= '\r');
	}

	enum class TrimSide { Both, Left, Right };

	static bool TrimString(CNeoVMWorker* pN, ValueRef pVar, short args, TrimSide side)
	{
		assert(pVar.GetType() == VAR_STRING && args == 0);
		const std::string& text = pVar->_str->_str;
		size_t first = 0, end = text.size();
		if (side != TrimSide::Right)
			while (first < end && IsTrimSpace(text[first])) ++first;
		if (side != TrimSide::Left)
			while (first < end && IsTrimSpace(text[end - 1])) --end;
		pN->Var_SetStringA(pN->GetReturnVar(), text.substr(first, end - first));
		return true;
	}

	static bool Str_trim(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		return TrimString(pN, pVar, args, TrimSide::Both);
	}
	static bool Str_ltrim(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		return TrimString(pN, pVar, args, TrimSide::Left);
	}
	static bool Str_rtrim(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		return TrimString(pN, pVar, args, TrimSide::Right);
	}
	static bool Str_replace(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_STRING);
		assert(args == 2);

		ValueRef pFind = pN->GetStack(1);
		ValueRef pReplace = pN->GetStack(2);
		assert(pFind.GetType() == VAR_STRING || pFind.GetType() == VAR_NONE);
		if (pFind.GetType() == VAR_NONE) return pN->NullArgumentError("string.replace", "from");
		assert(pReplace.GetType() == VAR_STRING || pReplace.GetType() == VAR_NONE);
		if (pReplace.GetType() == VAR_NONE) return pN->NullArgumentError("string.replace", "to");

		std::string str = pVar->_str->_str;
		const size_t found = str.find(pFind->_str->_str);
		if (found != std::string::npos)
		{
			CheckRuntimeStringGrowth(str.size() - pFind->_str->_str.size(), pReplace->_str->_str.size());
			str.replace(found, pFind->_str->_str.length(), pReplace->_str->_str);
		}
		pN->Var_SetStringA(pN->GetReturnVar(), str);
		return true;
	}
	static bool Str_replaceAll(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_STRING && args == 2);
		ValueRef pFind = pN->GetStack(1);
		ValueRef pReplace = pN->GetStack(2);
		assert((pFind.GetType() == VAR_STRING || pFind.GetType() == VAR_NONE) &&
			(pReplace.GetType() == VAR_STRING || pReplace.GetType() == VAR_NONE));
		if (pFind.GetType() == VAR_NONE) return pN->NullArgumentError("string.replaceAll", "from");
		if (pReplace.GetType() == VAR_NONE) return pN->NullArgumentError("string.replaceAll", "to");
		const std::string& source = pVar->_str->_str;
		const std::string& needle = pFind->_str->_str;
		const std::string& replacement = pReplace->_str->_str;
		// Match the original input once, left to right. Never search inserted
		// text, and define an empty needle as a no-op to guarantee progress.
		std::string result;
		size_t begin = 0;
		if (!needle.empty())
		{
			for (size_t found = source.find(needle); found != std::string::npos;
				found = source.find(needle, begin))
			{
				CheckRuntimeStringGrowth(result.size(), found - begin);
				result.append(source, begin, found - begin);
				CheckRuntimeStringGrowth(result.size(), replacement.size());
				result += replacement;
				begin = found + needle.size();
			}
		}
		CheckRuntimeStringGrowth(result.size(), source.size() - begin);
		result.append(source, begin, std::string::npos);
		pN->Var_SetStringA(pN->GetReturnVar(), result);
		return true;
	}
	// 결과를 완성한 뒤 반환 슬롯에 기록해 수신자와 슬롯이 겹치는 경우를 보호한다.
	static bool StringRegex(CNeoVMWorker* pN, ValueRef pVar, short args, int operation)
	{
		const int required = operation == 2 ? 2 : 1;
		assert(pVar.GetType() == VAR_STRING && (args == required || args == required + 1));
		for (int i = 1; i <= required; ++i)
		{
			assert(pN->GetStack(i).GetType() == VAR_STRING || pN->GetStack(i).GetType() == VAR_NONE);
			if (pN->GetStack(i).GetType() == VAR_NONE)
			{
				static const char* const methods[] = { "string.regex_match", "string.regex_search", "string.regex_replace" };
				return pN->NullArgumentError(methods[operation], i == 1 ? "pattern" : "replacement");
			}
		}
		assert(args <= required || pN->GetStack(args).GetType() == VAR_BOOL);
		if (pN->GetStack(1)->_str->_str.size() > pN->GetVM()->_maxRegexPatternBytes)
		{
			pN->SetError("regular expression pattern exceeds the host byte limit");
			return false;
		}
		// 정규식 자체의 작업량 제한은 호스트의 VM 시간 예산과 별개다.
		if (pN->IsSynchronousExecutionLimited())
		{
			pN->SetError("regular expressions are not allowed during time-limited execution");
			return false;
		}
		RegexResult result;
		try
		{
			result = pN->GetVM()->_regex.Run(pVar->_str->_str,
				pN->GetStack(1)->_str->_str, operation == 2 ? pN->GetStack(2)->_str->_str : std::string(),
				operation, args > required && pN->GetStack(args)->_bl);
		}
		catch (const std::runtime_error& error)
		{
			pN->SetError(error.what());
			return false;
		}
		if (operation == 0) pN->ReturnValue(result.matched);
		else if (operation == 2) pN->Var_SetStringA(pN->GetReturnVar(), result.text);
		else if (!result.matched) pN->ReturnValue();
		else
		{
			ListInfo* list = pN->GetVM()->ListAlloc(0, ListLayout(ListRole::Sequence, VAR_STRING));
			pN->Var_SetList(pN->GetStack(0), list);
			for (const auto& capture : result.captures) list->InsertLast(capture);
		}
		return true;
	}
	static bool Str_regex_match(CNeoVMWorker* pN, ValueRef pVar, short args) { return StringRegex(pN, pVar, args, 0); }
	static bool Str_regex_search(CNeoVMWorker* pN, ValueRef pVar, short args) { return StringRegex(pN, pVar, args, 1); }
	static bool Str_regex_replace(CNeoVMWorker* pN, ValueRef pVar, short args) { return StringRegex(pN, pVar, args, 2); }

	static bool Str_split(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_STRING);
		assert(args == 1);

		ValueRef pFind = pN->GetStack(1);
		assert(pFind.GetType() == VAR_STRING || pFind.GetType() == VAR_NONE);
		if (pFind.GetType() == VAR_NONE) return pN->NullArgumentError("string.split", "separator");
		const std::string& findstr = pFind->_str->_str;
		// 빈 구분자는 검색 위치가 전진하지 않으므로 결과 리스트를 만들기 전에 거절한다.
		if (findstr.empty())
		{
			pN->SetError("split separator must not be empty");
			return false;
		}
		std::string str = pVar->_str->_str;

		ValueRef pRet = pN->GetStack(0);
		ListInfo* pListR = pN->GetVM()->ListAlloc(0, ListLayout(ListRole::Sequence, VAR_STRING));
		pN->Var_SetList(pRet, pListR); // Set Return Value

		size_t previous = 0, current;
		current = str.find(findstr);
		while (current != std::string::npos)
		{
			std::string substring = str.substr(previous, current - previous);
			pListR->InsertLast(substring);

			// 구분자 길이만큼 넘어가야 한다. 1 씩 넘기면 두 글자 이상 구분자에서
			// 남은 글자가 다음 토큰 앞에 붙는다("a::b".split("::") -> ["a", ":b"]).
			previous = current + findstr.length();
			current = str.find(findstr, previous);
		}
		pListR->InsertLast(str.substr(previous, current - previous)); // Last
		return true;
	}


	static bool Collection_clear(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);
		HeldValue receiver(pN, pVar);
		switch (receiver.value.GetType())
		{
		case VAR_ARRAY: pN->GetVM()->ArrayResize(receiver.value._array, 0); break;
		case VAR_MAP: receiver.value._tbl->Clear(); break;
		case VAR_LIST: receiver.value._lst->Resize(0); break;
		case VAR_SET: receiver.value._set->Clear(); break;
		default: return false;
		}
		pN->ReturnValue();
		return true;
	}
	static bool ReadCollectionSize(CNeoVMWorker* worker, int argument, int& size)
	{
		const NS_INT value = worker->GetStack(argument)->_int;
		if (value > INT32_MAX)
		{
			worker->SetError("collection capacity exceeds limit");
			return false;
		}
		// 음수 resize/map.reserve의 기존 빈 컬렉션 규칙은 유지한다.
		size = value < 0 ? 0 : static_cast<int>(value);
		return true;
	}
	static bool Sequence_reserve(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1 && pN->GetStack(1).GetType() == VAR_INT);
		int capacity;
		if (pN->GetStack(1)->_int < 0)
		{
			pN->SetError("reserve capacity must not be negative");
			return false;
		}
		if (!ReadCollectionSize(pN, 1, capacity)) return false;
		if (pVar.GetType() == VAR_LIST) pVar->_lst->Reserve(capacity);
		else if (pVar.GetType() == VAR_ARRAY) pN->GetVM()->ArrayReserve(pVar->_array, capacity);
		else return false;
		pN->ReturnValue();
		return true;
	}
	static bool CollectionValueEquals(CNeoVMWorker* pN, ValueRef a, ValueRef b)
	{
		// 검색은 대입 변환 없이 스크립트 == 규칙을 따른다. 정수끼리는 정밀도를 잃지 않는다.
		if (a.GetType() == VAR_INT && b.GetType() == VAR_INT) return a->_int == b->_int;
		if (a.IsNumber() && b.IsNumber()) return a.GetFloatNumber() == b.GetFloatNumber();
        if (a.GetType() != b.GetType()) return false;
        switch (a.GetType())
        {
        case VAR_BOOL: return a->_bl == b->_bl;
        case VAR_NONE: return true;
        case VAR_VEC:
        case VAR_VEC3:
        case VAR_VEC4: return VectorValuesEqual(a, b);
        case VAR_STRING: return a->_str->_str == b->_str->_str;
        default: return ReferenceEquals(a, b);
        }
	}
	// 검색값은 배열의 저장 폭으로 좁히지 않는다. 특히 float32는 읽을 때와 같이 확장해서 비교한다.
	template<class T, class U>
	static int FindNumber(const T* data, int count, U needle)
	{
		for (int i = 0; i < count; ++i)
			if (data[i] == needle) return i;
		return -1;
	}
	template<int N>
	static int FindVector(const ArrayInfo& array, ValueRef needle)
	{
		if (needle.VectorComponentCount() != N) return -1;
		float components[N];
		needle.CopyVectorComponents<N>(components);
		for (int i = 0; i < array._count; ++i)
		{
			float v[N];
			array.VectorAt(i).CopyVectorComponents<N>(v);
			int j = 0;
			while (j < N && v[j] == components[j]) ++j;
			if (j == N) return i;
		}
		return -1;
	}
	static int SequenceFind(CNeoVMWorker* pN, ValueRef pVar, ValueRef value)
	{
		if (pVar.GetType() == VAR_LIST)
		{
			ListInfo* list = pVar->_lst;
			if (list->_layout.element == value.GetType())
			{
				switch (list->_layout.element)
				{
				case VAR_INT:
					for (int i = 0; i < list->_itemCount; ++i) if (list->DataAt(i)->_int == value->_int) return i;
					return -1;
				case VAR_FLOAT:
					for (int i = 0; i < list->_itemCount; ++i) if (list->DataAt(i)->_float == value->_float) return i;
					return -1;
				case VAR_BOOL:
					for (int i = 0; i < list->_itemCount; ++i) if (list->DataAt(i)->_bl == value->_bl) return i;
					return -1;
				default: break;
				}
			}
			for (int i = 0; i < list->GetCount(); ++i)
				if (CollectionValueEquals(pN, list->At(i), value)) return i;
			return -1;
		}
		const ArrayInfo& a = *pVar->_array;
		switch (a._elementType)
		{
		case NeoArrayElementType::Bool:
			if (value.GetType() == VAR_BOOL)
				for (int i = 0; i < a._count; ++i)
					if (a.GetBool(i) == value->_bl) return i;
			break;
		case NeoArrayElementType::Int:
			if (value.GetType() == VAR_INT) return FindNumber(a.IntData(), a._count, value->_int);
			if (value.GetType() == VAR_FLOAT) return FindNumber(a.IntData(), a._count, value->_float);
			break;
		case NeoArrayElementType::Float:
			if (value.IsNumber()) return FindNumber(a.FloatData(), a._count, value.GetFloatNumber());
			break;
		case NeoArrayElementType::Vector2: return FindVector<2>(a, value);
		case NeoArrayElementType::Vector3: return FindVector<3>(a, value);
		case NeoArrayElementType::Vector4: return FindVector<4>(a, value);
		case NeoArrayElementType::Int32:
			if (value.IsNumber()) return FindNumber(a.Int32Data(), a._count, value.GetFloatNumber());
			break;
		case NeoArrayElementType::Float32:
			if (value.IsNumber()) return FindNumber(a.Float32Data(), a._count, value.GetFloatNumber());
			break;
		}
		return -1;
	}
	static bool Sequence_find(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(!(args != 1 || (pVar.GetType() != VAR_LIST && pVar.GetType() != VAR_ARRAY)));
		pN->ReturnValue(SequenceFind(pN, pVar, pN->GetStack(1)));
		return true;
	}
	static bool Sequence_contains(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(!(args != 1 || (pVar.GetType() != VAR_LIST && pVar.GetType() != VAR_ARRAY)));
		pN->ReturnValue(SequenceFind(pN, pVar, pN->GetStack(1)) >= 0);
		return true;
	}
	static bool Array_copy_from(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_ARRAY && args == 4);
		ValueRef source = pN->GetStack(1);
		if (source.GetType() == VAR_NONE)
		{
			pN->SetError("cannot copy from a null array");
			return false;
		}
		ArrayInfo* src = source->_array;
		ArrayInfo* dst = pVar->_array;
		assert(src->_elementType == dst->_elementType);
		const NS_INT from = pN->GetStack(2)->_int;
		const NS_INT to = pN->GetStack(3)->_int;
		const NS_INT count = pN->GetStack(4)->_int;
		// 원소를 쓰기 전에 두 범위를 모두 검사한다. 시작과 개수를 더하면 정수 범위를 넘을 수 있다.
		if (from < 0 || to < 0 || count < 0 || count > src->_count - from || count > dst->_count - to)
		{
			pN->SetError("array.copy_from range out of bounds");
			return false;
		}
		if (count > 0 && (src != dst || from != to))
		{
			const int s = static_cast<int>(from), d = static_cast<int>(to), n = static_cast<int>(count);
			const bool backward = src == dst && d > s && d - s < n;
			switch (dst->_elementType)
			{
			case NeoArrayElementType::Bool:
				if (((s | d | n) & 7) == 0)
					std::memmove(dst->BoolBits() + d / 8, src->BoolBits() + s / 8, n / 8);
				else
					for (int i = 0; i < n; ++i)
					{
						const int offset = backward ? n - 1 - i : i;
						dst->SetBool(d + offset, src->GetBool(s + offset));
					}
				break;
			case NeoArrayElementType::Int:
				std::memmove(dst->IntData() + d, src->IntData() + s, n * sizeof(NS_INT));
				break;
			case NeoArrayElementType::Float:
				std::memmove(dst->FloatData() + d, src->FloatData() + s, n * sizeof(NS_FLOAT));
				break;
			case NeoArrayElementType::Vector2:
			case NeoArrayElementType::Vector3:
			case NeoArrayElementType::Vector4:
				std::memmove(dst->VectorAt(d).Data(), src->VectorAt(s).Data(),
					static_cast<size_t>(n) * dst->VectorStride() * sizeof(VarInfo));
				break;
			case NeoArrayElementType::Int32:
				std::memmove(dst->Int32Data() + d, src->Int32Data() + s, n * sizeof(int32_t));
				break;
			case NeoArrayElementType::Float32:
				std::memmove(dst->Float32Data() + d, src->Float32Data() + s, n * sizeof(float));
				break;
			}
		}
		pN->ReturnValue();
		return true;
	}
	static bool Array_fill(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_ARRAY && args == 1);
		ArrayInfo* array = pVar->_array;
		ValueRef value = pN->GetStack(1);
		if (!array->CanAssignValue(value))
		{
			pN->SetArrayAssignError(array, value);
			return false;
		}
		HeldValue held(pN, value);
		// 기존 원소만 바꾸며, resize가 사용할 생성 시 초기값은 보존한다.
		array->FillChecked(held.value);
		pN->ReturnValue();
		return true;
	}
	static bool Set_add(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_SET && args == 1);
		if (pN->GetStack(1).GetType() == VAR_NONE) { pN->SetError("set element cannot be null"); return false; }
		HeldValue receiver(pN, pVar);
		SetInfo* set = receiver.value._set;
		const int before = set->GetCount();
		if (!set->Insert(pN->GetStack(1))) return false;
		pN->ReturnValue(set->GetCount() != before);
		return true;
	}
	static bool Set_remove(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_SET && args == 1);
		HeldValue receiver(pN, pVar), key(pN, pN->GetStack(1));
		SetInfo* set = receiver.value._set;
		const int before = set->GetCount();
		set->Remove(&key.value);
		pN->ReturnValue(set->GetCount() != before);
		return true;
	}
	static bool Set_contains(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_SET && args == 1);
		pN->ReturnValue(pVar->_set->Find(pN->GetStack(1)));
		return true;
	}
	enum class SetOperation { Intersection, Union, Difference };
	static bool CombineSets(CNeoVMWorker* pN, ValueRef receiver, short args, SetOperation op, const char* method)
	{
		assert(receiver.GetType() == VAR_SET && args == 1);
		ValueRef other = pN->GetStack(1);
		if (other.GetType() == VAR_NONE) return pN->NullArgumentError(method, "other");
		assert(other.GetType() == VAR_SET);

		// 결과 슬롯이 입력과 겹쳐도 두 집합이 순회 중에 해제되지 않도록 보관한다.
		HeldValue left(pN, receiver), right(pN, other);
		SetInfo* a = left.value._set;
		SetInfo* b = right.value._set;
		SetInfo* result = pN->GetVM()->SetAlloc(a->_element);
		pN->Var_SetSet(pN->GetStack(0), result);
		if (op == SetOperation::Intersection && a->GetCount() > b->GetCount()) std::swap(a, b);
		result->Reserve(a->GetCount());
		for (CollectionIterator it = a->FirstNode(); it._pSetNode; a->NextNode(it))
		{
			ValueRef key = a->Key(it._pSetNode->data);
			if (op != SetOperation::Union && b->Find(key) != (op == SetOperation::Intersection)) continue;
			if (!result->Insert(key)) return false;
		}
		if (op == SetOperation::Union && a != b)
			for (CollectionIterator it = b->FirstNode(); it._pSetNode; b->NextNode(it))
				if (!result->Insert(b->Key(it._pSetNode->data))) return false;
		return true;
	}
	static bool Set_intersection(CNeoVMWorker* pN, ValueRef receiver, short args)
	{
		return CombineSets(pN, receiver, args, SetOperation::Intersection, "set.intersection");
	}
	static bool Set_union(CNeoVMWorker* pN, ValueRef receiver, short args)
	{
		return CombineSets(pN, receiver, args, SetOperation::Union, "set.union");
	}
	static bool Set_difference(CNeoVMWorker* pN, ValueRef receiver, short args)
	{
		return CombineSets(pN, receiver, args, SetOperation::Difference, "set.difference");
	}
	static bool Set_values(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_SET && args == 0);
		HeldValue receiver(pN, pVar);
		SetInfo* source = receiver.value._set;
		ListInfo* dest = pN->GetVM()->ListAlloc(0, ListLayout(ListRole::Sequence, source->_element));
		pN->Var_SetList(pN->GetStack(0), dest);
		dest->Resize(source->GetCount());
		int index = 0;
		for (CollectionIterator it = source->FirstNode(); it._pSetNode; source->NextNode(it))
			dest->SetValue(index++, source->Key(it._pSetNode->data));
		return true;
	}
	static bool Map_contains(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_MAP && args == 1);
		pN->ReturnValue(pVar->_tbl->Find(pN->GetStack(1)) != nullptr);
		return true;
	}
	// 키가 있으면 두 번째 인자 슬롯(Out)에 값을 쓰고 true 를 돌려준다. 없으면 슬롯을 건드리지 않으므로 호출자의
	// 변수는 원래 값을 유지한다. 값이 null 인 키도 있는 것으로 본다.
	static bool Map_try_get(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_MAP && args == 2);
		ValueRef found = pVar->_tbl->Find(pN->GetStack(1));
		const bool exists = found != nullptr;
		if (exists) pN->Move(pN->GetStack(2), found);
		pN->ReturnValue(exists);
		return true;
	}
	static bool Map_remove(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_MAP && args == 1);
		HeldValue receiver(pN, pVar), key(pN, pN->GetStack(1));
		MapInfo* map = receiver.value._tbl;
		const int before = map->GetCount();
		map->Remove(&key.value);
		pN->ReturnValue(map->GetCount() != before);
		return true;
	}
	static bool Collection_clone(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);
		// 반환 슬롯과 수신자가 겹쳐도 원본은 유지한다. 중첩 컨테이너는 얕게 공유한다.
		HeldValue receiver(pN, pVar);
		CNeoVM* vm = pN->GetVM();
		switch (receiver.value.GetType())
		{
		case VAR_ARRAY:
		{
			ArrayInfo* source = receiver.value._array;
			BoundaryValue initial;
			switch (source->_elementType)
			{
			case NeoArrayElementType::Bool: initial = BoundaryValue(VAR_BOOL); initial._bl = source->_initialBool; break;
			case NeoArrayElementType::Int: initial = BoundaryValue(VAR_INT); initial._int = source->_initialInt; break;
			case NeoArrayElementType::Float: initial = BoundaryValue(VAR_FLOAT); initial._float = source->_initialFloat; break;
			case NeoArrayElementType::Vector2:
			case NeoArrayElementType::Vector3:
			case NeoArrayElementType::Vector4: initial = BoundaryValue(ValueRef(source->_initialVector, source->VectorType())); break;
			case NeoArrayElementType::Int32: initial = BoundaryValue(VAR_INT); initial._int = source->_initialInt; break;
			case NeoArrayElementType::Float32: initial = BoundaryValue(VAR_FLOAT); initial._float = source->_initialFloat; break;
			}
			ArrayInfo* dest = vm->ArrayAlloc(source->_elementType, source->_count, initial);
			if (dest == nullptr) return false;
			pN->Var_SetArray(pN->GetStack(0), dest);
			if (source->VectorDimension() != 0)
			{
				for (int i = 0; i < source->_count; ++i) dest->AssignValue(i, source->VectorAt(i));
			}
			else if (source->_count != 0) memcpy(dest->_data, source->_data, dest->BufferBytes());
			break;
		}
		case VAR_MAP:
		{
			MapInfo* source = receiver.value._tbl;
			MapInfo* dest = vm->TableAlloc(0, source->_layout);
			pN->Var_SetTable(pN->GetStack(0), dest);
			dest->Reserve(source->GetCount());
			for (CollectionIterator it = source->FirstNode(); it._pTableNode; source->NextNode(it))
			{
				MapData* data = it._pTableNode->data;
				ValueRef slot = dest->Insert(source->Key(data));
				if (slot == nullptr) return false;
				if (source->Value(data).IsContainerType()) dest->MarkContainerChild();
				vm->Move(slot, source->Value(data));
			}
			break;
		}
		case VAR_LIST:
		{
			ListInfo* source = receiver.value._lst;
			ListInfo* dest = vm->ListAlloc(source->GetCount(), source->_layout);
			pN->Var_SetList(pN->GetStack(0), dest);
			// ListAlloc은 필드 수까지 일치해야 원본 배치를 적용한다. 벡터의 두 번째 슬롯도 복사한다.
			const RecordLayout* record = dest->_layout.record.get();
			if (record && record->owned.empty())
				std::memcpy(dest->_Bucket, source->_Bucket, sizeof(VarInfo) * record->cells);
			else
				for (int i = 0; i < source->GetCount(); ++i) dest->SetValue(i, source->GetValue(i));
			break;
		}
		case VAR_SET:
		{
			SetInfo* source = receiver.value._set;
			SetInfo* dest = vm->SetAlloc(source->_element);
			pN->Var_SetSet(pN->GetStack(0), dest);
			dest->Reserve(source->GetCount());
			for (CollectionIterator it = source->FirstNode(); it._pSetNode; source->NextNode(it))
				if (!dest->Insert(source->Key(it._pSetNode->data))) return false;
			break;
		}
		default: return false;
		}
		return true;
	}
	static bool List_concat(CNeoVMWorker* pN, ValueRef receiver, short args)
	{
		assert(receiver.GetType() == VAR_LIST && args == 1);
		ValueRef other = pN->GetStack(1);
		if (other.GetType() == VAR_NONE) return pN->NullArgumentError("list.concat", "other");
		assert(other.GetType() == VAR_LIST);
		HeldValue left(pN, receiver), right(pN, other);
		ListInfo* a = left.value._lst;
		ListInfo* b = right.value._lst;
		const int first = a->GetCount(), second = b->GetCount();
		if (second > (std::numeric_limits<int>::max)() - first)
		{
			pN->SetError("list.concat exceeds the list length limit");
			return false;
		}
		ListInfo* result = pN->GetVM()->ListAlloc(0, a->_layout);
		pN->Var_SetList(pN->GetStack(0), result);
		result->Resize(first + second);
		for (int i = 0; i < first; ++i) result->SetValue(i, a->GetValue(i));
		for (int i = 0; i < second; ++i) result->SetValue(first + i, b->GetValue(i));
		return true;
	}
	static bool List_resize(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_LIST);
		assert((args == 1 || args == 2) && pN->GetStack(1).GetType() == VAR_INT);

		int size;
		if (!ReadCollectionSize(pN, 1, size)) return false;
		// 기존 이미지와 구조체 복사 헬퍼는 길이만 넘긴다.
		if (args == 1) pVar->_lst->Resize(size);
		else if (!pVar->_lst->ResizeFilled(size, pN->GetStack(2))) return false;
		pN->ReturnValue();
		return true;
	}
	static bool List_len(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_LIST);
		assert(args == 0);

		pN->ReturnValue((int)pVar->_lst->GetCount());
		return true;
	}
	static bool Array_len(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_ARRAY);
		assert(args == 0);

		pN->ReturnValue(pVar->_array->_count);
		return true;
	}
	static bool Array_resize(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_ARRAY);
		assert(args == 1 && pN->GetStack(1).GetType() == VAR_INT);

		int size;
		if (!ReadCollectionSize(pN, 1, size)) return false;
		pN->GetVM()->ArrayResize(pVar->_array, size);
		pN->ReturnValue();
		return true;
	}
	static bool Array_append(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_ARRAY);
		assert(args == 1);

		ArrayInfo* array = pVar->_array;
		ValueRef value = pN->GetStack(1);
		if (array->CanAssignValue(value) == false)
		{
			pN->SetArrayAssignError(array, value);
			return false;
		}
		if (array->_count == INT32_MAX)
			return false;

		const int index = array->_count;
		pN->GetVM()->ArrayResize(array, index + 1);
		array->AssignValue(index, value);
		pN->ReturnValue();
		return true;
	}
	static bool List_append(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_LIST);
		if (args == 1)
		{
			pVar->_lst->InsertLast(pN->GetStack(1));
			pN->ReturnValue();
			return true;
		}
		else if (args == 2)
		{
			ValueRef pIndex = pN->GetStack(2);
			assert(pIndex.GetType() == VAR_INT);
			if (!pVar->_lst->Insert(NeoNarrowInt(pIndex->_int), pN->GetStack(1)))
			{
				pN->SetError(RTE_LIST_APPEND_INDEX);
				return false;
			}
			pN->ReturnValue();
			return true;
		}
		return false;
	}
	static bool List_insert(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_LIST && args == 2);
		ValueRef index = pN->GetStack(1);
		assert(index.GetType() == VAR_INT);
		if (!pVar->_lst->Insert(NeoNarrowInt(index->_int), pN->GetStack(2)))
		{
			pN->SetError(RTE_LIST_INSERT_INDEX);
			return false;
		}
		pN->ReturnValue();
		return true;
	}
	static bool ListRemoveAt(CNeoVMWorker* pN, ValueRef pVar, int offset, bool swapLast)
	{
		HeldValue receiver(pN, pVar);
		ListInfo* list = receiver.value._lst;
		ValueRef item = list->GetValue(offset);
		if (item == nullptr)
		{
			pN->SetError("list remove index out of range");
			return false;
		}
		// 삭제할 값과 수신자를 보존해 자기 참조와 반환 슬롯 중첩을 처리한다.
		HeldValue removed(pN, item);
		if (swapLast)
		{
			const int last = list->GetCount() - 1;
			if (offset != last) list->SetValue(offset, list->GetValue(last));
			list->Resize(last);
		}
		else list->Remove(offset);
		pN->ReturnValue(&removed.value);
		return true;
	}
	static bool List_remove(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_LIST && args == 1 && pN->GetStack(1).GetType() == VAR_INT);
		return ListRemoveAt(pN, pVar, NeoNarrowInt(pN->GetStack(1)->_int), false);
	}
	static bool List_remove_swap(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_LIST && args == 1 && pN->GetStack(1).GetType() == VAR_INT);
		return ListRemoveAt(pN, pVar, NeoNarrowInt(pN->GetStack(1)->_int), true);
	}
	static bool List_pop(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_LIST && args == 0);
		const int count = pVar->_lst->GetCount();
		if (count == 0)
		{
			pN->SetError("cannot pop an empty list");
			return false;
		}
		return ListRemoveAt(pN, pVar, count - 1, false);
	}
	static bool List_sort(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_LIST && args == 1);
		ValueRef compare = pN->GetStack(1);
		assert(compare.GetType() == VAR_NONE || compare.GetType() == VAR_FUN || compare.GetType() == VAR_CLOSURE);
		if (compare.GetType() == VAR_NONE) return pN->NullArgumentError("list.sort", "comparator");
		// The native sort cannot suspend and resume its C++ frame. Never disable
		// a host's time limit to run a comparator: it may loop forever.
		if (pN->IsSynchronousExecutionLimited())
		{
			pN->SetError("list.sort is not allowed during time-limited execution");
			return false;
		}
		HeldValue receiver(pN, pVar), callback(pN, compare);
		// A synchronous native sort cannot preserve its C++ frame across a
		// script suspension or coroutine switch. Use the VM's nested-call guard.
		struct SynchronousCall
		{
			CNeoVMWorker* worker;
			explicit SynchronousCall(CNeoVMWorker* value) : worker(value) { worker->BeginNestedScriptCall(); }
			~SynchronousCall() { worker->EndNestedScriptCall(); }
		} synchronousCall(pN);
		ListInfo* list = receiver.value._lst;
		const size_t count = static_cast<size_t>(list->GetCount());
		const u32 version = list->_mutationVersion;
		struct Snapshot
		{
			CNeoVMWorker* worker;
			std::vector<BoundaryValue> values;
			~Snapshot() { for (auto& value : values) worker->Var_Release(&value); }
		} snapshot{pN, std::vector<BoundaryValue>(count)};
		std::vector<size_t> order(count), next(count);
		for (size_t i = 0; i < count; ++i)
		{
			Move_DestNoRelease(&snapshot.values[i], list->GetValue(static_cast<int>(i)));
			order[i] = i;
		}
		// Stable, bounded mergesort: even an inconsistent script comparator must
		// not violate std::sort's strict-weak-ordering precondition or read past
		// a buffer. Never retain a list bucket or VM stack pointer across calls.
		for (size_t width = 1; width < count; width *= 2)
		{
			for (size_t begin = 0; begin < count; begin += width * 2)
			{
				const size_t middle = std::min(begin + width, count);
				const size_t end = std::min(begin + width * 2, count);
				size_t left = begin, right = middle;
				for (size_t dest = begin; dest < end; ++dest)
				{
					bool takeRight = left == middle;
					if (left < middle && right < end)
					{
						BoundaryValue callArgs[2] = {snapshot.values[order[right]], snapshot.values[order[left]]};
						ValueRef result = pN->testCall(&callback.value, callArgs, 2);
						if (pN->GetVM()->IsLastErrorMsg()) return false;
						if (list->_mutationVersion != version)
						{
							pN->SetError("list was modified during sort");
							return false;
						}
						if (result == nullptr)
						{
							pN->SetError("list sort comparator must accept two arguments and return bool");
							return false;
						}
						assert(result.GetType() == VAR_BOOL);
						takeRight = result->_bl;
					}
					next[dest] = takeRight ? order[right++] : order[left++];
				}
			}
			order.swap(next);
		}
		if (count > 1)
		{
			for (size_t i = 0; i < count; ++i)
				list->SetValue(static_cast<int>(i), &snapshot.values[order[i]]);
			++list->_mutationVersion;
		}
		pN->ReturnValue();
		return true;
	}
	static bool Set_len(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_SET && args == 0);
		pN->ReturnValue(pVar->_set->GetCount());
		return true;
	}
	static bool Math_abs(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(AbsValue(v));
		return true;
	}
	static bool Math_acos(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::acos(v));
		return true;
	}
	static bool Math_asin(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::asin(v));
		return true;
	}
	static bool Math_atan(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::atan(v));
		return true;
	}
	static bool Math_ceil(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::ceil(v));
		return true;
	}
	static bool Math_floor(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::floor(v));
		return true;
	}
	static bool Math_round(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::round(v));
		return true;
	}
	static bool Math_sin(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::sin(v));
		return true;
	}
	static bool Math_cos(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::cos(v));
		return true;
	}
	static bool Math_tan(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::tan(v));
		return true;
	}
	static bool Math_log(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::log(v));
		return true;
	}
	static bool Math_log10(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::log10(v));
		return true;
	}
	static bool Math_exp(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::exp(v));
		return true;
	}
	static bool Math_pow(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);

		NS_FLOAT v1 = FloatArgument(pN, 1);
		NS_FLOAT v2 = FloatArgument(pN, 2);
		pN->ReturnValue(::pow(v1, v2));
		return true;
	}
	static bool Math_deg(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT radian = FloatArgument(pN, 1);
		pN->ReturnValue(DegValue(radian));
		return true;
	}
	static bool Math_rad(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT degree = FloatArgument(pN, 1);
		pN->ReturnValue(RadValue(degree));
		return true;
	}
	static bool Math_sqrt(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		NS_FLOAT v = FloatArgument(pN, 1);
		pN->ReturnValue(::sqrt(v));
		return true;
	}

	// ── 게임 스크립트가 자주 찾는 것들 ─────────────────────────────────────────
	//
	// atan2 가 없어서 스크립트가 사분면을 손으로 나누고 있었다. 각도·보간·거리
	// 도우미를 한 번에 넣는다. 각도는 전부 라디안이고, WrapAngle 은 (-pi, pi] 다.
	static constexpr NS_FLOAT kNsPi = (NS_FLOAT)3.14159265358979323846;
	static constexpr NS_FLOAT kNsTwoPi = (NS_FLOAT)6.28318530717958647692;

	static NS_FLOAT NsWrapAngle(NS_FLOAT a)
	{
		a = static_cast<NS_FLOAT>(::fmod(a, kNsTwoPi));
		if (a > kNsPi) a -= kNsTwoPi;
		if (a <= -kNsPi) a += kNsTwoPi;
		return a;
	}
	static double NsWrapAngleWide(double a)
	{
		// Keep the language's existing float pi/tau, but reduce before large
		// endpoints are subtracted or a small angular step is added to them.
		if (a > kNsPi || a <= -kNsPi)
		{
			a = ::fmod(a, static_cast<double>(kNsTwoPi));
			if (a > kNsPi) a -= kNsTwoPi;
			if (a <= -kNsPi) a += kNsTwoPi;
		}
		return a;
	}
	static NS_FLOAT NsAngleResult(double a)
	{
		const NS_FLOAT result = static_cast<NS_FLOAT>(NsWrapAngleWide(a));
		// Rounding a double just above -pi can land on the excluded endpoint.
		return result <= -kNsPi ? kNsPi : result;
	}
	static NS_FLOAT NsRepeat(NS_FLOAT x, NS_FLOAT length)
	{
		if (length <= (NS_FLOAT)0) return (NS_FLOAT)0;
		NS_FLOAT result = static_cast<NS_FLOAT>(::fmod(x, length));
		if (result < 0) result += length;
		// Adding a tiny negative remainder can round up to length.
		return result == (NS_FLOAT)0 || result >= length ? (NS_FLOAT)0 : result;
	}
	static NS_FLOAT NsMoveToward(NS_FLOAT cur, NS_FLOAT target, NS_FLOAT maxDelta)
	{
		NS_FLOAT d = target - cur;
		if (::fabs(d) <= maxDelta) return target;
		return cur + (d > (NS_FLOAT)0 ? maxDelta : -maxDelta);
	}

	static bool Math_atan2(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		pN->ReturnValue(::atan2(FloatArgument(pN, 1), FloatArgument(pN, 2)));
		return true;
	}
	static bool Math_hypot(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		NS_FLOAT x = FloatArgument(pN, 1);
		NS_FLOAT y = FloatArgument(pN, 2);
		pN->ReturnValue(HypotValue(x, y));
		return true;
	}
	static bool Math_fmod(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		NS_FLOAT x = FloatArgument(pN, 1);
		NS_FLOAT y = FloatArgument(pN, 2);
		pN->ReturnValue(FmodValue(x, y));
		return true;
	}
	static bool Math_trunc(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(::trunc(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_fract(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(FractValue(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_sinh(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(::sinh(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_cosh(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(::cosh(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_tanh(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(::tanh(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_IsNaN(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(std::isnan(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_IsFinite(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(std::isfinite(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_IsInfinity(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(std::isinf(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_Sign(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		NS_FLOAT x = FloatArgument(pN, 1);
		pN->ReturnValue(SignValue(x));
		return true;
	}
	static bool Math_Min(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		NS_FLOAT a = FloatArgument(pN, 1);
		NS_FLOAT b = FloatArgument(pN, 2);
		pN->ReturnValue(MinValue(a, b));
		return true;
	}
	static bool Math_Max(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		NS_FLOAT a = FloatArgument(pN, 1);
		NS_FLOAT b = FloatArgument(pN, 2);
		pN->ReturnValue(MaxValue(a, b));
		return true;
	}
	static bool Math_Repeat(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		pN->ReturnValue(NsRepeat(FloatArgument(pN, 1), FloatArgument(pN, 2)));
		return true;
	}
	static bool Math_PingPong(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		NS_FLOAT x = FloatArgument(pN, 1);
		NS_FLOAT length = FloatArgument(pN, 2);
		if (length > 0 && std::isfinite(length) && std::isfinite(x))
		{
			// 두 배 주기가 double 범위를 넘으면 유한 입력은 첫 왕복 안에 있다.
			if (length > (std::numeric_limits<double>::max)() * 0.5)
			{
				const double magnitude = ::fabs(x);
				pN->ReturnValue(magnitude <= length ? magnitude : length - (magnitude - length));
				return true;
			}
			const double period = static_cast<double>(length) * 2.0;
			const double t = ::fmod(::fabs(static_cast<double>(x)), period);
			pN->ReturnValue(static_cast<NS_FLOAT>(t <= length ? t : period - t));
			return true;
		}
		NS_FLOAT t = NsRepeat(x, length * (NS_FLOAT)2);
		pN->ReturnValue(length - ::fabs(t - length));
		return true;
	}
	static bool Math_WrapAngle(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(NsWrapAngle(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_DeltaAngle(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		const NS_FLOAT from = FloatArgument(pN, 1), to = FloatArgument(pN, 2);
		if (std::isfinite(from) && std::isfinite(to))
			pN->ReturnValue(NsAngleResult(NsWrapAngleWide(to) - NsWrapAngleWide(from)));
		else
			pN->ReturnValue(NsWrapAngle(to - from));
		return true;
	}
	static bool Math_LerpAngle(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		NS_FLOAT a = FloatArgument(pN, 1);
		NS_FLOAT b = FloatArgument(pN, 2), t = FloatArgument(pN, 3);
		if (std::isfinite(a) && std::isfinite(b) && std::isfinite(t))
		{
			if (t == 0) pN->ReturnValue(NsWrapAngle(a));
			else if (t == 1) pN->ReturnValue(NsWrapAngle(b));
			else
			{
				const double start = NsWrapAngleWide(a);
				const double delta = NsWrapAngleWide(NsWrapAngleWide(b) - start);
				// 곱이 넘칠 때만 매개변수를 한 주기 안으로 줄인다.
				const double product = delta * t;
				const double offset = std::isfinite(product) ? product : delta * ::fmod(t, kNsTwoPi / ::fabs(delta));
				pN->ReturnValue(NsAngleResult(start + NsWrapAngleWide(offset)));
			}
		}
		else
		{
			NS_FLOAT d = NsWrapAngle(b - a);
			pN->ReturnValue(NsWrapAngle(a + d * t));
		}
		return true;
	}
	static bool Math_MoveToward(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		pN->ReturnValue(NsMoveToward(FloatArgument(pN, 1), FloatArgument(pN, 2), FloatArgument(pN, 3)));
		return true;
	}
	static bool Math_MoveTowardAngle(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		NS_FLOAT cur = FloatArgument(pN, 1);
		NS_FLOAT target = FloatArgument(pN, 2), maxDelta = FloatArgument(pN, 3);
		if (std::isfinite(cur) && std::isfinite(target) && std::isfinite(maxDelta) && maxDelta >= 0)
		{
			const double start = NsWrapAngleWide(cur);
			const double delta = NsWrapAngleWide(NsWrapAngleWide(target) - start);
			pN->ReturnValue(::fabs(delta) <= maxDelta ? NsWrapAngle(target) :
				NsAngleResult(start + (delta > 0 ? static_cast<double>(maxDelta) : -static_cast<double>(maxDelta))));
		}
		else
		{
			NS_FLOAT d = NsWrapAngle(target - cur);
			pN->ReturnValue(NsWrapAngle(NsMoveToward(cur, cur + d, maxDelta)));
		}
		return true;
	}
	static bool Math_InverseLerp(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		NS_FLOAT a = FloatArgument(pN, 1);
		NS_FLOAT b = FloatArgument(pN, 2);
		NS_FLOAT v = FloatArgument(pN, 3);
		pN->ReturnValue(InverseLerpValue(a, b, v));
		return true;
	}
	static bool Math_Remap(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 5);
		NS_FLOAT v = FloatArgument(pN, 1);
		NS_FLOAT inMin = FloatArgument(pN, 2);
		NS_FLOAT inMax = FloatArgument(pN, 3);
		NS_FLOAT outMin = FloatArgument(pN, 4);
		NS_FLOAT outMax = FloatArgument(pN, 5);
		NS_FLOAT t = InverseLerpValue(inMin, inMax, v);
		pN->ReturnValue(LerpValue(outMin, outMax, t));
		return true;
	}
	static bool Math_SmoothStep(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		NS_FLOAT e0 = FloatArgument(pN, 1);
		NS_FLOAT e1 = FloatArgument(pN, 2);
		NS_FLOAT x = FloatArgument(pN, 3);
		pN->ReturnValue(SmoothStepValue(e0, e1, x));
		return true;
	}
	static bool Math_Distance2(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 4);
		NS_FLOAT dx = FloatArgument(pN, 3) - FloatArgument(pN, 1);
		NS_FLOAT dy = FloatArgument(pN, 4) - FloatArgument(pN, 2);
		pN->ReturnValue(HypotValue(dx, dy));
		return true;
	}
	static bool Math_Dot3(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		float a[3], b[3];
		ReadVec3(pN->GetStackVar(1), a);
		ReadVec3(pN->GetStackVar(2), b);
		pN->ReturnValue((NS_FLOAT)(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]));
		return true;
	}
	// float32 성분의 차와 제곱은 double 범위 안에 있다.
	static double SquaredLength3(double x, double y, double z)
	{
		return x * x + y * y + z * z;
	}
	static double SquaredDistance3(const float a[3], const float b[3])
	{
		return SquaredLength3(static_cast<double>(a[0]) - b[0],
			static_cast<double>(a[1]) - b[1], static_cast<double>(a[2]) - b[2]);
	}
	static bool Math_Length3(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		float v[3];
		ReadVec3(pN->GetStackVar(1), v);
		pN->ReturnValue(std::sqrt(SquaredLength3(v[0], v[1], v[2])));
		return true;
	}
	static bool Math_Distance3(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		float a[3], b[3];
		ReadVec3(pN->GetStackVar(1), a);
		ReadVec3(pN->GetStackVar(2), b);
		pN->ReturnValue(std::sqrt(SquaredDistance3(a, b)));
		return true;
	}
	static NS_FLOAT MathClamp01Value(NS_FLOAT v)
	{
		if (v < (NS_FLOAT)0.0) return (NS_FLOAT)0.0;
		if (v > (NS_FLOAT)1.0) return (NS_FLOAT)1.0;
		return v;
	}
	static NS_FLOAT MathClampValue(NS_FLOAT v, NS_FLOAT minValue, NS_FLOAT maxValue)
	{
		if (v < minValue) return minValue;
		if (v > maxValue) return maxValue;
		return v;
	}
	// 아래 값 함수는 수학 API 본체가 쓴다. 한 곳에서만 고친다.
	static NS_FLOAT AbsValue(NS_FLOAT v) { return ::abs(v); }
	static NS_FLOAT DegValue(NS_FLOAT radian) { return ((radian) * (180.0f / MATH_PI)); }
	static NS_FLOAT RadValue(NS_FLOAT degree) { return ((degree) * (MATH_PI / 180.0f)); }
	static NS_FLOAT HypotValue(NS_FLOAT x, NS_FLOAT y) { return std::hypot(x, y); }
	// C 의 fmod(x, 0) 은 NaN 이다. 스크립트에 NaN 을 흘리지 않는다.
	static NS_FLOAT FmodValue(NS_FLOAT x, NS_FLOAT y) { return y == (NS_FLOAT)0 ? (NS_FLOAT)0 : ::fmod(x, y); }
	static NS_FLOAT FractValue(NS_FLOAT x)
	{
		NS_FLOAT result = x - ::floor(x);
		// The exact fraction is below one, but a tiny negative input can round
		// up to one in binary32. Keep finite results inside the promised range.
		if (result == (NS_FLOAT)1.0) result = std::nextafter((NS_FLOAT)1.0, (NS_FLOAT)0.0);
		return result;
	}
	static NS_FLOAT SignValue(NS_FLOAT x) { return x > (NS_FLOAT)0 ? (NS_FLOAT)1 : (x < (NS_FLOAT)0 ? (NS_FLOAT)-1 : (NS_FLOAT)0); }
	static NS_FLOAT MinValue(NS_FLOAT a, NS_FLOAT b) { return a < b ? a : b; }
	static NS_FLOAT MaxValue(NS_FLOAT a, NS_FLOAT b) { return a > b ? a : b; }
	static NS_FLOAT SmoothStep01Value(NS_FLOAT v)
	{
		NS_FLOAT x = MathClamp01Value(v);
		return x * x * ((NS_FLOAT)3.0 - (NS_FLOAT)2.0 * x);
	}
	template<typename Float>
	static Float LerpValue(Float a, Float b, Float t)
	{
		if (t == 0) return a;
		if (t == 1) return b;
		// 부호가 다른 두 끝값의 차가 표현 범위를 벗어날 수 있다.
		if ((a < 0 && b > 0) || (a > 0 && b < 0)) return (1 - t) * a + t * b;
		// 끝값이 무한대이면 차가 무한대나 NaN이 되고, 가까운 끝값에서 더하는 식은 inf - inf 를 만든다.
		// 이때는 가중 합으로 계산해 Lerp(0, inf, t)와 Lerp(inf, 0, t)가 0 < t < 1 에서 같은 무한대가 되게 한다.
		if (!std::isfinite(b - a)) return (1 - t) * a + t * b;
		return t <= 0.5 ? a + t * (b - a) : b + (1 - t) * (a - b);
	}
	static NS_FLOAT InverseLerpValue(NS_FLOAT a, NS_FLOAT b, NS_FLOAT v)
	{
		if (a == b) return 0;
		const NS_FLOAT width = b - a;
		const NS_FLOAT offset = v - a;
		// 유한한 입력의 차가 넘치는 경우에만 분자와 분모를 같은 비율로 줄인다.
		if ((!std::isfinite(width) || !std::isfinite(offset)) &&
			std::isfinite(a) && std::isfinite(b) && std::isfinite(v))
			return (0.5 * v - 0.5 * a) / (0.5 * b - 0.5 * a);
		return offset / width;
	}
	static NS_FLOAT SmoothStepValue(NS_FLOAT e0, NS_FLOAT e1, NS_FLOAT x)
	{
		NS_FLOAT t = e1 == e0 ? (x < e0 ? (NS_FLOAT)0 : (NS_FLOAT)1) : MathClamp01Value(InverseLerpValue(e0, e1, x));
		return t * t * ((NS_FLOAT)3.0 - (NS_FLOAT)2.0 * t);
	}
	static bool Math_Clamp01(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(MathClamp01Value(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_Clamp(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		pN->ReturnValue(MathClampValue(FloatArgument(pN, 1), FloatArgument(pN, 2), FloatArgument(pN, 3)));
		return true;
	}
	static bool Math_SmoothStep01(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);
		pN->ReturnValue(SmoothStep01Value(FloatArgument(pN, 1)));
		return true;
	}
	static bool Math_Lerp(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		NS_FLOAT a = FloatArgument(pN, 1);
		NS_FLOAT b = FloatArgument(pN, 2);
		NS_FLOAT t = FloatArgument(pN, 3);
		pN->ReturnValue(LerpValue(a, b, t));
		return true;
	}
	// Read 는 BoundaryValue::GetVec* 로 벡터 값타입(VAR_VEC*)만 받는다 (리스트 폴백 없음).
	static void ReadVec3(ValueRef pVar, float out[3])
	{
		assert(pVar != nullptr && pVar.VectorComponentCount() == 3);
		pVar.CopyVectorComponents<3>(out);
	}
	// Write 는 워커 Var_SetVec3(release 처리)로 인라인 값타입을 반환한다(힙 리스트 할당 제거).
	static bool WriteVec3(CNeoVMWorker* pN, float x, float y, float z)
	{
		pN->Var_SetVec3(pN->GetReturnVar(), x, y, z);
		return true;
	}
	static void ReadQuat(ValueRef pVar, float out[4])
	{
		assert(pVar != nullptr && pVar.VectorComponentCount() == 4);
		pVar.CopyVectorComponents<4>(out);
	}
	// q 는 wxyz. 정규화한 뒤 반환한다 (인자는 건드리지 않는다 — 호출측이 계속 쓸 수 있게).
	static bool WriteQuat(CNeoVMWorker* pN, float w, float x, float y, float z)
	{
		float lenSq = w * w + x * x + y * y + z * z;
		if (lenSq < (float)0.000001)
		{
			pN->Var_SetQuat(pN->GetReturnVar(), 1.0f, 0.0f, 0.0f, 0.0f);
		}
		else
		{
			float invLen = (float)((float)1.0 / (float)::sqrt(lenSq));
			pN->Var_SetQuat(pN->GetReturnVar(), w * invLen, x * invLen, y * invLen, z * invLen);
		}
		return true;
	}
	static void Lerp3Value(CNeoVMWorker* worker, ValueRef result, const VarInfo* from, const VarInfo* to, NS_FLOAT time)
	{
		float a[3], b[3];
		std::memcpy(a, from, sizeof(a));
		std::memcpy(b, to, sizeof(b));
		const float t = NeoNarrowFloat32(time);
		worker->Var_SetVec3(result, LerpValue(a[0], b[0], t), LerpValue(a[1], b[1], t), LerpValue(a[2], b[2], t));
	}
	static bool Math_Lerp3(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		Lerp3Value(pN, pN->GetReturnVar(), pN->GetStack(1).Data(), pN->GetStack(2).Data(), FloatArgument(pN, 3));
		return true;
	}
	static bool Math_DistanceSquared3(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);

		float a[3], b[3];
		ReadVec3(pN->GetStackVar(1), a);
		ReadVec3(pN->GetStackVar(2), b);

		pN->ReturnValue(SquaredDistance3(a, b));
		return true;
	}
	static bool Math_Normalize3(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);

		float v[3], fallback[3];
		ReadVec3(pN->GetStackVar(1), v);
		ReadVec3(pN->GetStackVar(2), fallback);
		float lenSq = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
		if (lenSq < (float)0.00000001)
			return WriteVec3(pN, fallback[0], fallback[1], fallback[2]);
		if (std::isinf(lenSq) && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]))
		{
			// Only finite overflow needs the wider path. Preserve the usual float
			// calculation and its small-vector fallback threshold.
			const double x = v[0], y = v[1], z = v[2];
			const double invLen = 1.0 / ::sqrt(x * x + y * y + z * z);
			return WriteVec3(pN, static_cast<float>(x * invLen), static_cast<float>(y * invLen), static_cast<float>(z * invLen));
		}

		float invLen = (float)((float)1.0 / (float)::sqrt(lenSq));
		return WriteVec3(pN, v[0] * invLen, v[1] * invLen, v[2] * invLen);
	}
	static bool Math_Cross3(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);

		float a[3], b[3];
		ReadVec3(pN->GetStackVar(1), a);
		ReadVec3(pN->GetStackVar(2), b);
		return WriteVec3(pN,
			a[1] * b[2] - a[2] * b[1],
			a[2] * b[0] - a[0] * b[2],
			a[0] * b[1] - a[1] * b[0]);
	}
	static bool Math_RotateVectorByQuat(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);

		float q[4];   // wxyz
		ReadQuat(pN->GetStackVar(1), q);

		float v[3];
		ReadVec3(pN->GetStackVar(2), v);
		// 외적의 두 배가 float32를 넘어도 최종 회전 벡터는 표현될 수 있다.
		const double qw = q[0], qx = q[1], qy = q[2], qz = q[3];
		const double x = v[0], y = v[1], z = v[2];
		const double tx = 2 * (qy * z - qz * y);
		const double ty = 2 * (qz * x - qx * z);
		const double tz = 2 * (qx * y - qy * x);
		return WriteVec3(pN,
			NeoNarrowFloat32(x + qw * tx + (qy * tz - qz * ty)),
			NeoNarrowFloat32(y + qw * ty + (qz * tx - qx * tz)),
			NeoNarrowFloat32(z + qw * tz + (qx * ty - qy * tx)));
	}
	// 기저 축은 0이 아닌 작은 벡터도 정규화한다.
	static bool NormalizeVec3(float v[3])
	{
		const double lenSq = SquaredLength3(v[0], v[1], v[2]);
		if (lenSq == 0) return false;
		const double invLen = 1.0 / std::sqrt(lenSq);
		for (int i = 0; i < 3; ++i) v[i] = static_cast<float>(v[i] * invLen);
		return true;
	}
	static bool Math_quat_from_basis(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);

		float right[3], up[3], fwd[3];
		ReadVec3(pN->GetStackVar(1), right);
		ReadVec3(pN->GetStackVar(2), up);
		ReadVec3(pN->GetStackVar(3), fwd);
		if (NormalizeVec3(right) == false) return false;
		if (NormalizeVec3(up) == false) return false;
		if (NormalizeVec3(fwd) == false) return false;

		float m00 = right[0], m01 = up[0], m02 = fwd[0];
		float m10 = right[1], m11 = up[1], m12 = fwd[1];
		float m20 = right[2], m21 = up[2], m22 = fwd[2];
		float w, x, y, z;
		float trace = m00 + m11 + m22;
		if (trace > (float)0.0)
		{
			float s = (float)::sqrt(trace + (float)1.0) * (float)2.0;
			w = (float)0.25 * s;
			x = (m21 - m12) / s;
			y = (m02 - m20) / s;
			z = (m10 - m01) / s;
		}
		else if (m00 > m11 && m00 > m22)
		{
			float s = (float)::sqrt((float)1.0 + m00 - m11 - m22) * (float)2.0;
			w = (m21 - m12) / s;
			x = (float)0.25 * s;
			y = (m01 + m10) / s;
			z = (m02 + m20) / s;
		}
		else if (m11 > m22)
		{
			float s = (float)::sqrt((float)1.0 + m11 - m00 - m22) * (float)2.0;
			w = (m02 - m20) / s;
			x = (m01 + m10) / s;
			y = (float)0.25 * s;
			z = (m12 + m21) / s;
		}
		else
		{
			float s = (float)::sqrt((float)1.0 + m22 - m00 - m11) * (float)2.0;
			w = (m10 - m01) / s;
			x = (m02 + m20) / s;
			y = (m12 + m21) / s;
			z = (float)0.25 * s;
		}

		return WriteQuat(pN, (float)w, (float)x, (float)y, (float)z);
	}
	static bool Math_quat_slerp(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);

		float a[4], b[4];   // wxyz
		ReadQuat(pN->GetStackVar(1), a);
		ReadQuat(pN->GetStackVar(2), b);
		float t = static_cast<float>(MathClamp01Value(NeoNarrowFloat32(FloatArgument(pN, 3))));

		// 곱은 double에 정확히 들어간다. 합산 중 상쇄된 작은 항까지 반영해 최단 호의 부호를 정한다.
		double dot = 0, correction = 0;
		for (int i = 0; i < 4; ++i)
		{
			const double product = static_cast<double>(a[i]) * b[i];
			const double sum = dot + product;
			correction += std::fabs(dot) >= std::fabs(product) ? (dot - sum) + product : (product - sum) + dot;
			dot = sum;
		}
		dot += correction;
		if (dot < 0)
		{
			dot = -dot;
			b[0] = -b[0];
			b[1] = -b[1];
			b[2] = -b[2];
			b[3] = -b[3];
		}

		float scaleA;
		float scaleB;
		if (dot > (float)0.9995)
		{
			scaleA = (float)1.0 - t;
			scaleB = t;
		}
		else
		{
			float theta = (float)::acos(MathClampValue(dot, (float)-1.0, (float)1.0));
			float sinTheta = (float)::sin(theta);
			if (::fabs(sinTheta) < (float)0.000001)
			{
				scaleA = (float)1.0 - t;
				scaleB = t;
			}
			else
			{
				scaleA = (float)::sin(((float)1.0 - t) * theta) / sinTheta;
				scaleB = (float)::sin(t * theta) / sinTheta;
			}
		}

		return WriteQuat(pN,
			(float)(a[0] * scaleA + b[0] * scaleB),
			(float)(a[1] * scaleA + b[1] * scaleB),
			(float)(a[2] * scaleA + b[2] * scaleB),
			(float)(a[3] * scaleA + b[3] * scaleB));
	}
	static bool	Math_srand(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1 && pN->GetStack(1).GetType() == VAR_INT);

		int init = NeoNarrowInt(pN->GetStack(1)->_int);
		//::srand((u32)init);
		pN->m_sRand.seed(init);
		pN->ReturnValue();
		return true;
	}
	static bool	Math_rand(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);

		//pN->ReturnValue((int)::rand());
		pN->ReturnValue(pN->m_sRand.rnd());
		return true;
	}
	// 실수를 왕복 가능한 문자열로 만든다.
	//
	// 보통의 문자열 변환(".." 연결 포함)은 "%g" 라 유효숫자 6자리에서 잘린다. 화면과 로그에는
	// 그게 읽기 좋지만, 데이터 파일로 내보내면 원래 값을 되찾을 수 없다. double 은 17자리를
	// 적어야 정확히 왕복하므로 여기서는 "%.17g" 를 쓴다.
	//
	// 유한한 값은 필요할 때만 지수 표기로 넘어간다. NaN과 무한대는 JSON 숫자가 아니다.
	static bool	Math_ToStr(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		char ch[64];
		FormatRoundTripNumber(FloatArgument(pN, 1), ch);
		pN->ReturnValue(ch);
		return true;
	}
	static bool Math_Fixed(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2 && pN->GetStack(2).GetType() == VAR_INT);
		const NS_INT decimals = pN->GetStack(2)->_int;
		if (decimals < 0 || decimals > 9)
		{
			pN->SetError("math.fixed decimals must be in [0, 9]");
			return false;
		}
		char text[FixedNumberBufferSize];
		const NS_FLOAT value = FloatArgument(pN, 1);
		if (!FormatFixedNumber(value, static_cast<unsigned>(decimals), text))
			FormatNonFiniteNumber(value, text);
		pN->ReturnValue(text);
		return true;
	}
	static bool Math_Rand01(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);
		pN->ReturnValue((NS_FLOAT)pN->m_sRand.rnd() / (NS_FLOAT)32767.0);
		return true;
	}
	static bool Math_RandRange(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		NS_FLOAT a = FloatArgument(pN, 1);
		NS_FLOAT b = FloatArgument(pN, 2);
		NS_FLOAT t = (NS_FLOAT)pN->m_sRand.rnd() / (NS_FLOAT)32767.0;
		pN->ReturnValue(LerpValue(a, b, t));
		return true;
	}
	static bool Math_Hash32(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1 && pN->GetStack(1).GetType() == VAR_INT);

		// Keep the exact unsigned 32-bit overflow behavior used by native gameplay code.
		std::uint32_t value = static_cast<std::uint32_t>(pN->GetStack(1)->_int);
		value ^= value >> 16;
		value *= 0x7feb352du;
		value ^= value >> 15;
		value *= 0x846ca68bu;
		value ^= value >> 16;
		pN->ReturnValue(static_cast<int>(value));
		return true;
	}
	static int MathColorByte(NS_FLOAT value)
	{
		// 색 채널의 NaN은 0으로 변환하고, 나머지는 기존 0..1 제한과 소수부 버림을 유지한다.
		return static_cast<int>(NeoFloatToInt(MathClamp01Value(value) * (NS_FLOAT)255.0));
	}
	static bool Math_ColorRGB(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 3);
		const int r = MathColorByte(FloatArgument(pN, 1));
		const int g = MathColorByte(FloatArgument(pN, 2));
		const int b = MathColorByte(FloatArgument(pN, 3));
		const int color = -16777216 + b * 65536 + g * 256 + r;
		pN->ReturnValue(color);
		return true;
	}
	static int ColorARGBValue(NS_FLOAT alpha, NS_FLOAT red, NS_FLOAT green, NS_FLOAT blue)
	{
		const int a = MathColorByte(alpha);
		const int r = MathColorByte(red);
		const int g = MathColorByte(green);
		const int b = MathColorByte(blue);
		const int rgb = b * 65536 + g * 256 + r;
		// 각 채널은 0..255다. 알파를 먼저 부호 범위로 옮겨 int32 오버플로를 피한다.
		return a < 128 ? a * 16777216 + rgb : (a - 256) * 16777216 + rgb;
	}
	static bool Math_ColorARGB(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 4);
		pN->ReturnValue(ColorARGBValue(FloatArgument(pN, 1), FloatArgument(pN, 2),
			FloatArgument(pN, 3), FloatArgument(pN, 4)));
		return true;
	}

	static bool map_len(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_MAP);
		assert(args == 0);

		pN->ReturnValue((int)pVar->_tbl->GetCount());
		return true;
	}
	static bool map_reserve(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_MAP);
		assert(args == 1 && pN->GetStack(1).GetType() == VAR_INT);

		int size;
		if (!ReadCollectionSize(pN, 1, size)) return false;
		pVar->_tbl->Reserve(size);
		pN->ReturnValue();
		return true;
	}
	static bool map_sort(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(pVar.GetType() == VAR_MAP && args == 1);
		ValueRef compare = pN->GetStack(1);
		assert(compare.GetType() == VAR_NONE || compare.GetType() == VAR_FUN || compare.GetType() == VAR_CLOSURE);
		if (compare.GetType() == VAR_NONE) return pN->NullArgumentError("map.sort", "comparator");
		// The native sort cannot suspend and resume its C++ frame. Never disable
		// a host's time limit to run a comparator: it may loop forever.
		if (pN->IsSynchronousExecutionLimited())
		{
			pN->SetError("map.sort is not allowed during time-limited execution");
			return false;
		}
		HeldValue receiver(pN, pVar), callback(pN, compare);
		// A synchronous native sort cannot preserve its C++ frame across a
		// script suspension or coroutine switch. Use the VM's nested-call guard.
		struct SynchronousCall
		{
			CNeoVMWorker* worker;
			explicit SynchronousCall(CNeoVMWorker* value) : worker(value) { worker->BeginNestedScriptCall(); }
			~SynchronousCall() { worker->EndNestedScriptCall(); }
		} synchronousCall(pN);
		MapInfo* table = receiver.value._tbl;
		std::vector<ValueRef> slots;
		if (!table->ToListValues(slots)) return false;
		const size_t count = slots.size();
		const u32 version = table->_mutationVersion;
		struct Snapshot
		{
			CNeoVMWorker* worker;
			std::vector<BoundaryValue> values;
			~Snapshot() { for (auto& value : values) worker->Var_Release(&value); }
		} snapshot{pN, std::vector<BoundaryValue>(count)};
		std::vector<size_t> order(count), next(count);
		for (size_t i = 0; i < count; ++i)
		{
			Move_DestNoRelease(&snapshot.values[i], slots[i]);
			order[i] = i;
		}
		slots.clear(); // No bucket pointer may survive a script callback.
		// Stable, bounded mergesort: even an inconsistent script comparator must
		// not violate std::sort's strict-weak-ordering precondition or read past
		// a buffer. Never retain a list bucket or VM stack pointer across calls.
		for (size_t width = 1; width < count; width *= 2)
		{
			for (size_t begin = 0; begin < count; begin += width * 2)
			{
				const size_t middle = std::min(begin + width, count);
				const size_t end = std::min(begin + width * 2, count);
				size_t left = begin, right = middle;
				for (size_t dest = begin; dest < end; ++dest)
				{
					bool takeRight = left == middle;
					if (left < middle && right < end)
					{
						BoundaryValue callArgs[2] = {snapshot.values[order[right]], snapshot.values[order[left]]};
						ValueRef result = pN->testCall(&callback.value, callArgs, 2);
						if (pN->GetVM()->IsLastErrorMsg()) return false;
						if (table->_mutationVersion != version)
						{
							pN->SetError("map was modified during sort");
							return false;
						}
						if (result == nullptr)
						{
							pN->SetError("map sort comparator must accept two arguments");
							return false;
						}
						assert(result.GetType() == VAR_BOOL);
						takeRight = result->_bl;
					}
					next[dest] = takeRight ? order[right++] : order[left++];
				}
			}
			order.swap(next);
		}
		if (count > 1)
		{
			if (!table->ToListValues(slots) || slots.size() != count) return false;
			for (size_t i = 0; i < count; ++i)
				pN->Move(slots[i], &snapshot.values[order[i]]);
		}
		pN->ReturnValue();
		return true;
	}
	static bool map_keys(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);
		assert(pVar.GetType() == VAR_MAP);

		std::vector<ValueRef> lst;
		if (false == pVar->_tbl->ToListKeys(lst)) return false;
		
		ValueRef pRet = pN->GetStack(0);
		ListInfo* pR = pN->GetVM()->ListAlloc(0, ListLayout(ListRole::Sequence, pVar->_tbl->_layout.key));
		pN->Var_SetList(pRet, pR); // return value
		pR->Resize((int)lst.size());

		bool mayContainContainerChild = false;
		for (int i = 0; i < (int)lst.size(); i++)
		{
			mayContainContainerChild |= lst[i].IsContainerType();
			Move_DestNoRelease(pR->At(i), lst[i]);
		}
		if (mayContainContainerChild)
			pR->MarkContainerChild();
		return true;
	}
	static bool map_values(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);
		assert(pVar.GetType() == VAR_MAP);

		std::vector<ValueRef> lst;
		if (false == pVar->_tbl->ToListValues(lst)) return false;

		ValueRef pRet = pN->GetStack(0);
		ListInfo* pR = pN->GetVM()->ListAlloc(0, ListLayout(ListRole::Sequence, pVar->_tbl->_layout.value));
		pN->Var_SetList(pRet, pR); // return value
		pR->Resize((int)lst.size());

		bool mayContainContainerChild = false;
		for (int i = 0; i < (int)lst.size(); i++)
		{
			mayContainContainerChild |= lst[i].IsContainerType();
			Move_DestNoRelease(pR->At(i), lst[i]);
		}
		if (mayContainContainerChild)
			pR->MarkContainerChild();
		return true;
	}

	static bool async_get(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		if (pN->IsNativeScriptCallActive())
		{
			pN->SetErrorFormat(RTE_NESTED_NOT_ALLOWED, "async.get");
			return false;
		}
		assert(args == 3);
		assert(pVar.GetType() == VAR_ASYNC);
		AsyncInfo* pAsync = pVar->_async;
		if(pAsync->_state != ASYNC_READY) return false;

		ValueRef v1 = pN->GetStack(1);
		assert(v1.GetType() == VAR_INT);

		ValueRef v2 = pN->GetStack(2);
		assert(v2.GetType() == VAR_STRING || v2.GetType() == VAR_NONE);
		if (v2.GetType() == VAR_NONE) return pN->NullArgumentError("AsyncRequest.get", "url");

		ValueRef v3 = pN->GetStack(3);
		assert(v3.GetType() == VAR_NONE || v3.GetType() == VAR_FUN || v3.GetType() == VAR_CLOSURE);
		if (v3.GetType() == VAR_NONE) return pN->NullArgumentError("AsyncRequest.get", "callback");

		pAsync->_type = ASYNC_GET;
		pAsync->_timeout = NeoNarrowInt(v1->_int);
		pAsync->_request = v2->_str->_str;
		pAsync->_fun_index = (v3.GetType() == VAR_FUN) ? v3.FunctionIndex() : v3->_closure->_funIndex;
		pN->Move(&pAsync->_callback, v3);

		pAsync->_event.reset();
		pAsync->_state = ASYNC_PENDING;
		if (pVar.IsContainerType() || v3.IsContainerType()) pAsync->_cycleState._mayContainContainerChild = true;
		pN->Move(&pAsync->_LockReferance, pVar);
		pN->GetVM()->AddHttp_Request(pN, pAsync);
		pN->ReturnValue();
		return true;
	}
	static bool async_post(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		if (pN->IsNativeScriptCallActive())
		{
			pN->SetErrorFormat(RTE_NESTED_NOT_ALLOWED, "async.post");
			return false;
		}
		assert(args == 4);
		assert(pVar.GetType() == VAR_ASYNC);
		AsyncInfo* pAsync = pVar->_async;
		if (pAsync->_state != ASYNC_READY) return false;

		ValueRef v1 = pN->GetStack(1);
		assert(v1.GetType() == VAR_INT);

		ValueRef v2 = pN->GetStack(2);
		assert(v2.GetType() == VAR_STRING || v2.GetType() == VAR_NONE);
		if (v2.GetType() == VAR_NONE) return pN->NullArgumentError("AsyncRequest.post", "url");

		ValueRef v3 = pN->GetStack(3);
		assert(v3.GetType() == VAR_STRING || v3.GetType() == VAR_NONE);
		if (v3.GetType() == VAR_NONE) return pN->NullArgumentError("AsyncRequest.post", "body");

		ValueRef v4 = pN->GetStack(4);
		assert(v4.GetType() == VAR_NONE || v4.GetType() == VAR_FUN || v4.GetType() == VAR_CLOSURE);
		if (v4.GetType() == VAR_NONE) return pN->NullArgumentError("AsyncRequest.post", "callback");

		pAsync->_type = ASYNC_POST;
		pAsync->_timeout = NeoNarrowInt(v1->_int);
		pAsync->_request = v2->_str->_str;
		pAsync->_body = v3->_str->_str;
		pAsync->_fun_index = (v4.GetType() == VAR_FUN) ? v4.FunctionIndex() : v4->_closure->_funIndex;
		pN->Move(&pAsync->_callback, v4);

		pAsync->_event.reset();
		pAsync->_state = ASYNC_PENDING;
		if (pVar.IsContainerType() || v4.IsContainerType()) pAsync->_cycleState._mayContainContainerChild = true;
		pN->Move(&pAsync->_LockReferance, pVar);
		pN->GetVM()->AddHttp_Request(pN, pAsync);
		pN->ReturnValue();
		return true;
	}

	static bool async_add_header(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 2);
		assert(pVar.GetType() == VAR_ASYNC);
		AsyncInfo* pAsync = pVar->_async;
		if (pAsync->_state != ASYNC_READY) return false;

		ValueRef v1 = pN->GetStack(1);
		assert(v1.GetType() == VAR_STRING || v1.GetType() == VAR_NONE);
		if (v1.GetType() == VAR_NONE) return pN->NullArgumentError("AsyncRequest.add_header", "name");

		ValueRef v2 = pN->GetStack(2);
		assert(v2.GetType() == VAR_STRING || v2.GetType() == VAR_NONE);
		if (v2.GetType() == VAR_NONE) return pN->NullArgumentError("AsyncRequest.add_header", "value");

		std::pair<std::string, std::string> header = { v1->_str->_str, v2->_str->_str };
		pAsync->_headers.push_back(header);
		pN->ReturnValue();
		return true;
	}
	static bool async_wait(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		if (pN->IsNativeScriptCallActive())
		{
			pN->SetErrorFormat(RTE_NESTED_NOT_ALLOWED, "async.wait");
			return false;
		}
		assert(args == 0);
		assert(pVar.GetType() == VAR_ASYNC);
		AsyncInfo* pAsync = pVar->_async;
		if (pAsync->_state != ASYNC_PENDING)
		{
			const bool completed = pAsync->_state == ASYNC_COMPLETED;
			if (completed) pN->JumpAsyncMsg();
			pN->ReturnValue(completed);
			return true;
		}

		bool ok = pAsync->_event.wait(pAsync->_timeout);
		pN->JumpAsyncMsg();
		pN->ReturnValue(ok);
		return true;
	}
	static bool async_close(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);
		assert(pVar.GetType() == VAR_ASYNC);
		pN->ReturnValue();
		return true;
	}

	static bool io_print(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		if (args == 1)
		{
			ValueRef pArg1 = pN->GetStack(1);
			std::string str = CNeoVMWorker::ToString(pArg1);
			if(NeoVMSystem::m_pFunPrint == nullptr)
				std::cout << str.c_str() << '\n';
			else
				NeoVMSystem::m_pFunPrint(str.c_str());
			pN->ReturnValue();
			return true;
		}
		else if (args == 2)
		{
			ValueRef pArg1 = pN->GetStack(1);
			ValueRef pArg2 = pN->GetStack(2);
			std::string str1 = CNeoVMWorker::ToString(pArg1);
			std::string str2 = CNeoVMWorker::ToString(pArg2);
			if (NeoVMSystem::m_pFunPrint == nullptr)
				std::cout << str1.c_str() << str2.c_str();
			else
				NeoVMSystem::m_pFunPrint((str1 + str2).c_str());
			pN->ReturnValue();
			return true;
		}
		return false;
	}

	static bool sys_time(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);

		// time_t가 32비트인 호스트에서도 초 값을 중간에 잘라내지 않는다.
		const auto now = std::chrono::system_clock::now().time_since_epoch();
		pN->ReturnValue(static_cast<NS_INT>(std::chrono::duration_cast<std::chrono::seconds>(now).count()));
		return true;
	}
	// 변환 실패를 오류로 만들지 않는 형태. 문법과 범위 판정은 int(text)·float(text)와 같다.
	static bool sys_intOr(CNeoVMWorker* pN, ValueRef, short args)
	{
		assert(args == 2 && pN->GetStack(2).GetType() == VAR_INT);
		ValueRef text = pN->GetStack(1);
		assert(text.GetType() == VAR_STRING || text.GetType() == VAR_NONE);
		std::int64_t value = pN->GetStack(2)->_int;
		if (text.GetType() == VAR_STRING)
		{
			const std::string& source = text->_str->_str;
			std::int64_t parsed = 0;
			if (ParseIntTextStrict(source.data(), source.size(), parsed) == NumberTextStatus::Ok) value = parsed;
		}
		pN->ReturnValue(static_cast<NS_INT>(value));
		return true;
	}
	static bool sys_floatOr(CNeoVMWorker* pN, ValueRef, short args)
	{
		assert(args == 2 && pN->GetStack(2).GetType() == VAR_FLOAT);
		ValueRef text = pN->GetStack(1);
		assert(text.GetType() == VAR_STRING || text.GetType() == VAR_NONE);
		double value = pN->GetStack(2)->_float;
		if (text.GetType() == VAR_STRING)
		{
			const std::string& source = text->_str->_str;
			double parsed = 0;
			if (ParseFloatTextStrict(source.c_str(), source.size(), parsed) == NumberTextStatus::Ok) value = parsed;
		}
		pN->ReturnValue(static_cast<NS_FLOAT>(value));
		return true;
	}
	static bool DateDirective(char code, char modifier)
	{
		if (code == 0 || std::strchr("aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYzZ%", code) == nullptr)
			return false;
		if (modifier == 0) return true;
#ifdef _WIN32
		// The Windows CRT accepts # but treats unsupported E/O as an invalid
		// parameter, which may terminate the host before we can report an error.
		return modifier == '#';
#else
		if (modifier == 'E') return std::strchr("cCxXyY", code) != nullptr;
		if (modifier == 'O') return std::strchr("deHImMSuUVwWy", code) != nullptr;
		return false;
#endif
	}
	static bool DateFormat(const std::string& format, const std::tm& timeinfo, std::string& result, bool utc = false)
	{
		// Keep literal UTF-8 bytes out of locale-dependent narrow strftime.
		// Wide directive output also preserves localized month/time-zone names.
		for (size_t pos = 0; pos < format.size();)
		{
			if (format[pos] != '%')
			{
				if (format[pos] == 0 || result.size() == 79) return false;
				result += format[pos++];
				continue;
			}
			++pos;
			char modifier = 0;
			if (pos < format.size() && (format[pos] == '#' || format[pos] == 'E' || format[pos] == 'O'))
				modifier = format[pos++];
			if (pos == format.size() || !DateDirective(format[pos], modifier)) return false;
			// UTC에서는 CRT가 프로세스의 로컬 시간대를 참조하지 않도록 직접 출력한다.
			if (utc && (format[pos] == 'z' || format[pos] == 'Z'))
			{
				const std::string zone = format[pos++] == 'z' ? "+0000" : "UTC";
				if (zone.size() > 79 - result.size()) return false;
				result += zone;
				continue;
			}
			wchar_t directive[5] = {L'!', L'%', 0, 0, 0};
			int end = 2;
			if (modifier) directive[end++] = static_cast<wchar_t>(modifier);
			directive[end] = static_cast<wchar_t>(format[pos++]);
			wchar_t buffer[81];
			// A sentinel distinguishes valid empty %z/%Z output from overflow.
			const size_t count = std::wcsftime(buffer, 81, directive, &timeinfo);
			if (count == 0) return false;
			std::u16string utf16;
			for (size_t i = 1; i < count; ++i)
			{
				const u32 point = static_cast<u32>(buffer[i]);
				if (point <= 0xFFFF) utf16 += static_cast<char16_t>(point);
				else if (point <= 0x10FFFF)
				{
					utf16 += static_cast<char16_t>(0xD800 + ((point - 0x10000) >> 10));
					utf16 += static_cast<char16_t>(0xDC00 + ((point - 0x10000) & 0x3FF));
				}
				else return false;
			}
			std::string text;
			if (utf_string::UNICODE_UTF8(utf16.data(), static_cast<int>(utf16.size()), text) < 0 ||
				text.size() > 79 - result.size()) return false;
			result += text;
		}
		return true;
	}
	static bool sys_utc_date(CNeoVMWorker* worker, ValueRef, short args)
	{
		assert(args == 2 && worker->GetStack(2).GetType() == VAR_INT);
		assert(worker->GetStack(1).GetType() == VAR_STRING || worker->GetStack(1).GetType() == VAR_NONE);
		if (worker->GetStack(1).GetType() == VAR_NONE) return worker->NullArgumentError("system.utc_date", "format");
		std::tm calendar;
		if (!TimeLibrary::UtcCalendar(worker->GetStack(2)->_int, calendar))
		{
			worker->SetError("system.utc_date timestamp must be in years 1900 through 9999");
			return false;
		}
		std::string result;
		if (!DateFormat(worker->GetStack(1)->_str->_str, calendar, result, true))
		{
			worker->SetError("invalid system.utc_date format or output exceeds 79 bytes");
			return false;
		}
		worker->ReturnValue(result.c_str());
		return true;
	}
	static bool sys_date(CNeoVMWorker* worker, ValueRef, short args)
	{
		assert(args == 2 && worker->GetStack(2).GetType() == VAR_INT);
		assert(worker->GetStack(1).GetType() == VAR_STRING || worker->GetStack(1).GetType() == VAR_NONE);
		if (worker->GetStack(1).GetType() == VAR_NONE) return worker->NullArgumentError("system.date", "format");
		const NS_INT seconds = worker->GetStack(2)->_int;
		std::tm calendar = std::tm();
		bool valid = false;
#ifdef _WIN32
		// CRT가 지원하지 않는 시각은 변환 전에 거부한다. 로컬 달력은 해당 시각의 서머타임을 따른다.
		const NS_INT lastSecondOf3000 = 32535215999LL;
		if (seconds >= 0 && seconds <= lastSecondOf3000)
		{
			const __time64_t timestamp = static_cast<__time64_t>(seconds);
			valid = _localtime64_s(&calendar, &timestamp) == 0;
		}
#else
		if (seconds >= -2208988800LL && seconds <= 253402300799LL &&
			seconds >= (std::numeric_limits<std::time_t>::min)() &&
			seconds <= (std::numeric_limits<std::time_t>::max)())
		{
			const std::time_t timestamp = static_cast<std::time_t>(seconds);
			valid = localtime_r(&timestamp, &calendar) != nullptr;
		}
#endif
		if (!valid || calendar.tm_year < 0 || calendar.tm_year > 8099)
		{
			worker->SetError("system.date timestamp is outside the host local calendar range");
			return false;
		}
		std::string result;
		if (!DateFormat(worker->GetStack(1)->_str->_str, calendar, result))
		{
			worker->SetError("invalid system.date format or output exceeds 79 bytes");
			return false;
		}
		worker->ReturnValue(result.c_str());
		return true;
	}
	static bool sys_clock(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);

		pN->ReturnValue(NS_FLOAT((double)clock() / (double)CLOCKS_PER_SEC));
		return true;
	}
	static bool coroutine_create(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		ValueRef v = pN->GetStack(1);
		assert(v.GetType() == VAR_NONE || v.GetType() == VAR_FUN || v.GetType() == VAR_CLOSURE);
		if (v.GetType() == VAR_NONE) return pN->NullArgumentError("coroutine.create", "entry");

		CNeoVM* pVM = pN->GetVM();
		CoroutineInfo* pCI = pVM->CoroutineAlloc();
		pCI->_refCount = 0;
		pCI->_fun_index = (v.GetType() == VAR_FUN) ? v.FunctionIndex() : v->_closure->_funIndex;
		pN->Move(&pCI->_function, v);
		pCI->_state = COROUTINE_STATE_SUSPENDED;

		pN->ReturnValue(pCI);
		return true;
	}
	static bool coroutine_resume(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		if (pN->IsNativeScriptCallActive())
		{
			pN->SetErrorFormat(RTE_NESTED_NOT_ALLOWED, "coroutine.resume");
			return false;
		}
		assert(args >= 1);

		ValueRef v = pN->GetStack(1);
		assert(v.GetType() == VAR_COROUTINE || v.GetType() == VAR_NONE);
		if (v.GetType() == VAR_NONE) return pN->NullArgumentError("coroutine.resume", "task");

		CoroutineInfo* pCI = v->_cor;
		if (pCI->_state != COROUTINE_STATE_SUSPENDED)
		{
			pN->SetError(pCI->_state == COROUTINE_STATE_DEAD ? RTE_COROUTINE_RESUME_DEAD : RTE_COROUTINE_NOT_SUSPENDED);
			return false;
		}

		pN->m_pRegisterActive = pCI;
		pCI->_sub_state = COROUTINE_SUB_START;
		pN->ReturnValue();
		return true;
	}
	static bool coroutine_status(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		ValueRef v = pN->GetStack(1);
		assert(v.GetType() == VAR_COROUTINE || v.GetType() == VAR_NONE);
		if (v.GetType() == VAR_NONE) return pN->NullArgumentError("coroutine.status", "task");

		CNeoVM* pVM = pN->GetVM();
		switch (v->_cor->_state)
		{
		case COROUTINE_STATE_SUSPENDED:
			pN->ReturnValue(&pVM->m_sDefaultValue[NDF_SUSPENDED]);
			break;
		case COROUTINE_STATE_RUNNING:
			pN->ReturnValue(&pVM->m_sDefaultValue[NDF_RUNNING]);
			break;
		case COROUTINE_STATE_DEAD:
			pN->ReturnValue(&pVM->m_sDefaultValue[NDF_DEAD]);
			break;
		case COROUTINE_STATE_NORMAL:
			pN->ReturnValue(&pVM->m_sDefaultValue[NDF_NORMAL]);
			break;
		default:
			pN->ReturnValue();
			return false;
		}

		return true;
	}
	static bool coroutine_close(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		if (pN->IsNativeScriptCallActive())
		{
			pN->SetErrorFormat(RTE_NESTED_NOT_ALLOWED, "coroutine.close");
			return false;
		}
		assert(args < 2);

		CoroutineInfo* pCI;
		if(args == 1)
		{
			ValueRef v = pN->GetStack(1);
			assert(v.GetType() == VAR_COROUTINE || v.GetType() == VAR_NONE);
			if (v.GetType() == VAR_NONE) return pN->NullArgumentError("coroutine.close", "task");
			pCI = v->_cor;
			if(pCI->_state == COROUTINE_STATE_DEAD)
			{
				return true;
			}
		}
		else
		{
			pCI = pN->m_pCur;
		}

		if (pN->IsMainCoroutine(pCI))
		{
			pN->SetError("coroutine.close cannot close the main context");
			return false;
		}

		pN->m_pRegisterActive = pCI;
		pCI->_sub_state = COROUTINE_SUB_CLOSE;

		return true;
	}

	static bool sys_aysnc_create(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 0);

		AsyncInfo* p = pN->GetVM()->AsyncAlloc();
		pN->ReturnValue(p);
		return true;
	}	

	static bool sys_set(CNeoVMWorker* pN, ValueRef pVar, short args)
	{
		assert(args == 1);

		ValueRef pRet = pN->GetStack(0);
		ValueRef pArg1 = pN->GetStack(1);
		switch(pArg1.GetType())
		{
		case VAR_LIST:
			{
				ListInfo* pListV1 = pArg1->_lst;
				SetInfo* pSetR = pN->GetVM()->SetAlloc(pListV1->_layout.element);
				pN->Var_SetSet(pRet, pSetR);
				int sz = pListV1->GetCount();
				for (int i = 0; i < sz; i++)
				{
					if (pListV1->At(i).GetType() == VAR_NONE) { pN->SetError("set element cannot be null"); return false; }
					if (!pSetR->Insert(pListV1->At(i))) return false;
				}
				return true;
			}
		default:
			pN->SetErrorFormat(RTE_SET_UNSUPPORTED, GetDataType(pArg1.GetType()).c_str());
			return false;
		}
		pN->ReturnValue();
		return false;
	}
};



typedef bool(*TYPE_NeoLib)(CNeoVMWorker* pN, ValueRef pVar, short args);

// 내장 API 본체 표. 선언 표(NeoCoreApiTable.inc)와 같은 줄에서 만들어지므로 번호가 NeoCore::CoreApi() 와 같다.
// 이름으로 찾는 표는 없다. 컴파일러가 서명으로 검사한 호출만 이미지의 연결 이름을 거쳐 이 번호로 들어온다.
static const TYPE_NeoLib g_sApiBodies[] = {
#define NEOCORE_API(owner, declaration, flags, body, description) body,
#include "NeoCoreApiTable.inc"
#undef NEOCORE_API
};

// 값 이외의 상태에 접근하거나 오류를 보고하거나 재진입할 수 있는 본체는 제외한다.
enum class MathLeaf : u8 { None, Lerp3, Lerp, Clamp01, Min, Max, Clamp, Sin, Cos, Sqrt, ColorARGB, SmoothStep01 };

static constexpr MathLeaf MathLeafFor(TYPE_NeoLib body)
{
	return body == neo_libs::Math_Lerp3 ? MathLeaf::Lerp3 :
		body == neo_libs::Math_Lerp ? MathLeaf::Lerp :
		body == neo_libs::Math_Clamp01 ? MathLeaf::Clamp01 :
		body == neo_libs::Math_Min ? MathLeaf::Min :
		body == neo_libs::Math_Max ? MathLeaf::Max :
		body == neo_libs::Math_Clamp ? MathLeaf::Clamp :
		body == neo_libs::Math_sin ? MathLeaf::Sin :
		body == neo_libs::Math_cos ? MathLeaf::Cos :
		body == neo_libs::Math_sqrt ? MathLeaf::Sqrt :
		body == neo_libs::Math_ColorARGB ? MathLeaf::ColorARGB :
		body == neo_libs::Math_SmoothStep01 ? MathLeaf::SmoothStep01 : MathLeaf::None;
}

static const MathLeaf g_sMathLeaf[] = {
#define NEOCORE_API(owner, declaration, flags, body, description) MathLeafFor(body),
#include "NeoCoreApiTable.inc"
#undef NEOCORE_API
};

// 빌린 슬롯을 읽을 때는 등록된 인자 수와 호출 계획의 저장형이 모두 맞아야 한다.
bool CNeoVM::CanBorrowMathArgs(int index, const CallStoragePlan& plan)
{
	if (index < 0 || index >= ApiCount() || plan.keepMask) return false;
	const MathLeaf leaf = g_sMathLeaf[index];
	if (leaf == MathLeaf::None || NeoCore::CoreApi()[index].parameters.size() + 1 != plan.types.size())
		return false;
	if (leaf == MathLeaf::Lerp3)
		return plan.types.size() == 4 && plan.types[0] == VAR_VEC3 && plan.types[1] == VAR_VEC3 &&
			plan.types[2] == VAR_VEC3 && plan.types[3] == VAR_FLOAT;
	if (plan.types[0] != (leaf == MathLeaf::ColorARGB ? VAR_INT : VAR_FLOAT)) return false;
	for (size_t i = 1; i < plan.types.size(); ++i)
		if (plan.types[i] != VAR_FLOAT) return false;
	return true;
}

// 재진입이나 오류 반환 없이 인자와 결과 슬롯만 쓰는 내장 함수에 한정한다.
// 등록된 본체를 그대로 실행하므로 수학 연산과 정밀도 규칙은 한 곳에서 유지된다.
bool CNeoVMWorker::TryMathCall(int index, short args, VarInfo* window)
{
	if (index < 0 || index >= CNeoVM::ApiCount() || g_sMathLeaf[index] == MathLeaf::None) return false;
	struct RestoreWindow
	{
		VarInfo*& slot;
		VarInfo* saved;
		~RestoreWindow() { slot = saved; }
	} restore = { m_pVarStack_Pointer, m_pVarStack_Pointer };
	m_pVarStack_Pointer = window;
	const bool ok = g_sApiBodies[index](this, ValueRef(nullptr), args);
	assert(ok);
	return ok;
}

// 입력은 모두 호출 창 밖에 있다. 목적지가 입력과 같아도 쓰기 전에 모든 성분을 읽는다.
void CNeoVMWorker::CallBorrowedMath(const SVMOperation* copies, const SVMOperation& call)
{
	VarInfo* result = GetVarRaw3(call);
	const auto arg = [this, copies](int i) -> const VarInfo* { return GetVarRaw2(copies[i]); };
	const auto number = [&arg](int i) { return arg(i)->_float; };
	switch (g_sMathLeaf[call.n1])
	{
	case MathLeaf::Lerp3:
		neo_libs::Lerp3Value(this, ValueRef(result, VAR_VEC3), arg(0), arg(1), number(2));
		break;
	case MathLeaf::Lerp: result->_float = neo_libs::LerpValue(number(0), number(1), number(2)); break;
	case MathLeaf::Clamp01: result->_float = neo_libs::MathClamp01Value(number(0)); break;
	case MathLeaf::Min: result->_float = neo_libs::MinValue(number(0), number(1)); break;
	case MathLeaf::Max: result->_float = neo_libs::MaxValue(number(0), number(1)); break;
	case MathLeaf::Clamp: result->_float = neo_libs::MathClampValue(number(0), number(1), number(2)); break;
	case MathLeaf::Sin: result->_float = ::sin(number(0)); break;
	case MathLeaf::Cos: result->_float = ::cos(number(0)); break;
	case MathLeaf::Sqrt: result->_float = ::sqrt(number(0)); break;
	case MathLeaf::ColorARGB:
		result->_int = neo_libs::ColorARGBValue(number(0), number(1), number(2), number(3));
		break;
	case MathLeaf::SmoothStep01: result->_float = neo_libs::SmoothStep01Value(number(0)); break;
	default: assert(false); break;
	}
}

int CNeoVM::ApiCount()
{
	return static_cast<int>(sizeof(g_sApiBodies) / sizeof(g_sApiBodies[0]));
}

int CNeoVM::FindApiIndex(const std::string& key)
{
	const int index = NeoCore::FindCoreApiIndex(key);
	// 본체가 다른 계층에 있는 선언(JSON 변환)은 이 경로로 부를 수 없다.
	return index >= 0 && index < ApiCount() && g_sApiBodies[index] != nullptr ? index : -1;
}

bool CNeoVM::CallApi(int index, CNeoVMWorker* pWorker, ValueRef receiver, short args)
{
	if (index < 0 || index >= ApiCount() || g_sApiBodies[index] == nullptr)
		return false;
	return (*g_sApiBodies[index])(pWorker, receiver, args);
}

const char* CNeoVM::ApiName(int index)
{
	const std::vector<NeoCore::ApiDeclaration>& declarations = NeoCore::CoreApi();
	return index >= 0 && index < static_cast<int>(declarations.size()) ? declarations[index].key.c_str() : "<unknown>";
}

void CNeoVM::InitLib()
{
	// 등록부는 처음 쓸 때 한 번 만들어진다. 여러 스레드가 프로그램을 만들기 전에 미리 만들어 둔다.
	assert(static_cast<std::size_t>(ApiCount()) == NeoCore::CoreApi().size());
	(void)NeoCore::CoreApi();
}


};
