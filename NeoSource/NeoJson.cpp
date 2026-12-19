#include "NeoJson.h"
#include "NeoVMWorker.h"
#include "../ThirdParty/yyjson/yyjson.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>

namespace NeoScript { namespace JsonInternal {
const char* NonFiniteFloatReason(double number) {
    if (std::isnan(number)) return "non-finite float (NaN)";
    return std::signbit(number) ? "non-finite float (-Infinity)" : "non-finite float (+Infinity)";
}

size_t AppendPathKey(char* buffer, size_t capacity, size_t used, const std::string& key) {
    if (used >= capacity) return used;
    auto first = [](unsigned char c) { return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 128; };
    bool plain = !key.empty() && first(static_cast<unsigned char>(key[0]));
    for (unsigned char c : key) {
        if (!plain || !(first(c) || (c >= '0' && c <= '9'))) { plain = false; break; }
    }
    const int shown = static_cast<int>(std::min<size_t>(key.size(), capacity));
    if (plain && key.size() + 1 < capacity - used) {
        buffer[used++] = '.';
        std::memcpy(buffer + used, key.data(), key.size());
        used += key.size();
        buffer[used] = 0;
        return used;
    }
    if (plain) return AppendDiagnostic(buffer, capacity, used, ".%.*s", shown, key.c_str());

    used = AppendDiagnostic(buffer, capacity, used, "[\"");
    size_t begin = 0;
    for (size_t i = 0; i < static_cast<size_t>(shown) && used < capacity; ++i) {
        const unsigned char c = static_cast<unsigned char>(key[i]);
        if (c >= 32 && c != '"' && c != '\\') continue;
        used = AppendDiagnostic(buffer, capacity, used, "%.*s", static_cast<int>(i - begin), key.data() + begin);
        if (c < 32) used = AppendDiagnostic(buffer, capacity, used, "\\u%04x", static_cast<unsigned>(c));
        else used = AppendDiagnostic(buffer, capacity, used, "\\%c", c);
        begin = i + 1;
    }
    return AppendDiagnostic(buffer, capacity, used, "%.*s\"]", shown - static_cast<int>(begin), key.c_str() + begin);
}

namespace {
using Document = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
using MutableDocument = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>;
struct HeldValue {
    CNeoVMWorker& worker;
    BoundaryValue value;
    explicit HeldValue(CNeoVMWorker& w) : worker(w) {}
    ~HeldValue() { worker.Var_Release(&value); }
};

struct JsonPath {
    const JsonPath* parent;
    const std::string* key;
    size_t index;

    JsonPath() : parent(nullptr), key(nullptr), index(0) {}
    JsonPath(const JsonPath& p, const std::string& k) : parent(&p), key(&k), index(0) {}
    JsonPath(const JsonPath& p, size_t i) : parent(&p), key(nullptr), index(i) {}

