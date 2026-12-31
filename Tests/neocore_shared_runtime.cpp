#include "NeoCore.h"
#include "NeoCoreDebugAccess.h"
#include "NeoCoreHost.h"

#include <cstdio>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
int checks = 0;
void Check(bool value, const std::string& message)
{
    ++checks;
    if (!value) throw std::runtime_error(message);
}
void Integer(const NeoCore::Result& result, std::int64_t expected, const char* label)
{
    Check(result.ok() && !result.suspended() && result.value.kind() == NeoCore::Scalar::Kind::Int &&
        result.value.asInt() == expected, std::string(label) + ": " + result.error.message);
}
void Rejected(const NeoCore::Result& result, const char* label)
{
    Check(!result.ok() && result.status == NeoCore::ExecutionStatus::Failed && !result.error.message.empty(), label);
}
std::unique_ptr<NeoCore::Program> Compile(NeoCore::Runtime& runtime, const std::string& source,
    bool debug, const std::string& name = "shared.nc")
{
    NeoCore::Error error;
    auto program = runtime.Compile(source, error, name, debug);
    Check(program && error.ok(), "compile " + name + ": " + error.message);
    return program;
}
std::unique_ptr<NeoCore::Instance> Instance(NeoCore::Program& program)
{
    NeoCore::Error error;
    auto instance = program.CreateInstance(error);
    Check(instance && error.ok(), "create instance: " + error.message);
    return instance;
}
NeoScript::IRuntime* Backend(NeoCore::Program& program, NeoScript::ProgramHandle* image = nullptr)
{
    NeoScript::IRuntime* runtime = nullptr;
    NeoScript::ProgramHandle compiled;
    NeoScript::InstanceHandle instance;
    const NeoCore::StaticCompileResult* checked = nullptr;
    const NeoCore::ModuleBundle* bundle = nullptr;
    Check(NeoCore::DebugAccess::Get(program, runtime, compiled, instance, checked, bundle), "inspect shared backend");
    if (image) *image = compiled;
    return runtime;
}

void RuntimeMode()
{
    NeoCore::Error error;
    NeoCore::RuntimeOptions options;
    options.enableJit = true;
    const bool available = NeoCore::Runtime::IsJitAvailable();
    auto jit = NeoCore::Runtime::Create(error, options);
    Check(available ? jit && error.ok() : !jit && !error.ok(), "JIT probe and runtime creation");
    auto plain = NeoCore::Runtime::Create(error);
    Check(plain && !plain->IsJitEnabled() && !plain->HasJitFailure() && plain->GetDebugger(),
        "default runtime supports debugging");
    NeoCore::CompileOptions mismatch;
    mismatch.enableJit = true;
    Check(!plain->Compile("int x = 1;", error, "mode.nc", false, mismatch) && !error.ok(),
        "compile cannot enable JIT on an interpreter runtime");
    if (!available) return;

    Check(jit->IsJitEnabled() && !jit->GetDebugger(), "JIT runtime has no debugger");
    auto a = jit->Compile("export int Divide(int x){return 4/x;}", error);
    auto b = jit->Compile("export int Answer(){return 42;}", error);
    Check(a && b && a->Run().ok() && b->Run().ok(), "shared JIT runtime");
    Check(!a->Call("Divide", {NeoCore::Scalar::Int(0)}).ok() && !jit->HasJitFailure(),
        "script failure does not disable JIT");
    Integer(b->Call("Answer"), 42, "other program still usable");
    Check(a->GetJitStats().nativeCalls && b->GetJitStats().nativeCalls && plain->GetDebugger(),
        "runtime selection remains isolated");
}

void IndependentPrograms(bool debug)
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "create shared runtime");
    auto first = Compile(*runtime,
        "int state=10;export int Step(){state+=1;return state;}export int Wait(){sleep(0);state+=10;return state;}", debug, "first.nc");
    auto second = Compile(*runtime,
        "int state=100;export int Step(){state+=2;return state;}export int Wait(){sleep(0);state+=20;return state;}", debug, "second.nc");
    NeoScript::ProgramHandle firstImage, secondImage;
    Check(Backend(*first, &firstImage) == Backend(*second, &secondImage), "programs use the same VM runtime");
    Check(firstImage.id != secondImage.id, "program handles are distinct");
    auto a = Instance(*first); auto aPeer = Instance(*first); auto b = Instance(*second);
    Check(a->Id() && aPeer->Id() && b->Id() && a->Id() != aPeer->Id() && a->Id() != b->Id() &&
        aPeer->Id() != b->Id(), "instance IDs are unique within shared runtime");
    Check(runtime->FindInstance(a->Id()) == a.get() && runtime->FindInstance(b->Id()) == b.get() &&
        !runtime->FindInstance(0), "runtime resolves live typed instances");
    int firstData = 1, secondData = 2;
    a->SetUserData(&firstData); b->SetUserData(&secondData);
    Check(a->GetUserData() == &firstData && b->GetUserData() == &secondData && !aPeer->GetUserData(), "user data is per instance");
    Integer(a->Call("Step"), 11, "first globals");
    Integer(aPeer->Call("Step"), 11, "same program independent globals");
    Integer(b->Call("Step"), 102, "second program globals");
    Check(a->Call("Wait").suspended(), "first program sleeps");
    auto third = Compile(*runtime, "export int Step(){return 303;}", debug, "third.nc");
    Integer(third->Call("Step"), 303, "compile while another program is suspended");
    Integer(b->Call("Step"), 104, "sibling runs while first sleeps");
    Integer(a->Resume(), 21, "first resumes its own code");
    auto invalid = runtime->Compile("export int Broken(){return \"bad\";}", error, "invalid.nc", debug);
    Check(!invalid && !error.ok(), "typed compile failure is reported");
    Integer(b->Call("Step"), 106, "compile failure does not poison existing program");
    auto recovered = Compile(*runtime, "export int Step(){return 404;}", debug, "recovered.nc");
    Integer(recovered->Call("Step"), 404, "compile succeeds after failure");
    const std::uint64_t id = a->Id();
    Check(a->Reset(error) && a->Id() == id && a->GetUserData() == &firstData && runtime->FindInstance(id) == a.get(),
        "reset preserves public identity and user data");
    Integer(a->Call("Step"), 11, "reset reinitializes only its instance");
    const std::uint64_t removed = aPeer->Id(); aPeer.reset();
    Check(!runtime->FindInstance(removed), "destroyed instance is no longer discoverable");
    first.reset();
    Integer(a->Call("Step"), 12, "instance retains released program");
    Integer(b->Call("Step"), 108, "releasing one program preserves another");
    auto privateProgram = NeoCore::Program::Compile("export int Step(){return 9;}", error);
    Check(privateProgram && Backend(*privateProgram) != Backend(*second), "compatibility compile uses a private runtime");
    auto privateInstance = Instance(*privateProgram);
    Check(privateInstance->Id() != a->Id() && privateInstance->Id() != b->Id() &&
        !runtime->FindInstance(privateInstance->Id()), "IDs are globally unique but lookup is runtime-local");
    runtime.reset(); second.reset(); third.reset(); recovered.reset();
    Integer(a->Call("Step"), 13, "child keeps runtime alive after wrapper destruction");
    Integer(b->Call("Step"), 110, "second child keeps shared runtime alive");
}

