#pragma once

#include <string>

namespace NeoCore
{
// 디버그 정보는 파일마다 1 ~ 65,534 번째 줄을 적는다. 그 뒤의 줄에서 나온 위치는 파일 이름과 함께 이 값을 준다.
// 오류·호출 스택·디버거·프로파일의 줄이 이 값이면 "이 파일의 65,535 번째 줄 또는 그 뒤, 정확한 줄은 모름"이다.
const int DebugLineUnknown = 65535;

// 중단 시점의 변수 분류다. 구조체 필드와 컬렉션 원소는 Child로 전달한다.
enum class DebugVariableScope { Child, Argument, Local, Global };

struct RuntimeStackFrame
{
    std::string functionName;
    std::string sourceName;
    int line = 0;
    int column = 0;
    int functionId = -1;
    int instruction = -1;
};

struct CompileDiagnostic
{
    std::string message;
    std::string sourceName;
    int line = 0;
    int column = 0;
};
}
