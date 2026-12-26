#include "NeoCore.h"
#include "../ThirdParty/yyjson/yyjson.h"
#define PCRE2_STATIC 1
#define PCRE2_CODE_UNIT_WIDTH 8
#include "../ThirdParty/pcre2/pcre2.h"
#include <cstdio>
#include <string>

// 호스트가 같은 이름의 함수를 직접 제공한다. NeoCore가 이 함수를 참조하면
// 중복 심볼로 링크가 실패하거나 아래 스크립트가 잘못된 결과를 돌려준다.
extern "C" const char* yyjson_read_number(const char*, yyjson_val*, yyjson_read_flag,
    const yyjson_alc*, yyjson_read_err*)
{
    return nullptr;
}

extern "C" pcre2_code* PCRE2_CALL_CONVENTION pcre2_compile(PCRE2_SPTR, PCRE2_SIZE, uint32_t,
    int* error, PCRE2_SIZE* offset, pcre2_compile_context*)
{
    *error = PCRE2_ERROR_BAD_OPTIONS;
    *offset = 0;
    return nullptr;
}

int main()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(
        "import system;\n"
        "export bool Check(string text, string line, string pattern) {\n"
        "  return float(text)==1.0 && system.jsonDecode<float>(text)==1.0 && line.regex_match(pattern);\n"
        "}\n", error);
    if (!program)
    {
        std::fprintf(stderr, "compile: %s\n", error.message.c_str());
        return 1;
    }
    // 두 라이브러리의 로컬 수정이 필요한 입력으로 호스트와의 분리를 확인한다.
    const std::string midpoint = "1.00000000000000011102230246251565404236316680908203125";
    using NeoCore::Scalar;
    const auto result = program->Call("Check", {Scalar::String(midpoint + std::string(800, '0')),
        Scalar::String("a\r"), Scalar::String(".+\\R")});
    if (!result.ok() || result.value.kind() != Scalar::Kind::Bool || !result.value.asBool())
    {
        std::fprintf(stderr, "bundled yyjson and PCRE2 must keep their local fixes: %s\n", result.error.message.c_str());
        return 1;
    }
    return 0;
}
