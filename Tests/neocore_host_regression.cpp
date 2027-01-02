#include "NeoCoreHost.h"

#include <cstdio>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>

namespace
{
int checks = 0;
int failures = 0;

void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition)
    {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label.c_str());
    }
}

struct Object
{
    NeoCore::TypeId type = NeoCore::InvalidType;
    std::int64_t value = 10;
    double amount = 1.5;
    bool enabled = false;
    std::string text = "initial";
};

struct Fixture
{
    NeoCore::HostSchema schema;
    NeoCore::TypeId objectType = NeoCore::InvalidType;
    NeoCore::TypeId alienType = NeoCore::InvalidType;
    std::unique_ptr<NeoCore::HostBindings> bindings;
    std::map<std::uint64_t, Object> objects;
    std::string trace;
    int calls = 0;
    int resolutions = 0;
    bool nestedSucceeded = false;
    bool nullReceiverAfterReentry = false;
    bool nullObjectAfterReentry = false;
    bool retainedString = false;
    std::uint64_t observedId = 0;

    static std::uint64_t HighId() { return (std::numeric_limits<std::uint64_t>::max)() - 7; }

    // ID 조회는 빌린 포인터만 반환한다. 중첩 실행 뒤에는 다시 조회해야 한다.
    static void* Resolve(void* data, NeoCore::TypeId type, NeoCore::ObjectHandle id)
    {
        Fixture& fixture = *static_cast<Fixture*>(data);
        ++fixture.resolutions;
        const auto found = fixture.objects.find(id.value);
        return found != fixture.objects.end() && found->second.type == type ? &found->second : nullptr;
    }

    void AddObject(std::uint64_t id, NeoCore::TypeId type, std::int64_t value)
    {
        Object object;
        object.type = type;
        object.value = value;
        Check(objects.insert(std::make_pair(id, object)).second, "mock object IDs are never reused");
    }

    void Method(const char* name, NeoCore::TypeId result, const std::vector<NeoCore::TypeId>& parameters = {})
    {
        Check(schema.AddMethod(objectType, name, result, parameters) != NeoCore::InvalidHostBinding,
            std::string("register mock method ") + name + ": " + schema.LastError());
    }

    Fixture()
    {
        objectType = schema.AddObject("Object");
        alienType = schema.AddObject("AlienObject");
        NeoCore::TypeRegistry& types = schema.Types();
        // 호스트 객체와 문자열은 타입 자체가 null 을 담는다. 별도 nullable 타입은 없다.
        const NeoCore::TypeId nullableObject = objectType;
        const NeoCore::TypeId nullableText = types.String();
        Check(schema.AddProperty(objectType, "Value", types.Int()), "register integer property");
        Check(schema.AddProperty(objectType, "Amount", types.Float()), "register float property");
        Check(schema.AddProperty(objectType, "Enabled", types.Bool()), "register bool property");
        Check(schema.AddProperty(objectType, "Text", types.String()), "register string property");
        Check(schema.AddProperty(objectType, "ReadOnly", types.Int(), true, false), "register readonly property");
        Check(schema.AddProperty(objectType, "WriteOnly", types.Int(), false, true), "register writeonly property");
        Check(schema.AddProperty(objectType, "Optional", nullableText), "register string property that accepts null");
        Check(schema.AddProperty(objectType, "Child", objectType, true, false), "register native property");
        Check(schema.AddProperty(objectType, "MaybeChild", nullableObject, true, false), "register nullable native property");
        Method("EchoInt", types.Int(), {types.Int()});
        Method("EchoFloat", types.Float(), {types.Float()});
        Method("EchoBool", types.Bool(), {types.Bool()});
        Method("EchoText", types.String(), {types.String()});
        Method("ZeroText", types.String());
        Method("Join", types.Int(), {objectType, objectType});
        Method("Identity", objectType, {objectType});
        Method("AcceptNullable", types.Bool(), {nullableObject});
        Method("NullableArgs", types.Bool(), {nullableText, nullableText});
        Method("NullableInt", nullableText);
        Method("NullableReturn", nullableObject);
        Method("Target", objectType);
        Method("Rhs", types.Int());
        Method("Mark", types.Int(), {types.Int()});
        Method("Reenter", types.Int());
        Method("ReenterObject", types.Int(), {objectType});
        Method("ReenterText", types.String(), {types.String()});
        Method("Destroy", types.Void());
        Method("DeleteOther", types.Void());
        Method("Touch", types.Void());
        Method("Fail", types.Int());
        Method("Bad", types.Int());
        Method("Void", types.Void());
        Check(schema.AddGlobal("Object", objectType), "native type and global can share a name");
        Check(schema.AddGlobal("Other", objectType), "register second host global");
        Check(schema.AddGlobal("Maybe", nullableObject), "register nullable host global");
        Check(schema.AddGlobal("Alien", alienType), "register different nominal host global");
        AddObject(1, objectType, 10);
        AddObject(2, objectType, 20);
        AddObject(3, alienType, 30);
        AddObject(HighId(), objectType, 70);
        bindings.reset(new NeoCore::HostBindings(schema, &Resolve, this));
        for (const NeoCore::HostBinding& binding : schema.Bindings())
        {
            const NeoCore::HostBinding copy = binding;
            Check(bindings->Bind(binding.id, [this, copy](NeoCore::HostCall& call) {
                ++calls;
                return Dispatch(copy, call);
            }), "link mock member " + binding.name);
        }
        Check(bindings->BindGlobal("Object", NeoCore::ObjectHandle(1)), "bind primary object");
        Check(bindings->BindGlobal("Other", NeoCore::ObjectHandle(2)), "bind second object");
        Check(bindings->BindGlobal("Maybe", NeoCore::ObjectHandle()), "bind nullable object to null");
        Check(bindings->BindGlobal("Alien", NeoCore::ObjectHandle(3)), "bind alien object");
        std::string error;
        Check(bindings->Validate(error), "complete mock binding: " + error);
    }

    void Override(const char* name, NeoCore::HostFunction function)
    {
        const NeoCore::HostBinding* method = schema.FindMethod(objectType, name);
        Check(method != nullptr, std::string("find override ") + name);
        if (method) Check(bindings->Bind(method->id, [this, function](NeoCore::HostCall& call) {
            ++calls;
            return function(call);
        }), std::string("override ") + name);
    }

