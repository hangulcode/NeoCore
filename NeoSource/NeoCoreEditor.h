#pragma once

#include "NeoCoreCompiler.h"

namespace NeoCore
{
struct HostBinding;
// 같은 수신자라도 호출마다 이벤트가 다르다. 스키마 포인터는 이번 분석에서만 사용한다.
struct EditorReceiver
{
    TypeId type = InvalidType;
    const HostBinding* event = nullptr;
    TypeId bindCallback = InvalidType;
};

void BuildEditorEventNames(const HostSchema& schema, TypeId owner, const std::string& method,
    char quote, StaticEditorContext& context);
void BuildEditorResults(TypeRegistry& types, const std::map<std::size_t, EditorReceiver>& receivers,
    const std::map<std::string, TypeId>& variables, const std::map<std::size_t, TypeId>& constructors,
    std::size_t firstWord, const StaticEditorInputs& inputs, bool signatureHelp, StaticEditorContext& context);
}
