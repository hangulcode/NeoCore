#pragma once
#include "NeoStringLimits.h"
#include "NeoCoreTypes.h"
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace NeoScript
{
// 원시 JSON의 열거 순서와 선언 순서는 다르다. 변환 오류가 있는 경로만 보관하고
// 타입 검사에서 해당 필드에 도달할 때 보고한다. 경로를 표시용 문자열로 잘라서 비교하지 않는다.
struct JsonDecodeIssue;
using JsonIssuePtr = std::unique_ptr<JsonDecodeIssue>;
struct JsonDecodeIssue
{
    const char* reason = nullptr;
    std::unique_ptr<std::string> unknownField;
    std::map<std::string, JsonIssuePtr> children;

    const JsonDecodeIssue* Child(const std::string& key) const
    {
        const auto found = children.find(key);
        return found == children.end() ? nullptr : found->second.get();
    }
};

// 정적 타입이 있는 호출에서만 해독하는 동안 빌려 쓴다.
struct JsonDecodeTarget
{
    const NeoCore::TypeRegistry& types;
    NeoCore::TypeId root;
    bool lenient;
    JsonIssuePtr& issue;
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