    bool Dispatch(const NeoCore::HostBinding& binding, NeoCore::HostCall& call)
    {
        Check(call.UserData() == this, "callback userdata is the owning mock world");
        Check(call.ArgumentCount() == binding.parameters.size(), "callback argument count excludes receiver");
        Object* object = static_cast<Object*>(call.Receiver());
        if (!object) return false;
        const std::string& name = binding.name;
        if (binding.kind == NeoCore::HostBindingKind::Getter)
        {
            trace += "G";
            if (name == "Value" || name == "ReadOnly") call.ReturnInt(object->value);
            else if (name == "Amount") call.ReturnFloat(object->amount);
            else if (name == "Enabled") call.ReturnBool(object->enabled);
            else if (name == "Text") call.ReturnString(object->text);
            else if (name == "Child") call.ReturnObject(NeoCore::ObjectHandle(2));
            else call.ReturnNull();
            return true;
        }
        if (binding.kind == NeoCore::HostBindingKind::Setter)
        {
            trace += "S";
            if (name == "Value" || name == "WriteOnly") object->value = call.Int(0);
            else if (name == "Amount") object->amount = call.Float(0);
            else if (name == "Enabled") object->enabled = call.Bool(0);
            else if (name == "Text") object->text = call.String(0);
            else if (name == "Optional") object->value = call.IsNull(0) ? -99 : call.Int(0);
            return true;
        }
        if (name == "EchoInt") call.ReturnInt(call.Int(0));
        else if (name == "EchoFloat") call.ReturnFloat(call.Float(0));
        else if (name == "EchoBool") call.ReturnBool(call.Bool(0));
        else if (name == "EchoText") call.ReturnString(call.String(0));
        else if (name == "ZeroText") call.ReturnString(std::string("a\0b", 3));
        else if (name == "Join")
        {
            // null 인자는 호스트가 판단한다. 모의 호스트는 두 객체를 모두 요구한다.
            if (call.Object(0) == nullptr || call.Object(1) == nullptr) { call.Fail("Join requires two live objects"); return false; }
            call.ReturnInt(static_cast<Object*>(call.Object(0))->value + static_cast<Object*>(call.Object(1))->value);
        }
        else if (name == "Identity") { observedId = call.ObjectId(0).value; call.ReturnObject(call.ObjectId(0)); }
        else if (name == "AcceptNullable") call.ReturnBool(call.IsNull(0) && !call.ObjectId(0) && call.Object(0) == nullptr);
        else if (name == "NullableArgs") call.ReturnBool(call.IsNull(0) && call.IsNull(1));
        else if (name == "NullableInt" || name == "NullableReturn") call.ReturnNull();
        else if (name == "Target") { trace += "T"; call.ReturnObject(call.ReceiverId()); }
        else if (name == "Rhs") { trace += "R"; call.ReturnInt(4); }
        else if (name == "Mark") { trace += std::to_string(call.Int(0)); call.ReturnInt(call.Int(0)); }
        else if (name == "Destroy") { trace += "D"; objects.erase(call.ReceiverId().value); }
        else if (name == "DeleteOther") { trace += "D"; objects.erase(2); }
        else if (name == "Touch") trace += "X";
        else if (name == "Void") {}
        else if (name == "Fail") { call.Fail("mock host failure"); return false; }
        else if (name == "Bad") call.ReturnInt(1);
        else { call.Fail("unconfigured reentry callback"); return false; }
        return true;
    }
};

std::unique_ptr<NeoCore::Program> Compile(Fixture& fixture, const char* source, const char* label, bool debug)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, *fixture.bindings, error, label, debug);
    Check(program != nullptr, std::string(label) + (debug ? " debug" : " release") + " compile: " + error.message);
    return program;
}

NeoCore::Result Invoke(Fixture& fixture, const char* source, const char* label, bool debug)
{
    std::unique_ptr<NeoCore::Program> program = Compile(fixture, source, label, debug);
    if (program) return program->Call("Probe");
    NeoCore::Result result;
    result.error.message = "compilation failed";
    return result;
}

void ExpectInt(const NeoCore::Result& result, std::int64_t expected, const char* label)
{
    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == expected,
        std::string(label) + ": " + result.error.message);
}

void ExpectError(const NeoCore::Result& result, const char* label, const char* fragment = "")
{
    Check(!result.ok() && !result.error.message.empty() && result.error.message.find(fragment) != std::string::npos,
        std::string(label) + ": " + result.error.message);
}

void CheckScalarBindings(bool debug)
{
    Fixture fixture;
    ExpectInt(Invoke(fixture,
        "export int Probe(){Object.Value=Object.EchoInt(31);Object.Amount=Object.EchoFloat(2);"
        "Object.Enabled=Object.EchoBool(true);Object.Text=Object.EchoText(\"hello\");"
        "if(Object.Amount==2.0&&Object.Enabled&&Object.Text==\"hello\")return Object.Value;return -1;}",
        "scalar arguments and properties", debug), 31, "scalar values retain declared types");
    Check(fixture.objects[1].value == 31 && fixture.objects[1].amount == 2.0 && fixture.objects[1].enabled && fixture.objects[1].text == "hello",
        "property setters update only the resolved receiver");
    ExpectInt(Invoke(fixture,
        "export int Probe(){Object local=Other;return Object.Join(Object,local)+Object.Child.Value;}",
        "native identity and nested property", debug), 71, "native variables and chained getters");
    ExpectInt(Invoke(fixture,
        "export int Probe(){if(Maybe==null&&Object.MaybeChild==null&&Object.NullableReturn()==null"
        "&&Object.NullableInt()==null&&Object.AcceptNullable(null)&&Object.NullableArgs(null,null))return 1;return 0;}",
        "nullable host contracts", debug), 1, "nullable inputs and outputs preserve null");
    ExpectInt(Invoke(fixture,
        "export int Probe(){Object.Optional=null;Object.WriteOnly=9;return Object.ReadOnly;}",
        "writeonly and nullable setters", debug), 9, "writeonly setter and readonly getter");
    ExpectInt(Invoke(fixture, "export int Probe(){if(Maybe!=null)return Maybe.Value;return 5;}",
        "null host global comparison", debug), 5, "a null host global compares without a nullable type");
    ExpectInt(Invoke(fixture, "export int Probe(){Object other=null;if(other==null)return 5;return 0;}",
        "null host local comparison", debug), 5, "a null host local compares without a nullable type");
    ExpectInt(Invoke(fixture, "export int Probe(){Object other=Object;if(other!=null){int v=other.Value;int w=Object.Value;if(v==w)return 7;}return 0;}",
        "nonnull host local comparison", debug), 7, "a bound host local compares and dereferences");
    const NeoCore::Result nullReceiver = Invoke(fixture, "export int Probe(){return Maybe.Value;}", "null host object dereference", debug);
    Check(!nullReceiver.ok() && nullReceiver.error.message.find("null host object") != std::string::npos, "dereferencing a null host object fails at runtime: " + nullReceiver.error.message);
    const NeoCore::Result nullArgument = Invoke(fixture, "export int Probe(){return Object.Join(Object,null);}", "null object argument", debug);
    Check(!nullArgument.ok(), "a null argument reaches the host, which rejects it: " + nullArgument.error.message);
    const NeoCore::Result text = Invoke(fixture,
        "export string Probe(){return Object.EchoText(Object.ZeroText());}", "embedded zero string", debug);
    Check(text.ok() && text.value.kind() == NeoCore::Scalar::Kind::String && text.value.asString() == std::string("a\0b", 3),
        "host string snapshots preserve embedded NUL bytes");
}

void CheckInternalNames(bool debug)
{
    NeoCore::HostSchema schema;
    const NeoCore::TypeId object = schema.AddObject("PrefixObject");
    Check(schema.AddGlobal("__neocore_host_g0", object), "register legal underscore host global");
    Check(schema.AddProperty(object, "Value", schema.Types().Int()), "register internal name test property");
    const NeoCore::HostBindingId add = schema.AddMethod(object, "Add", schema.Types().Int(), {schema.Types().Int()});
    Check(add != NeoCore::InvalidHostBinding, "register internal name test method");
    std::int64_t value = 7;
    NeoCore::HostBindings bindings(schema,
        [](void* data, NeoCore::TypeId, NeoCore::ObjectHandle id) -> void* { return id.value == 1 ? data : nullptr; }, &value);
    Check(bindings.BindGlobal("__neocore_host_g0", NeoCore::ObjectHandle(1)), "bind legal underscore host global");
    const NeoCore::HostProperty* property = schema.FindProperty(object, "Value");
    Check(property != nullptr, "find internal name test property");
    if (!property) return;
    Check(bindings.Bind(property->getter, [](NeoCore::HostCall& call) {
        call.ReturnInt(*static_cast<std::int64_t*>(call.Receiver())); return true;
    }), "bind internal name test getter");
    Check(bindings.Bind(property->setter, [](NeoCore::HostCall& call) {
        *static_cast<std::int64_t*>(call.Receiver()) = call.Int(0); return true;
    }), "bind internal name test setter");
    Check(bindings.Bind(add, [](NeoCore::HostCall& call) {
        call.ReturnInt(*static_cast<std::int64_t*>(call.Receiver()) + call.Int(0)); return true;
    }), "bind internal name test method");
    const char* source = "int __neocore_host_b1=3;\n"
        "int __neocore_hostwrite_0(int __neocore_1){return __neocore_1+2;}\n"
        "// $neocore_host_b1 는 참조가 아니라 주석 내용이다.\n"
        "export int Probe(){\n"
        "__neocore_host_g0.Value=__neocore_hostwrite_0(__neocore_host_b1);\n"
        "__neocore_host_g0.Value+=__neocore_host_g0.Add(4);\n"
        "return __neocore_host_g0.Value;}";
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(source, bindings, error, "internal_names.nc", debug);
    Check(program != nullptr, "underscore names coexist with generated host/property helpers: " + error.message);
    if (program)
    {
        ExpectInt(program->Call("Probe"), 14, "generated host methods and write helpers retain distinct identities");
        Check(value == 14, "internal names preserve host property writeback");
    }
    Fixture fixture;
    const NeoCore::Result text = Invoke(fixture,
        "export string Probe(){return Object.EchoText(\"$neocore_host_b1 $neocore_ir_0 $neocore_return_0\");}",
        "literal internal names", debug);
    Check(text.ok() && text.value.kind() == NeoCore::Scalar::Kind::String &&
        text.value.asString() == "$neocore_host_b1 $neocore_ir_0 $neocore_return_0",
        "internal-looking text passes through host calls unchanged");
}

