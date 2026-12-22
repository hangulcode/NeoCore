#include "NeoJson.h"
#include "NeoVMWorker.h"
#include "NeoCoreHostBridge.h"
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

// 한 값에 한 표기만 허용해 "01"과 "1", "-0"과 "0"이 같은 키로 합쳐지지 않게 한다.
// 음수로 누적하면 INT64_MIN도 양수로 바꾸지 않고 검사할 수 있다.
bool ParseCanonicalInt64(const std::string& text, std::int64_t& value)
{
    const bool negative = !text.empty() && text[0] == '-';
    std::size_t i = negative ? 1 : 0;
    if (i == text.size() || (text[i] == '0' && text.size() != 1)) return false;
    const std::int64_t limit = negative ? INT64_MIN : -INT64_MAX;
    std::int64_t result = 0;
    for (; i < text.size(); ++i)
    {
        const int digit = text[i] - '0';
        if (digit < 0 || digit > 9 || result < (limit + digit) / 10) return false;
        result = result * 10 - digit;
    }
    value = negative ? result : -result;
    return true;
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

    // 변환 중에는 입력과 겹칠 수 있는 반환 슬롯을 건드리지 않는다. 성공하면 임시 값의
    // 유일한 소유권을 넘겨 참조 수 증감으로 새 트리가 순환 후보가 되는 일을 막는다.
    void TransferTo(ValueRef destination) {
        worker.Var_Release(destination);
        destination.CopyPayload(&value);
        value = BoundaryValue();
    }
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
    const NeoCore::TypeRegistry* types;
    std::vector<const void*> active;
    yyjson_mut_val* Fail(const JsonPath& path, const std::string& message) { result.Fail(path.Text(), message); return nullptr; }
    // 선언된 필드와 원소를 바로 순회한다. 이종 값으로 된 임시 VM 맵이나 목록은 만들지 않는다.
    yyjson_mut_val* Real(double number, const JsonPath& path) {
        if (!std::isfinite(number)) return Fail(path, NonFiniteFloatReason(number));
        return yyjson_mut_real(doc, number);
    }
    yyjson_mut_val* ArrayItem(const ArrayInfo& array, int i, const JsonPath& path, int depth, NeoCore::TypeId element) {
        switch (array._elementType) {
        case NeoArrayElementType::Bool: return yyjson_mut_bool(doc, array.GetBool(i));
        case NeoArrayElementType::Int: return yyjson_mut_sint(doc, array.IntData()[i]);
        case NeoArrayElementType::Float: return Real(array.FloatData()[i], path);
        case NeoArrayElementType::Vector2:
        case NeoArrayElementType::Vector3:
        case NeoArrayElementType::Vector4: return Value(array.VectorAt(i), path, depth, element);
        case NeoArrayElementType::Int32: return yyjson_mut_sint(doc, array.Int32Data()[i]);
        case NeoArrayElementType::Float32: return Real(array.Float32Data()[i], path);
        default: return Fail(path, "invalid array storage");
        }
    }
    yyjson_mut_val* Value(const BoundaryValue& v, const JsonPath& path, int depth, NeoCore::TypeId type) {
        using Kind = NeoCore::TypeKind;
        const auto* desc = types ? &types->Get(type) : nullptr;
        if (desc && v.GetType() == VAR_NONE && !types->AllowsNull(type))
            return Fail(path, "null is not allowed for " + types->DiagnosticName(type));
        switch (v.GetType()) {
        case VAR_INT: return yyjson_mut_sint(doc, v._int);
        case VAR_FLOAT: return Real(v._float, path);
        case VAR_BOOL: return yyjson_mut_bool(doc, v._bl);
        case VAR_NONE: return yyjson_mut_null(doc);
        case VAR_FUN: return Fail(path, "unsupported type: function");
        case VAR_VEC:
        case VAR_VEC3:
        case VAR_VEC4: {
            if (!types) return Fail(path, "unsupported type: Vector" + std::to_string(v.VectorComponentCount()));
            if (++depth > 64) return Fail(path, "container depth exceeds 64");
            auto* array = yyjson_mut_arr(doc);
            if (!array) throw std::bad_alloc();
            for (int i = 0; i < v.VectorComponentCount(); ++i) {
                auto* number = Real(v.VectorComponent(i), JsonPath(path, i));
                if (!number) return nullptr;
                if (!yyjson_mut_arr_append(array, number)) throw std::bad_alloc();
            }
            return array;
        }
        case VAR_STRING: {
            const auto& s = v._str->_str;
            if (!ValidString(s.data(), s.size())) return Fail(path, "invalid UTF-8 or NUL in string");
            // Serialization is synchronous, with no callbacks or VM mutation.
            return yyjson_mut_strn(doc, s.data(), s.size());
        }
        case VAR_FP_NATIVE: return Fail(path, "unsupported type: engine object");
        case VAR_ARRAY:
        case VAR_MAP:
        case VAR_LIST:
        case VAR_SET: {
            if (!types && v.GetType() == VAR_ARRAY) return Fail(path, "unsupported type: system.array");
            if (!types && v.GetType() == VAR_SET) return Fail(path, "unsupported type: set");
            if (++depth > 64) return Fail(path, "container depth exceeds 64");
            const bool record = desc && desc->kind == Kind::Struct;
            const bool map = v.GetType() == VAR_MAP;
            const bool tracked = map || (!record && v.GetType() == VAR_LIST);
            if (tracked) {
                const void* identity = map ? static_cast<void*>(v._tbl) : static_cast<void*>(v._lst);
                if (std::find(active.begin(), active.end(), identity) != active.end())
                    return Fail(path, types ? "collection contains a cycle" : "cyclic reference");
                active.push_back(identity);
            }
            auto* container = map || record ? yyjson_mut_obj(doc) : yyjson_mut_arr(doc);
            if (!container) throw std::bad_alloc();
            if (map || record) {
                struct Member { std::string name; ValueRef value; NeoCore::TypeId type; };
                std::vector<Member> members;
                if (record) {
                    if (v.GetType() != VAR_LIST || static_cast<size_t>(v._lst->GetCount()) != desc->fields.size())
                        return Fail(path, "invalid struct storage");
                    for (size_t i = 0; i < desc->fields.size(); ++i) {
                        const auto& f = desc->fields[i];
                        members.push_back({f.name, v._lst->At(static_cast<int>(i)), f.type});
                    }
                } else {
                    const bool integer = desc && types->Get(desc->key).kind == Kind::Enum;
                    members.reserve(v._tbl->GetCount());
                    for (int i = 0; i < v._tbl->_BucketCapa; ++i) {
                        const auto& node = v._tbl->_Bucket[i];
                        if (!IsMapNodeUsed(node)) continue;
                        const auto key = v._tbl->Key(node.data);
                        if (!integer && key.GetType() != VAR_STRING) return Fail(path, "JSON objects require string or enum keys");
                        members.push_back({integer ? std::to_string(key->_int) : key->_str->_str,
                            v._tbl->Value(node.data), desc ? desc->value : NeoCore::InvalidType});
                    }
                }
                if (sorted) std::sort(members.begin(), members.end(), [](const Member& a, const Member& b) {
                    return a.name < b.name;
                });
                for (const auto& member : members) {
                    const auto& key = member.name;
                    const JsonPath child(path, key);
                    if (!ValidString(key.data(), key.size())) return Fail(child, "invalid UTF-8 or NUL in key");
                    if (!preserveNullMembers && member.value.GetType() == VAR_NONE) continue;
                    auto* value = Value(member.value, child, depth, member.type);
                    if (!value) return nullptr;
                    auto* name = yyjson_mut_strncpy(doc, key.data(), key.size());
                    if (!name || !yyjson_mut_obj_add(container, name, value)) throw std::bad_alloc();
                }
            } else {
                const auto element = desc ? desc->element : NeoCore::InvalidType;
                const bool set = v.GetType() == VAR_SET, array = v.GetType() == VAR_ARRAY;
                const int count = set ? v._set->_BucketCapa : array ? v._array->_count : v._lst->GetCount();
                int index = 0;
                for (int i = 0; i < count; ++i) {
                    if (set && !IsSetNodeUsed(v._set->_Bucket[i])) continue;
                    const JsonPath child(path, index++);
                    auto* item = array ? ArrayItem(*v._array, i, child, depth, element) :
                        Value(set ? v._set->Key(v._set->_Bucket[i].data) : v._lst->At(i), child, depth, element);
                    if (!item) return nullptr;
                    if (!yyjson_mut_arr_append(container, item)) throw std::bad_alloc();
                }
            }
            if (tracked) active.pop_back();
            return container;
        }
        case VAR_CLOSURE: return Fail(path, "unsupported type: function");
        default: return Fail(path, "unsupported type: opaque VM value");
        }
    }
};