    size_t Render(char (&buffer)[DiagnosticCapacity]) const {
        if (!parent) { buffer[0] = '$'; buffer[1] = 0; return 1; }
        const size_t used = parent->Render(buffer);
        return key ? AppendPathKey(buffer, sizeof(buffer), used, *key)
                   : AppendDiagnostic(buffer, sizeof(buffer), used, "[%zu]", index);
    }
    std::string Text() const {
        char buffer[DiagnosticCapacity];
        Render(buffer);
        return buffer;
    }
};
bool ValidString(const char* data, size_t size) {
    // Validate without creating a second copy or depending on the locale.
    for (size_t i = 0; i < size;) {
        unsigned char c = static_cast<unsigned char>(data[i++]);
        if (!c) return false;
        if (c < 128) continue;
        unsigned count, cp, minimum;
        if (c >= 0xc2 && c <= 0xdf) { count = 1; cp = c & 31; minimum = 0x80; }
        else if (c >= 0xe0 && c <= 0xef) { count = 2; cp = c & 15; minimum = 0x800; }
        else if (c >= 0xf0 && c <= 0xf4) { count = 3; cp = c & 7; minimum = 0x10000; }
        else return false;
        if (size - i < count) return false;
        while (count--) { c = static_cast<unsigned char>(data[i++]); if ((c & 0xc0) != 0x80) return false; cp = (cp << 6) | (c & 63); }
        if (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return false;
    }
    return true;
}

// This scanner runs only after a syntax error. yyjson owns JSON validation;
// the scanner recovers the enclosing key/index from its byte offset.
bool ReadDiagnosticKey(const char* token, size_t bytes, std::string& key) {
    // JSON 이스케이프 한 글자는 최대 6바이트다. 진단에 보일 접두사만 yyjson에 전달한다.
    const size_t encodedLimit = 6 * DiagnosticCapacity + 2;
    if (bytes <= encodedLimit) {
        Document doc(yyjson_read(token, bytes, 0), yyjson_doc_free);
        if (doc && yyjson_is_str(yyjson_doc_get_root(doc.get()))) {
            auto* value = yyjson_doc_get_root(doc.get());
            key.assign(yyjson_get_str(value), yyjson_get_len(value));
            return true;
        }
        return false;
    }
    std::string prefix(token, encodedLimit);
    // 자른 자리가 UTF-8 문자, 이스케이프, 서로게이트 쌍 중간이면 그 시작까지 물러난다.
    for (unsigned back = 0; back < 12; ++back) {
        prefix += '"';
        Document doc(yyjson_read(prefix.data(), prefix.size(), 0), yyjson_doc_free);
        if (doc) {
            auto* value = yyjson_doc_get_root(doc.get());
            key.assign(yyjson_get_str(value), yyjson_get_len(value));
            return true;
        }
        prefix.resize(prefix.size() - 2);
    }
    return false;
}
std::string ErrorPath(const char* text, size_t size, size_t stop) {
    struct Frame {
        Frame(bool isObject, const std::string& value) : object(isObject), path(value) {}
        bool object; std::string path, key; size_t index = 0; bool expectKey = true;
    };
    std::vector<Frame> stack;
    auto path = [&]() { if (stack.empty()) return std::string("$"); const auto& f = stack.back();
        // 키를 기다리는 동안에는 마지막으로 성공한 필드가 아니라 객체 자체를 가리킨다.
        if (f.object && f.expectKey) return f.path;
        char buffer[DiagnosticCapacity];
        const size_t used = AppendDiagnostic(buffer, sizeof(buffer), 0, "%s", f.path.c_str());
        if (f.object) AppendPathKey(buffer, sizeof(buffer), used, f.key);
        else AppendDiagnostic(buffer, sizeof(buffer), used, "[%zu]", f.index);
        return std::string(buffer); };
    size_t i = size >= 3 && std::memcmp(text, "\xef\xbb\xbf", 3) == 0 ? 3 : 0;
    while (i < size && i < stop) {
        char c = text[i];
        if (c == '"') {
            size_t begin = i++;
            bool closed = false;
            while (i < size) {
                if (text[i++] == '"') { closed = true; break; }
                if (text[i-1] == '\\' && i < size) ++i;
            }
            if (!closed || i > stop) break;
            if (!stack.empty() && stack.back().object && stack.back().expectKey)
                stack.back().expectKey = !ReadDiagnosticKey(text + begin, i - begin, stack.back().key);
        } else if (c == '{' || c == '[') {
            std::string child = path(); stack.emplace_back(c == '{', child); ++i;
            // A depth failure is reported at the first disallowed container.
            if (stack.size() > 64) return child;
        } else if (c == '}' || c == ']') { if (!stack.empty()) stack.pop_back(); ++i; }
        else if (c == ',') { if (!stack.empty()) { ++stack.back().index; stack.back().expectKey = true; } ++i; }
        else ++i;
    }
    // 마지막 쉼표 오류에서는 파서가 쉼표 자체를 오류 위치로 반환한다.
    if (!stack.empty() && stack.back().object && stop < size && text[stop] == ',') {
        size_t before = stop;
        while (before && std::strchr(" \t\r\n", text[before - 1])) --before;
        // 콜론 다음에 바로 쉼표가 오면 그 키의 값이 빠진 것이다.
        if (before && text[before - 1] != ':') stack.back().expectKey = true;
    }
    return path();
}

struct Encoder {
    yyjson_mut_doc* doc; JsonResult& result; bool sorted; bool preserveNullMembers;
    std::vector<const void*> active;
    yyjson_mut_val* Fail(const JsonPath& path, const std::string& message) { result.Fail(path.Text(), message); return nullptr; }
    yyjson_mut_val* Value(const BoundaryValue& v, const JsonPath& path, int depth) {
        switch (v.GetType()) {
        case VAR_INT: return yyjson_mut_sint(doc, v._int);
        case VAR_FLOAT: {
            if (!std::isfinite(v._float)) return Fail(path, NonFiniteFloatReason(v._float));
            auto* number = yyjson_mut_real(doc, v._float);
            return number;
        }
        case VAR_BOOL: return yyjson_mut_bool(doc, v._bl);
        case VAR_NONE: return yyjson_mut_null(doc);
        case VAR_FUN: return Fail(path, "unsupported type: function");
        case VAR_VEC: return Fail(path, "unsupported type: Vector" + std::to_string(v.VectorComponentCount()));
        case VAR_STRING: {
            const auto& s = v._str->_str;
            if (!ValidString(s.data(), s.size())) return Fail(path, "invalid UTF-8 or NUL in string");
            // Serialization is synchronous, with no callbacks or VM mutation.
            return yyjson_mut_strn(doc, s.data(), s.size());
        }
        case VAR_VEC3:
        case VAR_VEC4: return Fail(path, "unsupported type: Vector" + std::to_string(v.VectorComponentCount()));
        case VAR_FP_NATIVE: return Fail(path, "unsupported type: engine object");
        case VAR_ARRAY: return Fail(path, "unsupported type: system.array");
        case VAR_MAP:
        case VAR_LIST: {
            if (++depth > 64) return Fail(path, "container depth exceeds 64");
            const void* identity = v.GetType() == VAR_MAP ? static_cast<void*>(v._tbl) : static_cast<void*>(v._lst);
            if (std::find(active.begin(), active.end(), identity) != active.end()) return Fail(path, "cyclic reference");
            active.push_back(identity);
            yyjson_mut_val* container = v.GetType() == VAR_MAP ? yyjson_mut_obj(doc) : yyjson_mut_arr(doc);
            if (!container) throw std::bad_alloc();
            if (v.GetType() == VAR_MAP) {
                std::vector<MapData*> members;
                members.reserve(v._tbl->GetCount());
                for (int i = 0; i < v._tbl->_BucketCapa; ++i) {
                    const auto& node = v._tbl->_Bucket[i];
                    if (!IsMapNodeUsed(node)) continue;
                    if (v._tbl->Key(node.data).GetType() != VAR_STRING) {
                        result.Fail(path.Text() + "[<key>]", std::string("non-string key: ") + (v._tbl->Key(node.data).GetType() == VAR_INT ? "int" : v._tbl->Key(node.data).GetType() == VAR_FLOAT ? "float" : v._tbl->Key(node.data).GetType() == VAR_BOOL ? "bool" : "unsupported value"));
                        return nullptr;
                    }
                    members.push_back(node.data);
                }
                if (sorted) std::sort(members.begin(), members.end(), [](const MapData* a, const MapData* b) {
                    return a->key._str->_str < b->key._str->_str;
                });
                for (MapData* member : members) {
                    const auto& key = member->key._str->_str;
                    const JsonPath child(path, key);
                    if (!ValidString(key.data(), key.size())) return Fail(child, "invalid UTF-8 or NUL in key");
                    const BoundaryValue field(v._tbl->Value(member));
                    if (!preserveNullMembers && field.GetType() == VAR_NONE) continue;
                    auto* value = Value(field, child, depth); if (!value) return nullptr;
                    auto* name = yyjson_mut_strn(doc, key.data(), key.size());
                    if (!name || !yyjson_mut_obj_add(container, name, value)) throw std::bad_alloc();
                }
            } else {
                for (int i = 0; i < v._lst->GetCount(); ++i) {
                    auto* item = Value(*v._lst->GetValue(i), JsonPath(path, i), depth);
                    if (!item) return nullptr;
                    if (!yyjson_mut_arr_append(container, item)) throw std::bad_alloc();
                }
            }
            active.pop_back(); return container;
        }
        case VAR_SET: return Fail(path, "unsupported type: set");
        case VAR_CLOSURE: return Fail(path, "unsupported type: function");
        default: return Fail(path, "unsupported type: opaque VM value");
        }
    }
};

struct Decoder {
    CNeoVMWorker& worker; JsonResult& result; bool strict; bool preserveNullMembers;
    const JsonDecodeTarget* target;
    bool ScalarError(const JsonPath& path, JsonIssuePtr& issue, const char* reason) {
        if (!target) return result.Fail(path.Text(), reason);
        issue.reset(new JsonDecodeIssue);
        issue->reason = reason;
        return true;
    }
    bool Number(yyjson_val* value, ValueRef out, const JsonPath& path, NeoCore::TypeId type, JsonIssuePtr& issue) {
        if (yyjson_is_sint(value)) {
            worker.Var_SetInt(&out, yyjson_get_sint(value)); return true;
        }
        if (yyjson_is_uint(value) && yyjson_get_uint(value) <= uint64_t(INT64_MAX)) {
            worker.Var_SetInt(&out, static_cast<int64_t>(yyjson_get_uint(value))); return true;
        }

        // yyjson은 큰 양의 정수는 uint64로, 그 범위도 벗어나는 수는 원문으로 돌려준다.
        std::string token;
        if (yyjson_is_raw(value)) token.assign(yyjson_get_raw(value), yyjson_get_len(value));
        const bool wideInteger = yyjson_is_uint(value) ||
            (!token.empty() && token.find_first_of(".eE") == std::string::npos);
        const bool floatTarget = wideInteger && target && type == target->types.Float();
        if (wideInteger && !floatTarget && strict) return ScalarError(path, issue, "integer outside int64 range");

        double number;
        if (!token.empty()) {
            yyjson_val numeric; yyjson_read_err error;
            if (!yyjson_read_number(token.c_str(), &numeric, 0, nullptr, &error))
                return ScalarError(path, issue, "number outside float64 range");
            number = yyjson_get_num(&numeric);
        } else number = yyjson_get_num(value);
        if (!std::isfinite(number) || std::fabs(number) > (std::numeric_limits<NS_FLOAT>::max)())
            return ScalarError(path, issue, "number outside float64 range");
        if (wideInteger && !floatTarget) {
            const std::string where = path.Text();
            static const char reason[] = "integer outside int64 range converted to float64";
            char message[DiagnosticCapacity];
            FormatJsonDiagnostic(message, where.data(), where.size(), reason, sizeof(reason) - 1);
            result.warnings.push_back(message);
        }
        worker.Var_SetFloat(&out, static_cast<NS_FLOAT>(number)); return true;
    }
    bool Value(yyjson_val* value, ValueRef out, const JsonPath& path, int depth, NeoCore::TypeId type, JsonIssuePtr& issue) {
        using NeoCore::TypeKind;
        // 미선언 필드는 슬롯 없이 순회한다. 스칼라 변환은 생략해도 깊이와 모든 키는 검사한다.
        if (!out && !yyjson_is_arr(value) && !yyjson_is_obj(value)) return true;
        if (yyjson_is_null(value)) return true;
        if (yyjson_is_bool(value)) { worker.Var_SetBool(&out, yyjson_get_bool(value)); return true; }
        if (yyjson_is_num(value) || yyjson_is_raw(value)) return Number(value, out, path, type, issue);
        if (yyjson_is_str(value)) {
            const char* str = yyjson_get_str(value); size_t len = yyjson_get_len(value);
            if (std::memchr(str, 0, len)) return ScalarError(path, issue, "NUL in string");
            worker.Var_SetStringA(&out, std::string(str, len)); return true;
        }
        if (++depth > 64) return result.Fail(path.Text(), "container depth exceeds 64");
        const size_t size = yyjson_get_len(value);
        if (out && size > static_cast<size_t>(INT32_MAX)) return result.Fail(path.Text(), "container exceeds VM index range");
        const auto* desc = out && target ? &target->types.Get(type) : nullptr;
        if (yyjson_is_arr(value)) {
            NeoCore::TypeId element = NeoCore::InvalidType;
            if (desc) {
                switch (desc->kind) {
                case TypeKind::Vector2: case TypeKind::Vector3: case TypeKind::Vector4: case TypeKind::Quaternion:
                    element = target->types.Float(); break;
                case TypeKind::Array: case TypeKind::Array32: case TypeKind::List: case TypeKind::Set:
                    element = desc->element; break;
                default: break;
                }
            }
            auto* list = out ? worker.GetVM()->ListAlloc() : nullptr;
            if (list) { worker.Var_SetList(&out, list); list->Resize(static_cast<int>(size)); }
            size_t i, max; yyjson_val* item;
            yyjson_arr_foreach(value, i, max, item) {
                const ValueRef slot = list ? *list->GetValue(static_cast<int>(i)) : ValueRef();
                JsonIssuePtr child;
                if (!Value(item, slot, JsonPath(path, i), depth, element, child)) return false;
                if (child) {
                    if (!issue) issue.reset(new JsonDecodeIssue);
                    issue->children.emplace(std::to_string(i), std::move(child));
                }
                if (slot && slot.IsContainerType()) list->MarkContainerChild();
            }
        } else {
            const bool filter = desc && desc->kind == TypeKind::Struct;
            const size_t capacity = filter ? (std::min)(size, desc->fields.size()) : size;
            auto* map = out ? worker.GetVM()->TableAlloc(static_cast<int>(capacity)) : nullptr;
            if (map) worker.Var_SetTable(&out, map);
            size_t i, max; yyjson_val *key, *item;
            yyjson_obj_foreach(value, i, max, key, item) {
                const std::string name(yyjson_get_str(key), yyjson_get_len(key));
                const JsonPath child(path, name);
                if (name.find('\0') != std::string::npos) return result.Fail(child.Text(), "NUL in key");
                JsonIssuePtr nested;
                const auto* field = filter ? target->types.FindStructField(type, name) : nullptr;
                if (!map || (filter && !field)) {
                    if (filter && !target->lenient) {
                        if (!issue) issue.reset(new JsonDecodeIssue);
                        if (!issue->unknownField) issue->unknownField.reset(new std::string(name));
                    }
                    if (!Value(item, nullptr, child, depth, NeoCore::InvalidType, nested)) return false;
                    continue;
                }
                const auto itemType = field ? field->type :
                    desc && desc->kind == TypeKind::Map ? desc->value : NeoCore::InvalidType;
                HeldValue converted(worker), keyValue(worker);
                if (!Value(item, &converted.value, child, depth, itemType, nested)) return false;
                // 같은 키가 여러 번 나올 때 값과 오류 모두 마지막 항목을 따른다.
                if (nested) {
                    if (!issue) issue.reset(new JsonDecodeIssue);
                    issue->children[name] = std::move(nested);
                } else if (issue) issue->children.erase(name);
                worker.Var_SetStringA(&keyValue.value, name);
                if (!preserveNullMembers && converted.value.GetType() == VAR_NONE) map->Remove(&keyValue.value);
                else map->Insert(&keyValue.value, &converted.value);
            }
        }
        return true;
    }
};
}

bool Encode(const BoundaryValue& value, std::string& text, JsonResult& result, bool sortKeys, bool preserveNullMembers) {
    result = JsonResult(); text.clear();
    try {
        MutableDocument doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
        if (!doc) throw std::bad_alloc();
        Encoder encoder{doc.get(), result, sortKeys, preserveNullMembers, {}};
        auto* root = encoder.Value(value, JsonPath(), 0);
        if (!root) { if (result.error.empty()) throw std::bad_alloc(); return false; }
        yyjson_mut_doc_set_root(doc.get(), root);
        size_t size = 0; yyjson_write_err error;
        std::unique_ptr<char, decltype(&std::free)> buffer(
            yyjson_mut_write_opts(doc.get(), 0, nullptr, &size, &error), std::free);
        if (!buffer) return result.Fail("$", error.msg ? error.msg : "JSON write failed");
        text.assign(buffer.get(), size); return true;
    } catch (const std::exception& error) { return result.Fail("$", error.what()); }
}
bool Decode(CNeoVMWorker& worker, const char* text, size_t size, ValueRef value,
    JsonResult& result, bool strictIntegers, bool requireMap, bool preserveNullMembers, const JsonDecodeTarget* target) {
    result = JsonResult();
    try {
        yyjson_read_err error;
        Document doc(yyjson_read_opts(const_cast<char*>(text), size,
            YYJSON_READ_ALLOW_BOM | YYJSON_READ_BIGNUM_AS_RAW, nullptr, &error), yyjson_doc_free);
        if (!doc) return result.Fail(ErrorPath(text, size, error.pos),
            std::string(error.msg ? error.msg : "JSON read failed") + " at byte " + std::to_string(error.pos));
        auto* root = yyjson_doc_get_root(doc.get());
        if (requireMap && !yyjson_is_obj(root)) return result.Fail("$", "expected map");
        HeldValue decoded(worker); Decoder decoder{worker, result, strictIntegers, preserveNullMembers, target};
        JsonIssuePtr issue;
        if (!decoder.Value(root, &decoded.value, JsonPath(), 0, target ? target->root : NeoCore::InvalidType, issue)) return false;
        if (target) target->issue = std::move(issue);
        // Commit only a complete value. The return slot can alias an input.
        worker.Move(&value, &decoded.value); return true;
    } catch (const std::exception& error) { return result.Fail("$", error.what()); }
}
}}