void CheckPropertyOrder(bool debug)
{
    Fixture fixture;
    ExpectInt(Invoke(fixture,
        "export int Probe(){Object.Target().Value=Object.Rhs();return 1;}", "property assignment order", debug),
        1, "plain property assignment succeeds");
    Check(fixture.trace == "RTS" && fixture.objects[1].value == 4, "property assignment evaluates RHS before target once");
    fixture.trace.clear();
    ExpectInt(Invoke(fixture,
        "export int Probe(){Object.Target().Value+=Object.Rhs();return 1;}", "compound property order", debug),
        1, "compound property assignment succeeds");
    Check(fixture.trace == "RTGS" && fixture.objects[1].value == 8, "compound property evaluates RHS then target getter setter once");
    fixture.trace.clear();
    ExpectInt(Invoke(fixture,
        "export int Probe(){int before=Object.Target().Value++;int after=++Object.Target().Value;return before*100+after;}",
        "property increment results", debug), 810, "postfix returns old value and prefix returns stored value");
    Check(fixture.trace == "TGSTGS", "property increments resolve one target and read/write once");
    fixture.trace.clear();
    ExpectInt(Invoke(fixture,
        "export int Probe(){Object.Target().Value-=2;Object.Target().Value*=3;Object.Target().Value/=4;return Object.Value;}",
        "property arithmetic", debug), 6, "all scalar compound property operators");
    fixture.trace.clear();
    ExpectInt(Invoke(fixture,
        "export int Probe(){return Object.EchoInt(Object.Mark(1)+Object.Mark(2));}", "method argument order", debug),
        3, "method arguments preserve left to right evaluation");
    Check(fixture.trace == "12", "method argument side effects run in source order");
    fixture.trace.clear();
    ExpectInt(Invoke(fixture,
        "export int Probe(){return Object.Enabled?Object.Mark(1):Object.Mark(2);}", "conditional host calls", debug),
        2, "conditional host property selects one callback");
    Check(fixture.trace == "G2", "conditional getter runs once and unselected host call is skipped");
    fixture.trace.clear();
    ExpectInt(Invoke(fixture,
        "export int Probe(){return (true?Object:Maybe).Value;}", "conditional host object", debug),
        6, "conditional native handle preserves its static object type");
    Check(fixture.trace == "G", "unselected null host object is not accessed");
    const NeoCore::Result floating = Invoke(fixture,
        "export float Probe(){Object.Amount=2;Object.Amount+=3;Object.Amount*=2;return Object.Amount;}",
        "floating property compound widening", debug);
    Check(floating.ok() && floating.value.kind() == NeoCore::Scalar::Kind::Float && floating.value.asFloat() == 10.0,
        "floating compound properties widen integer RHS before typed arithmetic");
}

void CheckIntegerPropertyOperators(bool debug)
{
    struct Case { const char* operation; std::int64_t initial; std::int64_t expected; };
    const Case cases[] = {
        {"%=", 11, 3}, {"&=", 13, 4}, {"|=", 9, 13},
        {"^=", 13, 9}, {"<<=", 3, 48}, {">>=", -32, -2}
    };
    for (const Case& item : cases)
    {
        Fixture fixture;
        fixture.objects[1].value = item.initial;
        const std::string source = "export int Probe(){return Object.Target().Value" + std::string(item.operation) + "Object.Rhs();}";
        ExpectInt(Invoke(fixture, source.c_str(), "integer property compound", debug), item.expected,
            "integer property compound uses typed arithmetic and returns stored value");
        Check(fixture.trace == "RTGS" && fixture.objects[1].value == item.expected,
            "integer property compound preserves RHS target getter setter order");
    }
    for (const char* operation : {"%=", "<<=", ">>="})
    {
        Fixture fixture;
        const char* divisor = std::string(operation) == "%=" ? "0" : "64";
        const std::string source = "export int Probe(){\nObject.Value" + std::string(operation) + divisor + ";\nreturn 1;}";
        const NeoCore::Result result = Invoke(fixture, source.c_str(), "integer property error", debug);
        ExpectError(result, "integer property errors stop before setter", std::string(operation) == "%=" ? "zero" : "shift");
        Check(fixture.trace == "G" && fixture.objects[1].value == 10,
            "failed integer property arithmetic does not call setter or alter the value");
        if (debug) Check(result.error.line == 2, "integer property error retains source line");
    }
}

void CheckRebinding(bool debug)
{
    Fixture fixture;
    const char* source = "export int Probe(){return Object.Value;}";
    std::unique_ptr<NeoCore::Program> first = Compile(fixture, source, "first instance", debug);
    std::unique_ptr<NeoCore::Program> second = Compile(fixture, source, "second instance", debug);
    if (!first || !second) return;
    NeoCore::Error error;
    ExpectInt(first->Call("Probe"), 10, "first initial object");
    Check(first->SetHostObject("Object", NeoCore::ObjectHandle(2), error), "instance global rebind: " + error.message);
    ExpectInt(first->Call("Probe"), 20, "global is resolved from current instance binding on each call");
    ExpectInt(second->Call("Probe"), 10, "rebinding does not affect another compiled instance");
    Check(first->SetHostObject("Object", NeoCore::ObjectHandle(), error), "host global accepts null: " + error.message);
    ExpectError(first->Call("Probe"), "null host global fails on member access", "null host object");
    Check(first->SetHostObject("Object", NeoCore::ObjectHandle(2), error), "rebind after null: " + error.message);
    ExpectInt(first->Call("Probe"), 20, "rebinding after null restores member access");
    Check(!first->SetHostObject("Unknown", NeoCore::ObjectHandle(1), error), "rebind rejects unknown global");
    Check(first->SetHostObject("Object", NeoCore::ObjectHandle(Fixture::HighId()), error), "rebind full-width unsigned object ID");
    ExpectInt(first->Call("Probe"), 70, "high ID receiver survives signed backend payload");
    Check(fixture.bindings->BindGlobal("Other", NeoCore::ObjectHandle(Fixture::HighId())), "bind high ID argument");
    ExpectInt(Invoke(fixture,
        "export int Probe(){Object local=Object.Identity(Other);return local.Value;}", "high ID return roundtrip", debug),
        70, "native return and argument retain all 64 ID bits");
    Check(fixture.observedId == Fixture::HighId(), "host observes original unsigned object argument ID");
}