struct Decoder {
    CNeoVMWorker& worker; JsonResult& result; bool strict; bool preserveNullMembers;
    const JsonDecodeTarget* target;

    bool Number(yyjson_val* value, ValueRef out, const JsonPath& path, bool floatTarget) {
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
        if (wideInteger && !floatTarget && strict) return result.Fail(path.Text(), "integer outside int64 range");

        double number;
        if (!token.empty()) {
            yyjson_val numeric; yyjson_read_err error;
            if (!yyjson_read_number(token.c_str(), &numeric, 0, nullptr, &error))
                return result.Fail(path.Text(), "number outside float64 range");
            number = yyjson_get_num(&numeric);
        } else number = yyjson_get_num(value);
        if (!std::isfinite(number) || std::fabs(number) > (std::numeric_limits<NS_FLOAT>::max)())
            return result.Fail(path.Text(), "number outside float64 range");
        if (wideInteger && !floatTarget) {
            const std::string where = path.Text();
            static const char reason[] = "integer outside int64 range converted to float64";
            char message[DiagnosticCapacity];
            FormatJsonDiagnostic(message, where.data(), where.size(), reason, sizeof(reason) - 1);
            result.warnings.push_back(message);
        }
        worker.Var_SetFloat(&out, static_cast<NS_FLOAT>(number)); return true;
    }