void ResumeAfterPeerFailure(bool debug)
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "create runtime for resume errors");
    auto program = Compile(*runtime,
        "export int Bad(){int zero=0;return 1/zero;}\n"
        "bool Less(int x,int y){return x<y;}\n"
        "export int SortList(){list<int> a=[3,1,2];sleep(0);a.sort(Less);return a[0];}\n"
        "export int SortMap(){map<int,int> m={1:3,2:1,3:2};sleep(0);m.sort(Less);return m[2];}\n"
        "export int Read(){list<int> a=[1];sleep(0);return a[7];}\n", debug, "resume.nc");
    auto a = Instance(*program);
    auto b = Instance(*program);
    auto resume = [&](const char* name) {
        Check(a->Call(name).suspended(), std::string(name) + " suspends");
        auto peer = b->Call("Bad");
        Rejected(peer, "peer division fails");
        Check(peer.error.message.find("division by zero") != std::string::npos, "peer division error");
        return a->Resume();
    };
    Integer(resume("SortList"), 1, "list sort after peer failure");
    Integer(resume("SortMap"), 2, "map sort after peer failure");
    auto failed = resume("Read");
    Rejected(failed, "resumed read fails");
    Check(failed.error.message.find("list index out of range on read") != std::string::npos &&
        failed.error.message.find("division by zero") == std::string::npos &&
        !failed.error.stackTrace.empty() &&
        (!debug || (failed.error.sourceName == "resume.nc" && failed.error.line == 5 &&
            failed.error.stackTrace.front().functionName == "Read")),
        "resumed call reports its own error and stack: " + failed.error.message);

    auto other = Compile(*runtime, "int zero=0;int v=1/zero;", debug, "peer.nc");
    auto peer = Instance(*other);
    auto top = Compile(*runtime,
        "export list<int> data=[2,1];sleep(0);data.sort(fn(int x,int y)->bool{return x<y;});"
        "export int First(){return data[0];}", debug, "top.nc");
    Check(top->Call("First").suspended(), "global code suspends before the first call");
    auto original = peer->Run();
    Rejected(original, "peer top-level failure");
    Integer(top->Resume(), 1, "resume global sort and deferred call across programs");
    auto saved = peer->Run();
    Rejected(saved, "peer retains top-level failure");
    Check(saved.error.message.find("division by zero") != std::string::npos &&
        saved.error.message == original.error.message && saved.error.line == original.error.line &&
        saved.error.sourceName == original.error.sourceName &&
        saved.error.stackTrace.size() == original.error.stackTrace.size(), "peer error survives resume");
}

struct Transport : NeoCore::IHttpTransport
{
    NeoCore::HttpResponse Send(const NeoCore::HttpRequest&) override { return NeoCore::HttpResponse(); }
};
void OwnedValueLifetime(bool debug)
{
    NeoCore::CompileOptions options;
    std::shared_ptr<Transport> transport(new Transport());
    std::weak_ptr<Transport> retained = transport;
    options.httpTransport = transport;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error, options);
    Check(runtime && error.ok(), "runtime owns configured transport");
    auto program = Compile(*runtime, "export list<int> Get(){return [7,8];}", debug);
    auto instance = Instance(*program);
    NeoCore::Result result = instance->Call("Get");
    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::List, "capture runtime-owned list");
    NeoCore::Scalar value = result.value; result = NeoCore::Result();
    transport.reset(); options.httpTransport.reset(); runtime.reset(); program.reset(); instance.reset();
    Check(!retained.expired() && value.At(0).asInt() == 7, "owned value retains runtime after all wrappers disappear");
    value.Append(NeoCore::Scalar::Int(9));
    Check(value.Count() == 3 && value.At(2).asInt() == 9, "retained value remains mutable");
    auto alias = value.Retain();
    auto copy = value.Clone();
    value = NeoCore::Scalar();
    alias.Clear();
    Check(copy.Count() == 3 && alias.Count() == 0, "clone and retained handle outlive the original owner");
    alias = NeoCore::Scalar();
    Check(!retained.expired(), "clone keeps runtime services alive");
    copy = NeoCore::Scalar();
    Check(retained.expired(), "last owned value releases runtime services");
}

void CloneCollections(bool debug)
{
    using NeoCore::Scalar;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(bool(runtime), "create clone runtime");
    auto program = Compile(*runtime, R"NC(
import system;
struct Inner { int n; };
struct Row { Inner data; list<int> items; };
export list<int> items=[7];
export map<int,string> names={1:null,2:"two"};
export set<int> ids=set<int>([7]);
export array<int> ints=array<int>(1,42);
export array32<int> compact=array32<int>(1,23);
export array<Vector3> points=array<Vector3>(1,Vector3(1,2,3));
export map<int,list<int>> nested={1:items};
export list<Row> rows=[Row(Inner(4),items)];
export map<int,Row> keyed={1:Row(Inner(5),items)};
export int Change(list<Row> a,map<int,Row> b){
    a[0].data.n=8;
    b[1].data.n=9;
    return rows[0].data.n*10+keyed[1].data.n;
}
export int ChangeScriptCopies(){return Change(rows.clone(),keyed.clone());}
export int ChangeItems(list<int> a){a[0]=66;return items[0];}
export void Grow(array32<int> a,array<Vector3> b){a.resize(2);b.resize(2);}
)NC", debug, "clone.nc");
    auto instance = Instance(*program);
    Check(instance->Run().ok(), "initialize clone inputs");
    auto read = [&](const char* name) -> Scalar {
        const auto result = instance->ReadGlobal(name);
        Check(result.ok(), std::string("read ") + name);
        return result.value;
    };
    const Scalar one = Scalar::Int(1);
    for (const char* name : {"items", "names", "ids", "ints", "compact", "points"})
    {
        const Scalar original = read(name);
        const Scalar copy = original.Clone();
        const auto count = original.Count();
        Check(!copy.SameStorage(original) && copy.Count() == count && copy.typeName() == original.typeName(),
            std::string("independent clone of ") + name);
        copy.Clear();
        Check(copy.Count() == 0 && read(name).Count() == count, std::string("clear clone of ") + name);
    }
    const auto names = read("names").Clone();
    Check(names.Get(one).kind() == Scalar::Kind::Null && names.Get(Scalar::Int(2)).asString() == "two",
        "cloned map keeps null entries and string values");
    const auto ids = read("ids").Clone();
    Check(ids.Remove(Scalar::Int(7)) && read("ids").Contains(Scalar::Int(7)), "remove from cloned set only");
    const auto compact = read("compact").Clone();
    const auto points = read("points").Clone();
    Check(instance->Call("Grow", {compact, points}).ok(), "grow clones with the script constructor fill");
    std::int32_t data[2] = {};
    compact.ReadArray(data, 2);
    Check(data[0] == 23 && data[1] == 23, "compact clone keeps storage width and resize fill");
    Check(points.At(0).asVector()[2] == 3 && points.At(1).asVector()[2] == 3, "clone keeps full vector fill");
    Integer(instance->Call("ChangeScriptCopies"), 45, "script clone also isolates nested records");
    const auto rows = read("rows").Clone();
    const auto keyed = read("keyed").Clone();
    Integer(instance->Call("Change", {rows, keyed}), 45, "nested record writes stay in clones");
    Check(rows.At(0).At(0).At(0).asInt() == 8 && keyed.Get(one).At(0).At(0).asInt() == 9,
        "nested record writes reached both copies");
    const auto items = read("items");
    Check(rows.At(0).At(1).SameStorage(items) && keyed.Get(one).At(1).SameStorage(items),
        "record collection fields keep shared storage");
    const auto alias = items.Retain();
    Check(alias.SameStorage(items), "retain shares original collection storage");
    Integer(instance->Call("ChangeItems", {alias}), 66, "retained list writes reach original global");
    const auto nested = read("nested");
    Check(nested.Get(one).SameStorage(items) && nested.Clone().Get(one).SameStorage(items),
        "map reads and shallow copies keep nested collection identity");
    auto fresh = program->CreateValue("list<int>", error);
    Check(error.ok(), "create empty collection");
    fresh.Clone().Append(one);
    Check(fresh.Count() == 0, "clone of host-created collection has separate storage");
    const auto row = rows.At(0);
    const auto retainedRow = row.Retain();
    retainedRow.Set(0, keyed.Get(one).At(0));
    Check(row.At(0).At(0).asInt() == 8 && retainedRow.At(0).At(0).asInt() == 9 &&
        row.At(1).SameStorage(retainedRow.At(1)), "retained structs preserve value and reference fields");
    Check(Scalar::Null().Clone().kind() == Scalar::Kind::Null && one.Retain().asInt() == 1,
        "plain values need no collection backing");
}