void CheckInvalidObjects(bool debug)
{
    {
        Fixture fixture;
        std::unique_ptr<NeoCore::Program> program = Compile(fixture,
            "export int Probe(){\n Object.Destroy();\n return Object.Value;\n}", "destroyed receiver.nc", debug);
        if (!program) return;
        const NeoCore::Result result = program->Call("Probe");
        ExpectError(result, "destroyed receiver fails before getter", "no longer valid");
        Check(fixture.calls == 1 && fixture.trace == "D", "dead receiver never reaches host callback");
        if (debug) Check(result.error.line == 3, "dead receiver error refers to original source line, got " + std::to_string(result.error.line));
    }
    for (int argument = 0; argument != 2; ++argument)
    {
        Fixture fixture;
        const char* source = argument == 0
            ? "export int Probe(){Object dead=Other;Object.DeleteOther();return Object.Join(dead,Object);}"
            : "export int Probe(){Object dead=Other;Object.DeleteOther();return Object.Join(Object,dead);}";
        ExpectError(Invoke(fixture, source, "all object arguments validated", debug), "dead object argument is rejected", "argument");
        Check(fixture.calls == 1, "unused or later object argument is validated before callback entry");
    }
    {
        Fixture fixture;
        Check(fixture.bindings->BindGlobal("Other", NeoCore::ObjectHandle(3)), "bind object ID with wrong nominal runtime type");
        ExpectError(Invoke(fixture, "export int Probe(){return Object.Join(Object,Other);}", "resolver type mismatch", debug),
            "resolver rejects object of different native type", "argument");
        Check(fixture.calls == 0, "wrong runtime native type cannot enter typed thunk");
    }
    {
        Fixture fixture;
        Check(fixture.bindings->BindGlobal("Object", NeoCore::ObjectHandle(999)), "stale nonzero ID may be bound without dereferencing");
        ExpectError(Invoke(fixture, "export int Probe(){return Object.Value;}", "unresolved global", debug), "stale global fails at member access");
        Check(fixture.calls == 0, "unresolved global never reaches callback");
    }
}

void CheckReentry(bool debug)
{
    {
        Fixture fixture;
        fixture.Override("ReenterText", [&fixture](NeoCore::HostCall& call) {
            fixture.nestedSucceeded = call.CallScript("Nested").ok();
            call.ReturnString("ignored after nested failure");
            return true;
        });
        std::unique_ptr<NeoCore::Program> program = Compile(fixture,
            "string text=Object.ReenterText(\"initial\");export void Nested(){Object.EchoText(text);}"
            "export int Probe(){Object.Touch();return 1;}", "top-level execution rejects reentry", debug);
        if (program)
        {
            const char* reentry = "reentry is not allowed before top-level execution completes";
            ExpectError(program->Call("Probe"), "nested call cannot observe a pending dynamic assignment", reentry);
            Check(!fixture.nestedSucceeded && fixture.calls == 1 && fixture.trace.empty(),
                "top-level reentry never enters nested callback or exported body");
            ExpectError(program->Run(), "failed top-level execution stays failed", reentry);
            Check(fixture.calls == 1, "failed top-level code is not replayed");
        }
    }
    {
        Fixture fixture;
        fixture.Override("Reenter", [&fixture](NeoCore::HostCall& call) {
            Check(call.Receiver() != nullptr, "receiver valid before nested call");
            const NeoCore::Result nested = call.CallScript("Nested");
            fixture.nestedSucceeded = nested.ok();
            fixture.nullReceiverAfterReentry = call.Receiver() == nullptr;
            call.ReturnInt(99);
            return true;
        });
        ExpectError(Invoke(fixture,
            "export void Nested(){Object.Destroy();}export int Probe(){int x=Object.Reenter();Object.Touch();return x;}",
            "reentry destroys receiver", debug), "reentry invalidates cached receiver", "no longer valid");
        Check(fixture.nestedSucceeded && fixture.nullReceiverAfterReentry && fixture.trace == "D",
            "nested destruction succeeds but outer callback cannot resume with stale pointer");
    }
    {
        Fixture fixture;
        fixture.Override("ReenterObject", [&fixture](NeoCore::HostCall& call) {
            Check(call.Object(0) != nullptr, "argument valid before nested call");
            fixture.nestedSucceeded = call.CallScript("Nested").ok();
            fixture.nullObjectAfterReentry = call.Object(0) == nullptr;
            call.ReturnInt(99);
            return true;
        });
        ExpectError(Invoke(fixture,
            "export void Nested(){Object.DeleteOther();}export int Probe(){return Object.ReenterObject(Other);}",
            "reentry destroys argument", debug), "reentry invalidates every cached argument", "argument");
        Check(fixture.nestedSucceeded && fixture.nullObjectAfterReentry, "argument cache is re-resolved after script callback");
    }
    {
        Fixture fixture;
        fixture.Override("Reenter", [&fixture](NeoCore::HostCall& call) {
            fixture.nestedSucceeded = call.CallScript("Nested").ok();
            call.ReturnInt(99);
            return true;
        });
        ExpectError(Invoke(fixture,
            "export int Nested(){return Object.Fail();}export int Probe(){int x=Object.Reenter();Object.Touch();return x;}",
            "nested host failure remains sticky", debug), "swallowed nested failure propagates", "mock host failure");
        Check(!fixture.nestedSucceeded && fixture.trace.empty(), "failed nested callback prevents outer script continuation");
    }
    {
        Fixture fixture;
        fixture.Override("Reenter", [&fixture](NeoCore::HostCall& call) {
            const NeoCore::Result nested = call.CallScript("Nested", {NeoCore::Scalar::Int(7)});
            fixture.nestedSucceeded = nested.ok();
            call.ReturnInt(nested.ok() ? nested.value.asInt() + static_cast<Object*>(call.Receiver())->value : 0);
            return true;
        });
        ExpectInt(Invoke(fixture,
            "export int Nested(int n){Object.Value=n;return n+1;}export int Probe(){return Object.Reenter();}",
            "successful typed reentry", debug), 15, "callback passes scalar arguments and observes re-resolved receiver");
        Check(fixture.nestedSucceeded, "successful nested exported function result");
        ExpectInt(Invoke(fixture, R"(
            fn(int)->int callback;
            export int Nested(int n) { Object.Value = 0; return callback(n); }
            export int Probe() {
                int state = 0;
                callback = fn(int n)->int {
                    if (n == 0) {
                        state = 4;
                        int nested = Object.Reenter();
                        return state * 100 + nested;
                    }
                    state += n;
                    return state;
                };
                return callback(0);
            }
        )", "closure reentry through host", debug), 1111, "host reentry shares the calling closure's state");
    }
    {
        Fixture fixture;
        fixture.Override("ReenterText", [&fixture](NeoCore::HostCall& call) {
            const std::string& saved = call.String(0);
            const std::string before = saved;
            fixture.nestedSucceeded = call.CallScript("Nested").ok();
            fixture.retainedString = saved == before && call.String(0) == "before/value";
            call.ReturnString(saved);
            return true;
        });
        const NeoCore::Result result = Invoke(fixture,
            "string source=\"before\";void Grow(int n){if(n>0) Grow(n-1);else source=\"after\";}"
            "export void Nested(){Grow(256);list<string> slots=[];slots.resize(64,\"overwritten\");Object.Text=source;}"
            "export string Probe(){return Object.ReenterText(source..\"/value\");}", "argument string survives reentry", debug);
        Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::String && result.value.asString() == "before/value"
            && fixture.nestedSucceeded && fixture.retainedString, "owned string snapshot survives VM stack and source mutation: " + result.error.message);
    }
    {
        Fixture fixture;
        fixture.Override("Reenter", [&fixture](NeoCore::HostCall& call) {
            fixture.objects.erase(call.ReceiverId().value);
            fixture.nullReceiverAfterReentry = call.ResolveReceiver() == nullptr;
            call.ReturnInt(99);
            return true;
        });
        ExpectError(Invoke(fixture, "export int Probe(){return Object.Reenter();}", "external receiver invalidation", debug),
            "explicit resolver reports deletion outside CallScript");
        Check(fixture.nullReceiverAfterReentry, "ResolveReceiver bypasses old borrowed pointer");
    }
}