    using TypeId = NeoCore::TypeId;
    using Kind = NeoCore::TypeKind;
    using Desc = NeoCore::TypeDesc;

    // 키와 깊이는 스키마와 무관하다. 버리는 필드와 앞에서 덮어쓴 값도 먼저 검사한다.
    bool CheckTree(yyjson_val* value, const JsonPath& path, int depth) {
        if (!yyjson_is_ctn(value)) return true;
        if (++depth > 64) return result.Fail(path.Text(), "container depth exceeds 64");
        if (yyjson_get_len(value) > static_cast<size_t>(INT32_MAX))
            return result.Fail(path.Text(), "container exceeds VM index range");
        size_t i, max;
        yyjson_val *key, *item;
        if (yyjson_is_arr(value)) {
            yyjson_arr_foreach(value, i, max, item)
                if (yyjson_is_ctn(item) && !CheckTree(item, JsonPath(path, i), depth)) return false;
        } else {
            yyjson_obj_foreach(value, i, max, key, item) {
                const char* text = yyjson_get_str(key);
                const size_t length = yyjson_get_len(key);
                const bool nul = std::memchr(text, 0, length) != nullptr;
                if (!nul && !yyjson_is_ctn(item)) continue;
                const std::string name(text, length);
                const JsonPath child(path, name);
                if (nul) return result.Fail(child.Text(), "NUL in key");
                if (!CheckTree(item, child, depth)) return false;
            }
        }
        return true;
    }

    bool String(yyjson_val* value, ValueRef out, const JsonPath& path) {
        const char* text = yyjson_get_str(value);
        const size_t length = yyjson_get_len(value);
        if (std::memchr(text, 0, length)) return result.Fail(path.Text(), "NUL in string");
        if (out) worker.Var_SetStringA(out, std::string(text, length));
        return true;
    }

    // 입력 길이는 고유 항목 수의 상한일 뿐이다. 작은 표는 한 번에 예약하고 큰 표는
    // 실제 항목 수가 예약량을 넘을 때만 다음 구간을 확보해 반복 재해시를 줄인다.
    struct HashReservation {
        const int limit;
        int reserved;
        explicit HashReservation(yyjson_val* value)
            : limit(static_cast<int>(std::min<size_t>(yyjson_get_len(value), MAX_HASH_ITEMS))),
              reserved(std::min(limit, 256)) {}
        template<class Table>
        void Grow(Table* table) {
            if (table->GetCount() <= reserved) return;
            reserved = reserved > limit / 8 ? limit : reserved * 8;
            table->Reserve(reserved);
        }
    };