void Images(bool debug)
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "image runtime");
    const std::string originalSource = "int n=3;export int Step(){n+=1;return n;}";
    auto original = Compile(*runtime, originalSource, debug, "image-source.nc");
    std::vector<std::uint8_t> bytes;
    Check(runtime->CompileImage(originalSource, bytes, error, "image-source.nc", debug), "save typed image: " + error.message);
    auto loaded = runtime->LoadImage(bytes, error);
    Check(loaded && error.ok() && Backend(*original) == Backend(*loaded), "source and image share backend");
    Integer(original->Call("Step"), 4, "original image state");
    Integer(original->Call("Step"), 5, "original advances");
    Integer(loaded->Call("Step"), 4, "loaded image has independent globals");
    auto corrupt = bytes; corrupt.back() ^= 1;
    Check(!runtime->LoadImage(corrupt, error) && !error.ok(), "corrupt image rejected");
    Integer(loaded->Call("Step"), 5, "bad image does not poison loaded program");
    original.reset();
    auto after = Compile(*runtime, "export int Step(){return 80;}", debug);
    Integer(after->Call("Step"), 80, "source compile after image load");
    auto peer = Instance(*loaded); runtime.reset(); loaded.reset(); after.reset();
    Integer(peer->Call("Step"), 4, "image instance retains shared runtime");
}

void TransportContract(bool debug)
{
    NeoCore::Error error;
    NeoCore::CompileOptions fixed, same, different;
    fixed.httpTransport.reset(new Transport()); same.httpTransport = fixed.httpTransport;
    different.httpTransport.reset(new Transport());
    auto runtime = NeoCore::Runtime::Create(error, fixed); Check(runtime && error.ok(), "fixed transport runtime");
    const std::string programSource = "export int Value(){return 42;}";
    auto program = runtime->Compile(programSource, error, "transport.nc", debug, same);
    Check(program && error.ok(), "same transport is accepted for compile");
    auto inherited = Compile(*runtime, "export int Value(){return 43;}", debug);
    Check(!runtime->Compile("export int Value(){return 0;}", error, "wrong-transport.nc", debug, different) && !error.ok(),
        "compile cannot replace runtime transport");
    std::vector<std::uint8_t> image; Check(runtime->CompileImage(programSource, image, error, "transport.nc", debug, same), "transport contract image");
    Check(!runtime->LoadImage(image, error, different) && !error.ok(), "image load cannot replace runtime transport");
    auto sameImage = runtime->LoadImage(image, error, same); Check(sameImage && error.ok(), "same transport accepted for image");
    auto inheritedImage = runtime->LoadImage(image, error); Check(inheritedImage && error.ok(), "null transport inherits fixed service");
    Integer(program->Call("Value"), 42, "rejected service replacement preserves original");
    Integer(inherited->Call("Value"), 43, "inherited service source remains runnable");
}

struct Host
{
    NeoCore::HostSchema schema;
    NeoCore::TypeId type;
    std::unique_ptr<NeoCore::HostBindings> bindings;
    NeoCore::Runtime* runtime = nullptr;
    NeoCore::Instance* nested = nullptr;
    std::map<std::uint64_t, void*> users;
    std::map<std::uint64_t, std::int64_t> objects;
    std::function<void(NeoCore::HostCall&)> guarded;
    const NeoCore::Scalar* returned = nullptr;
    int initialized = 0;
    int callbacks = 0;
    static void* Resolve(void* data, NeoCore::TypeId type, NeoCore::ObjectHandle id)
    {
        Host& self = *static_cast<Host*>(data);
        const auto object = self.objects.find(id.value);
        return type == self.type && object != self.objects.end() ? &object->second : nullptr;
    }
    Host()
    {
        type = schema.AddObject("Entity");
        Check(type && schema.AddProperty(type, "Value", schema.Types().Int(), true, false), "host property schema");
        Check(schema.AddMethod(type, "Add", schema.Types().Int(), {schema.Types().Int()}) != 0, "host Add schema");
        for (const char* name : {"Hit", "Owner", "Bounce", "Guard"})
            Check(schema.AddMethod(type, name, schema.Types().Int(), {}) != 0, "host method schema");
        Check(schema.AddMethod(type, "GuardWide", schema.Types().Int(), {schema.Types().Vector4()}, {"value"},
            {NeoCore::ApiParameterMode::Out}) != 0, "wide host argument schema");
        Check(schema.AddMethod(type, "GuardText", schema.Types().String(), {schema.Types().String()}, {"value"},
            {NeoCore::ApiParameterMode::Out}) != 0, "text host result schema");
        Check(schema.AddMethod(type, "Fetch", schema.Types().ListOf(schema.Types().Int()), {}) != 0, "host owned result schema");
        Check(schema.AddGlobal("Host", type), "host global schema");
        bindings.reset(new NeoCore::HostBindings(schema, &Resolve, this));
        objects[1] = 10; objects[2] = 20;
        for (const auto& binding : schema.Bindings())
        {
            const std::string name = binding.name;
            Check(bindings->Bind(binding.id, [this, name](NeoCore::HostCall& call) {
                ++callbacks;
                Check(call.UserData() == this, "shared binding user data is distinct from instance user data");
                NeoCore::Instance& owner = call.CallerInstance();
                if (runtime) Check(runtime->FindInstance(owner.Id()) == &owner, "callback lookup returns exact caller");
                Check(owner.IsExecuting(), "callback owner is executing");
                const auto expected = users.find(owner.Id());
                if (expected != users.end()) Check(call.InstanceUserData() == expected->second, "callback user data belongs to caller");
                if (name == "Value") call.ReturnInt(*static_cast<std::int64_t*>(call.Receiver()));
                else if (name == "Add")
                {
                    std::int64_t& value = *static_cast<std::int64_t*>(call.Receiver());
                    value += call.Int(0); call.ReturnInt(value);
                }
                else if (name == "Hit") call.ReturnInt(++initialized);
                else if (name == "Owner") call.ReturnInt(static_cast<std::int64_t>(owner.Id()));
                else if (name == "Guard" || name == "GuardWide" || name == "GuardText") { Check(bool(guarded), "guard action configured"); guarded(call); }
                else if (name == "Fetch") { Check(returned != nullptr, "owned result configured"); call.ReturnValue(*returned); }
                else
                {
                    if (nested) Integer(nested->Call("Owner"), static_cast<std::int64_t>(nested->Id()), "nested other-program owner");
                    const auto local = call.CallScript("Local");
                    Check(local.ok() && !local.suspended(), "reenter exact script program");
                    Check(&call.CallerInstance() == &owner && call.InstanceUserData() == owner.GetUserData(), "outer callback context restored");
                    call.ReturnInt(local.value.asInt());
                }
                return true;
            }), "host callback binding");
        }
        Check(bindings->BindGlobal("Host", NeoCore::ObjectHandle(1)), "default host object");
    }
};

