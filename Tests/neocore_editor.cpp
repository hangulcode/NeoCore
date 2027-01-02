#include "NeoCoreCompiler.h"
#include "NeoCoreHostSchema.h"
#include "NeoCoreModules.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>

using namespace NeoCore;

static void Check(bool value, const std::string& label)
{
    if (!value) throw std::runtime_error(label);
}

static StaticEditorContext Query(const std::string& source, bool signature = false,
    const StaticEditorInputs& inputs = {})
{
    StaticEditorContext result;
    Check(AnalyzeStaticEditor(source, source.size(), {}, signature, result, {}, inputs), source);
    return result;
}

static std::string Detail(const StaticEditorContext& result, const std::string& name)
{
    for (const auto& item : result.candidates)
        if (item.name == name) return item.detail;
    return "";
}

static void Descriptions()
{
    const auto keywords = Query("");
    for (const std::string name : {"is", "as", "out"})
        Check(Detail(keywords, name) == "NeoCore keyword", "keyword completion for " + name);
    const auto print = Query("prin");
    Check(print.candidates.size() == 1 && print.candidates.front().description &&
        std::string(print.candidates.front().description).find("replaces the console newline") != std::string::npos,
        "print completion explains the suffix");
    const auto builtin = Query("import math; math.ColorAR");
    Check(builtin.candidates.size() == 1 && builtin.candidates.front().description &&
        std::string(builtin.candidates.front().description).find('\n') != std::string::npos, "builtin line break");
    const std::string prefix = "// ignored\r\n  /// Line 1\\nLine 2 \\\\n  \r\n\t";
    const auto source = prefix + "public\nint\nExample(int n) {return n;}\nExamp";
    const auto local = Query(source);
    Check(local.candidates.size() == 1 && !local.candidates.front().description &&
        local.candidates.front().declarationStart == prefix.size(), "defer user text");
    Check(EditorFunctionDescription(source, local.candidates.front().declarationStart) == "Line 1\nLine 2 \\n",
        "single comment with escapes");
    for (std::string before : {"", "//   \n", "// \\n  \n", "// Title\n\n", "/* text */\n", "int x; // note\n", "// Title\nint x; "})
        Check(EditorFunctionDescription(before + "void F(){}", before.size()).empty(), "no description: " + before);
    Check(EditorFunctionDescription("\xef\xbb\xbf// note\n", 11) == "note", "first line with BOM");
    const std::string path = "// \\\\server\\data\r";
    Check(EditorFunctionDescription(path, path.size()) == "\\\\server\\data", "preserve unrelated escapes");
    Check(EditorFunctionDescription("", std::string::npos).empty(), "invalid offset");
}

static void Receivers()
{
    for (const auto& example : std::vector<std::pair<std::string, std::string>>{
        {"map<string,int> m; m.keys().", "list<string>"},
        {"list<list<int>> groups; groups[0].", "list<int>"},
        {"array<float> a; a[0].", "float"},
        {"array32<int> a; a[0].", "int"},
        {"map<int,string> m; m[0].", "string"},
        {"array32<int> a; a.clone().", "array32<int>"},
        {"struct Row{map<string,int> data;}; Row r; r.data.", "map<string, int>"}})
    {
        auto c = Query(example.first);
        Check(c.receivers.at(c.words.size()).type == example.second, example.first);
    }
    Check(Detail(Query("map<string,int> m;m.keys()."), "append").find("string value") != std::string::npos, "map keys");
    Check(Detail(Query("list<list<int>> a;a[0]."), "pop") == "int list.pop()", "pop");
    Check(Detail(Query("array32<int> a;a.clone()."), "copy_from").find("array32<int> source") != std::string::npos, "Self");
    Check(Detail(Query("list<int> a;a."), "sort").find("fn(int, int) -> bool") != std::string::npos, "comparator");
    auto c = Query("map<string,int> m;m.try_get(\"id\", ", true);
    Check(c.activeParameter == 1 && c.signature.parameters.at(1) == "out int value", "out");
    Check(Detail(Query("struct S{int x;};list<S> a;a."), "sort").empty(), "excluded API");
    Check(Detail(Query("struct S{int x;};list<S> a;a."), "swap") == "void list.swap(int first, int second)", "struct list swap");
    Check(Detail(Query("enum Mode{A,B};Mode."), "A") == "Mode.A", "local enum");
    Check(!AnalyzeStaticEditor("// x.", 5, {}, false, c) && c.candidates.empty(), "comment");
    Check(!AnalyzeStaticEditor("\"x.\"", 3, {}, false, c), "string");
}

static void IndexedReceivers()
{
    // set과 코루틴에도 element 정보가 있지만 첨자로 읽을 수 있는 원소 타입은 아니다.
    const std::string start = "import system;set<string> tags=set<string>();";
    for (const std::string source : {start + "tags[0].", start + "tags.clone()[0].",
        std::string("import coroutine;coroutine<fn()->void> task=null;task[0].")})
    {
        const auto c = Query(source);
        Check(!c.receivers.count(c.words.size()) && c.candidates.empty(), "unsupported index: " + source);
        Check(Query(source + "sub(1, ", true).signature.name.empty(), "unsupported index signature: " + source);
    }
    StaticCompileResult result;
    Check(!CompileStaticSource(start + "print(tags[0].trim());", result) &&
        result.errorMessage.find("indexing requires") != std::string::npos, "compiler rejects indexed set");
    Check(CompileStaticSource(start + "print(tags.values()[0].trim());", result), "index the values list");

    StaticEditorDocument doc;
    StaticEditorContext c;
    doc.Open(start + "tags[0].", 1);
    Check(doc.Analyze(doc.Text().size(), false, c) && c.candidates.empty(), "initial set index");
    const auto at = doc.Text().find('[');
    Check(doc.Change(at, at, ".values()", 2) && doc.Analyze(doc.Text().size(), false, c) &&
        !Detail(c, "trim").empty(), "insert values call");
    Check(doc.Change(at, doc.Text().find('['), "", 3) && doc.Analyze(doc.Text().size(), false, c) &&
        c.candidates.empty(), "remove values call");
}

static void AssignmentReceivers()
{
    const std::string start = "struct Row{string text;};void F(){string s=\"\"; Row r=Row(s);"
        "list<string> words=[s]; map<int,string> labels={}; fn()->string f=null; ";
    for (const std::string expr : {"(s=\"abc\")", "(r.text=\"abc\")", "(words[0]=\"abc\")",
        "(labels[1]=\"abc\")", "(s=words[0]=\"abc\")", "(r=Row(\"abc\")).text",
        "(f=fn()->string{return \"abc\";})()", "(true?(s=\"abc\"):\"b\")"})
    {
        const auto prefix = start + "print(" + expr + ".";
        const auto c = Query(prefix);
        Check(!Detail(c, "trim").empty() && c.receivers.at(c.words.size()).type == "string", expr);
        const auto call = Query(prefix + "sub(1, ", true);
        Check(call.signature.name == "sub" && call.activeParameter == 1, "assignment signature: " + expr);
        StaticCompileResult result;
        Check(CompileStaticSource(prefix + "sub(1,1));}", result), "valid assignment: " + expr);
    }
    // null과 빈 리터럴의 타입은 저장 대상에서 온다. 오른쪽 값만으로 없는 대상의 타입을 추측하지 않는다.
    Check(Detail(Query("list<int> a=[];(a=null)."), "pop") == "int list.pop()", "null assignment");
    Check(Detail(Query("list<string> a=[];(a=[])."), "pop") == "string list.pop()", "empty list assignment");
    for (const std::string expr : {"(missing=\"x\")", "(r.missing=\"x\")", "(\"x\"=\"y\")",
        "(Row(\"a\")=r)", "(labels[1]+=\"a\")"})
    {
        const auto prefix = start + expr + ".";
        Check(Query(prefix).candidates.empty() && Query(prefix + "sub(", true).signature.name.empty(),
            "invalid assignment target: " + expr);
    }
    Check(Query("import system;set<string> a=set<string>();(a[0]=\"x\").").candidates.empty(),
        "no indexed set assignment");
    StaticEditorDocument doc;
    const std::string source = "string s; list<int> l; (s=null).";
    doc.Open(source, 1);
    StaticEditorContext c;
    Check(doc.Analyze(source.size(), false, c) && !Detail(c, "trim").empty(), "string destination");
    const auto target = source.find("s=null");
    Check(doc.Change(target, target + 1, "l", 2) && doc.Analyze(source.size(), false, c) &&
        Detail(c, "pop") == "int list.pop()" && Detail(c, "trim").empty(), "changed assignment destination");
}