    // 문서가 알려 준 용량은 한 번에 확보하되, 해제할 길이는 변환이 시작된 슬롯까지만 늘린다.
    // 중첩 변환 도중에도 현재 슬롯이 이미 부분 값을 소유할 수 있으므로 먼저 길이에 포함한다.
    ListInfo* BeginList(ValueRef out, int capacity, const ListLayout& layout) {
        auto* list = worker.GetVM()->ListAlloc(0, layout);
        worker.Var_SetList(out, list);
        list->Reserve(capacity);
        return list;
    }

    // 타입 표가 없는 내부 호스트 호출만 태그가 있는 VM 객체를 만든다.
    bool Untyped(yyjson_val* value, ValueRef out, const JsonPath& path, int depth) {
        if (yyjson_is_null(value)) return true;
        if (yyjson_is_bool(value)) { worker.Var_SetBool(out, yyjson_get_bool(value)); return true; }
        if (yyjson_is_num(value) || yyjson_is_raw(value)) return Number(value, out, path, false);
        if (yyjson_is_str(value)) return String(value, out, path);
        if (++depth > 64) return result.Fail(path.Text(), "container depth exceeds 64");
        if (yyjson_get_len(value) > static_cast<size_t>(INT32_MAX))
            return result.Fail(path.Text(), "container exceeds VM index range");
        const int size = static_cast<int>(yyjson_get_len(value));
        size_t i, max;
        yyjson_val *key, *item;
        if (yyjson_is_arr(value)) {
            auto* list = BeginList(out, size, ListLayout());
            yyjson_arr_foreach(value, i, max, item) {
                const ValueRef slot = list->At(list->_itemCount++);
                if (!Untyped(item, slot, JsonPath(path, i), depth)) return false;
                if (slot.IsContainerType()) list->MarkContainerChild();
            }
        } else {
            HashReservation capacity(value);
            auto* map = worker.GetVM()->TableAlloc(capacity.reserved);
            worker.Var_SetTable(out, map);
            yyjson_obj_foreach(value, i, max, key, item) {
                const std::string name(yyjson_get_str(key), yyjson_get_len(key));
                const JsonPath child(path, name);
                if (name.find('\0') != std::string::npos) return result.Fail(child.Text(), "NUL in key");
                HeldValue converted(worker), keyValue(worker);
                if (!Untyped(item, &converted.value, child, depth)) return false;
                worker.Var_SetStringA(&keyValue.value, name);
                if (!preserveNullMembers && converted.value.GetType() == VAR_NONE) map->Remove(&keyValue.value);
                else if (!map->Insert(&keyValue.value, &converted.value))
                    return result.Fail(child.Text(), "could not store JSON object field");
                capacity.Grow(map);
            }
        }
        return true;
    }

    bool Vector(yyjson_val* value, ValueRef out, const JsonPath& path, TypeId type, Kind kind) {
        const size_t count = kind == Kind::Vector2 ? 2 : kind == Kind::Vector3 ? 3 : 4;
        if (!yyjson_is_arr(value) || yyjson_get_len(value) != count)
            return result.Fail(path.Text(), "expected an array of " + std::to_string(count) +
                " numbers for " + target->types.DiagnosticName(type));
        float parts[4] = {};
        size_t i, max;
        yyjson_val* item;
        yyjson_arr_foreach(value, i, max, item) {
            const JsonPath child(path, i);
            if (!yyjson_is_num(item) && !yyjson_is_raw(item)) {
                if (yyjson_is_str(item) && !String(item, nullptr, child)) return false;
                return result.Fail(child.Text(), "vector components must be numbers");
            }
            BoundaryValue number;
            if (!Number(item, &number, child, true)) return false;
            parts[i] = NeoNarrowFloat32(number.GetFloatNumber());
            if (!std::isfinite(parts[i]))
                return result.Fail(child.Text(), "vector component exceeds finite float32 range");
        }
        worker.StoreVector(out, static_cast<int>(count), parts[0], parts[1], parts[2], parts[3]);
        return true;
    }