void HostInstances(bool debug)
{
    Host host; NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error);
    Check(runtime && error.ok(), "runtime copies host bindings"); host.runtime = runtime.get();
    const std::string firstSource = "export int Read(){return Host.Value;}export int Add(int x){return Host.Add(x);}export int Owner(){return Host.Owner();}export int Bounce(){return Host.Bounce();}export int Local(){return 101;}";
    auto first = Compile(*runtime,
        firstSource, debug);
    auto second = Compile(*runtime,
        "export int Read(){return Host.Value+1000;}export int Add(int x){return Host.Add(x)+1000;}export int Owner(){return Host.Owner();}export int Local(){return 202;}", debug);
    auto a = Instance(*first); auto peer = Instance(*first); auto b = Instance(*second);
    int dataA = 1, dataPeer = 2, dataB = 3;
    for (const auto& item : {std::make_pair(a.get(), &dataA), std::make_pair(peer.get(), &dataPeer), std::make_pair(b.get(), &dataB)})
    { item.first->SetUserData(item.second); host.users[item.first->Id()] = item.second; }
    Check(peer->SetHostObject("Host", NeoCore::ObjectHandle(2), error) && b->SetHostObject("Host", NeoCore::ObjectHandle(2), error), "per-instance receiver IDs");
    Integer(a->Call("Read"), 10, "first host receiver"); Integer(peer->Call("Read"), 20, "peer host receiver");
    Integer(b->Call("Read"), 1020, "other program receiver and code");
    Integer(a->Call("Add", {NeoCore::Scalar::Int(3)}), 13, "argument plan registered once");
    Integer(b->Call("Add", {NeoCore::Scalar::Int(4)}), 1024, "second program argument plan intact");
    host.nested = b.get(); Integer(a->Call("Bounce"), 101, "nested callbacks preserve caller program"); host.nested = nullptr;
    std::vector<std::uint8_t> image; Check(runtime->CompileImage(firstSource, image, error, "shared.nc", debug), "save host image");
    auto loaded = runtime->LoadImage(image, error); Check(loaded && error.ok(), "load host image in fixed schema runtime");
    Integer(loaded->Call("Add", {NeoCore::Scalar::Int(1)}), 14, "image reuses host registration without rebuilding plans");
    const auto removed = peer->Id(); peer.reset(); Check(!runtime->FindInstance(removed), "callback owner lookup expires");
    host.objects.erase(2); Rejected(b->Call("Read"), "ID lifetime validation remains runtime work");
    Integer(a->Call("Read"), 14, "invalid sibling object does not poison live receiver");
    host.bindings.reset(); host.runtime = nullptr; runtime.reset(); first.reset(); second.reset(); loaded.reset();
    Integer(a->Call("Add", {NeoCore::Scalar::Int(2)}), 16, "callbacks retained after runtime and binding wrappers die");
}

// 첫 실행과 재진입 64회는 허용한다. 다음 호출은 대상 워커가 비어 있어도 거부해야 한다.
// 한도 검사가 없는 구현에서도 66번째 함수에서 반드시 멈춘다.
void HostCallDepth(bool debug)
{
    Host host;
    NeoCore::Error error;
    auto first = NeoCore::Runtime::Create(*host.bindings, error);
    auto second = NeoCore::Runtime::Create(*host.bindings, error);
    Check(first && second, "create runtimes for host call depth");
    enum class Entry { Call, Run, Resume };
    for (Entry entry : {Entry::Call, Entry::Run, Entry::Resume})
    {
        // 마지막으로 허용된 호스트 호출에서도 VM 내부 재귀는 별도 값 스택만 사용한다.
        std::string source =
            "int Walk(int n){if(n==0)return 0;return Walk(n-1)+1;}\n"
            "export int Next(){int value=Host.Guard();return Walk(128)+value;}\n";
        if (entry == Entry::Resume) source += "sleep(0);";
        if (entry != Entry::Call) source += "Next();";
        auto a = Compile(*first, source, debug);
        auto b = Compile(*second, source, debug);
        std::vector<std::unique_ptr<NeoCore::Instance>> chain;
        const int allowed = 65;
        for (int i = 0; i <= allowed; ++i)
        {
            // Call은 같은 런타임의 다른 워커로, Run과 Resume은 두 런타임을 번갈아 진입한다.
            chain.push_back(Instance(entry == Entry::Call || i % 2 == 0 ? *a : *b));
            if (entry != Entry::Run)
            {
                auto init = chain.back()->Run();
                Check(init.ok() && init.suspended() == (entry == Entry::Resume), "prepare host chain");
            }
        }
        auto enter = [&](int i) -> NeoCore::Result {
            if (entry == Entry::Run) return chain[i]->Run();
            if (entry == Entry::Resume) return chain[i]->Resume();
            return chain[i]->Call("Next");
        };
        int hits = 0;
        NeoCore::Result rejected;
        host.guarded = [&](NeoCore::HostCall& call) {
            const int next = ++hits;
            if (next == allowed) rejected = enter(next);
            else if (next < allowed)
            {
                auto result = enter(next);
                Check(result.ok() && !result.suspended(), "caller can handle a peer depth error");
                if (entry == Entry::Call) Integer(result, 129, "script recursion below a host callback");
            }
            call.ReturnInt(1);
        };
        auto result = enter(0);
        Check(result.ok() && !result.suspended(), "outer host chain completes");
        Check(hits == allowed, "limit host depth across instances and runtimes before the next body runs");
        Rejected(rejected, "excess host reentry must fail");
        Check(rejected.error.message.find("call stack overflow") != std::string::npos,
            "host depth error keeps the overflow reason");
        host.guarded = [](NeoCore::HostCall& call) { call.ReturnInt(1); };
        Integer(chain.front()->Call("Next"), 129, "host entry after unwinding");
    }
}