static void ConditionalReceivers()
{
    for (const auto& item : std::vector<std::pair<std::string, std::string>>{
        {"string s=\"a\"; (true ? s : null).", "string"},
        {"(false ? null : \"a\").", "string"},
        {"list<int> a=[1]; (false ? (true ? null : null) : a).", "list<int>"},
        {"map<string,int> m={}; (true ? m : null).keys().", "list<string>"},
        {"(true ? 1 : 2.5).", "float"},
        {"(false ? 2.5 : 1).", "float"}})
    {
        const auto c = Query(item.first);
        Check(c.receivers.count(c.words.size()) && c.receivers.at(c.words.size()).type == item.second,
            "conditional type: " + item.first);
    }
    for (const std::string source : {"(true ? missing : \"a\").", "(false ? null : 1).",
        "list<int> a;list<float> b;(true ? a : b).", "void A(){}(true ? A() : A())."})
    {
        const auto c = Query(source);
        Check(!c.receivers.count(c.words.size()) && c.candidates.empty(), "unknown conditional type: " + source);
    }
}

static void FunctionValueReceivers()
{
    const std::string names = "string A(int x=1){return string(x);}string B(int y){return string(y);}";
    for (const std::string expr : {"(fn(int x)->string{return string(x);})(1)", "(true ? A : B)(1)",
        "(false ? null : A)(1)", "(true ? A : fn(int n)->string{return string(n);})(1)",
        "(fn()->fn(int)->string{return A;})()(1)"})
    {
        const auto prefix = names + "print(" + expr + ".";
        const auto c = Query(prefix);
        Check(!Detail(c, "trim").empty() && c.receivers.at(c.words.size()).type == "string",
            "function result: " + expr);
        const auto signature = Query(prefix + "sub(0, ", true);
        Check(signature.signature.name == "sub" && signature.activeParameter == 1, "result signature: " + expr);
    }
    for (const std::string expr : {"A", "(fn(int x)->string{return string(x);})", "(true ? A : B)",
        "(true ? A : fn(float x)->string{return string(x);})(1)", "(true ? A : fn()->string{return \"x\";})()",
        "(true ? A : fn(int x)->int{return x;})(1)", "(true ? A : Missing)(1)"})
    {
        const auto prefix = names + "print(" + expr + ".";
        Check(Query(prefix).candidates.empty() && Query(prefix + "sub(", true).signature.name.empty(),
            "no result members: " + expr);
    }
    const std::string forward = "print((true ? A : B)(1).";
    StaticEditorContext c;
    Check(AnalyzeStaticEditor(forward + "trim());" + names, forward.size(), {}, false, c) &&
        !Detail(c, "trim").empty(), "forward function values");
}

static void LambdaReturnSignatures()
{
    // 람다의 반환 타입과 본문에 있는 쉼표는 바깥 호출의 인자를 구분하지 않는다.
    for (const auto& test : std::vector<std::pair<std::string, std::string>>{
        {"map<int,int>", "{0:7,1:8}"}, {"list<map<int,int>>", "[{0:7}]"},
        {"map<int,map<int,int>>", "{0:{1:7}}"}, {"map<int, map<int, int> >", "{0:{1:7}}"},
        {"list<int>", "[7,8]"}})
    {
        const auto decl = "int Apply(fn()->" + test.first + " cb,int index,int extra){cb();return index+extra;}\n";
        const auto prefix = decl + "print(Apply(fn()->" + test.first + "{return " + test.second + ";}";
        const auto source = prefix + ", 1, 2));";
        StaticCompileResult compiled;
        Check(CompileStaticSource(source, compiled), "valid lambda: " + test.first);
        StaticEditorDocument doc;
        doc.Open(source, 1);
        for (int arg = 0; arg < 3; ++arg)
        {
            const auto offset = prefix.size() + (arg == 0 ? 0 : arg == 1 ? 2 : 5);
            StaticEditorContext c;
            Check(doc.Analyze(offset, true, c) && c.signature.name == "Apply" && c.activeParameter == arg,
                "lambda return type: " + test.first + " argument " + std::to_string(arg));
            const auto partial = Query(source.substr(0, offset), true);
            Check(partial.signature.name == "Apply" && partial.activeParameter == arg,
                "unfinished call: " + test.first + " argument " + std::to_string(arg));
        }
    }
    const std::string call = "int Apply(fn()->map<int,int> cb,int i){return cb()[i];} Apply(";
    const auto partial = Query(call + "fn()->map<int,", true);
    Check(partial.signature.name == "Apply" && partial.activeParameter == 0, "unfinished lambda return type");
    const auto comparison = Query("void Use(bool a,int b,int c){} int n=3; Use(n < 4, n >> 1, ", true);
    Check(comparison.signature.name == "Use" && comparison.activeParameter == 2, "comparison and shift");
    const auto nested = Query("import system;" + call + "fn()->map<int,int>{return system.jsonDecode<map<int,int>>(", true);
    Check(nested.signature.name == "jsonDecode" && nested.activeParameter == 0, "generic call inside lambda");
}

static void CollectionConstructors()
{
    Check(Query("array32<float> a; a.copy_from(", true).signature.parameters ==
        std::vector<std::string>{"array32<float> source", "int sourceStart", "int destinationStart", "int count"},
        "array copy argument names");
    Check(Query("array<float>(", true).signature.detail == "array<float>(int size = 0, float fill = 0.0)", "array signature");
    const auto a = Query("void Run(){array32<int> pixels = array32<int>(128, ", true);
    Check(a.signature.name == "array32" && a.activeParameter == 1 &&
        a.signature.parameters == std::vector<std::string>{"int size = 0", "int fill = 0"}, "compact array fill");
    Check(Query("import system; set<string>(", true).signature.detail ==
        "set<string>(list<string> values (optional))", "set initializer");
    Check(Query("enum Tone { Dark, Light }; array<Tone>(", true).signature.detail ==
        "array<Tone>(int size = 0, Tone fill = Tone(0))", "enum default");
    for (const auto& item : std::vector<std::pair<std::string, std::string>>{
        {"array<bool>", "bool fill = false"}, {"array<Vector2>", "Vector2 fill = Vector2()"},
        {"array<Vector3>", "Vector3 fill = Vector3()"}, {"array<Vector4>", "Vector4 fill = Vector4()"},
        {"array<Quaternion>", "Quaternion fill = Quaternion()"}, {"array32<float>", "float fill = 0.0"}})
    {
        const auto c = Query(item.first + "(max(1, 2), ", true);
        Check(c.activeParameter == 1 && c.signature.parameters.size() == 2 && c.signature.parameters[1] == item.second,
            item.first);
    }
    const std::string outer = "void Use(array<float> a, int n){} Use(";
    Check(Query(outer + "array<float>(", true).signature.name == "array", "inner constructor");
    const auto resumed = Query(outer + "array<float>(2, 0.5), ", true);
    Check(resumed.signature.name == "Use" && resumed.activeParameter == 1, "resume outer call");
    for (const auto& invalid : {"array<string>(", "array32<bool>(", "set<float>("})
        Check(Query(outer + invalid, true).signature.name.empty(), invalid);
    Check(Query("array<float>()", true).signature.name.empty(), "closed constructor");
    Check(Query("import system; system.jsonDecode<array<int>>(", true).signature.name == "jsonDecode", "nested generic type");
    StaticEditorDocument doc;
    const std::string text = "int n = 1;\narray<float> x = array<float>(n, );";
    doc.Open(text, 1);
    StaticEditorContext c;
    Check(doc.Analyze(text.find('(') + 1, true, c) && c.signature.name == "array" && c.activeParameter == 0,
        "cached constructor");
    Check(doc.Analyze(text.find(')'), true, c) && c.signature.name == "array" && c.activeParameter == 1 &&
        doc.Stats().fullParses == 1, "cached fill");
}