    bool Array(yyjson_val* value, ValueRef out, const JsonPath& path, const Desc& type) {
        const bool compact = type.kind == Kind::Array32;
        NeoArrayElementType storage;
        HeldValue seed(worker);
        switch (target->types.Get(type.element).kind) {
        case Kind::Int: case Kind::Enum:
            storage = compact ? NeoArrayElementType::Int32 : NeoArrayElementType::Int;
            worker.Var_SetInt(&seed.value, 0); break;
        case Kind::Float:
            storage = compact ? NeoArrayElementType::Float32 : NeoArrayElementType::Float;
            worker.Var_SetFloat(&seed.value, 0); break;
        case Kind::Bool: storage = NeoArrayElementType::Bool; worker.Var_SetBool(&seed.value, false); break;
        case Kind::Vector2: storage = NeoArrayElementType::Vector2; worker.Var_SetVec2(&seed.value, 0, 0); break;
        case Kind::Vector3: storage = NeoArrayElementType::Vector3; worker.Var_SetVec3(&seed.value, 0, 0, 0); break;
        case Kind::Vector4: case Kind::Quaternion:
            storage = NeoArrayElementType::Vector4; worker.Var_SetVec4(&seed.value, 0, 0, 0, 0); break;
        default: return result.Fail(path.Text(), "unsupported typed array element");
        }
        auto* array = worker.GetVM()->ArrayAlloc(storage, static_cast<int>(yyjson_get_len(value)), seed.value);
        if (!array) return result.Fail(path.Text(), "could not allocate typed value");
        worker.Var_SetArray(out, array);
        size_t i, max;
        yyjson_val* item;
        yyjson_arr_foreach(value, i, max, item) {
            const JsonPath child(path, i);
            HeldValue element(worker);
            if (!Typed(item, &element.value, child, type.element)) return false;
            if (storage == NeoArrayElementType::Int32 &&
                (element.value._int < INT32_MIN || element.value._int > INT32_MAX))
                return result.Fail(child.Text(), "integer outside int32 range");
            if (storage == NeoArrayElementType::Float32 && !std::isfinite(NeoNarrowFloat32(element.value._float)))
                return result.Fail(child.Text(), "compact array element exceeds finite float32 range");
            if (!array->AssignValue(static_cast<int>(i), &element.value))
                return result.Fail(child.Text(), "could not store JSON collection element");
        }
        return true;
    }

    bool Sequence(yyjson_val* value, ValueRef out, const JsonPath& path, TypeId type, const Desc& desc) {
        if (!yyjson_is_arr(value))
            return result.Fail(path.Text(), "expected an array for " + target->types.DiagnosticName(type));
        if (desc.kind == Kind::Array || desc.kind == Kind::Array32) return Array(value, out, path, desc);
        const auto& layout = target->domain.Layout(target->types, type);
        const int size = static_cast<int>(yyjson_get_len(value));
        size_t i, max;
        yyjson_val* item;
        if (desc.kind == Kind::Set) {
            auto* set = worker.GetVM()->SetAlloc(layout.setElement);
            worker.Var_SetSet(out, set);
            HashReservation capacity(value);
            set->Reserve(capacity.reserved);
            yyjson_arr_foreach(value, i, max, item) {
                const JsonPath child(path, i);
                if (yyjson_is_null(item)) return result.Fail(child.Text(), "set element cannot be null");
                HeldValue element(worker);
                if (!Typed(item, &element.value, child, desc.element)) return false;
                if (!set->Insert(&element.value)) return result.Fail(child.Text(), "could not store JSON collection element");
                capacity.Grow(set);
            }
        } else {
            auto* list = BeginList(out, size, layout.list);
            yyjson_arr_foreach(value, i, max, item) {
                const ValueRef slot = list->At(list->_itemCount++);
                if (!Typed(item, slot, JsonPath(path, i), desc.element)) return false;
                if (slot.IsContainerType()) list->MarkContainerChild();
            }
        }
        return true;
    }

