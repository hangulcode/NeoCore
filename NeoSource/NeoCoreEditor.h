#pragma once

#include "NeoCoreCompiler.h"

namespace NeoCore
{
// 분석 중의 타입 번호는 이 호출 안에서만 쓰고 결과에는 표시할 문자열만 남긴다.
void BuildEditorResults(TypeRegistry& types, const std::map<std::size_t, TypeId>& receivers,
    const std::map<std::string, TypeId>& variables, const std::map<std::size_t, TypeId>& constructors,
    std::size_t firstWord, const StaticEditorInputs& inputs, bool signatureHelp, StaticEditorContext& context);
}