static void IncompleteStatement()
{
    const std::string start = "void F(map<string,int> m){\n m.keys().append(";
    const std::string next = "\n int n = 0;\n}";
    const std::string closed = start + ")" + next;
    StaticEditorDocument doc;
    doc.Open(closed, 1);
    StaticEditorContext c;
    Check(doc.Analyze(start.size(), true, c) && c.signature.parameters.at(0) == "string value",
        "chain before declaration without semicolon");
    Check(doc.Change(start.size(), start.size() + 1, "", 2), "delete closing parenthesis");
    Check(doc.Analyze(start.size(), true, c) && c.signature.parameters.at(0) == "string value",
        "open chain before declaration");
    Check(doc.Analyze(doc.Text().find("0;") + 2, false, c) && c.variables.count("n"), "next declaration");
    const std::string comma = start + "\"id\", ";
    Check(AnalyzeStaticEditor(comma + ")" + next, comma.size(), {}, true, c) && c.activeParameter == 1 &&
        c.signature.parameters.size() == 2 && c.signature.parameters[1] == "int index (optional)", "second argument before automatic closing parenthesis");
    const std::string multi = "void F(map<string,int> m, int n){m.try_get(\n  \"id\",\n  out n);\n}";
    Check(AnalyzeStaticEditor(multi, multi.find("out n") + 4, {}, true, c) && c.activeParameter == 1 &&
        c.signature.parameters.at(1) == "out int value", "multiline out argument");
    const std::string valid = start + "\"id\");" + next;
    StaticCompileResult result;
    Check(CompileStaticSource(valid, result), "valid semicolon");
    Check(!CompileStaticSource(comma + ");" + next, result), "compiler rejects incomplete argument");
    Check(!CompileStaticSource(start + "\"id\")" + next, result), "compiler still requires semicolon");
}

static void HostMemberBeforeStatement(const StaticEditorInputs& inputs)
{
    const std::string start = "enum Mode{Off,On};struct Point{int x;};void Foo(){}\n"
        "void Inspect(){GameObject p=this;\n";
    StaticEditorContext c;
    for (const std::string type : {"Mode", "Vector3", "Point", "GameObject"})
    {
        const std::string before = start + "this.";
        const std::string tail = "\n" + type + " next;\nnext.\n}";
        StaticEditorDocument doc;
        doc.Open(before + tail, 1);
        Check(doc.Analyze(before.size(), false, c, inputs) && Detail(c, "Name") == "string this.Name" &&
            c.receivers.at(c.words.size()).type == "GameObject", "host receiver before " + type);
        Check(doc.Change(before.size(), before.size(), "Na", 2) &&
            doc.Analyze(before.size() + 2, false, c, inputs) && Detail(c, "Name") == "string this.Name" &&
            doc.Stats().prefixReuses == 1, "cached host member before " + type);
        Check(doc.Analyze(doc.Text().rfind('.') + 1, false, c, inputs) &&
            c.variables.at("next").type == type, "preserve declaration after host member: " + type);
    }
    for (const std::string next : {"Foo();", "this.Name=\"changed\";", "GameObject node=this;"})
    {
        const std::string tail = "\n" + next + "\n}";
        const std::string prefix = start + "Services.Sc";
        Check(AnalyzeStaticEditor(prefix + tail, prefix.size(), {}, false, c, {}, inputs) &&
            !Detail(c, "Scene").empty(), "host prefix before " + next);
        const std::string name = start + "this.Name";
        Check(AnalyzeStaticEditor(name + tail, name.size() - 1, {}, false, c, {}, inputs) &&
            c.hover == "string this.Name", "host hover before " + next);
    }
    for (const std::string expr : {"this.", "this.Na", "p."})
        Check(Detail(Query(start + expr + "\nGameObject node=this;\nnode.", false, inputs), "Name") ==
            "string node.Name", "next receiver after " + expr);
    StaticCompileResult compiled;
    Check(!CompileStaticSource("this.\nGameObject node=this;", compiled, inputs.host),
        "editor recovery does not allow unfinished members in scripts");
    Check(CompileStaticSource("string name=this.\nName;", compiled, inputs.host) &&
        !Detail(Query("this.\nName.", false, inputs), "trim").empty(), "valid multiline host property");
}