    bool Map(yyjson_val* value, ValueRef out, const JsonPath& path, TypeId type, const Desc& desc) {
        if (!yyjson_is_obj(value))
            return result.Fail(path.Text(), "expected an object for " + target->types.DiagnosticName(type));
        const auto& layout = target->domain.Layout(target->types, type);
        HashReservation capacity(value);
        auto* map = worker.GetVM()->TableAlloc(capacity.reserved, layout.map);
        worker.Var_SetTable(out, map);
        const bool enumKey = target->types.Get(desc.key).kind == Kind::Enum;
        // 키 포인터를 역순으로 읽어 마지막 값만 변환한다. 앞에서 덮어쓴 값의 오류가 남지 않는다.
        std::vector<yyjson_val*> keys;
        keys.reserve(yyjson_get_len(value));
        yyjson_obj_iter iter = yyjson_obj_iter_with(value);
        while (auto* key = yyjson_obj_iter_next(&iter)) keys.push_back(key);
        for (auto it = keys.rbegin(); it != keys.rend(); ++it) {
            const std::string name(yyjson_get_str(*it), yyjson_get_len(*it));
            const JsonPath child(path, name);
            BoundaryValue key;
            if (enumKey) {
                std::int64_t code;
                if (!ParseCanonicalInt64(name, code))
                    return result.Fail(child.Text(), "expected a canonical int64 key for " + target->types.DiagnosticName(desc.key));
                worker.Var_SetInt(&key, code);
            } else {
                key = BoundaryValue(VAR_STRING);
                key._str = worker.GetVM()->StringIntern(name);
            }
            PendingInternedKey pending(worker.GetVM(), key);
            const int count = map->GetCount();
            const ValueRef slot = map->Insert(&key);
            if (!slot) return result.Fail(child.Text(), "could not store JSON object field");
            if (map->GetCount() == count) continue;
            if (!Typed(yyjson_obj_iter_get_val(*it), slot, child, desc.value)) return false;
            if (slot.IsContainerType()) map->MarkContainerChild();
            capacity.Grow(map);
        }
        return true;
    }

    // 필드 슬롯은 처음에 0이다. 참조의 기본값은 null이고 누락된 구조체는 독립적으로 만든다.
    bool DefaultField(ValueRef out, const JsonPath& path, const NeoCore::StructField& field) {
        const auto& desc = target->types.Get(field.type);
        static const float zero[4] = {};
        const auto* v = field.hasDefault ? field.defaultVector : zero;
        switch (desc.kind) {
        case Kind::Int: case Kind::Enum: worker.Var_SetInt(out, field.hasDefault ? field.defaultInteger : 0); break;
        case Kind::Float: worker.Var_SetFloat(out, field.hasDefault ? field.defaultNumber : 0); break;
        case Kind::Bool: worker.Var_SetBool(out, field.hasDefault && field.defaultInteger != 0); break;
        case Kind::String: if (field.hasDefault) worker.Var_SetStringA(out, field.defaultText); break;
        case Kind::Vector2: worker.Var_SetVec2(out, v[0], v[1]); break;
        case Kind::Vector3: worker.Var_SetVec3(out, v[0], v[1], v[2]); break;
        case Kind::Vector4: worker.Var_SetVec4(out, v[0], v[1], v[2], v[3]); break;
        case Kind::Quaternion: worker.Var_SetVec4(out, field.hasDefault ? v[0] : 1.0f, v[1], v[2], v[3]); break;
        case Kind::Struct: return Record(nullptr, out, path, field.type, desc);
        default: break;
        }
        return true;
    }

