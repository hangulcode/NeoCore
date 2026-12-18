#include "NeoCoreEditor.h"
#include "NeoCoreApi.h"
#include "NeoCoreHostSchema.h"
#include "NeoCoreModules.h"

namespace NeoCore
{
namespace
{
using Item = StaticEditorItem;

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
            const auto* api = i && Identifier(words[i - 1]) ? FindCoreApi(OwnerBefore(words, i - 1), words[i - 1]) : nullptr;
            // 컬렉션 생성자는 API 테이블에 없다. 잘못된 원소 타입도 바깥 함수의 인자 안내를 가린다.
            const bool constructor = i && (i < 2 || words[i - 2] != ".") &&
                (words[i - 1] == "array" || words[i - 1] == "array32" || words[i - 1] == "set");
            if (constructor || (api && !api->typeParameters.empty())) stack.push_back({'<', i, 0});
            else if (!stack.empty() && stack.back().kind == '<') stack.push_back({'<', 0, 0});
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
    void Add(Item::Kind kind, const std::string& name, const std::string& detail,
        const std::vector<std::string>& parameters = {})
    {
        if (!Wants(name) || (signature && kind != Item::Function)) return;
        if (!signature && context.identifier == name && kind != Item::Keyword && kind != Item::Module &&
            (context.hover.empty() || kind == Item::Variable)) context.hover = detail;
        if (!seen.insert(name).second) return;
        Item item;
        item.kind = kind; item.name = name; item.detail = detail; item.parameters = parameters;
        if (signature) context.signature = std::move(item);
        else context.candidates.push_back(std::move(item));
    }
    void Function(const std::string& owner, const std::string& name, const std::string& result,
        const std::vector<std::string>& parameters, const std::string& generic = "")
    {
        if (!Wants(name)) return;
        std::string detail = (result.empty() ? "" : result + " ") + Qualified(owner, name) + generic + "(";
        for (std::size_t i = 0; i < parameters.size(); ++i)
            detail += (i ? ", " : "") + parameters[i];
        Add(Item::Function, name, detail + ")", parameters);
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
            Function(owner, api.name, bound.result == InvalidType ? FormatApiType(api.result) : TypeName(types, bound.result),
                parameters, api.typeParameters);
        }
    }
    void Imported(const ModuleEnumHints& symbols, const std::string& owner)
    {
        const auto prefix = owner + ".";
        for (const auto& s : symbols.structures)
            if (s.first.compare(0, prefix.size(), prefix) == 0)
                Add(Item::Struct, s.first.substr(prefix.size()), "struct " + s.first);
        for (const auto& g : symbols.globals)
            if (g.first.compare(0, prefix.size(), prefix) == 0)
                Add(Item::Variable, g.first.substr(prefix.size()), g.second + " " + g.first);
        for (const auto& f : symbols.functionParameters)
        {
            if (f.first.compare(0, prefix.size(), prefix) != 0) continue;
            const auto type = symbols.functionResults.find(f.first);
            if (type != symbols.functionResults.end()) Function(owner, f.first.substr(prefix.size()), type->second, f.second);
        }
    }
    void HostMembers(const HostSchema& schema, TypeId id, const std::string& path)
    {
        const auto& types = schema.Types();
        const auto owner = path.empty() ? TypeName(types, id) : path;
        for (const auto& method : schema.Bindings())
        {
            if (method.ownerType != id || !Wants(method.name)) continue;
            if (method.kind == HostBindingKind::Getter)
                Add(Item::Property, method.name, TypeName(types, method.returnType) + " " + Qualified(owner, method.name));
            if (method.kind != HostBindingKind::Method) continue;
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
            Function(owner, method.name, TypeName(types, method.returnType), parameters);
        }
    }
    void Globals()
    {
        static const char* keywords[] = {
            "int", "float", "bool", "string", "void", "struct", "enum", "fn", "list", "map", "array", "array32", "set",
            "Vector2", "Vector3", "Vector4", "Quaternion", "TimeSpan", "Stopwatch", "AsyncRequest", "JobPool", "JobResult",
            "export", "if", "else", "switch", "case", "default", "while", "for", "foreach", "in", "continue", "break", "return",
            "true", "false", "null", "import", "public", "const", "yield", "sleep"
        };
        for (const auto* keyword : keywords) Add(Item::Keyword, keyword, "NeoCore keyword");
        Function("", "string", "string", {"number/bool/string/enum/null value"});
        Function("", "int", "int", {"number/bool/string/enum value"});
        Function("", "float", "float", {"number/bool/string value"});
        Function("", "sleep", "void", {"int milliseconds"});
        Function("", "Vector2", "Vector2", {"float x", "float y"});
        Function("", "Vector3", "Vector3", {"float x", "float y", "float z"});
        Function("", "Vector4", "Vector4", {"float x", "float y", "float z", "float w"});
        Function("", "Quaternion", "Quaternion", {"float w", "float x", "float y", "float z"});
        for (const auto& d : context.declarations)
            if (d.function) Function("", d.name, d.type, d.parameters);
        if (signature) return;
        for (const auto& api : CoreApi())
            if (IsCoreApiModule(api.owner)) Add(Item::Module, api.owner, "NeoCore module");
        for (const auto& v : context.variables)
            if (Wants(v.first)) Add(Item::Variable, v.first, v.second.type + " " + v.first);
    }
};
}

void BuildEditorResults(TypeRegistry& types, const std::map<std::size_t, TypeId>& receivers,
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
        const auto& v = receiver == receivers.end() ? variable->second : context.receivers.at(end);
        const auto id = receiver == receivers.end() ? variables.at(owner) : receiver->second;
        if (!v.methodOwner.empty()) results.Builtins(types, v.methodOwner, id, v.excludedApiFlags);
        if (inputs.host && types.Get(id).kind == TypeKind::Native)
            results.HostMembers(*inputs.host, id, owner);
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