void CheckSortAfterFailedHandler(bool debug)
{
    for (const char* first : {"Bad", "FailList", "FailMap"})
    {
        Fixture fixture;
        fixture.Override("Reenter", [first](NeoCore::HostCall& call) {
            ExpectError(call.CallScript(first), "first handler fails", "list index out of range");
            ExpectInt(call.CallScript("Rank"), 123, "list.sort completes after a failed handler");
            ExpectInt(call.CallScript("Keys"), 123, "map.sort completes after a failed handler");
            call.ReturnInt(1);
            return true;
        });
        const NeoCore::Result result = Invoke(fixture, R"(export int Bad(){list<int> xs=[0];return xs[7];}
            bool Broken(int a,int b){list<int> xs=[0];return xs[7]<b;}
            export int FailList(){list<int> xs=[2,1];xs.sort(Broken);return 0;}
            export int FailMap(){map<int,int> m={1:2,2:1};m.sort(Broken);return 0;}
            bool Less(int a,int b){return a<b;}
            export int Rank(){
                list<int> xs=[3,1,2];
                xs.sort(Less);
                return xs[0]*100+xs[1]*10+xs[2];
            }
            export int Keys(){
                map<int,int> m={10:0,20:0,30:0};
                list<int> k=m.keys();
                m[k[0]]=3; m[k[1]]=1; m[k[2]]=2;
                m.sort(fn(int a,int b)->bool{return a<b;});
                return m[k[0]]*100+m[k[1]]*10+m[k[2]];
            }
            export int Probe(){return Object.Reenter();}
        )", "sort_handlers.nc", debug);
        ExpectError(result, "outer call retains the first handler failure", "list index out of range");
        if (debug)
            Check(result.error.sourceName == "sort_handlers.nc" && result.error.line == (std::string(first) == "Bad" ? 1 : 2),
                "first handler or comparator keeps its source location after successful sorts");
    }
}

void CheckReturnContracts(bool debug)
{
    for (int variant = 0; variant != 6; ++variant)
    {
        Fixture fixture;
        fixture.Override("Bad", [variant](NeoCore::HostCall& call) {
            if (variant == 0) call.ReturnFloat(1.0);
            else if (variant == 1) call.ReturnNull();
            else if (variant == 2) call.ReturnObject(NeoCore::ObjectHandle(1));
            else if (variant == 3) {}
            else if (variant == 4) { call.ReturnInt(1); return false; }
            else { call.Fail("sticky callback failure"); call.ReturnInt(1); }
            return true;
        });
        ExpectError(Invoke(fixture,
            "export int Probe(){int value=Object.Bad();Object.Touch();return value;}", "invalid host return contract", debug),
            "incorrect host result or callback failure is not silently converted");
        Check(fixture.trace.empty(), "bad host result prevents subsequent script side effects");
    }
    {
        Fixture fixture;
        fixture.Override("Void", [](NeoCore::HostCall& call) { call.ReturnInt(1); return true; });
        ExpectError(Invoke(fixture, "export int Probe(){Object.Void();return 1;}", "void host return contract", debug),
            "void callbacks must not return a scalar", "signature");
    }
    {
        Fixture fixture;
        fixture.Override("Identity", [](NeoCore::HostCall& call) { call.ReturnNull(); return true; });
        ExpectInt(Invoke(fixture, "export int Probe(){if(Object.Identity(Object)==null)return 3;return 0;}", "null object return", debug),
            3, "a host object result may be null");
        const NeoCore::Result nullResult = Invoke(fixture, "export int Probe(){return Object.Identity(Object).Value;}", "null object return dereference", debug);
        Check(!nullResult.ok() && nullResult.error.message.find("null host object") != std::string::npos,
            "dereferencing a null host result fails at runtime: " + nullResult.error.message);
    }
    {
        Fixture fixture;
        fixture.Override("Bad", [](NeoCore::HostCall&) -> bool { throw std::runtime_error("mock exception"); });
        ExpectError(Invoke(fixture, "export int Probe(){return Object.Bad();}", "host exception boundary", debug),
            "C++ callback exceptions become script errors", "mock exception");
    }
}

void CheckErrorLocations(bool debug)
{
    {
        Fixture fixture;
        const NeoCore::HostProperty* property = fixture.schema.FindProperty(fixture.objectType, "Value");
        Check(property && fixture.bindings->Bind(property->setter, [](NeoCore::HostCall& call) {
            call.Fail("setter failure from helper");
            return false;
        }), "override property setter for source mapping");
        const NeoCore::Result result = Invoke(fixture,
            "export int Probe(){\n Object.Value+=2;\n return 1;\n}", "helper_setter.nc", debug);
        ExpectError(result, "generated property helper propagates setter failure", "setter failure from helper");
        if (debug)
        {
            Check(result.error.line == 2, "helper setter error maps to source line 2, got " + std::to_string(result.error.line));
            Check(result.error.sourceName == "helper_setter.nc", "helper setter error keeps source name");
        }
    }
    {
        Fixture fixture;
        const NeoCore::Result result = Invoke(fixture,
            "export int Probe(){\n Object.Value/=0;\n return 1;\n}", "helper_arithmetic.nc", debug);
        ExpectError(result, "generated property helper preserves arithmetic failure", "zero");
        if (debug) Check(result.error.line == 2, "helper arithmetic error maps to source line 2, got " + std::to_string(result.error.line));
    }
    {
        Fixture fixture;
        fixture.Override("Reenter", [](NeoCore::HostCall& call) {
            call.CallScript("Nested");
            call.ReturnInt(1);
            return true;
        });
        const NeoCore::Result result = Invoke(fixture,
            "export int Nested(){\n return Object.Fail();\n}\nexport int Probe(){\n return Object.Reenter();\n}",
            "nested_error.nc", debug);
        ExpectError(result, "deepest nested failure retains structured location", "mock host failure");
        if (debug) Check(result.error.line == 2, "outer ctx.fail must preserve inner source line 2, got " + std::to_string(result.error.line));
    }
    {
        Fixture fixture;
        std::unique_ptr<NeoCore::Program> program = Compile(fixture,
            "export int First(){\n return Object.Fail();\n}\nexport int Second(){\n return Object.Fail();\n}\nexport int Recovery(){return 17;}",
            "fresh_error.nc", debug);
        if (program)
        {
            const NeoCore::Result first = program->Call("First");
            ExpectError(first, "first independently failed invocation");
            ExpectInt(program->Call("Recovery"), 17, "successful fresh invocation after failure");
            const NeoCore::Result second = program->Call("Second");
            ExpectError(second, "second independently failed invocation");
            if (debug) Check(first.error.line == 2 && second.error.line == 5,
                "new execution clears stale error location, got " + std::to_string(first.error.line) + "/" + std::to_string(second.error.line));
        }
    }
    {
        Fixture fixture;
        std::unique_ptr<NeoCore::Program> program = Compile(fixture,
            "int first=1;\nint second=2;\nint bad=Object.Fail();\nexport int Probe(){return 1;}",
            "global_error.nc", debug);
        if (program)
        {
            const NeoCore::Result result = program->Run();
            ExpectError(result, "global initializer reports structured host failure", "mock host failure");
            if (debug) Check(result.error.line == 3 && result.error.sourceName == "global_error.nc",
                "global init preserves original source line 3, got " + std::to_string(result.error.line));
        }
    }
}