    bool Record(yyjson_val* value, ValueRef out, const JsonPath& path, TypeId type, const Desc& desc) {
        if (value && !yyjson_is_obj(value))
            return result.Fail(path.Text(), "expected an object for struct " + target->types.DiagnosticName(type));
        const size_t count = desc.fields.size();
        // 문서의 포인터만 선언 순서로 모은다. 작은 구조체는 별도 배열 할당도 필요 없다.
        yyjson_val* local[8] = {};
        std::vector<yyjson_val*> extra;
        if (count > 8) extra.resize(count);
        auto** fields = count > 8 ? extra.data() : local;
        yyjson_val* unknown = nullptr;
        if (value) {
            size_t i, max;
            yyjson_val *key, *item;
            yyjson_obj_foreach(value, i, max, key, item) {
                const char* text = yyjson_get_str(key);
                const size_t length = yyjson_get_len(key);
                size_t index = i;
                if (i >= count || desc.fields[i].name.size() != length ||
                    std::memcmp(desc.fields[i].name.data(), text, length) != 0) {
                    if (!target->types.FindStructField(type, std::string(text, length), &index)) {
                        if (!unknown) unknown = key;
                        continue;
                    }
                }
                fields[index] = item;
            }
        }
        const auto& layout = target->domain.Layout(target->types, type);
        auto* record = worker.GetVM()->ListAlloc(static_cast<int>(count), layout.list);
        worker.Var_SetList(out, record);
        for (size_t i = 0; i < count; ++i) {
            const auto& field = desc.fields[i];
            const JsonPath child(path, field.name);
            const ValueRef slot = record->At(static_cast<int>(i));
            if (fields[i]) {
                if (!Typed(fields[i], slot, child, field.type)) return false;
            } else {
                if (!target->lenient) return result.Fail(child.Text(), "missing field");
                if (!DefaultField(slot, child, field)) return false;
            }
            if (slot.IsContainerType()) record->MarkContainerChild();
        }
        if (unknown && !target->lenient) {
            const std::string name(yyjson_get_str(unknown), yyjson_get_len(unknown));
            return result.Fail(JsonPath(path, name).Text(), "unknown field");
        }
        return true;
    }

    bool Typed(yyjson_val* value, ValueRef out, const JsonPath& path, TypeId type) {
        const auto& types = target->types;
        const auto& desc = types.Get(type);
        if (yyjson_is_null(value))
            return types.AllowsNull(type) || result.Fail(path.Text(), "null is not allowed for " + types.DiagnosticName(type));
        // 잘못된 스칼라가 선언 슬롯에 기록되지 않도록 숫자는 검사 후 대입한다.
        if (yyjson_is_num(value) || yyjson_is_raw(value)) {
            BoundaryValue number;
            if (!Number(value, &number, path, desc.kind == Kind::Float)) return false;
            if (desc.kind == Kind::Float) { worker.Var_SetFloat(out, number.GetFloatNumber()); return true; }
            if ((desc.kind == Kind::Int || desc.kind == Kind::Enum) && number.GetType() == VAR_INT) {
                worker.Var_SetInt(out, number._int);
                return true;
            }
        } else if (yyjson_is_str(value)) {
            if (desc.kind == Kind::String) return String(value, out, path);
            if (!String(value, nullptr, path)) return false;
        } else if (yyjson_is_bool(value) && desc.kind == Kind::Bool) {
            worker.Var_SetBool(out, yyjson_get_bool(value));
            return true;
        }
        switch (desc.kind) {
        case Kind::Vector2: case Kind::Vector3: case Kind::Vector4: case Kind::Quaternion:
            return Vector(value, out, path, type, desc.kind);
        case Kind::Array: case Kind::Array32: case Kind::List: case Kind::Set:
            return Sequence(value, out, path, type, desc);
        case Kind::Map: return Map(value, out, path, type, desc);
        case Kind::Struct: return Record(value, out, path, type, desc);
        default: return result.Fail(path.Text(), "expected " + types.DiagnosticName(type));
        }
    }
};
}

bool Encode(const BoundaryValue& value, std::string& text, JsonResult& result, bool sortKeys, bool preserveNullMembers,
    const NeoCore::TypeRegistry* types, NeoCore::TypeId type) {
    result = JsonResult(); text.clear();
    try {
        MutableDocument doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
        if (!doc) throw std::bad_alloc();
        Encoder encoder{doc.get(), result, sortKeys, preserveNullMembers, types, {}};
        auto* root = encoder.Value(value, JsonPath(), 0, type);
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
        const JsonPath path;
        if (target) {
            if (!decoder.CheckTree(root, path, 0) || !decoder.Typed(root, &decoded.value, path, target->root)) return false;
        } else if (!decoder.Untyped(root, &decoded.value, path, 0)) return false;
        decoded.TransferTo(value);
        return true;
    } catch (const std::exception& error) { return result.Fail("$", error.what()); }
}
}}
