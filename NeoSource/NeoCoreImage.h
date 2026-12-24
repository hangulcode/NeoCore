#pragma once

#include "NeoCoreCompiler.h"
#include "NeoCoreModules.h"
#include <cstdint>
#include <vector>

namespace NeoCore
{
namespace Image
{
// 실행 주소나 객체 ID 대신 컴파일된 코드와 정적 계약만 보관한다.
struct Data
{
    StaticCompileResult checked;
    ModuleBundle bundle;
    std::string sourceName;
    bool debug = false;
    std::vector<std::uint8_t> bytecode;
};

bool Write(const Data& data, const HostSchema* schema, std::vector<std::uint8_t>& image, Error& error);
// 동기 로드 동안만 호출자의 이미지 버퍼를 빌린다. 도구에서 수정할 때는 Data가 사본을 갖는다.
struct BytecodeView
{
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
};
bool Read(const std::uint8_t* bytes, std::size_t length, const HostSchema* schema, Data& data, Error& error,
    BytecodeView* view = nullptr);
inline bool Read(const std::vector<std::uint8_t>& image, const HostSchema* schema, Data& data, Error& error,
    BytecodeView* view = nullptr)
{
    return Read(image.data(), image.size(), schema, data, error, view);
}
}
}