// 구조체 속성의 필드를 쓰면 getter의 값 복사본을 바꾼 다음 같은 객체의 setter에 한 번 전달해야 한다.
void CheckStructPropertyWrites(bool debug)
{
    using namespace NeoCore;
    HostSchema schema;
    auto& types = schema.Types();
    const TypeId owner = schema.AddObject("Unit");
    const TypeId part = schema.AddStruct("Part");
    const TypeId stats = schema.AddStruct("Stats");
    Check(types.DefineStructFields(part, {{"hp", types.Int()}, {"pos", types.Vector3()}}) &&
        types.DefineStructFields(stats, {{"count", types.Int()}, {"part", part}, {"name", types.String()},
            {"items", types.ListOf(types.Int())}, {"speed", types.Float()}}), "define nested host records");
    Check(schema.AddProperty(owner, "stats", stats) && schema.AddProperty(owner, "readOnly", stats, true, false) &&
        schema.AddProperty(owner, "writeOnly", stats, false, true) && schema.AddGlobal("root", owner), "declare record properties");
    int object = 0;
    Scalar saved;
    std::string calls;
    bool failRead = false, failWrite = false;
    HostBindings bindings(schema,
        [](void* data, TypeId, ObjectHandle id) -> void* { return id.value == 1 ? data : nullptr; }, &object);
    const auto get = [&](HostCall& call) {
        calls += 'G';
        if (failRead) { call.Fail("stats getter failed"); return false; }
        call.ReturnValue(saved);
        return true;
    };
    const auto set = [&](HostCall& call) {
        calls += 'S';
        if (failWrite) { call.Fail("stats setter failed"); return false; }
        saved = call.Argument(0);
        return true;
    };
    Check(bindings.Bind(schema.FindProperty(owner, "stats")->getter, get) &&
        bindings.Bind(schema.FindProperty(owner, "stats")->setter, set) &&
        bindings.Bind(schema.FindProperty(owner, "readOnly")->getter, get) &&
        bindings.Bind(schema.FindProperty(owner, "writeOnly")->setter, set) &&
        bindings.BindGlobal("root", ObjectHandle(1)), "bind record properties");
    const char* source =
        "int order=0;\n"
        "int Value(){order=order*10+1;return 60;}\n"
        "Unit Receiver(){order=order*10+2;return root;}\n"
        "export int Seed(){root.writeOnly=Stats(9,Part(100,Vector3(1,2,3)),\"old\",[3,4],1.5);return 1;}\n"
        "export int Direct(){Receiver().stats.count=Value();return order;}\n"
        "export int Nested(){Unit u=root;return u.stats.part.hp-=40;}\n"
        "export int Post(){return root.stats.part.hp++;}\n"
        "export int Pre(){return --root.stats.part.hp;}\n"
        "export int Bits(){return root.stats.count>>=2;}\n"
        "export int Vector(){root.stats.part.pos+=Vector3(1,2,3);return int(root.stats.part.pos.x++);}\n"
        "export int More(){root.stats.speed+=2;root.stats.name=\"new\";return int(root.stats.speed*10);}\n"
        "export int Replace(){root.stats.items=[11,12];return root.stats.items[0];}\n"
        "export int Element(){root.stats.items[0]=77;return root.stats.items[0];}\n"
        "export int CheckAll(){Stats s=root.stats;if(s.name!=\"new\"||s.part.pos.y!=4||s.part.pos.z!=6)return -1;"
        "if(s.count!=15||s.part.hp!=60||s.part.pos.x!=3||s.items[0]!=77)return -2;return 1;}\n"
        "export int Divide(){root.stats.part.hp/=0;return 1;}\n"
        "export int Assign(){root.stats.part.hp=42;return 1;}\n"
        "export int Copy(){Part p=Part(19,Vector3(1,2,3));root.stats.part=p;p.hp=20;return root.stats.part.hp;}\n"
        "export int Change(){root.stats.count=(root.stats.part.hp+=3);return root.stats.count+root.stats.part.hp;}\n";
    Error error;
    auto program = Program::Compile(source, bindings, error, "record_writes.nc", debug);
    Check(bool(program), "compile record writes: " + error.message);
    if (!program) return;
    const auto run = [&](const char* name, int expected, const char* trace) {
        calls.clear();
        ExpectInt(program->Call(name), expected, name);
        Check(calls == trace, std::string(name) + " callback order: " + calls);
    };
    run("Seed", 1, "S");
    run("Direct", 12, "GS");
    run("Nested", 60, "GS");
    run("Post", 60, "GS");
    run("Pre", 60, "GS");
    run("Bits", 15, "GS");
    run("Vector", 2, "GSGS");
    run("More", 35, "GSGSG");
    run("Replace", 11, "GSG");
    run("Element", 77, "GG");
    run("CheckAll", 1, "G");
    calls.clear();
    ExpectError(program->Call("Divide"), "division before writeback", "zero");
    Check(calls == "G", "arithmetic failure skips setter");
    calls.clear();
    failRead = true;
    ExpectError(program->Call("Assign"), "field read failure", "stats getter failed");
    Check(calls == "G", "getter failure skips setter");
    failRead = false;
    failWrite = true;
    calls.clear();
    const auto failure = program->Call("Assign");
    ExpectError(failure, "field write failure", "stats setter failed");
    Check(calls == "GS", "setter fails once");
    if (debug) Check(failure.error.line == 16 && failure.error.sourceName == "record_writes.nc", "field write error location");
    failWrite = false;
    run("CheckAll", 1, "G");
    run("Copy", 19, "GSG");
    run("Change", 44, "GSGSGG");
    for (const char* property : {"readOnly", "writeOnly"})
    {
        const std::string bad = std::string("root.") + property + ".part.hp=3;";
        const char* message = std::string(property) == "readOnly" ? "read-only" : "write-only";
        Check(!Program::Compile(bad, bindings, error, "access.nc", debug) && error.message.find(message) != std::string::npos,
            "field update requires both accessors: " + error.message);
    }
}

void CheckSchemaStructures(bool debug)
{
    NeoCore::HostSchema schema;
    NeoCore::TypeRegistry& types = schema.Types();
    const NeoCore::TypeId owner = schema.AddObject("HostShape");
    const NeoCore::TypeId point = types.DeclareStruct("HostPoint");
    const NeoCore::TypeId node = types.DeclareStruct("HostNode");
    Check(types.DefineStructFields(point, {{"x", types.Int()}, {"y", types.Int()}}), "define host point fields");
    Check(types.DefineStructFields(node, {{"value", types.Int()}, {"children", types.ListOf(node)}}),
        "define host recursive collection fields");
    const NeoCore::HostBindingId echo = schema.AddMethod(owner, "Echo", node, {node});
    Check(echo != NeoCore::InvalidHostBinding, "accept recursive host type graph without recursion");
    Check(schema.AddProperty(owner, "Point", point), "declare host struct property");
    Check(schema.AddGlobal("Host", owner), "declare host shape global");
    int object = 0;
    NeoCore::Scalar saved;
    NeoCore::HostBindings bindings(schema,
        [](void* data, NeoCore::TypeId, NeoCore::ObjectHandle id) -> void* { return id.value == 1 ? data : nullptr; }, &object);
    Check(bindings.Bind(echo, [](NeoCore::HostCall& call) { call.ReturnValue(call.Argument(0)); return true; }),
        "bind host struct method");
    const NeoCore::HostProperty* property = schema.FindProperty(owner, "Point");
    Check(property && bindings.Bind(property->getter, [&saved](NeoCore::HostCall& call) { call.ReturnValue(saved); return true; }) &&
        bindings.Bind(property->setter, [&saved](NeoCore::HostCall& call) { saved = call.Argument(0); return true; }),
        "bind host struct property");
    Check(bindings.BindGlobal("Host", NeoCore::ObjectHandle(1)), "bind host shape global");
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(
        "export int Probe(){HostPoint a=HostPoint(4,5);Host.Point=a;HostPoint b=Host.Point;b.x=9;"
        "HostPoint c=Host.Point;list<HostNode> children=[];HostNode n=HostNode(3,children);"
        "HostNode copy=Host.Echo(n);copy.value=10;return c.x*100+n.value*10+copy.value;}",
        bindings, error, "host_structures.nc", debug);
    Check(program != nullptr, "compile host-declared struct helpers: " + error.message);
    if (program) ExpectInt(program->Call("Probe"), 440, "host structs preserve method/property value copies");
}

