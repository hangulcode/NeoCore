#include "NeoCoreEditor.h"
#include "NeoCoreApi.h"
#include "NeoCoreHostSchema.h"
#include "NeoCoreScriptHost.h"
#include "NeoCoreModules.h"

namespace NeoCore
{
std::string EditorFunctionDescription(const std::string& source, std::size_t start)
{
    // 선언의 첫 줄에 앞선 코드가 있거나 직전 줄이 독립된 // 주석이 아니면 연결하지 않는다.
    if (start > source.size()) return {};
    while (start && (source[start - 1] == ' ' || source[start - 1] == '\t')) --start;
    if (!start || (source[start - 1] != '\n' && source[start - 1] != '\r')) return {};
    auto end = start - 1;
    if (source[end] == '\n' && end && source[end - 1] == '\r') --end;
    const auto newline = end ? source.find_last_of("\r\n", end - 1) : std::string::npos;
    auto pos = newline == std::string::npos ? 0 : newline + 1;
    if (pos == 0 && source.compare(0, 3, "\xef\xbb\xbf") == 0) pos = 3;
    while (pos < end && (source[pos] == ' ' || source[pos] == '\t')) ++pos;
    if (source.compare(pos, 2, "//") != 0) return {};
    pos += 2;
    if (pos < end && source[pos] == '/') ++pos;

    // \n은 줄바꿈, \\n은 문자 그대로 표시한다. 다른 이스케이프는 해석하지 않는다.
    std::string text;
    for (; pos < end; ++pos)
    {
        if (source[pos] == '\\' && pos + 1 < end)
        {
            if (source[pos + 1] == 'n') { text += '\n'; ++pos; continue; }
            if (source[pos + 1] == '\\' && pos + 2 < end && source[pos + 2] == 'n')
            {
                text += "\\n";
                pos += 2;
                continue;
            }
        }
        text += source[pos];
    }
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

namespace
{
using Item = StaticEditorItem;

// 내장 본체와 같은 색인을 쓴다. 편집기를 사용하지 않는 실행에서는 설명을 만들지 않는다.
static const char* BuiltinDescription(const ApiDeclaration& api)
{
    static const char* const descriptions[] = {
#define NEOCORE_API(owner, declaration, flags, body, description) description,
#include "NeoCoreApiTable.inc"
#undef NEOCORE_API
    };
    return descriptions[api.index];
}

static bool Identifier(const std::string& word)
{
    if (word.empty()) return false;
    const char c = word.front();
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static std::string OwnerBefore(const std::vector<std::string>& words, std::size_t end)
{
    std::size_t begin = end;
    while (begin >= 2 && words[begin - 1] == "." && Identifier(words[begin - 2])) begin -= 2;
    // Mk().tag.처럼 이름 앞에 점이 남으면 tag는 앞 식의 멤버다. 독립된 이름으로 다시 찾지 않는다.
    if (begin && words[begin - 1] == ".") return {};
    std::string owner;
    for (std::size_t i = begin; i + 1 < end; ++i) owner += words[i];
    return owner;
}

// 닫히지 않은 가장 안쪽 호출을 찾는다. 알 수 없는 호출은 바깥 서명을 가린다.
static std::size_t ActiveCall(const std::vector<std::string>& words, int& parameter)
{
    struct Delimiter { char kind; std::size_t call; int commas; };
    std::vector<Delimiter> stack;
    std::size_t generic = 0;
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        const auto& word = words[i];
        const auto previous = generic;
        generic = 0;
        if (word == "(")
        {
            const bool named = i && Identifier(words[i - 1]);
            const bool indirect = i && (words[i - 1] == "]" || words[i - 1] == ")");
            stack.push_back({indirect ? '?' : '(', previous ? previous : named ? i : 0, 0});
        }
        else if (word == "[" || word == "{") stack.push_back({word.front(), 0, 0});
        else if (word == "<")
        {
            // fn()->map<K,V>의 반환 타입과 그 안의 제네릭은 호출이 아니다.
            // 타입 안의 쉼표가 바깥 호출의 인자 번호를 바꾸지 않도록 별도로 묶는다.
            if ((i >= 2 && words[i - 2] == "->") || (!stack.empty() && stack.back().kind == '<'))
            {
                stack.push_back({'<', 0, 0});
                continue;
            }
            const auto* api = i && Identifier(words[i - 1]) ? FindCoreApi(OwnerBefore(words, i - 1), words[i - 1]) : nullptr;
            // 컬렉션 생성자는 API 테이블에 없다. 잘못된 원소 타입도 바깥 함수의 인자 안내를 가린다.
            const bool constructor = i && (i < 2 || words[i - 2] != ".") &&
                (words[i - 1] == "array" || words[i - 1] == "array32" || words[i - 1] == "set");
            if (constructor || (api && !api->typeParameters.empty())) stack.push_back({'<', i, 0});
        }
        else if (word == ">" || word == ">>")
        {
            for (std::size_t n = 0; n < word.size() && !stack.empty() && stack.back().kind == '<'; ++n)
            {
                generic = stack.back().call;
                stack.pop_back();
            }
        }
        else if (word == ")" || word == "]" || word == "}")
        {
            if (!stack.empty()) stack.pop_back();
        }
        else if (word == "," && !stack.empty()) ++stack.back().commas;
    }
    for (auto it = stack.rbegin(); it != stack.rend(); ++it)
    {
        if (it->kind == '?') return 0;
        if (it->kind == '(' && it->call) { parameter = it->commas; return it->call; }
    }
    return 0;
}

static std::string Qualified(const std::string& owner, const std::string& name)
{
    return owner.empty() ? name : owner + "." + name;
}

static std::string TypeName(const TypeRegistry& types, TypeId id)
{
    if (id == InvalidType) return "";
    const auto& t = types.Get(id);
    if (t.kind != TypeKind::Function) return types.DiagnosticName(id);
    std::string text = "fn(";
    for (std::size_t i = 0; i < t.parameters.size(); ++i) text += (i ? ", " : "") + TypeName(types, t.parameters[i]);
    return text + ") -> " + TypeName(types, t.returnType);
}

struct Results
{
    StaticEditorContext& context;
    const std::string& filter;
    const bool signature;
    std::set<std::string> seen;

    Results(StaticEditorContext& c, const std::string& f, bool s) : context(c), filter(f), signature(s) {}
    bool Wants(const std::string& name) const
    {
        return signature ? name == filter : name.compare(0, filter.size(), filter) == 0;
    }
    // 실제로 추가한 후보에만 설명 출처를 연결한다. 인자 안내에는 필요 없다.
    Item* Add(Item::Kind kind, const std::string& name, const std::string& detail,
        const std::vector<std::string>& parameters = {})
    {
        if (!Wants(name) || (signature && kind != Item::Function)) return nullptr;
        if (!signature && context.identifier == name && kind != Item::Keyword && kind != Item::Module &&
            (context.hover.empty() || kind == Item::Variable)) context.hover = detail;
        if (!seen.insert(name).second) return nullptr;
        Item item;
        item.kind = kind; item.name = name; item.detail = detail; item.parameters = parameters;
        if (signature)
        {
            context.signature = std::move(item);
            return nullptr;
        }
        context.candidates.push_back(std::move(item));
        return &context.candidates.back();
    }
    Item* Function(const std::string& owner, const std::string& name, const std::string& result,
        const std::vector<std::string>& parameters, const std::string& generic = "")
    {
        if (!Wants(name)) return nullptr;
        std::string detail = (result.empty() ? "" : result + " ") + Qualified(owner, name) + generic + "(";
        for (std::size_t i = 0; i < parameters.size(); ++i)
            detail += (i ? ", " : "") + parameters[i];
        return Add(Item::Function, name, detail + ")", parameters);
    }
    void CollectionConstructor(const TypeRegistry& types, TypeId id)
    {
        const auto& type = types.Get(id);
        const auto element = TypeName(types, type.element);
        const auto generic = "<" + element + ">";
        if (type.kind == TypeKind::Set)
        {
            Function("", filter, "", {"list<" + element + "> values (optional)"}, generic);
            return;
        }
        // 기본 생성자로 영벡터와 단위 쿼터니언을 표시하고 열거형은 이름과 관계없이 값 0을 쓴다.
        std::string fill;
        switch (types.Get(type.element).kind)
        {
        case TypeKind::Int: fill = "0"; break;
        case TypeKind::Float: fill = "0.0"; break;
        case TypeKind::Bool: fill = "false"; break;
        case TypeKind::Vector2:
        case TypeKind::Vector3:
        case TypeKind::Vector4:
        case TypeKind::Quaternion: fill = element + "()"; break;
        case TypeKind::Enum: fill = element + "(0)"; break;
        default: return;
        }
        Function("", filter, "", {"int size = 0", element + " fill = " + fill}, generic);
    }
    void Enums(const std::map<std::string, std::vector<std::string>>& enums, const std::string& owner)
    {
        const auto type = enums.find(owner);
        if (type != enums.end())
            for (const auto& name : type->second) Add(Item::EnumMember, name, Qualified(owner, name));
        const auto prefix = owner.empty() ? "" : owner + ".";
        for (auto it = enums.lower_bound(prefix + filter); it != enums.end(); ++it)
        {
            if (it->first.compare(0, prefix.size(), prefix) != 0) break;
            const auto name = it->first.substr(prefix.size());
            if (!signature && !Wants(name)) break;
            if (name.find('.') != std::string::npos) continue;
            if (signature) Function(owner, name, it->first, {"int value"});
            else Add(Item::Enum, name, "enum " + it->first);
        }
    }
    void Builtins(TypeRegistry& types, const std::string& owner, TypeId receiver, std::uint32_t excluded)
    {
        const auto module = owner == "array32" ? "array" : owner;
        for (const auto& api : CoreApi())
        {
            if (api.owner != module || api.name.empty() || api.name.front() == '$' ||
                !Wants(api.name) || (api.flags & excluded)) continue;
            const auto bound = ResolveApiSignature(types, api, receiver);
            std::vector<std::string> parameters;
            for (std::size_t i = 0; i < api.parameters.size(); ++i)
                parameters.push_back(FormatApiParameter(api.parameters[i], TypeName(types, bound.parameters[i])));
            if (api.Is(ApiVariadic)) parameters.push_back("...");
            const auto result = bound.result == InvalidType ? FormatApiType(api.result) : TypeName(types, bound.result);
            if (auto* item = Function(owner, api.name, result, parameters, api.typeParameters))
                item->description = BuiltinDescription(api);
        }
    }
    // 가져온 선언은 fn 표기와 매개변수 기본값을 유지한다. 타입 부분의 내부 이름만 표시 이름으로 되돌린다.
    static std::string DisplayType(const ModuleEnumHints& symbols, const std::string& text)
    {
        if (symbols.indirectNames.empty() || text.find('.') == std::string::npos) return text;
        const char* separators = " ,()<>-";
        std::string result;
        const auto limit = text.find(" = ");
        std::size_t copied = 0;
        for (auto i = text.find_first_not_of(separators); i < limit; )
        {
            const auto end = text.find_first_of(separators, i);
            const auto name = symbols.indirectNames.find(text.substr(i, end - i));
            if (name != symbols.indirectNames.end())
            {
                result.append(text, copied, i - copied);
                result += name->second;
                if (end == std::string::npos) return result;
                copied = end;
            }
            if (end == std::string::npos) break;
            i = text.find_first_not_of(separators, end);
        }
        return result.append(text, copied, std::string::npos);
    }
    void Imported(const ModuleEnumHints& symbols, const std::string& owner)
    {
        const auto prefix = owner + ".";
        for (const auto& s : symbols.structures)
            if (s.first.compare(0, prefix.size(), prefix) == 0)
                Add(Item::Struct, s.first.substr(prefix.size()), "struct " + s.first);
        for (const auto& g : symbols.globals)
            if (g.first.compare(0, prefix.size(), prefix) == 0)
                Add(Item::Variable, g.first.substr(prefix.size()), DisplayType(symbols, g.second) + " " + g.first);
        for (const auto& f : symbols.functionParameters)
        {
            if (f.first.compare(0, prefix.size(), prefix) != 0) continue;
            const auto type = symbols.functionResults.find(f.first);
            if (type == symbols.functionResults.end()) continue;
            const auto name = f.first.substr(prefix.size());
            if (!Wants(name)) continue;
            std::vector<std::string> parameters;
            if (!symbols.indirectNames.empty())
                for (const auto& parameter : f.second) parameters.push_back(DisplayType(symbols, parameter));
            auto* item = Function(owner, name, DisplayType(symbols, type->second),
                symbols.indirectNames.empty() ? f.second : parameters);
            if (!item || symbols.functionLocations.empty()) continue;
            const auto location = symbols.functionLocations.find(f.first);
            if (location == symbols.functionLocations.end()) continue;
            item->moduleName = location->second.first;
            item->declarationStart = location->second.second;
        }
    }
    void HostMembers(const HostSchema& schema, TypeId id, const std::string& path, const HostBinding* event)
    {
        const auto& types = schema.Types();
        const auto owner = path.empty() ? TypeName(types, id) : path;
        for (const auto& method : schema.Bindings())
        {
            if (!schema.Types().IsNativeSubtype(id, method.ownerType) || !Wants(method.name)) continue;
            if (method.kind == HostBindingKind::Getter || method.kind == HostBindingKind::Setter)
            {
                const auto* property = schema.FindProperty(id, method.name);
                if (!property || method.id != (property->getter ? property->getter : property->setter)) continue;
                auto detail = TypeName(types, property->type) + " " + Qualified(owner, method.name);
                if (!property->getter) detail += " (write-only)";
                if (auto* item = Add(Item::Property, method.name, detail)) item->hostBinding = method.id;
                continue;
            }
            if (method.kind != HostBindingKind::Method) continue;
            if (!method.eventName.empty())
            {
                // 같은 등록 메서드는 한 번만 표시한다. 이름을 모르면 첫 이벤트의 타입이나 ID를 빌리지 않는다.
                if (!event || event->name != method.name)
                {
                    if (!seen.count(method.name)) Function(owner, method.name, "void", {"string eventName", "callback"});
                    continue;
                }
                if (&method != event) continue;
            }
            std::vector<std::string> parameters;
            const auto first = method.parameters.size() - method.parameterDefaults.size();
            for (std::size_t i = 0; i < method.parameters.size(); ++i)
            {
                std::string p = i < method.parameterModes.size() && method.parameterModes[i] == ApiParameterMode::Out ? "out " : "";
                p += i < method.parameterEnums.size() && !method.parameterEnums[i].empty()
                    ? method.parameterEnums[i] : TypeName(types, method.parameters[i]);
                p += " " + (i < method.parameterNames.size() ? method.parameterNames[i] : "arg" + std::to_string(i + 1));
                if (i >= first) p += " = " + method.parameterDefaults[i - first];
                parameters.push_back(std::move(p));
            }
            if (auto* item = Function(owner, method.name, TypeName(types, method.returnType), parameters))
                item->hostBinding = method.id;
        }
    }
    void Globals()
    {
        struct KeywordHelp { const char* name; const char* description; };
        static const KeywordHelp keywords[] = {
            {"int", "Converts to a signed 64-bit integer. Floats truncate toward zero and clamp to the range, including infinities. NaN becomes 0."},
            {"float", "Converts a value to a 64-bit floating-point number."},
            {"bool", nullptr},
            {"string", "Converts a scalar value to text."},
            {"void", nullptr}, {"struct", nullptr}, {"enum", nullptr}, {"fn", nullptr},
            {"list", "Stores elements in order, indexed from zero."},
            {"map", "Associates unique keys with values. Reading a missing key raises an error."},
            {"array", "Creates a typed array with the given size and optional fill value."},
            {"array32", "Creates a compact array with 32-bit elements and an optional fill value."},
            {"set", "Creates a set of unique values, optionally from a list."},
            {"Vector2", "Creates a 2D vector. The empty constructor returns the zero vector."},
            {"Vector3", "Creates a 3D vector. The empty constructor returns the zero vector."},
            {"Vector4", "Creates a four-component vector. The empty constructor returns the zero vector."},
            {"Quaternion", "Creates a rotation in w, x, y, z order. The empty constructor returns the identity."},
            {"TimeSpan", nullptr}, {"Stopwatch", nullptr}, {"AsyncRequest", nullptr}, {"JobPool", nullptr},
            {"JobResult", nullptr}, {"export", nullptr}, {"if", nullptr}, {"else", nullptr},
            {"switch", nullptr}, {"case", nullptr}, {"default", nullptr}, {"while", nullptr},
            {"for", nullptr}, {"foreach", nullptr}, {"in", nullptr}, {"continue", nullptr},
            {"break", nullptr}, {"return", nullptr}, {"true", nullptr}, {"false", nullptr}, {"null", nullptr},
            {"is", "Tests whether a live host object has the specified type."},
            {"as", "Casts a host object or gives an imported module an alias."},
            {"out", "Receives an API output in a writable variable."},
            {"import", nullptr}, {"public", nullptr}, {"const", nullptr}, {"yield", nullptr},
            {"sleep", "Suspends execution for the specified number of milliseconds."},
        };
        for (const auto& entry : keywords)
            if (auto* item = Add(Item::Keyword, entry.name, "NeoCore keyword")) item->description = entry.description;
        Function("", "string", "string", {"number/bool/string/enum/null value"});
        Function("", "int", "int", {"number/bool/string/enum value"});
        Function("", "float", "float", {"number/bool/string value"});
        Function("", "sleep", "void", {"int milliseconds"});
        Function("", "Vector2", "Vector2", {"float x", "float y"});
        Function("", "Vector3", "Vector3", {"float x", "float y", "float z"});
        Function("", "Vector4", "Vector4", {"float x", "float y", "float z", "float w"});
        Function("", "Quaternion", "Quaternion", {"float w", "float x", "float y", "float z"});
        for (const auto& d : context.declarations)
        {
            if (!d.function) continue;
            if (auto* item = Function("", d.name, d.type, d.parameters)) item->declarationStart = d.declarationStart;
        }
        if (signature) return;
        for (const auto& api : CoreApi())
            if (IsCoreApiModule(api.owner)) Add(Item::Module, api.owner, "NeoCore module");
        for (const auto& v : context.variables)
            if (Wants(v.first)) Add(Item::Variable, v.first, v.second.type + " " + v.first);
    }
};
}

// 호스트의 이벤트 이름에는 식별자에서 쓸 수 없는 문자도 들어간다.
static std::string EventSpelling(const std::string& name, char quote)
{
    std::string text;
    for (const char c : name)
    {
        if (c == '\n') text += "\\n";
        else if (c == '\r') text += "\\r";
        else if (c == '\t') text += "\\t";
        else
        {
            if (c == quote || c == '\\') text += '\\';
            text += c;
        }
    }
    return text;
}

void BuildEditorEventNames(const HostSchema& schema, TypeId owner, const std::string& method,
    char quote, StaticEditorContext& context)
{
    const auto* registration = schema.FindMethod(owner, method);
    if (!registration || registration->eventName.empty()) return;
    context.eventName = true;
    Results results(context, context.prefix, false);
    for (const auto& binding : schema.Bindings())
    {
        if (binding.name != method || binding.eventName.empty() ||
            !schema.Types().IsNativeSubtype(owner, binding.ownerType)) continue;
        const auto name = EventSpelling(binding.eventName, quote);
        if (!results.Wants(name)) continue;
        if (auto* item = results.Add(Item::Event, name, TypeName(schema.Types(), binding.parameters[1])))
            item->hostBinding = binding.id;
    }
}

void BuildEditorResults(TypeRegistry& types, const std::map<std::size_t, EditorReceiver>& receivers,
    const std::map<std::string, TypeId>& variables, const std::map<std::size_t, TypeId>& constructors,
    std::size_t firstWord, const StaticEditorInputs& inputs, bool signatureHelp, StaticEditorContext& context)
{
    const auto& words = context.words;
    const auto call = signatureHelp ? ActiveCall(words, context.activeParameter) : 0;
    if (signatureHelp && !call) return;
    const auto end = call ? call - 1 : words.size();
    const auto owner = OwnerBefore(words, end);
    const bool member = end && words[end - 1] == ".";
    Results results(context, call ? words[end] : context.prefix, signatureHelp);
    if (call)
    {
        const auto constructor = constructors.find(firstWord + end);
        if (constructor != constructors.end())
        {
            results.CollectionConstructor(types, constructor->second);
            return;
        }
    }
    const auto receiver = receivers.find(end);
    const auto variable = context.variables.find(owner);
    if (receiver != receivers.end() || (member && variable != context.variables.end()))
    {
        const auto id = receiver == receivers.end() ? variables.at(owner) : receiver->second.type;
        // 구문 복구 중 변수에서 직접 찾은 타입도 전체 분석과 같은 형식으로 접두사 캐시에 남긴다.
        if (receiver == receivers.end())
        {
            auto& resolved = context.receivers[end];
            resolved = variable->second;
            resolved.type = types.DiagnosticName(id);
        }
        const auto& v = context.receivers.at(end);
        if (!v.methodOwner.empty()) results.Builtins(types, v.methodOwner, id, v.excludedApiFlags);
        if (inputs.host && types.Get(id).kind == TypeKind::Native)
        {
            if (inputs.scriptHost && id == inputs.scriptHost->apiType && results.Wants("Bind"))
            {
                const TypeId callback = receiver == receivers.end() ? InvalidType : receiver->second.bindCallback;
                results.Function(owner, "Bind", "void", {"string eventName",
                    callback == InvalidType ? "callback" : TypeName(types, callback) + " callback"});
            }
            results.HostMembers(*inputs.host, id, owner, receiver == receivers.end() ? nullptr : receiver->second.event);
        }
        for (const auto& field : types.Get(id).fields)
            results.Add(Item::Field, field.name, TypeName(types, field.type) + " " + field.name);
        return;
    }
    if (member && owner.empty()) return;
    if (inputs.predefinedEnums) results.Enums(*inputs.predefinedEnums, owner);
    if (inputs.modules)
    {
        results.Enums(inputs.modules->members, owner);
        if (member) results.Imported(*inputs.modules, owner);
    }
    if (!member)
    {
        results.Globals();
        if (inputs.host)
            for (const auto& global : inputs.host->Globals())
                if (!context.variables.count(global.name))
                    results.Add(Item::Variable, global.name, TypeName(types, global.type) + " " + global.name);
    }
    results.Builtins(types, owner, InvalidType, 0);
}
}