static void Host()
{
    HostSchema schema;
    auto& types = schema.Types();
    const auto service = schema.AddObject("Services"), scene = schema.AddObject("Scene"), node = schema.AddObject("GameObject");
    Check(schema.AddGlobal("Services", service) && schema.AddProperty(service, "Scene", scene, true, false), "globals");
    Check(schema.AddMethod(scene, "Find", node, {types.String()}, {"name"}) &&
        schema.AddProperty(node, "Name", types.String()), "members");
    Check(schema.AddMethod(node, "Get", types.Bool(), {types.Int()}, {"v"}, {ApiParameterMode::Out}) != 0, "host out");
    const auto ready = schema.AddEvent(node, "OnReady", types.FunctionOf(types.Void(), {}));
    const auto text = schema.AddEvent(node, "OnText", types.FunctionOf(types.Void(), {types.String()}));
    Check(ready && text && schema.AddEvent(node, "OnText", types.FunctionOf(types.Void(), {types.Int()}), "On"),
        "host events");
    const auto player = schema.AddObject("Player", node);
    Check(schema.AddProperty(player, "Score", types.Int()), "derived property");
    StaticEditorInputs inputs;
    inputs.host = &schema;
    Check(schema.AddGlobal("this", node) != 0, "host object for member recovery");
    HostMemberBeforeStatement(inputs);
    Check(schema.AddProperty(node, "Sink", types.String(), false, true) &&
        schema.AddProperty(node, "Title", types.String(), true, false), "property access");
    // 파생 타입의 element는 부모 타입이므로 첨자 접근에서 부모 멤버를 노출하면 안 된다.
    const std::string indexed = "Player p;p[0].";
    const auto invalid = Query(indexed, false, inputs);
    Check(!invalid.receivers.count(invalid.words.size()) && invalid.candidates.empty() &&
        Query(indexed + "Get(", true, inputs).signature.name.empty(), "native object index");
    const auto players = Query("list<Player> ps;ps[0].", false, inputs);
    Check(!Detail(players, "Name").empty() && !Detail(players, "Score").empty(), "indexed list of derived objects");
    const auto assigned = Query("GameObject base;Player child;(base=child).", false, inputs);
    Check(!Detail(assigned, "Name").empty() && Detail(assigned, "Score").empty() &&
        assigned.receivers.at(assigned.words.size()).type == "GameObject", "assignment preserves base type");
    for (const std::string property : {"Name", "Sink"})
    {
        const auto prefix = "GameObject obj;print((obj." + property + "=\"abc\").";
        Check(!Detail(Query(prefix, false, inputs), "trim").empty() &&
            Query(prefix + "sub(", true, inputs).signature.name == "sub", "property assignment: " + property);
        StaticCompileResult compiled;
        Check(CompileStaticSource(prefix + "sub(1,1));", compiled, &schema), "valid property assignment: " + property);
    }
    for (const std::string expr : {"obj.Sink", "(obj.Title=\"abc\")", "(obj.Sink+=\"abc\")", "(Services=null)"})
        Check(Query("GameObject obj;" + expr + ".", false, inputs).candidates.empty(), "access denied: " + expr);
    for (const std::string expr : {"true ? base : child", "false ? child : base", "true ? base : null"})
    {
        const auto c = Query("GameObject base;Player child;(" + expr + ").", false, inputs);
        Check(!Detail(c, "Name").empty() && Detail(c, "Score").empty() &&
            c.receivers.at(c.words.size()).type == "GameObject", "conditional host type: " + expr);
    }
    const auto sink = Query("Player p;p.Sink", false, inputs);
    Check(sink.hover == "string p.Sink (write-only)" && sink.candidates.size() == 1 &&
        sink.candidates.front().kind == StaticEditorItem::Property &&
        sink.candidates.front().hostBinding == schema.FindProperty(node, "Sink")->setter,
        "inherited write-only property uses its setter and reports the value type");
    const auto nameItems = Query("Player p;p.Name", false, inputs);
    Check(nameItems.candidates.size() == 1 && nameItems.hover == "string p.Name" &&
        nameItems.candidates.front().hostBinding == schema.FindProperty(node, "Name")->getter,
        "a readable and writable property appears once with its getter");
    StaticCompileResult rejected;
    Check(!CompileStaticSource("GameObject obj;string s=obj.Sink;", rejected, &schema) &&
        rejected.errorMessage.find("write-only") != std::string::npos, "listing a setter does not permit reads");

    const auto methods = Query("Player p;p.Add", false, inputs);
    Check(methods.candidates.size() == 1 && methods.candidates.front().hostBinding == InvalidHostBinding &&
        Detail(methods, "AddEvent") == "void p.AddEvent(string eventName, callback)", "unresolved event completion");
    const std::string registration = "Services.Scene.Find(\"Tree\").AddEvent(";
    const auto move = schema.AddEvent(player, "OnMove", types.FunctionOf(types.Void(), {types.Float()}));
    Check(move && schema.AddEvent(player, "Key \"A\"\\B", types.FunctionOf(types.Void(), {})), "derived events");
    const auto names = Query(registration + "\"", false, inputs);
    Check(names.eventName && names.candidates.size() == 2 && Detail(names, "OnReady") == "fn() -> void" &&
        Detail(names, "OnText") == "fn(string) -> void", "first argument on a returned base object");
    const auto inheritedNames = Query("Player p;p.AddEvent('On", false, inputs);
    Check(inheritedNames.candidates.size() == 3 && !Detail(inheritedNames, "OnReady").empty() &&
        Detail(inheritedNames, "OnMove") == "fn(float) -> void", "prefix includes inherited and derived events");
    const auto castNames = Query("GameObject g;(g as Player).AddEvent(/*name*/ \"OnM", false, inputs);
    Check(castNames.candidates.size() == 1 && castNames.candidates.front().kind == StaticEditorItem::Event &&
        castNames.candidates.front().hostBinding == move, "cast selects derived event ID");
    const auto custom = Query("Player p;p.On(\"", false, inputs);
    Check(custom.candidates.size() == 1 && Detail(custom, "OnText") == "fn(int) -> void",
        "custom registration method filters events and callback signatures");
    const auto escaped = Query("Player p;p.AddEvent(\"Key", false, inputs);
    Check(escaped.candidates.size() == 1 && escaped.candidates.front().name == "Key \\\"A\\\"\\\\B",
        "escape names for insertion in the current quote style");
    for (const std::string expr : {"print(\"", "Services.Scene.Find(\"", "Player p;p.AddEvent(\"OnReady\", \"",
        "Player p;p.AddEvent(print(\"", "Player p;p.AddEvent(\"On\"..\"", "Player p; // p.AddEvent(\"",
        "void F(){int p=0;p.AddEvent(\""})
    {
        StaticEditorContext other;
        Check(!AnalyzeStaticEditor(expr, expr.size(), {}, false, other, {}, inputs) && other.candidates.empty(),
            "ordinary strings and comments stay silent: " + expr);
    }
    for (const std::string arg : {"", "\"OnT", "\"Missing\", ", "name, ", "\"On\"..\"Text\", ", "\"\\u12\", "})
    {
        const auto help = Query(registration + arg, true, inputs);
        Check(help.signature.parameters == std::vector<std::string>{"string eventName", "callback"},
            "unknown event must not guess the callback: " + arg);
    }
    Check(Query(registration + "\"OnReady\", ", true, inputs).signature.parameters.at(1) == "fn() -> void callback",
        "first event");
    const auto event = Query(registration + "(\"On\\u0054ext\"), ", true, inputs);
    Check(event.activeParameter == 1 &&
        event.signature.parameters == std::vector<std::string>{"string eventName", "fn(string) -> void callback"},
        "decoded event name on a method result");
    Check(Query("Player p;p.On(\"OnText\", ", true, inputs).signature.parameters.at(1) == "fn(int) -> void callback",
        "inherited event under a different registration method");
    StaticEditorDocument events;
    const std::string call = "Player p;p.AddEvent(\"OnText\", );";
    events.Open(call, 1);
    StaticEditorContext help;
    const auto at = call.find("AddEvent");
    Check(events.Analyze(at, false, help, inputs) && events.Analyze(at + 2, false, help, inputs) &&
        help.hover == "void p.AddEvent(string eventName, fn(string) -> void callback)" &&
        help.candidates.size() == 1 && help.candidates.front().hostBinding == text, "cached event hover and binding");
    const auto name = call.find("OnText");
    Check(events.Analyze(name + 3, false, help, inputs) && help.eventName && help.prefix == "OnT" &&
        help.identifier == "OnText" && help.candidates.size() == 1 && help.candidates.front().hostBinding == text,
        "replace just the event contents when editing an existing call");
    Check(events.Change(name, name + 6, "OnReady", 2) && events.Analyze(at + 2, false, help, inputs) &&
        help.hover == "void p.AddEvent(string eventName, fn() -> void callback)" &&
        help.candidates.size() == 1 && help.candidates.front().hostBinding == ready, "changing the event refreshes hover");

    Check(Detail(Query("Services.Scene.", false, inputs), "Find") == "GameObject Services.Scene.Find(string name)", "Find");
    Check(Query("Services.Scene.Find(", true, inputs).signature.parameters.at(0) == "string name", "Find argument");
    const std::string path = "Services.Scene.Find(\"Tree\").";
    Check(!Detail(Query(path, false, inputs), "Name").empty(), "returned property");
    Check(!Detail(Query(path + "Name.", false, inputs), "trim").empty(), "string method");
    Check(Query(path + "Get(", true, inputs).signature.parameters.at(0) == "out int v", "host out label");
    Check(!Detail(Query("void F(){list<int> Services=[];Services.", false, inputs), "append").empty(), "local priority");
    StaticCompileResult result;
    Check(!CompileStaticSource("void F(){list<int> Services=[];}", result, &schema) &&
        result.errorMessage.find("cannot hide a host global") != std::string::npos, "language unchanged");
    StaticEditorDocument doc;
    doc.Open(path, 1);
    StaticEditorContext c;
    doc.Analyze(path.size(), false, c, inputs);
    Check(Detail(c, "Reset").empty(), "absent");
    Check(schema.AddMethod(node, "Reset", types.Void(), {}) != 0, "new method");
    doc.Analyze(path.size(), false, c, inputs);
    Check(!Detail(c, "Reset").empty(), "schema invalidation");
}

static void EditorLexicalRecovery()
{
    const std::string header = "void A(){\n";
    const std::string tail = "\n}\nvoid F(list<string> items){items[0].upper().find(\"x\");}";
    for (const std::string broken : {"string s=\"open;", "string s='open;", "string s=\"abc\\", "float x=1e+;",
        "int x=0x;", "int x=1 # 2;", "$x;", "int x=\xEF\xBC\x9B;", "int x=2\xC2\xA0;", "@; 1e; 0x;"})
    {
        const auto source = header + broken + tail;
        StaticCompileResult result;
        Check(!CompileStaticSource(source, result) && result.errorLine == 2, "strict lexical diagnostic: " + broken);
        StaticEditorContext c;
        const auto dot = source.find(".find") + 1;
        Check(AnalyzeStaticEditor(source, dot, {}, false, c) && !Detail(c, "find").empty(), "after error: " + broken);
        Check(AnalyzeStaticEditor(source, dot + 2, {}, false, c) && !c.hover.empty(), "hover after error: " + broken);
        Check(AnalyzeStaticEditor(source, dot + 5, {}, true, c) && c.signature.name == "find", "call after error: " + broken);
    }

    const std::string start = "void F(list<string> items){\nitems[0].find(\"items[0].";
    const auto source = start + "\nitems[0].find('second\nitems[0].";
    StaticEditorContext c;
    Check(!AnalyzeStaticEditor(source, start.size(), {}, false, c), "no completion inside a broken string");
    Check(AnalyzeStaticEditor(source, start.size(), {}, true, c) && c.signature.name == "find",
        "keep enclosing signature in a broken string");
    Check(!Detail(Query(source), "trim").empty(), "two broken strings in the same block");
    const std::string comment = "/*\nstring s;s.";
    Check(!AnalyzeStaticEditor(comment, comment.size(), {}, false, c), "an open block comment covers the rest");
    Check(!Detail(Query("void A(){string s=\"x;}\nvoid F(string t){t.upper()."), "find").empty(),
        "function after a quote that hid the closing brace");
    StaticEditorDocument doc;
    doc.Open(source, 1);
    Check(doc.Analyze(source.size(), false, c) && !Detail(c, "trim").empty(), "recover in cached document");
    Check(doc.Change(start.size(), start.size(), "\");", 2) &&
        doc.Analyze(doc.Text().size(), false, c) && !Detail(c, "trim").empty(), "repair one string and reparse");
}