// 이미 반환한 재귀의 슬롯은 비교 함수와 호스트 재진입이 다시 쓸 수 있어야 한다.
void ReentryAfterRecursion(bool debug)
{
    Host host;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error);
    Check(runtime && error.ok(), "create runtime for reentry stack checks");
    auto program = Compile(*runtime, R"NC(
        int Rec(int n) { if (n == 0) return 0; return Rec(n - 1) + 1; }
        export int Deep() { return Rec(8000); }
        bool Less(int a, int b) { return Deep() == 8000 && a < b; }
        export int Lists() {
            int n = Deep();
            list<int> items = [2, 1];
            items.sort(Less);
            return n + items[0];
        }
        export int Maps() {
            int n = Deep();
            map<int,int> items = {1:2, 2:1};
            items.sort(fn(int a, int b)->bool { return Deep() == n && a < b; });
            return n + items[1] + items[2];
        }
        export int Layers() {
            int n = Deep();
            list<int> items = [2, 1];
            items.sort(fn(int a, int b)->bool { return Deep() == Host.Guard() && a < b; });
            return n + items[0];
        }
        export int Wide() {
            int n = Deep();
            Vector4 v = Vector4(1, 2, 3, 4);
            int nested = Host.GuardWide(out v);
            return n + nested + int(v.z + v.w);
        }
        export int Busy(int n) {
            if (n == 0) return Host.Guard();
            return Busy(n - 1) + 1;
        }
    )NC", debug, "reentry-stack.nc");
    auto instance = Instance(*program);
    int calls = 0;
    host.guarded = [&](NeoCore::HostCall& call) {
        ++calls;
        auto nested = call.CallScript("Deep");
        if (nested.ok()) call.ReturnInt(nested.value.asInt());
    };
    Integer(instance->Call("Deep"), 8000, "one recursive call fits");
    Integer(instance->Call("Lists"), 8001, "named comparator reuses returned frames");
    Integer(instance->Call("Maps"), 8003, "capturing comparator reuses returned frames");
    // 호스트가 쓰지 않은 out 인자의 두 번째 슬롯도 중첩 실행 뒤에 그대로 남는다.
    Integer(instance->Call("Wide"), 16007, "reentry preserves the full vector window");
    Check(calls == 1, "wide call reached its handler");
    // 비교 함수가 부른 호스트 메서드에서 다시 들어와도 각 단계가 반환된 슬롯을 다시 쓴다.
    Integer(instance->Call("Layers"), 8001, "host reentry inside a comparator reuses returned frames");
    const auto busy = instance->Call("Busy", {NeoCore::Scalar::Int(8000)});
    Check(calls == 3 && !busy.ok() && busy.error.message.find("call stack overflow") != std::string::npos,
        "still count active recursive frames during reentry");
    Integer(instance->Call("Wide"), 16007, "reuse after a genuine nested stack overflow");
}

// 재진입에서 같은 오류를 다시 전파해도 로그는 한 번이고, 별도 인스턴스의 오류는 따로 기록한다.
std::vector<std::string> errorLogs;
void CaptureLog(const char* message) { errorLogs.emplace_back(message); }

void ReentryErrorLogs(bool debug)
{
    Host host;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error);
    Check(runtime && error.ok(), "create runtime for error logs");
    auto program = Compile(*runtime, R"nc(
        list<int> armor = [];
        export int OnHit() { return armor[0]; }
        int Attack(string label) { return Host.Guard(); }
        export int Update() { return Attack("hit"); }
        bool Before(int a, int b) { return armor[0] < b; }
        int SortScores() { list<int> scores = [2, 1]; scores.sort(Before); return scores[0]; }
        export int Rank() { return SortScores(); }
    )nc", debug, "error-log.nc");
    auto caller = Instance(*program);
    auto peer = Instance(*program);
    host.guarded = [](NeoCore::HostCall& call) { call.CallScript("OnHit"); };
    NeoCore::SetLogHandler(nullptr, CaptureLog);

    auto verify = [debug](const NeoCore::Result& result, const std::vector<std::string>& expected,
                          const std::string& log) {
        Rejected(result, "propagate the original error");
        const auto& frames = result.error.stackTrace;
        Check(frames.size() == expected.size(), "capture all script callers");
        std::size_t pos = 0;
        for (std::size_t i = 0; i < frames.size(); ++i) {
            if (debug) Check(frames[i].functionName == expected[i], "structured frame " + expected[i]);
            const std::string prefix = "\n  #" + std::to_string(i) + " ";
            pos = log.find(prefix, pos);
            Check(pos != std::string::npos, "log includes frame " + expected[i]);
            pos += prefix.size();
            const auto end = log.find('\n', pos);
            const std::string line = log.substr(pos, end - pos);
            if (debug) Check(line.find(expected[i] + " : IP(") == 0, "log names frame " + expected[i]);
            Check(line.find(" : IP(" + std::to_string(frames[i].instruction) + "),") != std::string::npos,
                "log uses the captured instruction for " + expected[i]);
            if (expected[i] == "Attack") Check(line.find(":string]") != std::string::npos,
                "log uses the waiting caller's string argument");
        }
        Check(log.find("\n  #", pos) == std::string::npos, "log has no extra frames");
    };

    // 같은 인스턴스가 같은 줄에서 연달아 실패해도 각각 독립적인 오류다.
    for (const char* entry : {"Update", "Update", "Rank"}) {
        errorLogs.clear();
        const auto result = caller->Call(entry);
        Check(errorLogs.size() == 1, std::string(entry) + " logs one error");
        if (std::string(entry) == "Rank") verify(result, {"Before", "SortScores", "Rank"}, errorLogs[0]);
        else verify(result, {"OnHit", "Attack", "Update"}, errorLogs[0]);
    }

    NeoCore::Result peerError;
    host.guarded = [&](NeoCore::HostCall& call) {
        peerError = peer->Call("OnHit");
        call.CallScript("OnHit");
    };
    errorLogs.clear();
    const auto callerError = caller->Call("Update");
    NeoCore::SetLogHandler(nullptr, nullptr);
    Check(errorLogs.size() == 2, "log the peer and caller failures separately");
    verify(peerError, {"OnHit"}, errorLogs[0]);
    verify(callerError, {"OnHit", "Attack", "Update"}, errorLogs[1]);
}

// 재진입이 거부되면 아직 시작하지 않은 함수의 앞 명령이 아니라 호출한 문장을 가리켜야 한다.
void ReentryErrorLocation(bool debug)
{
    Host host;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error);
    Check(runtime && error.ok(), "create runtime for reentry diagnostics");
    auto checkLocation = [debug](const NeoCore::Result& result, const char* file, int line, const char* function) {
        Rejected(result, "reject excessive synchronous reentry");
        const auto& e = result.error;
        Check(e.message.find("call stack overflow") != std::string::npos, "keep the reentry error reason");
        if (!debug) return;
        Check(e.sourceName == file && e.line == line &&
            e.message.find("Line(" + std::to_string(line) + ")") != std::string::npos,
            std::string("reentry call site in ") + file + ": " + e.message);
        Check(!e.stackTrace.empty() && e.stackTrace.front().sourceName == file &&
            e.stackTrace.front().line == line && e.stackTrace.front().functionName == function,
            std::string("innermost frame is the caller in ") + file);
    };

    auto program = Compile(*runtime, "export int F(){\n return Host.Guard();\n}\n", debug, "host-call.nc");
    auto instance = Instance(*program);
    int calls = 0;
    host.guarded = [&](NeoCore::HostCall& call) {
        if (++calls > 65) { call.ReturnInt(0); return; }
        auto nested = call.CallScript("F");
        if (nested.ok()) call.ReturnInt(1);
    };
    checkLocation(instance->Call("F"), "host-call.nc", 2, "F");
    Check(calls == 65, "do not run the refused host callback");
    host.guarded = [](NeoCore::HostCall& call) { call.ReturnInt(42); };
    Integer(instance->Call("F"), 42, "reuse caller after reentry failure");

    // 이름 있는 비교 함수와 지역 변수를 캡처한 비교 함수가 각각 testCall의 두 경로를 거친다.
    for (bool closure : {false, true})
    {
        const char* file = closure ? "closure.nc" : "compare.nc";
        const std::string source =
            std::string("int depth=0;\nexport int Sort(){\n list<int> items=[2,1]; int n=depth;\n") +
            (closure ? " items.sort(fn(int a,int b)->bool{depth+=1;if(n<66) Sort();return a<b;});\n"
                     : " items.sort(Less);\n") +
            " return items[0];\n}\n"
            "export int Other(){\n return 42;\n}\n"
            "bool Less(int a,int b){depth+=1;if(depth<67) Sort();return a<b;}\n";
        auto sorted = Compile(*runtime, source, debug, file);
        auto worker = Instance(*sorted);
        checkLocation(worker->Call("Sort"), file, 4, "Sort");
        Integer(worker->Call("Other"), 42, "reuse caller after comparator failure");
    }
}

