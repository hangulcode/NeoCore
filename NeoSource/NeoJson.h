#pragma once
#include "NeoStringLimits.h"
#include <string>
#include <vector>

namespace NeoScript
{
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
bool Encode(const BoundaryValue& value, std::string& text, JsonResult& result, bool sortKeys,
    bool preserveNullMembers = false);
bool Decode(CNeoVMWorker& worker, const char* text, size_t size, ValueRef value,
    JsonResult& result, bool strictIntegers = true, bool requireMap = false,
    bool preserveNullMembers = false);
}
}