static void ImportedBodyRecovery()
{
    ModuleEnumHints hints;
    hints.sourceName = "main.nc";
    hints.collectFunctionLocations = true;
    const std::string entry = "import labels as p;";
    const std::string before = "public struct Row{int id;}; public int First(int n){return n;}\nvoid Work(){\n";
    const std::string after = "\n}\nint Private(){return 0;}\npublic string Last(string s){return s;}\n"
        "public const int Size=1; public enum Kind{A,B};";
    for (const std::string body : {"int n=(1;", "int n=a[0;", "if(true { }", "int n=0; }", "{ int n;",
        "string s=\"unfinished;", "string s='abc\\", "int n=];", "if(true){int n=(2;}"})
    {
        const auto source = before + body + after;
        const auto loader = [&](const std::string&, const std::string&, ModuleSource& file, Error&) {
            file.sourceName = "labels.nc"; file.source = source; return true;
        };
        ModuleBundle bundle;
        Error strict, error;
        Check(!BundleModules(entry, hints.sourceName, loader, bundle, strict), "reject broken module: " + body);
        Check(!BundleModules(entry, hints.sourceName, loader, bundle, error, {}, nullptr, 100, nullptr, {}, &hints)
            && error.sourceName == "labels.nc" && error.message == strict.message && error.line == strict.line &&
            error.column == strict.column && bundle.source.empty(), "keep module diagnostic: " + body);
        Check(hints.functionResults.size() == 2 && hints.functionParameters.at("p.First").size() == 1 &&
            hints.functionLocations.at("p.Last").second == source.find("public string Last") &&
            hints.structures.at("p.Row").count("id") && hints.members.at("p.Kind").size() == 2 &&
            hints.globals.count("p.Size"), "recover only public declarations: " + body);
    }
}

static void Modules()
{
    ModuleEnumHints hints;
    hints.sourceName = "main.nc";
    StaticEditorInputs inputs;
    inputs.modules = &hints;
    ModuleBundle bundle;
    Error error;
    const std::string prefix = "import labels as p; ";
    const auto loader = [](const std::string&, const std::string&, ModuleSource& file, Error&) {
        file.sourceName = "labels.nc";
        file.source = "public enum Ink{Black,White};public struct Label{string text;};"
            "public list<int> IDs(int limit = 10){return [limit];} int Private(){return 0;}";
        return true;
    };
    Check(BundleModules(prefix, hints.sourceName, loader, bundle, error, {}, nullptr, 100, nullptr, {}, &hints), error.message);
    Check(hints.functionLocations.empty() && hints.definitions.empty(), "no locations by default");
    hints.collectFunctionLocations = true;
    Check(BundleModules(prefix, hints.sourceName, loader, bundle, error, {}, nullptr, 100, nullptr, {}, &hints), error.message);
    Check(hints.functionLocations.size() == 1 && hints.functionLocations.at("p.IDs").first == "labels",
        "only public functions from the original import");
    const auto items = Query(prefix + "p.", false, inputs);
    Check(items.candidates.size() == 3 && Detail(items, "Private").empty() && !Detail(items, "Label").empty(), "public only");
    Check(Query(prefix + "p.IDs(", true, inputs).signature.detail == "list<int> p.IDs(int limit = 10)", "default");
    Check(Detail(Query(prefix + "p.IDs().", false, inputs), "pop") == "int list.pop()", "import result");
    Check(Detail(Query(prefix + "list<int> Local(int n){return [n];}(true?p.IDs:Local)(1).", false, inputs),
        "pop") == "int list.pop()", "imported function value with default argument");
    Check(Query(prefix + "list<int> Local(string n){return [];}(true?p.IDs:Local)(1).", false, inputs).candidates.empty(),
        "imported parameter type mismatch");
    Check(Detail(Query(prefix + "p.Label x;x.", false, inputs), "text") == "string text", "field");
    for (const std::string decl : {"p.\nLabel x;", "p.Label\nx;"})
        Check(Detail(Query(prefix + decl + "x.", false, inputs), "text") == "string text",
            "multiline imported type: " + decl);
    Check(Query(prefix + "p.Ink.", false, inputs).candidates.size() == 2, "enum");
    Check(Query(prefix + "array<p.Ink>(", true, inputs).signature.detail ==
        "array<p.Ink>(int size = 0, p.Ink fill = p.Ink(0))", "imported enum array");
    Check(Query(prefix + "set<p.Ink>(", true, inputs).signature.detail ==
        "set<p.Ink>(list<p.Ink> values (optional))", "imported enum set");
    StaticEditorDocument doc;
    doc.Open(prefix + "p.IDs().", 1);
    StaticEditorContext c;
    doc.Analyze(doc.Text().size(), false, c, inputs);
    hints.functionResults["p.IDs"] = "string";
    ++inputs.revision;
    doc.Analyze(doc.Text().size(), false, c, inputs);
    Check(Detail(c, "pop").empty() && !Detail(c, "trim").empty(), "new module signature");
}

