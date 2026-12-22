#pragma once
#include "NeoStringLimits.h"
#include "NeoCoreTypes.h"
#include <string>
#include <vector>

namespace NeoCoreBackend { struct ValueDomain; }

namespace NeoScript
{
// 호출자의 타입 표와 저장 배치를 해독이 끝날 때까지만 빌린다.
struct JsonDecodeTarget
{
    const NeoCore::TypeRegistry& types;
    NeoCore::TypeId root;
    bool lenient;
    NeoCoreBackend::ValueDomain& domain;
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
bool ParseCanonicalInt64(const std::string& text, std::int64_t& value);
size_t AppendPathKey(char* buffer, size_t capacity, size_t used, const std::string& key);
const char* NonFiniteFloatReason(double number);
bool Encode(const BoundaryValue& value, std::string& text, JsonResult& result, bool sortKeys,
    bool preserveNullMembers = false, const NeoCore::TypeRegistry* types = nullptr,
    NeoCore::TypeId type = NeoCore::InvalidType);
bool Decode(CNeoVMWorker& worker, const char* text, size_t size, ValueRef value,
    JsonResult& result, bool strictIntegers = true, bool requireMap = false,
    bool preserveNullMembers = false, const JsonDecodeTarget* target = nullptr);
}
}