void CheckObjectUpcasts(NeoCore::Instance& instance, int count)
{
    using namespace NeoCore;
    const Scalar gem = Scalar::Object("Gem", 1);
    const auto fromScript = instance.Call("CurrentGem");
    Check(fromScript.ok() && fromScript.value.kind() == Scalar::Kind::Object &&
        fromScript.value.objectType() == "Gem" && fromScript.value.asObject() == 1, "script returns a typed Gem");
    ExpectInt(instance.Call("ReadItem", {gem}), count, "direct native upcast");
    const auto echo = instance.Call("EchoEntity", {fromScript.value});
    const auto isEntity = [](const Scalar& value) {
        return value.kind() == Scalar::Kind::Object && value.objectType() == "Entity" && value.asObject() == 1;
    };
    Check(echo.ok() && isEntity(echo.value), "transitive upcast keeps the ID and returns the declared type");
    const auto none = instance.Call("EchoEntity", {Scalar::Null()});
    Check(none.ok() && none.value.kind() == Scalar::Kind::Null, "null native argument");
    Check(instance.WriteGlobal("saved", gem).ok() && isEntity(instance.ReadGlobal("saved").value),
        "native upcast into an exported global");

    // 실제 ID가 Gem으로 해석되더라도 선언된 타입을 좁히거나 다른 계층으로 바꿀 수 없다.
    for (const char* type : {"Entity", "Rock", "Unknown", "int"})
        ExpectError(instance.Call("ReadItem", {Scalar::Object(type, 1)}), "invalid native conversion", "requires Item");
    ExpectError(instance.WriteGlobal("saved", Scalar::Object("Unknown", 1)), "unregistered native global", "requires Entity");
    Check(isEntity(instance.ReadGlobal("saved").value), "rejected write preserves the global");
    const auto list = instance.ReadGlobal("entities").value;
    const auto map = instance.ReadGlobal("byId").value;
    const auto box = instance.ReadGlobal("box").value;
    const auto key = Scalar::Int(3);
    try
    {
        list.Append(gem);
        Check(isEntity(list.At(0)), "upcast on list append");
        list.Set(0, Scalar::Null());
        list.Set(0, fromScript.value);
        map.Put(key, gem);
        box.Set(0, gem);
        Check(isEntity(list.At(0)) && isEntity(map.Get(key)) && isEntity(box.At(0)),
            "upcast on list, map and struct writes");
    }
    catch (const std::exception& e) { Check(false, std::string("native value writes: ") + e.what()); }

    bool rejected = false;
    try { map.Put(key, Scalar::Object("Unknown", 1)); }
    catch (const std::invalid_argument&) { rejected = true; }
    Check(rejected && map.Contains(key) && isEntity(map.Get(key)), "invalid object preserves the map entry");

    // 원소 하나를 상위 타입으로 전달해도 컬렉션 자체와 함수 서명의 타입은 달라지지 않는다.
    ExpectError(instance.WriteGlobal("entities", instance.ReadGlobal("gems").value),
        "list of derived objects stays invariant", "requires list<Entity>");
    ExpectError(instance.WriteGlobal("entitySink", instance.ReadGlobal("gemSink").value),
        "function parameter stays invariant", "requires");
    ExpectError(instance.Call("ReadItem", {Scalar::Object("Gem", 99)}),
        "upcast does not bypass the live object resolver", "no longer valid");
}

// 등록과 런타임 연결 모두 큰 단일 타입을 처리해야 한다. 앞과 끝의 ID를 실제 호출까지 확인한다.
void CheckLargeHost()
{
    using namespace NeoCore;
    HostSchema schema;
    const TypeId owner = schema.AddObject("Catalog");
    const int count = 10000;
    Check(schema.AddGlobal("catalog", owner), "large host global");
    for (int i = 0; i < count; ++i)
        if (schema.AddMethod(owner, "Read" + std::to_string(i), schema.Types().Int(), {}) != HostBindingId(i + 1))
        {
            Check(false, "large host method ids: " + schema.LastError());
            return;
        }
    Check(!schema.AddMethod(owner, "Read0", schema.Types().Int(), {}) &&
        !schema.AddProperty(owner, "Read9999", schema.Types().Int()), "duplicates keep the first and last ids");
    HostBindings bindings(schema, [](void* context, TypeId, ObjectHandle) { return context; }, &schema);
    Check(bindings.BindGlobal("catalog", ObjectHandle(1)), "bind large host global");
    for (const auto& member : schema.Bindings())
    {
        const auto id = member.id;
        if (!bindings.Bind(id, [id](HostCall& call) { call.ReturnInt(id); return true; }))
        {
            Check(false, "large host binding");
            return;
        }
    }
    Error error;
    auto runtime = Runtime::Create(bindings, error);
    Check(bool(runtime), "link large host: " + error.message);
    if (!runtime) return;
    auto program = runtime->Compile("export int Probe(){return catalog.Read0()*100000+catalog.Read9999();}", error);
    Check(bool(program), "compile large host: " + error.message);
    if (!program) return;
    const auto result = program->Call("Probe");
    Check(result.ok() && result.value.asInt() == 110000, "large host keeps registration order");
}

void CheckObjectTypeOnly(bool debug)
{
    using namespace NeoCore;
    HostSchema schema;
    const TypeId actor = schema.AddObject("Actor");
    const TypeId mover = schema.AddObject("Mover", actor);
    std::string diagnostic;
    Check(schema.Prepare(diagnostic), "prepare object types without members or globals");

    const char* expected = "host bindings require an object resolver";
    HostBindings missing(schema, nullptr);
    Error error;
    Check(!missing.Validate(diagnostic) && diagnostic == expected, "object types alone require a resolver");
    Check(!Runtime::Create(missing, error) && error.message == expected, "reject missing resolver at runtime creation");
    Check(!Program::Compile("export int Probe(){return 1;}", missing, error, "unused.nc", debug) &&
        error.message == expected, "reject even unused object types before compilation");

    struct State { const TypeRegistry& types; TypeId actor, mover; int calls; };
    State state = {schema.Types(), actor, mover, 0};
    HostBindings bindings(schema, [](void* data, TypeId requested, ObjectHandle id) -> void* {
        State& s = *static_cast<State*>(data);
        ++s.calls;
        const TypeId actual = id.value == 5 ? s.mover : id.value == 6 ? s.actor : InvalidType;
        return s.types.IsNativeSubtype(actual, requested) ? &s : nullptr;
    }, &state);
    const char* source =
        "export bool IsMover(Actor a){return a is Mover;}\n"
        "export Mover Cast(Actor a){return a as Mover;}";
    auto program = Program::Compile(source, bindings, error, "casts.nc", debug);
    Check(bool(program), "compile object casts without members: " + error.message);
    std::vector<std::uint8_t> image;
    Check(!Program::CompileImage(source, missing, image, error, "casts.nc", debug) && error.message == expected,
        "image compilation requires a resolver");
    Check(Program::CompileImage(source, bindings, image, error, "casts.nc", debug), "compile object cast image");
    Check(!Program::LoadImage(image, missing, error) && error.message == expected, "image load requires a resolver");
    auto loaded = Program::LoadImage(image, bindings, error);
    Check(bool(loaded), "load object cast image: " + error.message);
    for (auto* current : {program.get(), loaded.get()})
    {
        if (!current) continue;
        state.calls = 0;
        for (int id : {5, 6, 99, 0})
        {
            const Scalar a = id ? Scalar::Object("Actor", id) : Scalar::Null();
            const auto test = current->Call("IsMover", {a});
            const auto cast = current->Call("Cast", {a});
            Check(test.ok() && test.value.asBool() == (id == 5), "is checks the live object type");
            Check(cast.ok() && (id == 5 ? cast.value.asObject() == 5 : cast.value.kind() == Scalar::Kind::Null),
                "as preserves a matching ID and rejects incompatible, stale and null handles");
        }
        Check(state.calls == 6, "is and as resolve each non-null handle once");
    }
}