static void IndirectModuleTypes()
{
    ModuleEnumHints hints;
    hints.sourceName = "main.nc";
    StaticEditorInputs inputs;
    inputs.modules = &hints;
    ModuleBundle bundle;
    Error error;
    const auto loader = [](const std::string& name, const std::string& importer, ModuleSource& file, Error&) {
        file.sourceName = name + ".nc";
        if (name == "hero")
            file.source = "import stats as s; public struct Hero{int id; s.Stats data;};"
                "public s.Stats Get(){return s.Stats();} public s.Stats baseStats;"
                "public int Health(s.Stats v, int extra=1){return v.hp+extra;}"
                "public map<string,list<s.Stats>> rows; public fn(s.Stats)->s.Stats update;"
                "public fn(s.Stats)->s.Stats Wrap(fn(s.Stats)->s.Stats cb){return cb;}";
        else if (name == "other")
            file.source = "import stats as s; public s.Stats Get(){return s.Stats();}";
        else if (name == "stats" && importer == "other.nc")
        {
            file.sourceName = "other/stats.nc";
            file.source = "public struct Stats{string title;};";
        }
        else if (name == "stats")
            file.source = "import detail as d; public struct Stats{int hp; d.Row row; list<Stats> children;};"
                "public struct Unused{int unrelated;}; public int Secret(){return 1;}";
        else if (name == "detail")
            file.source = "public enum Kind{A,B}; public struct Row{string label; array<Kind> kinds;};";
        else return false;
        return true;
    };
    const auto prepare = [&](const std::string& source) {
        Check(BundleModules(source, hints.sourceName, loader, bundle, error, {}, nullptr, 100, nullptr, {}, &hints), error.message);
    };
    const std::string start = "import hero as h; ";
    hints.collectDefinitions = true;
    prepare(start);
    StaticEditorDocument doc;
    StaticEditorLocation point;
    doc.Open(start + "print(h.Get().row.label);", 1);
    Check(doc.Definition(doc.Text().find("label"), point, inputs) && point.sourceName == "detail.nc" &&
        point.begin == std::string("public enum Kind{A,B}; public struct Row{string ").size(), "indirect field definition");
    Check(!hints.definitions.count("h.Secret"), "indirect module names stay private");
    Check(hints.indirectNames.size() == 3 && hints.indirectStructures.size() == 2,
        "only reachable public types including recursive fields");
    const auto ask = [&](const std::string& expr) { return Query(start + expr, false, inputs); };
    Check(Detail(ask("h.Hero v; v."), "data") == "stats.Stats data", "indirect field type");
    Check(Detail(ask("h."), "baseStats") == "stats.Stats h.baseStats" &&
        Detail(ask("h."), "Get") == "stats.Stats h.Get()", "indirect result and global");
    Check(Query(start + "h.Health(", true, inputs).signature.detail ==
        "int h.Health(stats.Stats v, int extra = 1)", "indirect parameter and default");
    Check(Query(start + "h.Wrap(", true, inputs).signature.detail ==
        "fn(stats.Stats)->stats.Stats h.Wrap(fn(stats.Stats)->stats.Stats cb)", "nested signature");
    for (const std::string expr : {"h.Hero v; v.data.", "h.Get().", "h.baseStats.", "h.rows[\"x\"][0].",
        "h.update(h.Get()).", "h.Get().children[0].", "h.Wrap(h.update)(h.Get())."})
        Check(Detail(ask(expr), "hp") == "int hp", "indirect receiver " + expr);
    Check(Detail(ask("h.Get().row."), "kinds") == "array<detail.Kind> kinds" &&
        !Detail(ask("h.Get().row.label."), "trim").empty(), "nested enum and structure");
    Check(ask("stats.").candidates.empty() && ask("s.").candidates.empty() &&
        ask("detail.Kind.").candidates.empty() && ask("stats.Stats fake; fake.").candidates.empty(),
        "display names and dependency aliases are not in source scope");
    prepare(start + "import other; ");
    const std::string both = start + "import other; ";
    Check(Detail(Query(both + "h.Get().", false, inputs), "hp") == "int hp" &&
        Detail(Query(both + "other.Get().", false, inputs), "title") == "string title" &&
        Query(both + "(true?h.Get():other.Get()).", false, inputs).candidates.empty(),
        "same import and type spelling in different files");
    const std::string direct = both + "import stats as first; import stats as again; ";
    prepare(direct);
    Check(Query(direct + "h.Health(", true, inputs).signature.detail ==
        "int h.Health(first.Stats v, int extra = 1)", "use first alias of the resolved file");
    Check(Detail(Query(direct + "again.Stats v; (true?v:h.Get()).", false, inputs), "hp") == "int hp",
        "multiple aliases keep one type identity");
    Check(Detail(Query(direct + "other.Get().", false, inputs), "hp").empty(), "no matching by module spelling");
    prepare("");
    Check(hints.indirectNames.empty() && hints.indirectStructures.empty() && hints.typeAliases.empty() &&
        Query("h.Get().", false, inputs).candidates.empty(), "clear after removing imports");
}

static void Compare(StaticEditorDocument& doc, std::size_t pos, bool signature = false)
{
    StaticEditorContext full, cached;
    const auto& source = doc.Text();
    const bool ok = AnalyzeStaticEditor(source, pos, {}, signature, full);
    Check(doc.Analyze(pos, signature, cached) == ok, "query " + source);
    Check(full.identifier == cached.identifier && full.prefix == cached.prefix && full.hover == cached.hover &&
        full.words == cached.words && full.receivers.size() == cached.receivers.size() &&
        full.signature.detail == cached.signature.detail && full.signature.parameters == cached.signature.parameters &&
        full.activeParameter == cached.activeParameter && full.candidates.size() == cached.candidates.size(), "context " + source);
    for (const auto& r : full.receivers)
    {
        const auto& v = cached.receivers.at(r.first);
        Check(v.type == r.second.type && v.methodOwner == r.second.methodOwner &&
            v.excludedApiFlags == r.second.excludedApiFlags, "receiver " + source);
    }
    for (std::size_t i = 0; i < full.candidates.size(); ++i)
    {
        const auto& a = full.candidates[i];
        const auto& b = cached.candidates[i];
        Check(a.kind == b.kind && a.name == b.name && a.detail == b.detail && a.parameters == b.parameters, "item " + source);
    }
}

static void UnresolvedMembers()
{
    const std::string start = "import math; enum Mode{A,B}; struct P{string name;}; P Mk(){return P(\"p\");}"
        "void F(){P p=Mk(); list<P> lp=[p]; string tag=\"t\"; list<int> name=[]; ";
    // 없는 필드를 같은 이름의 지역 변수, 모듈 또는 열거형으로 해석하지 않는다.
    for (const std::string expr : {"Mk()", "lp[0]", "(p)", "missing()", "p"})
    {
        const auto prefix = start + expr + ".";
        for (const std::string field : {"tag", "math", "Mode"})
        {
            const auto result = Query(prefix + field + ".");
            Check(result.candidates.empty() && !result.receivers.count(result.words.size()),
                "unknown member: " + expr + "." + field);
        }
        Check(Query(prefix + "tag.sub(1, ", true).signature.name.empty(), "unknown string field: " + expr);
        Check(Query(prefix + "math.pow(1, ", true).signature.name.empty(), "unknown module field: " + expr);
    }
    Check(!Detail(Query(start + "tag."), "sub").empty() && !Detail(Query(start + "math."), "pow").empty() &&
        !Detail(Query(start + "Mode."), "A").empty(), "standalone names");
    const auto field = Query(start + "Mk().name.");
    Check(!Detail(field, "sub").empty() && Detail(field, "append").empty(), "field type takes precedence");

    // 편집 중에 독립된 이름과 필드 사이를 오갈 때 후보를 다시 판정한다.
    StaticEditorDocument doc;
    StaticEditorContext c;
    doc.Open(start + "tag.", 1);
    Check(doc.Analyze(doc.Text().size(), false, c) && !Detail(c, "sub").empty(), "initial variable");
    Check(doc.Change(start.size(), start.size(), "Mk().", 2) &&
        doc.Analyze(doc.Text().size(), false, c) && c.candidates.empty(), "variable becomes a missing field");
    Check(doc.Change(doc.Text().size(), doc.Text().size(), "su", 3), "partial name");
    Compare(doc, doc.Text().size());
    Check(doc.Change(start.size(), start.size() + 5, "", 4) &&
        doc.Analyze(doc.Text().size(), false, c) && !Detail(c, "sub").empty(), "restore variable");
}

static void IncompleteConditionals()
{
    const std::string start = "void F(bool b, list<string> ls){\n";
    StaticEditorContext c;
    for (const std::string head : {"int n=b ? ", "int n=b ? b ? ", "int n=b ? 0 : b ? ", "return b ? ", "print(b ? "})
    {
        const auto before = start + head + "ls[0].";
        for (const std::string tail : {"", ":", ": ;}", "\n}", ";\nstring later;", "\nstring later;", ":\nstring later;"})
            Check(AnalyzeStaticEditor(before + tail, before.size(), {}, false, c) &&
                !Detail(c, "trim").empty() && !c.variables.count("later"), "conditional member: " + head + tail);
        const auto call = start + head + "ls[0].upper().find(\"x\", ";
        for (const std::string tail : {"", ")", ") : ", ") : 0;}", ": 0;}", "\nstring later;"})
            Check(AnalyzeStaticEditor(call + tail, call.size(), {}, true, c) &&
                c.signature.name == "find" && c.activeParameter == 1, "conditional signature: " + head + tail);
    }

    // 바깥 호출의 닫는 괄호와 쉼표, 색인의 닫는 괄호는 해당 식에 남겨 둔다.
    for (const std::string expr : {"print(b ? ls[0].);", "print(b ? ls[0]. :, 2);", "ls[b ? ls[0]. : ];",
        "print(b ? (b ? ls[0].) : 0);", "int n=b ? ls[0]. :\nstring later=\"\";\nlater.trim();"})
    {
        const auto source = start + expr + "}";
        Check(AnalyzeStaticEditor(source, source.find("].") + 2, {}, false, c) &&
            !Detail(c, "trim").empty(), "conditional delimiter: " + expr);
    }
    for (const std::string tail : {"", " :"})
    {
        Check(!Detail(Query(start + "int n=b ? ls[0]." + tail + "\nlist<int> later;\nlater."), "append").empty(),
            "sibling after unfinished conditional" + tail);
        const auto partial = Query(start + "(b ? ls[0]" + tail + ").");
        Check(!partial.receivers.count(partial.words.size()) && partial.candidates.empty(),
            "unfinished conditional has no result type" + tail);
        StaticCompileResult result;
        Check(!CompileStaticSource(start + "string s=b ? ls[0]" + tail + ";}", result),
            "compiler rejects unfinished conditional" + tail);
    }
    StaticEditorDocument doc;
    const auto prefix = start + "string s=b ? ls[0].";
    doc.Open(prefix, 1);
    Compare(doc, prefix.size());
    Check(doc.Change(prefix.size(), prefix.size(), "tr", 2), "type in first branch");
    Compare(doc, prefix.size() + 2);
    Check(doc.Stats().prefixReuses == 1, "reuse partial conditional receiver");
    Check(doc.Change(prefix.size() + 2, prefix.size() + 2, "im() : ls[1].", 3), "start second branch");
    Compare(doc, doc.Text().size());
    Check(doc.Analyze(doc.Text().size(), false, c) && !Detail(c, "trim").empty(), "second branch after edit");

    const auto valid = start + "int n=(b ? ls[0] :\n b ? ls[1] :\n \"\").len();}";
    StaticCompileResult result;
    Check(CompileStaticSource(valid, result) &&
        AnalyzeStaticEditor(valid, valid.find(".len") + 1, {}, false, c) && !Detail(c, "trim").empty(),
        "complete multiline conditional retains its type");
}