void HandledPeerFailure(bool debug)
{
    Host host;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error);
    Check(runtime && error.ok(), "create runtime for nested errors");
    auto caller = Compile(*runtime,
        "import coroutine;\n"
        "export int Bad(){int z=0;return 1/z;}\n"
        "bool Less(int x,int y){return x<y;}\n"
        "export int SortList(){list<int> a=[3,1,2];Host.Guard();a.sort(Less);return a[0];}\n"
        "export int SortMap(){map<int,int> a={1:3,2:1,3:2};Host.Guard();a.sort(Less);return a[2];}\n"
        "export int Bounds(){list<int> a=[1];Host.Guard();return a[7];}\n"
        "export int Guard(){return Host.Guard();}\n"
        "bool Compare(int x,int y){Host.Guard();return x<y;}\n"
        "int first;void Sort(int n){list<int> a=[n,1];a.sort(Compare);first=a[0];}\n"
        "export int Task(){coroutine<fn(int)->void> co=coroutine.create(Sort);coroutine.resume(co,3);return first;}\n",
        debug, "caller.nc");
    auto other = Compile(*runtime, "export int Wait(){sleep(0);int z=0;return 1/z;}", debug, "peer.nc");
    auto init = Compile(*runtime, "int z=0;int value=1/z;", debug, "init.nc");
    auto a = Instance(*caller);
    auto b = Instance(*caller);
    auto delayed = Instance(*other);
    auto starting = Instance(*init);
    auto division = [](const NeoCore::Result& result) {
        Rejected(result, "nested division fails");
        Check(result.error.message.find("division by zero") != std::string::npos &&
            !result.error.stackTrace.empty(), "nested failure retains reason and stack");
    };

    // 호스트가 별도 인스턴스의 실패를 처리하고 정상 반환하면 A의 정렬과 오류는 독립적이다.
    host.guarded = [&](NeoCore::HostCall& call) { division(b->Call("Bad")); call.ReturnInt(42); };
    Integer(a->Call("SortList"), 1, "sort after handled peer call");
    Integer(a->Call("Task"), 1, "peer call inside coroutine sort comparator");
    const auto bounds = a->Call("Bounds");
    Rejected(bounds, "caller bounds error");
    Check(bounds.error.message.find("list index out of range on read") != std::string::npos &&
        bounds.error.message.find("division by zero") == std::string::npos &&
        !bounds.error.stackTrace.empty() && (!debug || (bounds.error.sourceName == "caller.nc" &&
        bounds.error.line == 6 && bounds.error.stackTrace.front().functionName == "Bounds")),
        "caller keeps its own error and stack: " + bounds.error.message);

    Check(delayed->Call("Wait").suspended(), "peer ready to resume");
    host.guarded = [&](NeoCore::HostCall& call) { division(delayed->Resume()); call.ReturnInt(42); };
    Integer(a->Call("SortMap"), 2, "sort after handled peer resume");
    host.guarded = [&](NeoCore::HostCall& call) { division(starting->Run()); call.ReturnInt(42); };
    Integer(a->Call("SortList"), 1, "sort after handled peer initialization failure");
    division(starting->Run());

    host.guarded = [&](NeoCore::HostCall& call) { division(b->Call("Bad")); call.Fail("host rejected request"); };
    const auto rejected = a->Call("Guard");
    Rejected(rejected, "explicit host failure");
    Check(rejected.error.message.find("host rejected request") != std::string::npos &&
        rejected.error.message.find("division by zero") == std::string::npos, "host controls its own failure");

    // 같은 인스턴스의 CallScript 실패는 호스트가 성공을 반환해도 바깥 호출에 전파한다.
    host.guarded = [&](NeoCore::HostCall& call) { division(call.CallScript("Bad")); };
    division(a->Call("Guard"));
    host.guarded = [](NeoCore::HostCall& call) { call.ReturnInt(7); };
    Integer(a->Call("SortList"), 1, "new top-level call resets only its own error");
}

void FailedDirectReentry(bool debug)
{
    Host host;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error);
    Check(runtime && error.ok(), "create runtime for direct reentry");
    auto program = Compile(*runtime,
        "export int Bad(){list<int> armor=[];return armor[0];}\n"
        "export int Healthy(){return Host.Value;}\n"
        "export int Relay(){return Host.Guard();}\n"
        "export string Status(){int dealt=Host.Guard();Host.Hit();return \"dealt \"..dealt;}\n",
        debug, "reentry.nc");
    auto a = Instance(*program);
    auto b = Instance(*program);
    // 직접 재진입과 다른 인스턴스를 거친 재진입 모두 A의 호출 창만 무효화한다.
    for (bool throughPeer : {false, true})
    {
        NeoCore::Result nested, later, peer;
        host.guarded = [&](NeoCore::HostCall& call) {
            if (throughPeer && &call.CallerInstance() == a.get())
                peer = b->Call("Relay");
            else
            {
                nested = a->Call("Bad");
                later = a->Call("Healthy");
            }
            call.ReturnInt(40);
        };
        const auto result = a->Call("Status");
        // 콜백에서 던진 검사 예외는 최초 스크립트 오류에 가려질 수 있어 복귀 후 확인한다.
        Rejected(nested, "direct call into the original instance fails");
        Integer(later, 10, "later handler has its own valid host result");
        if (throughPeer) Integer(peer, 40, "peer can handle the original caller's error");
        Rejected(result, "host success cannot replace an unwound call");
        Check(result.error.message.find("list index out of range") != std::string::npos &&
            !result.error.stackTrace.empty() && (!debug || (result.error.sourceName == "reentry.nc" &&
            result.error.line == 1 && result.error.stackTrace.front().functionName == "Bad")),
            "first error and location survive a successful handler: " + result.error.message);
        Check(host.initialized == 0, "failed script does not continue after the host call");
        Integer(a->Call("Healthy"), 10, "instance can start a new call after failure");
    }
    host.guarded = [&](NeoCore::HostCall& call) {
        Integer(a->Call("Healthy"), 10, "successful direct reentry");
        call.ReturnInt(40);
    };
    const auto ok = a->Call("Status");
    Check(ok.ok() && ok.value.asString() == "dealt 40" && host.initialized == 1,
        "successful direct reentry preserves the host return value");

    host.guarded = [](NeoCore::HostCall& call) {
        call.CallScript("Missing");
        call.ReturnInt(7);
    };
    const auto missing = a->Call("Relay");
    Check(!missing.ok() && missing.error.message.find("exported function not found") != std::string::npos,
        "CallScript propagates a failure before execution");
}