void CheckInheritance(bool debug)
{
    using namespace NeoCore;
    HostSchema schema;
    const TypeId root = schema.AddObject("Entity");
    const TypeId item = schema.AddObject("Item", root);
    const TypeId leaf = schema.AddObject("Gem", item);
    const TypeId sibling = schema.AddObject("Rock", root);
    TypeRegistry& types = schema.Types();
    Check(schema.AddGlobal("this", root), "declare base global");
    Check(schema.AddProperty(root, "Count", types.Int()), "declare inherited property");
    const HostBindingId method = schema.AddMethod(item, "Read", types.Int(), {root});
    const HostBindingId event = schema.AddEvent(root, "Changed", types.FunctionOf(types.Void(), {}));
    std::string diagnostic;
    Check(schema.Prepare(diagnostic) && schema.IsPrepared(), "prepare inheritance: " + diagnostic);
    Check(types.IsNativeSubtype(leaf, root) && !types.IsNativeSubtype(sibling, item), "transitive ancestry");
    const auto* property = schema.FindProperty(leaf, "Count");
    const auto* inherited = schema.FindEvent(leaf, "AddEvent", "Changed");
    Check(property && inherited && inherited->id == event, "resolve inherited property and event");
    if (!property) return;
    struct State { const TypeRegistry* types; TypeId gem, rock; int count, events; };
    State state = { &types, leaf, sibling, 0, 0 };
    HostBindings bindings(schema, [](void* context, TypeId requested, ObjectHandle handle) -> void* {
        State* s = static_cast<State*>(context);
        const TypeId actual = handle.value == 1 ? s->gem : handle.value == 2 ? s->rock : InvalidType;
        return s->types->IsNativeSubtype(actual, requested) ? s : nullptr;
    }, &state);
    Check(bindings.BindGlobal("this", ObjectHandle(2)), "bind a Rock by default");
    Check(bindings.Bind(property->getter, [&state](HostCall& call) {
        call.ReturnInt(state.count); return true;
    }), "bind inherited getter");
    Check(bindings.Bind(property->setter, [&state](HostCall& call) {
        state.count = static_cast<int>(call.Int(0)); return true;
    }), "bind inherited setter");
    Check(bindings.Bind(method, [](HostCall& call) {
        call.ReturnInt(call.Object(0) == call.Receiver() ? 10 : 0); return true;
    }), "bind inherited method");
    Check(bindings.Bind(event, [&state](HostCall& call) {
        ++state.events; return call.Receiver() != nullptr;
    }), "bind inherited event");
    const char* source = "struct Box{Entity value;}; export Box box; export Entity saved;\n"
        "export list<Entity> entities=[]; export map<int,Entity> byId={}; export list<Gem> gems=[];\n"
        "export fn(Entity)->void entitySink; export fn(Gem)->void gemSink=fn(Gem g)->void{};\n"
        "export Gem CurrentGem(){return this as Gem;} export Entity EchoEntity(Entity e){return e;}\n"
        "export int ReadItem(Item obj){return obj.Count;}\n"
        "Entity Up(Entity e){return e;}\n"
        "export int Probe(){Entity e=Up(this);Entity none=null;"
        "if(!(e is Item) || e is Rock || none is Gem)return -1;"
        "if((e as Rock)!=null || (none as Gem)!=null)return -2;"
        "Gem g=e as Gem;if(g==null)return -3;g.Count=6;this.Count+=1;"
        "g.AddEvent(\"Changed\",fn()->void{});return e.Count+g.Read(g);}";
    Error error;
    auto program = Program::Compile(source, bindings, error, "inheritance.nc", debug);
    Check(program != nullptr, "compile inherited calls: " + error.message);
    if (!program) return;
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(source, bindings, image, error, "inheritance.nc", debug), "save native casts");
    auto loaded = Program::LoadImage(image, bindings, error);
    Check(loaded != nullptr, "load native casts: " + error.message);
    for (auto* current : {program.get(), loaded.get()})
    {
        if (!current) continue;
        auto instance = current->CreateInstance(error);
        Check(instance != nullptr, "instantiate inheritance example");
        if (!instance) continue;
        Check(instance->Run().ok(), "initialize with the declared base type");
        ExpectInt(instance->Call("Probe"), -1, "default Rock is not an Item");
        const auto missing = instance->Call("CurrentGem");
        Check(missing.ok() && missing.value.kind() == Scalar::Kind::Null, "failed cast returns null");
        Check(instance->SetHostObject("this", ObjectHandle(1), error), "bind a Gem");
        state.events = 0;
        ExpectInt(instance->Call("Probe"), 17, "inheritance and checked cast preserve receiver identity");
        Check(state.events == 1, "inherited event binds once");
        CheckObjectUpcasts(*instance, state.count);
        Check(instance->SetHostObject("this", ObjectHandle(2), error), "rebind to a Rock");
        ExpectInt(instance->Call("Probe"), -1, "a subsequent type test uses the current object");
        Check(instance->SetHostObject("this", ObjectHandle(0), error), "clear the host global");
        const auto cleared = instance->Call("CurrentGem");
        Check(cleared.ok() && cleared.value.kind() == Scalar::Kind::Null, "a cleared global casts to null");
    }
    for (const char* invalid : {"Item value=this;", "int x=this.Read(this);", "this=null;", "target Gem;"})
        Check(!Program::Compile(invalid, bindings, error, "invalid.nc", debug), std::string("reject: ") + invalid);
}

void CheckRejectedSource(bool debug)
{
    struct Rejected { const char* source; const char* name; };
    const Rejected cases[] = {
        {"export int Probe(){return Object.EchoInt(1.5);}", "float argument cannot narrow to int"},
        {"export int Probe(){return Object.EchoInt(true);}", "bool argument is not int"},
        {"export int Probe(){return Object.EchoInt();}", "host argument count"},
        {"export int Probe(){return Object.Missing(1);}", "unknown method"},
        {"export int Probe(){return Object.Missing;}", "unknown property"},
        {"export int Probe(){Object.ReadOnly=3;return 1;}", "readonly property assignment"},
        {"export int Probe(){Object.ReadOnly++;return 1;}", "readonly property increment"},
        {"export int Probe(){return Object.WriteOnly;}", "writeonly property read"},
        {"export int Probe(){Object.WriteOnly+=1;return 1;}", "writeonly property compound read"},
        {"export int Probe(){Object.Value=\"wrong\";return 1;}", "property assignment type"},
        {"export int Probe(){return Object.Join(Object,Alien);}", "native nominal argument type"},
        {"export int Probe(){int value=Object.NullableInt();return value;}", "string return does not convert to int"},
        {"export int Probe(){Object value=Object();return 1;}", "native types cannot be constructed"},
        {"export int Probe(){int value=Object;return value;}", "native opaque IDs do not become integers"},
        {"export int Probe(){return int(Object);}", "native opaque ID numeric conversion"},
        {"export int Probe(){Object=Other;return 1;}", "script cannot rebind host global"},
        {"export int Probe(){int& value=Object.Value;return 1;}", "host property cannot escape as reference"},
        {"struct S{int value;};export int Probe(){return Object.EchoInt(S(1));}", "struct cannot enter scalar thunk"},
        {"export int Probe(){Vector3 value;return Object.EchoInt(value);}", "unimplemented vector boundary rejected"}
    };
    Fixture fixture;
    for (const Rejected& rejected : cases)
    {
        NeoCore::Error error;
        std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(rejected.source, *fixture.bindings, error, rejected.name, debug);
        Check(!program && !error.message.empty() && error.line == 1, std::string(rejected.name) + " rejected with source diagnostic: " + error.message);
    }
    Check(fixture.calls == 0, "rejected host programs execute no callbacks");
}

}

int main()
{
    CheckLargeHost();
    for (int mode = 0; mode != 2; ++mode)
    {
        const bool debug = mode != 0;
        CheckScalarBindings(debug);
        CheckInternalNames(debug);
        CheckPropertyOrder(debug);
        CheckIntegerPropertyOperators(debug);
        CheckRebinding(debug);
        CheckInvalidObjects(debug);
        CheckReentry(debug);
        CheckSortAfterFailedHandler(debug);
        CheckReturnContracts(debug);
        CheckErrorLocations(debug);
        CheckSchemaStructures(debug);
        CheckStructPropertyWrites(debug);
        CheckObjectTypeOnly(debug);
        CheckInheritance(debug);
        CheckRejectedSource(debug);
    }
    std::printf("NeoCore host regression: %d/%d checks passed\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
