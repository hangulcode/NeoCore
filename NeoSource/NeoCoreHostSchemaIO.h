#pragma once

#include "NeoCoreHostSchema.h"
#include "NeoCoreOptions.h"

namespace NeoCore
{

// 서명에서 쓰는 열거형만 가져온다. 멤버와 이름 색인은 사전 정의 표와 공유한다.
TypeId ImportHostEnum(HostSchema& schema, const PredefinedSymbols& symbols, const std::string& name);
bool ValidateHostSymbols(const HostSchema& schema, const PredefinedSymbols& symbols, std::string& error);

// 등록 직후 한 번 호출한다. 호스트 메서드가 지정한 열거형 이름도 함께 확인한다.
PredefinedSymbols PrepareHostSymbols(const HostSchema& schema, const std::vector<CompileDefine>& defines,
    const std::vector<CompileEnum>& enums, std::string& error);

struct HostSchemaDocument
{
    HostSchema schema;
    std::vector<CompileDefine> defines;
    std::vector<CompileEnum> enums;

    bool ToJson(std::string& json, std::string& error) const;
    static bool FromJson(const std::string& json, HostSchemaDocument& output, std::string& error,
        PredefinedSymbols* symbols = nullptr);
    bool SaveFile(const std::string& path, std::string& error) const;
    static bool LoadFile(const std::string& path, HostSchemaDocument& output, std::string& error,
        PredefinedSymbols* symbols = nullptr);
};

}