// 콜백이 실행 중인 인스턴스를 잘못 부르면 이유와 상관없이 바깥 호출은 그 자리에서 끝난다.
void RefusedDirectReentry(bool debug)
{
    using NeoCore::Scalar;
    Host host;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error);
    Check(runtime && error.ok(), "create runtime for refused reentry");
    auto program = Compile(*runtime,
        "export int Quick(int n){return n;}\n"
        "export int Relay(){return Host.Guard();}\n"
        "export int Update(){\n"
        " int n=Host.Guard();\n"
        " Host.Hit();\n"
        " return n;\n"
        "}\n"
        "export fn()->int Make(){int k=5;return fn()->int{return k;};}\n"
        "export int Text(){string s=\"\";string r=Host.GuardText(out s);return r.len()+s.len();}\n",
        debug, "refused.nc");
    auto other = Compile(*runtime, "export int Quick(int n){return n;}", debug, "other.nc");
    auto a = Instance(*program);
    auto b = Instance(*program);
    const Scalar foreign = other->FindFunction("Quick", error);
    const auto closure = b->Call("Make");
    Check(error.ok() && closure.ok(), "prepare unavailable functions");
    NeoCore::ExecutionLimits invalid;
    invalid.timeoutMs = -2;
    const Scalar one = Scalar::Int(1);
    const std::vector<std::pair<const char*, std::function<NeoCore::Result()>>> mistakes = {
        {"exported function not found: Missing", [&] { return a->Call("Missing"); }},
        {"argument count mismatch for Quick", [&] { return a->Call("Quick"); }},
        {"argument 1 requires int", [&] { return a->Call("Quick", {Scalar::String("x")}); }},
        {"callback is null", [&] { return a->Call(Scalar::Null()); }},
        {"callback does not belong to this program", [&] { return a->Call(foreign, {one}); }},
        {"callback is unavailable in this instance", [&] { return a->Call(closure.value); }},
        {"call timeout must be -1 or nonnegative", [&] { return a->Call("Quick", {one}, invalid); }},
        {"run timeout must be -1 or nonnegative", [&] { return a->Run(invalid); }},
        {"resume delta time must be finite and nonnegative", [&] { return a->Resume(-1.0); }},
        {"cannot resume an executing instance", [&] { return a->Resume(); }},
    };
    for (const auto& mistake : mistakes) for (bool throughPeer : {false, true})
    {
        const std::string reason = mistake.first;
        NeoCore::Result refused, later, peer;
        host.initialized = 0;
        host.guarded = [&](NeoCore::HostCall& call) {
            if (throughPeer && &call.CallerInstance() == a.get()) peer = b->Call("Relay");
            else
            {
                refused = mistake.second();
                later = a->Call("Quick", {one});
                Rejected(a->Call("AlsoMissing"), "second mistake is refused");
            }
            call.ReturnInt(40);
        };
        const auto result = a->Call("Update");
        Rejected(refused, "wrong call is refused");
        Check(refused.error.message == reason, "refusal keeps its reason: " + refused.error.message);
        Integer(later, 1, "later handler still runs after the refusal");
        if (throughPeer) Integer(peer, 40, "peer can handle the refusal");
        Rejected(result, "wrong call ends the outer call");
        Check(host.initialized == 0, "script does not continue after: " + reason);
        Check(result.error.message.find(reason) == 0 && (!debug || (result.error.sourceName == "refused.nc" &&
            result.error.line == 4 && !result.error.stackTrace.empty() &&
            result.error.stackTrace.front().functionName == "Update")),
            "outer call reports the first refusal at the host call: " + result.error.message);
        Integer(a->Call("Quick", {one}), 1, "instance can start a new call after the refusal");

        // 실행 중이 아닌 인스턴스의 거부는 호스트가 처리한다.
        Rejected(mistake.second(), "idle instance refuses the same call");
        Integer(a->Call("Quick", {one}), 1, "idle refusal leaves the instance usable");
    }

    // 거부된 뒤 호스트가 돌려준 문자열과 Out 값은 저장하지 않으므로 남지 않는다.
    NeoCore::ExecutionLimits limits;
    limits.instructionBudget = 1000;
    const auto text = [&](const std::function<void()>& action, const NeoCore::ExecutionLimits& outer) {
        host.guarded = [&action](NeoCore::HostCall& call) {
            action();
            call.OutString(0, "text written by the host");
            call.ReturnString("text returned by the host");
        };
        const auto result = a->Call("Text", {}, outer);
        program->CollectGarbage(true);
        return result;
    };
    const auto accepted = text([] {}, limits);
    Integer(accepted, 49, "host text reaches the script");
    const auto strings = program->GetObjectStats().strings.Outstanding();
    Rejected(text([&] { a->Call("Missing"); }, {}), "missing export discards host text");
    Rejected(text([&] { a->Call("Quick", {one}, limits); }, {}), "nested limits discard host text");
    Rejected(text([&] { a->Call("Quick", {one}); }, limits), "limited outer call discards host text");
    Check(program->GetObjectStats().strings.Outstanding() == strings, "discarded host text is released");

    host.guarded = [&](NeoCore::HostCall& call) {
        // 다른 인스턴스에 대한 잘못된 호출과 함수 조회 실패는 실행을 끝내지 않는다.
        Rejected(b->Call("Missing"), "peer refuses a missing export");
        Check(program->FindFunction("Missing", error).kind() != Scalar::Kind::Function && !error.ok(),
            "optional handler is absent");
        const Scalar found = program->FindFunction("Quick", error);
        Integer(a->Call(found, {Scalar::Int(41)}), 41, "optional handler is called through its value");
        call.ReturnInt(40);
    };
    Integer(a->Call("Update"), 40, "caller continues after handled lookups");
    Check(host.initialized == 1, "handled lookups run the rest of the script");

    auto pending = Compile(*runtime,
        "export int Value(){return 3;}\n"
        "int first=Host.Guard();\n"
        "Host.Hit();\n", debug, "pending.nc");
    for (bool run : {false, true})
    {
        auto instance = Instance(*pending);
        host.initialized = 0;
        host.guarded = [&](NeoCore::HostCall& call) {
            Rejected(run ? instance->Run() : instance->Call("Value"), "top-level code cannot be reentered");
            call.ReturnInt(40);
        };
        const auto result = instance->Run();
        Check(!result.ok() && host.initialized == 0 &&
            result.error.message.find("script reentry is not allowed before top-level execution completes") == 0 &&
            (!debug || result.error.line == 2), "refused reentry ends top-level code: " + result.error.message);
        host.guarded = [](NeoCore::HostCall& call) { call.ReturnInt(40); };
        Check(instance->Reset(error), "reset after refused top-level reentry");
        Integer(instance->Call("Value"), 3, "reset instance runs normally");
    }
}