static void IncompleteControlHeaders()
{
    const std::string start = "void F(list<string> ls, map<string,int> m){\n";
    for (const std::string header : {"if (", "if(false){} else if (", "while (", "switch (",
        "for(int i in ", "for(int i in 0, ", "foreach(string e in "})
    {
        const std::string before = start + header + "ls[0].";
        for (const std::string tail : {"", "\n}", ")\n}", "){}\n}"})
        {
            StaticEditorContext c;
            Check(AnalyzeStaticEditor(before + tail, before.size(), {}, false, c) &&
                !Detail(c, "trim").empty() && c.receivers.at(c.words.size()).type == "string" &&
                !c.variables.count("i") && !c.variables.count("e"), "control header: " + header + tail);
        }
        const std::string call = start + header + "ls[0].sub(1, ";
        for (const std::string tail : {"", "\n}", ")\n}", "))\n}"})
        {
            StaticEditorContext c;
            Check(AnalyzeStaticEditor(call + tail, call.size(), {}, true, c) && c.signature.name == "sub" &&
                c.activeParameter == 1, "control header signature: " + header + tail);
        }
        const std::string next = start + header + "m.keys().\nstring later=\"x\";\nlater.";
        const auto after = Query(next);
        Check(!Detail(after, "trim").empty() && !after.variables.count("i") && !after.variables.count("e"),
            "sibling after incomplete header: " + header);
    }

    for (const std::string range : {"ls[0].,", "0, ls[0].", ",ls[0].", "ls[0].,2"})
    {
        const auto source = start + "for(int i in " + range + ")\nstring later=\"x\";\nlater.";
        StaticEditorContext c;
        Check(AnalyzeStaticEditor(source, source.find("].") + 2, {}, false, c) &&
            !Detail(c, "trim").empty(), "partial range: " + range);
        Check(!Detail(Query(source), "trim").empty(), "sibling after partial range: " + range);
    }

    StaticEditorDocument doc;
    const auto prefix = start + "foreach(string e in m.keys().";
    doc.Open(prefix + "\n{e.trim();}\nls[0].trim();\n}", 1);
    StaticEditorContext c;
    Check(doc.Analyze(prefix.size(), false, c) && !Detail(c, "append").empty() && !c.variables.count("e"),
        "loop variable hidden in header");
    Check(doc.Analyze(doc.Text().find("e.trim") + 2, false, c) && !Detail(c, "trim").empty(),
        "loop variable visible in explicit block");
    Check(doc.Analyze(doc.Text().find("ls[0].") + 6, false, c) && !c.variables.count("e"),
        "loop variable hidden after block");
    Check(doc.Change(prefix.size(), prefix.size(), "a", 2), "control header prefix");
    Compare(doc, prefix.size() + 1);
    Check(doc.Change(prefix.size(), prefix.size() + 1, "clone())", 3), "finish control header");
    Compare(doc, doc.Text().find("e.trim") + 2);

    StaticCompileResult result;
    for (const std::string broken : {"if(true {}", "if(true){} else if(false {}", "while(false {}",
        "for(int i in 0){}", "for(int i in 0,){}", "for(int i in 0,1,){}", "for(int i in ,1){}",
        "for(int i in 0,,2){}", "foreach(string e in ls {}",
        "switch(1)", "switch(1 {}"})
        Check(!CompileStaticSource(start + broken + "}", result), "compiler rejects incomplete header: " + broken);
    const std::string valid = start + "for(int i in 0,\nint(2)) if(ls[i].trim().len()>0) print(i);\n"
        "foreach(string e in ls)\nprint(e);\nswitch(ls.len())\n{case 1: break;}\n}";
    Check(CompileStaticSource(valid, result), "valid multiline headers");
    Check(AnalyzeStaticEditor(valid, valid.find("].trim") + 2, {}, false, c) && !Detail(c, "trim").empty() &&
        c.variables.count("i"), "multiline range with a single-statement body");
}

static void MemberBeforeStatement()
{
    const std::string start = "import system;\nstring Name(){return \"a\";}\nvoid F(){\n"
        "list<string> ls=[\"a\"]; map<string,string> m={\"k\":\"a\"}; string s=\"a\";\n";
    for (const std::string next : {"if(true){}", "while(false){}", "for(int i in 0,2){}", "foreach(string v in ls){}",
        "switch(1){case 1: break;}", "return;", "print(s);", "sleep(0);", "Name();", "{print(1);}", "int n=1;", "// comment\nif(true){}",
        "fn()->void cb;", "fn(int)->list<string> convert;", "array<int> a;", "array32<float> b;", "set<int> ids;"})
    {
        const std::string tail = "\n" + next + "\n}";
        for (const std::string expr : {"ls[0].", "m[\"k\"].", "Name().", "(s).", "s."})
        {
            const std::string before = start + expr;
            StaticEditorDocument doc;
            doc.Open(before + tail, 1);
            StaticEditorContext c;
            Check(doc.Analyze(before.size(), false, c) && !Detail(c, "sub").empty() &&
                c.receivers.count(c.words.size()) && c.receivers.at(c.words.size()).type == "string",
                "receiver before statement: " + expr + tail);
            Check(doc.Change(before.size(), before.size(), "s", 2), "insert member prefix");
            Compare(doc, before.size() + 1);
            Check(doc.Stats().prefixReuses == 1, "reuse member before " + next);
        }
        for (const std::string call : {"ls[0].sub(1, ", "m.keys().append("})
        {
            const std::string before = start + call;
            StaticEditorContext c;
            const bool second = call == "ls[0].sub(1, ";
            Check(AnalyzeStaticEditor(before + tail, before.size(), {}, true, c) &&
                c.signature.name == (second ? "sub" : "append") && c.activeParameter == (second ? 1 : 0),
                "signature before statement: " + call + tail);
        }
    }
    StaticEditorContext c;
    const std::string declaration = start + "s.\nint n=1;\n";
    Check(AnalyzeStaticEditor(declaration + "}", declaration.size(), {}, false, c) &&
        c.variables.count("n") && c.variables.at("n").type == "int", "declaration after a plain receiver");

    const std::string methods = "import system;\nstring Pick(map<string,int> data){return \"a\";}\n"
        "void F(){list<string> ls=[\"a\"];\n";
    for (const std::string expr : {"ls[0].\nsub(\nint(0),\n1).", "ls[0].sub(\narray<int>(1)[0]).",
        "ls[0].sub(\nfn()->int{return 0;}()).", "ls[0].sub(\nset<int>().len()).", "Pick(\n{\"n\":1}).",
        "ls[0].sub(\nfalse ? 0 : 1)."})
    {
        const std::string source = methods + expr + "trim();\n}";
        StaticCompileResult result;
        Check(CompileStaticSource(source, result), "valid multiline source: " + expr);
        Check(AnalyzeStaticEditor(source, methods.size() + expr.size(), {}, false, c) &&
            !Detail(c, "sub").empty(), "multiline method and arguments: " + expr);
    }
}

