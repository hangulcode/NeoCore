#pragma once

#include "NeoProcessStorage.h"
#include <initializer_list>
#include <string>
#include <unordered_set>

namespace NeoCore
{
// 모듈에서 이름을 바꾸기 전과 파서·호스트가 선언을 검사할 때 같은 예약어 표를 쓴다.
inline const std::unordered_set<std::string>& ReservedWords()
{
    static const NeoCoreInternal::ProcessStorage<std::unordered_set<std::string>> words(std::initializer_list<std::string>{
        "var", "fun", "int", "float", "bool", "string", "void", "int32", "float32", "any",
        "null", "true", "false", "if", "else", "while", "for", "foreach", "in", "return",
        "break", "continue", "import", "as", "is", "out", "public", "export", "const", "struct",
        "enum", "class", "switch", "case", "default", "print", "tostring", "toint", "tofloat",
        "tosize", "sleep", "yield", "list", "map", "array", "array32"
    });
    return words.Get();
}

inline bool IsReserved(const std::string& name)
{
    return ReservedWords().count(name) != 0;
}

// 내장 이름도 기본적으로 모듈 접두사와 컴파일 정의 치환에서 제외한다.
// fn, set 등은 필드 이름으로 허용하므로 모든 위치에 적용되는 예약어와 구분한다.
inline const std::unordered_set<std::string>& UnprefixedNames()
{
    static const NeoCoreInternal::ProcessStorage<std::unordered_set<std::string>> names([]() -> std::unordered_set<std::string> {
        auto result = ReservedWords();
        result.insert({"set", "fn", "coroutine", "math", "system", "jobs", "Vector2", "Vector3",
            "Vector4", "Quaternion", "TimeSpan", "Stopwatch", "AsyncRequest", "JobPool", "JobResult"});
        return result;
    }());
    return names.Get();
}
}
