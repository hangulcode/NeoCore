#pragma once
#include "NeoStringLimits.h"
#include "NeoCoreTypes.h"
#include <string>
#include <vector>

namespace NeoScript
{
// 정적 타입이 있는 호출에서만 해독하는 동안 빌려 쓴다.
struct JsonDecodeTarget
{
    const NeoCore::TypeRegistry& types;
    NeoCore::TypeId root;
    bool lenient;
};

struct JsonResult
{
    std::string error;
    std::vector<std::string> warnings;
    bool Fail(const std::string& path, const std::string& reason)
    {
        if (error.empty()) {
            char message[DiagnosticCapacity];
            FormatJsonDiagnostic(message, path.data(), path.size(), reason.data(), reason.size());
            error.assign(message);
        }
        return false;
    }
};

class CNeoVMWorker;
struct BoundaryValue;
class ValueRef;
namespace JsonInternal
{
size_t AppendPathKey(char* buffer, size_t capacity, size_t used, const std::string& key);
const char* NonFiniteFloatReason(double number);
bool Encode(const BoundaryValue& value, std::string& text, JsonResult& result, bool sortKeys,
    bool preserveNullMembers = false);
bool Decode(CNeoVMWorker& worker, const char* text, size_t size, ValueRef value,
    JsonResult& result, bool strictIntegers = true, bool requireMap = false,
    bool preserveNullMembers = false, const JsonDecodeTarget* target = nullptr);
}
}