static void Navigation()
{
    const std::string source =
        "int value = 3; void Run(int n){"
        "int copy=value; {int value=value; print(value);} print(value);"
        "for(int i in 0,n){print(i);} foreach(int j in [n]){print(j);}"
        "fn(int)->int f=fn(int x)->int{return x+copy;}; print(f(n));}"
        "void Later(){Run(value);}";
    StaticEditorDocument doc;
    doc.Open(source, 1);
    StaticEditorLocation point;
    const auto expect = [&](const char* use, const char* declaration, const std::string& word) {
        const auto cursor = source.find(use) + std::string(use).rfind(word);
        const auto target = source.find(declaration) + std::string(declaration).rfind(word);
        Check(doc.Definition(cursor, point) && point.sourceName.empty() && point.begin == target &&
            point.end == target + word.size(), use);
    };
    expect("copy=value", "int value", "value");
    expect("int value=value", "int value", "value");
    expect("value; print(value)", "{int value", "value");
    expect("} print(value)", "int value", "value");
    expect("print(i)", "int i", "i");
    expect("print(j)", "int j", "j");
    expect("return x", "int x", "x");
    expect("x+copy", "int copy", "copy");
    expect("print(f", "int f", "f");
    expect("print(f(n", "int n", "n");
    expect("Later(){Run", "void Run", "Run");
    Check(doc.DocumentSymbols().size() == 3 && doc.Stats().fullParses == 1, "shared navigation tree");
    Check(!doc.Definition(source.size() + 1, point) && !doc.Definition(source.find("print"), point), "no script definition");

    doc.Open("int Red; enum Color{Red,Blue}; print(Color.Red); print(Red);", 1);
    const auto member = doc.Text().find("{Red") + 1;
    Check(doc.Definition(member, point) && point.begin == member &&
        doc.Definition(doc.Text().find(".Red") + 1, point) && point.begin == member &&
        doc.Definition(doc.Text().rfind("Red"), point) && point.begin == doc.Text().find("Red"),
        "enum declaration and qualified member never select a same-named global");

    doc.Open("struct S{int a; int ab;}; S s; print(s.a); int tail; print(tail);", 2);
    const auto field = doc.Text().find(".a") + 2;
    StaticEditorContext context;
    Check(doc.Analyze(field, false, context), "member candidates");
    bool memberEdit = false;
    Check(doc.Change(field, field, "b", 3, &memberEdit) && memberEdit, "prefix edit");
    Check(doc.Definition(field + 1, point) && point.begin == doc.Text().find("ab"), "new field after prefix edit");
    Check(doc.Definition(doc.Text().rfind("tail"), point) && point.begin == doc.Text().find("tail") &&
        doc.DocumentSymbols().back().nameBegin == point.begin && doc.Stats().fullParses == 2, "shifted outline and definition");
    doc.Open("int First(){return Second();} int Second(){return 1;", 4);
    Check(doc.Definition(doc.Text().find("Second"), point) && point.begin == doc.Text().rfind("Second") &&
        doc.DocumentSymbols().back().end == doc.Text().size(), "forward call and unfinished function");
}

static void Incremental()
{
    StaticEditorDocument doc;
    doc.Open("string Name(){return \"a\";}print((true?Name:fn()->string{return \"b\";})().", 1);
    Compare(doc, doc.Text().size());
    Check(doc.Change(doc.Text().size(), doc.Text().size(), "tr", 2), "function result prefix");
    Compare(doc, doc.Text().size());
    Check(doc.Stats().prefixReuses == 1, "function result cache");

    doc.Open("string s=\"a\";(true?s:null).", 1);
    Compare(doc, doc.Text().size());
    const auto dot = doc.Text().size();
    Check(doc.Change(dot, dot, "tr", 2), "conditional prefix");
    Compare(doc, dot + 2);
    Check(doc.Stats().prefixReuses == 1, "conditional receiver cache");

    doc.Open("import math; math.", 1);
    Compare(doc, doc.Text().size());
    for (const auto* edit : {"s", "i", "n"})
    {
        const auto pos = doc.Text().size();
        Check(doc.Change(pos, pos, edit, doc.Version() + 1), "range");
        Compare(doc, pos + 1);
    }
    Check(doc.Stats().fullParses == 1 && doc.Stats().prefixReuses == 3, "prefix path");
    Check(!doc.Change(0, 1, "x", 2) && !doc.Change(2, 1, "x", 5), "invalid version and range");
    Check(doc.Change(doc.Text().size(), doc.Text().size(), "(", 5), "open call");
    Compare(doc, doc.Text().size(), true);
    Check(doc.Stats().fullParses == 2, "fallback");
    std::string source = "void F(){list<int> m;m.append(1,0); /*m.*/ string s=\"m.\";}\n"
                         "void G(){map<string,int> m;m.try_get(\"id\", ";
    doc.Open(source, 1);
    for (std::size_t i = 0; i <= source.size(); ++i)
    {
        Compare(doc, i);
        Compare(doc, i, true);
    }
    Check(doc.Stats().fullParses == 1 && doc.Stats().treeReuses > 100, "cursor-only reuse");
    const auto pos = source.find("list<int>");
    Check(doc.Change(pos, pos + 9, "string", 2), "declaration");
    Compare(doc, doc.Text().find("append"));
    Check(doc.Stats().fullParses == 2, "declaration invalidation");
    StaticEditorDocument other;
    other.Open("string m;m.", 2);
    Compare(other, other.Text().size());
    Check(other.Stats().fullParses == 1 && doc.Version() == 2, "project isolation");
}

static void Measure(bool reuse)
{
    std::string source = "import math;\n";
    for (int i = 0; i < 1000; ++i)
        source += "int F" + std::to_string(i) + "(int x){list<int> a=[x];return a.pop();}\n";
    const auto offset = source.size();
    source += "map<string,int> m;m.try_get(\"id\", out n); math.";
    StaticEditorDocument doc;
    doc.Open(source, 1);
    std::vector<double> times;
    for (int i = 0; i < 100; ++i)
    {
        const int step = i % 5;
        const auto pos = step == 0 ? offset + 20 : step == 1 ? source.find("out n", offset) : source.size();
        const auto start = std::chrono::steady_clock::now();
        StaticEditorContext result;
        const bool ok = reuse ? doc.Analyze(pos, step == 1, result) : AnalyzeStaticEditor(source, pos, {}, step == 1, result);
        const auto stop = std::chrono::steady_clock::now();
        Check(ok && (step == 1 ? result.activeParameter == 1 : !result.candidates.empty()), "measurement result");
        times.push_back(std::chrono::duration<double, std::milli>(stop - start).count());
        if (step >= 2)
        {
            const std::string name = step == 2 ? "s" : step == 3 ? "si" : "";
            source.replace(source.rfind('.') + 1, std::string::npos, name);
            if (reuse) doc.Change(doc.Text().rfind('.') + 1, doc.Text().size(), name, doc.Version() + 1);
        }
    }
    const auto stats = doc.Stats();
    std::sort(times.begin(), times.end());
    std::printf("bytes=%zu requests=100 parses=%zu tree=%zu prefix=%zu p50_ms=%.4f p95_ms=%.4f\n",
        source.size(), reuse ? stats.fullParses : times.size(), stats.treeReuses, stats.prefixReuses, times[49], times[94]);
}

int main(int argc, char** argv)
{
    try
    {
        if (argc == 2 && std::string(argv[1]) == "--measure-full") Measure(false);
        else if (argc == 2 && std::string(argv[1]) == "--measure-cached") Measure(true);
        else { Descriptions(); Receivers(); IndexedReceivers(); AssignmentReceivers(); ConditionalReceivers(); FunctionValueReceivers(); LambdaReturnSignatures(); CollectionConstructors(); IncompleteStatement(); Host(); EditorLexicalRecovery(); ImportedBodyRecovery(); Modules(); IndirectModuleTypes(); UnresolvedMembers(); IncompleteConditionals(); IncompleteControlHeaders(); MemberBeforeStatement(); Navigation(); Incremental(); std::puts("Editor checks passed"); }
        return 0;
    }
    catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); return 1; }
}