// 콜백에서 같은 인스턴스를 제한과 함께 부르면 호스트가 성공을 반환해도 바깥 호출은 그 자리에서 끝난다.
void LimitedDirectReentry(bool debug)
{
    Host host;
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error);
    Check(runtime && error.ok(), "create runtime for limited reentry");
    auto program = Compile(*runtime,
        "export int Quick(){return 1;}\n"
        "export int Relay(){return Host.Guard();}\n"
        "export int Update(){\n"
        " int n=Host.Guard();\n"
        " Host.Hit();\n"
        " list<int> a=[];\n"
        " return n+a[0];\n"
        "}\n"
        "export int Count(){int n=Host.Guard();return n+Host.Hit();}\n",
        debug, "limited.nc");
    auto a = Instance(*program);
    auto b = Instance(*program);
    NeoCore::ExecutionLimits budget, timeout;
    budget.instructionBudget = 1000;
    timeout.timeoutMs = 1000;
    for (const auto& limits : {budget, timeout}) for (bool throughPeer : {false, true})
    {
        NeoCore::Result refused, later, peer;
        host.initialized = 0;
        host.guarded = [&](NeoCore::HostCall& call) {
            if (throughPeer && &call.CallerInstance() == a.get()) peer = b->Call("Relay");
            else
            {
                refused = a->Call("Quick", {}, limits);
                later = a->Call("Quick");
            }
            call.ReturnInt(40);
        };
        const auto result = a->Call("Update");
        Rejected(refused, "limited direct reentry is refused");
        Integer(later, 1, "unlimited handler still runs after the refusal");
        if (throughPeer) Integer(peer, 40, "peer can handle the refusal");
        Rejected(result, "refused limits end the outer call");
        Check(host.initialized == 0, "script does not continue after refused limits");
        const NeoCore::Result* failures[] = {&refused, &result};
        for (const auto* failed : failures)
            Check(failed->error.message.find("time-limited execution is not allowed") == 0 &&
                (!debug || (failed->error.sourceName == "limited.nc" && failed->error.line == 4 &&
                !failed->error.stackTrace.empty() && failed->error.stackTrace.front().functionName == "Update")),
                "refusal reports the host call site: " + failed->error.message);

        // 다른 인스턴스는 제한과 함께 부를 수 있고, 실패한 인스턴스도 다음 호출은 정상으로 시작한다.
        host.guarded = [&](NeoCore::HostCall& call) {
            Integer(b->Call("Quick", {}, limits), 1, "limited call of another instance");
            call.ReturnInt(40);
        };
        Integer(a->Call("Count"), 41, "caller continues after a limited peer call");
    }
}

void ActiveRuntimeGuards(bool debug)
{
    Host host; NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error); Check(runtime && error.ok(), "active guard runtime");
    host.runtime = runtime.get();
    auto outer = Compile(*runtime, "export int Guard(){return Host.Guard();}", debug);
    const std::string peerSource = "export int Value(){return 42;}";
    auto peer = Compile(*runtime, peerSource, debug);
    std::vector<std::uint8_t> image; Check(runtime->CompileImage(peerSource, image, error, "shared.nc", debug), "prepare guard image");
    host.guarded = [&](NeoCore::HostCall& call) {
        NeoCore::Error rejected;
        Check(!runtime->Compile("export int New(){return 7;}", rejected) && !rejected.ok(), "compile during callback rejected");
        Check(!runtime->LoadImage(image, rejected) && !rejected.ok(), "image load during callback rejected");
        std::vector<std::uint8_t> pending;
        Check(!runtime->CompileImage("void F(){}", pending, rejected) && !rejected.ok(), "active program image compilation rejected");
        Check(!runtime->CompileImage(peerSource, pending, rejected) && !rejected.ok(), "idle peer image compilation rejected while runtime executes");
        Integer(peer->Call("Value"), 42, "existing peer can still execute reentrantly");
        call.ReturnInt(9);
    };
    Integer(outer->Call("Guard"), 9, "guard failures do not poison callback");
    auto next = Compile(*runtime, "export int Value(){return 43;}", debug);
    auto loaded = runtime->LoadImage(image, error); Check(loaded && error.ok(), "image load works after callback");
    Check(runtime->CompileImage("export int Guard(){return Host.Guard();}", image, error, "shared.nc", debug), "image compilation works after callback");
    Integer(next->Call("Value"), 43, "compile works after callback");
}

void ForeignValues(bool debug)
{
    Host host; NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*host.bindings, error); Check(runtime && error.ok(), "foreign-value runtime");
    host.runtime = runtime.get();
    auto origin = Compile(*runtime,
        "struct Record{int n;};export list<int> values=[7];export int Value(){return 111;}export list<int> Get(){return values;}export int Read(list<int> x){return x[0];}export fn()->int Make(){int n=5;return fn()->int{return n;};}export list<fn()->int> Functions(){return [Value];}export Record Data(){return Record(9);}", debug);
    auto target = Compile(*runtime,
        "struct Record{string n;};struct Container{list<int> values;};int initialized=Host.Hit();export list<list<int>> nested=[];export int Value(){return 222;}export int Read(list<int> x){return x[0];}export int Use(fn()->int f){return f();}export int Functions(list<fn()->int> f){return f[0]();}export string Data(Record r){return r.n;}export int Fetch(){return Host.Fetch()[0];}", debug);
    auto source = Instance(*origin); auto sibling = Instance(*origin); auto pending = Instance(*target);
    const auto list = source->Call("Get"); Check(list.ok(), "origin list");
    Integer(sibling->Call("Read", {list.value}), 7, "same-program collections retain sharing");
    const NeoCore::Scalar named = origin->FindFunction("Value", error); Check(error.ok(), "origin named function");
    Integer(sibling->Call(named), 111, "same-program named function can run in peer");
    const auto closure = source->Call("Make"); const auto functions = source->Call("Functions"); const auto record = source->Call("Data");
    Check(closure.ok() && functions.ok() && record.ok(), "origin owned values");
    Rejected(pending->Call("Read", {list.value}), "cross-program collection rejected");
    Rejected(pending->Call(named), "foreign named function cannot execute equal index");
    Rejected(pending->Call(closure.value), "foreign closure cannot execute");
    Rejected(pending->Call("Use", {named}), "foreign named function argument rejected");
    Rejected(pending->Call("Functions", {functions.value}), "nested foreign functions rejected");
    Rejected(pending->Call("Data", {record.value}), "same-name foreign struct rejected before layout access");
    Check(host.initialized == 0, "ownership rejection happens before target initialization");
    NeoCore::Scalar nested = target->CreateValue("list<list<int>>", error); Check(error.ok(), "target nested list");
    bool rejectedMutation = false;
    try { nested.Append(list.value); } catch (const std::exception&) { rejectedMutation = true; }
    Check(rejectedMutation && nested.Count() == 0, "nested collection cannot import a foreign program value");
    NeoCore::Scalar local = target->CreateValue("list<int>", error); Check(error.ok(), "target local list");
    nested.Append(local); rejectedMutation = false;
    try { nested.Set(0, list.value); } catch (const std::exception&) { rejectedMutation = true; }
    Check(rejectedMutation && nested.At(0).SameStorage(local), "rejected nested replacement preserves original element");
    target->CreateValue("Container", {list.value}, error);
    Check(!error.ok(), "struct construction cannot import foreign collection field");
    target->ToJson(list.value, error);
    Check(!error.ok(), "JSON conversion cannot adopt foreign program ownership");
    Integer(pending->Call("Value"), 222, "target remains usable after rejected values");
    Check(host.initialized == 1, "target initialized exactly once when actually invoked");
    host.returned = &list.value;
    Rejected(pending->Call("Fetch"), "host cannot return a foreign program collection");
    Integer(pending->Call("Value"), 222, "host result rejection preserves target state");
}
}

int main()
{
    try
    {
        RuntimeMode();
        for (bool debug : {false, true})
        {
            IndependentPrograms(debug); ResumeAfterPeerFailure(debug); OwnedValueLifetime(debug);
            CloneCollections(debug); Images(debug); TransportContract(debug); HostInstances(debug);
            HostCallDepth(debug); ReentryAfterRecursion(debug); ReentryErrorLocation(debug); ReentryErrorLogs(debug);
            HandledPeerFailure(debug); FailedDirectReentry(debug); RefusedDirectReentry(debug); LimitedDirectReentry(debug);
            ActiveRuntimeGuards(debug); ForeignValues(debug);
        }
    }
    catch (const std::exception& error) { std::fprintf(stderr, "NeoCore shared runtime: %s\n", error.what()); return 1; }
    std::printf("NeoCore shared runtime: %d checks passed\n", checks);
    return 0;
}
