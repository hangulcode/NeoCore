#include "NeoCore.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreDebugger.h"
#include "NeoCoreModules.h"
#include "NeoCoreHost.h"
#include "NeoCoreConsoleAccess.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <string>

namespace
{

int checks = 0;
int failures = 0;
typedef std::map<std::string, std::string> Sources;

void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label.c_str()); }
}

NeoCore::ModuleLoader Loader(const Sources& sources)
{
    return [&sources](const std::string& name, const std::string&, NeoCore::ModuleSource& source, NeoCore::Error& error)
    {
        const Sources::const_iterator found = sources.find(name);
        if (found == sources.end()) { error.message = "missing module: " + name; return false; }
        source.source = found->second;
        source.sourceName = name + ".nc";
        return true;
    };
}

void ExpectInt(const Sources& sources, const std::string& root, std::int64_t expected, const std::string& label, bool debug)
{
    NeoCore::ModuleBundle bundle;
    NeoCore::Error error;
    const bool bundled = NeoCore::BundleModules(root, "root.nc", Loader(sources), bundle, error);
    Check(bundled, label + " bundle: " + error.message);
    if (!bundled) return;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(bundle.source, error, "bundle.nc", debug);
    if (!program) bundle.Translate(error);
    Check(program != nullptr, label + " checked compile: " + error.message);
    if (!program) return;
    const NeoCore::Result result = program->Call("Probe");
    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == expected,
        label + " value: " + result.error.message);
}

void Reject(const Sources& sources, const std::string& root, const std::string& message, const std::string& label)
{
    NeoCore::ModuleBundle bundle;
    NeoCore::Error error;
    Check(!NeoCore::BundleModules(root, "root.nc", Loader(sources), bundle, error), label + " rejected");
    Check(error.message.find(message) != std::string::npos, label + " diagnostic: " + error.message);
    Check(bundle.source.empty() && bundle.lines.empty(), label + " no partial bundle");
}

void CheckExecution(bool debug)
{
    Sources modules;
    modules["compact"] = R"(public int Run(){
        int x=0; int n=1; list<int> values=[2,3];
        if(false) x=0; else++x;
        for(int i in(n),3) x+=i;
        foreach(int v in(values)) x+=v;
        switch(x){case(9): x+=1; break; default: return 0;}
        fn(int)->int twice=fn(int a)->int{return(a*2);};
        return(twice(x));
    })";
    ExpectInt(modules, "import compact;export int Probe(){return(compact.Run());}",
        20, "compact keyword expressions in an imported module", debug);
    ExpectInt(modules, "struct target{int n;};target row;row.n=5;export int Probe(){return row.n;}",
        5, "target can name a type at file scope", debug);
    modules["names"] = "struct target{int n;};target row;row.n=42;public int Read(){return row.n;}";
    ExpectInt(modules, "import names;export int Probe(){int target=names.Read();return target;}",
        42, "target is an ordinary identifier in modules and the entry", debug);
    modules["calc"] = "int secret=2;\npublic const int OFFSET=3;\npublic int value=5;\n"
        "public int Add(int n){return n+secret+OFFSET;}\npublic int Twice(int n){return Later(n);}\n"
        "int Later(int n){return n*2;}\nexport int HostOnly(){return 99;}\n";
    ExpectInt(modules, "import calc;\nexport int Probe(){calc.value+=1;return calc.Add(4)+calc.Twice(calc.value);}",
        21, "public functions variables constants and forward calls", debug);
    ExpectInt(modules, "import calc as c;\nexport int Probe(){return c.Add(c.OFFSET);}",
        8, "explicit import alias", debug);
    ExpectInt(modules, "int __ncmodule_1_secret=50;import calc;export int Probe(){return calc.Add(4)+__ncmodule_1_secret;}",
        59, "generated identifier collision avoided", debug);

    modules["choices"] = "public int Pick(int a){return a*2;}public struct Row{int n;};"
        "bool ready=true;int first=ready ? Pick(1) : 0;Row row=ready ? Row(1) : Row(2);"
        "public int Total(){return first+row.n;}";
    ExpectInt(modules, "import choices as c;export int Probe(){c.Row r=c.Row(c.Pick(3));return c.Total()*10+r.n;}",
        36, "conditional initializers preserve public functions and struct types", debug);
    modules["choices"] = "public int quality=0;public void Low(){quality+=3;}bool ready=false;"
        "if(ready)quality=1;else quality=2;if(ready){}else Low();";
    ExpectInt(modules, "import choices;export int Probe(){choices.Low();return choices.quality;}",
        8, "unbraced else preserves public variables and functions", debug);
    modules["choices"] = "public int Pick(int a){return a*2;}bool ready=true;ready ? Pick(1) : Pick(2);";
    ExpectInt(modules, "import choices;export int Probe(){return choices.Pick(3);}",
        6, "conditional expression at the start of a statement is not a declaration", debug);

    modules["state"] = "public int value=1;value+=1;";
    modules["worker"] = "import state;state.value+=7;public int Read(){return state.value;}";
    ExpectInt(modules, "import state;state.value=3;import worker;export int Probe(){return worker.Read();}",
        10, "module initialization occurs at first import position", debug);
    modules["left"] = "import state as s;public int Read(){return s.value;}";
    modules["right"] = "import state as t;public int Read(){return t.value;}";
    ExpectInt(modules, "import left;import right;export int Probe(){return left.Read()*100+right.Read();}",
        202, "diamond imports initialize dependency once", debug);
    ExpectInt(modules, "import state as first;first.value=8;import state as second;export int Probe(){return second.value;}",
        8, "two aliases share module globals", debug);

    modules["fields"] = "struct S{int counter;};int counter=3;public int Read(int counter){S s=S(counter);return s.counter;}";
    ExpectInt(modules, "import fields;export int Probe(){return fields.Read(17);}",
        17, "local shadowing and struct field names", debug);
    modules["text"] = "// import missing; text.fake\npublic string Read(){return \"text.member // import missing;\";}\n";
    ExpectInt(modules, "import text;export int Probe(){return text.Read().len();}",
        30, "strings and comments are unchanged", debug);
    modules["numeric"] = "public float Read(){return 1.25e2+0x10+0.5;}";
    ExpectInt(modules, "import numeric;export int Probe(){return int(numeric.Read());}",
        141, "exponents hexadecimal literals and decimals", debug);
    modules["trig"] = "import math;public int Read(){return int(math.cos(0));}";
    ExpectInt(modules, "import math;import trig;export int Probe(){return trig.Read()+int(math.cos(0));}",
        2, "builtins imported independently by each file", debug);
    // jobs 를 가져오지 않은 파일에서는 그 이름이 보통 식별자다.
    ExpectInt(modules, "list<int> jobs=[];export int Probe(){jobs.append(3);jobs.append(4);return jobs.len();}",
        2, "global variable named jobs", debug);
    ExpectInt(modules, "export int Probe(){list<int> jobs=[];jobs.append(1);return jobs.len();}",
        1, "local variable named jobs", debug);
    modules["queuea"] = "public list<int> jobs=[];public int Add(int v){jobs.append(v);return jobs.len();}";
    modules["queueb"] = "public list<int> jobs=[];public int Add(int v){jobs.append(v);return jobs.len();}";
    ExpectInt(modules, "import queuea;import queueb;list<int> jobs=[];"
        "export int Probe(){jobs.append(1);queuea.Add(1);queuea.Add(2);queueb.Add(5);return jobs.len()*100+queuea.jobs.len()*10+queueb.jobs.len();}",
        121, "module globals named jobs stay separate", debug);
    modules["pooluser"] = "import jobs;import queuea;public int Workers(JobPool pool){return pool.workers();}"
        "public int Queued(){queuea.Add(7);return queuea.jobs.len();}";
    ExpectInt(modules, "import pooluser;export int Probe(){return pooluser.Queued();}",
        1, "module variable named jobs beside a module that imports jobs", debug);

    modules["shape"] = "public struct Target{int id;float x;};struct Hidden{int v;};"
        "public Target Make(int id,float x){return Target(id,x);}public list<Target> targets=[];public Hidden MakeHidden(){return Hidden(1);}";
    ExpectInt(modules, "import shape;shape.Target t=shape.Make(1,2.5);list<shape.Target> items=[t];items.append(shape.Target(4,0.5));"
        "shape.targets.append(items[1]);map<string,shape.Target> named={\"a\":t};int Sum(shape.Target v){return v.id;}"
        "export int Probe(){return Sum(items[0])*1000+items[1].id*100+shape.targets[0].id*10+named[\"a\"].id+int(t.x);}",
        1443, "public struct types across modules", debug);
    modules["holder"] = "import shape;public shape.Target current=shape.Make(7,1.0);public list<shape.Target> all=[current];"
        "public int Id(shape.Target v){return v.id;}public fn(shape.Target)->int picker=fn(shape.Target v)->int{return v.id*2;};";
    ExpectInt(modules, "import shape;import holder;export int Probe(){shape.Target c=holder.current;return holder.Id(c)*100+holder.all[0].id*10+holder.picker(c)/2;}",
        777, "qualified struct types declared inside another module", debug);
    ExpectInt(modules, "import shape;export int Probe(){return shape.MakeHidden().v;}",
        1, "private struct values remain usable without naming the type", debug);
    modules["defaults"] = "public const int LIMIT=7;public struct Cfg{int limit=LIMIT;string tag=\"m\";};public Cfg Make(){Cfg c;return c;}";
    ExpectInt(modules, "import defaults;export int Probe(){defaults.Cfg c;defaults.Cfg m=defaults.Make();return c.limit*100+m.limit*10+m.tag.len();}",
        771, "struct field defaults referencing a module constant", debug);

    NeoCore::ModuleBundle bundle;
    NeoCore::Error error;
    Check(NeoCore::BundleModules("import calc;export int Probe(){return 1;}", "root.nc", Loader(modules), bundle, error),
        "module export bundle");
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(bundle.source, error, "bundle.nc", debug);
    Check(program != nullptr, "module export typed compile");
    if (program) Check(!program->Call("__ncmodule_1_HostOnly").ok(), "imported export does not expose a host function");
}

// 내장 모듈의 이름(모듈 이름, 모듈이 선언하는 타입 이름)은 그 모듈을 가져온 파일에서만 내장 이름이다.
// 가져오지 않은 모듈에서는 그 모듈만의 이름이어서 다른 모듈·진입 파일과 섞이지 않는다.
void CheckBuiltinNames(bool debug)
{
    Sources modules;
    // Coroutine 은 내장 이름이 아니다. 두 모듈의 비공개 변수가 따로 있다.
    modules["left"] = "int Coroutine=10;public int Read(){return Coroutine;}";
    modules["right"] = "int Coroutine=11;public int Read(){return Coroutine;}";
    ExpectInt(modules, "import left;import right;export int Probe(){return left.Read()+right.Read();}",
        21, "private names in two modules stay separate", debug);

    // 비공개 이름은 진입 파일에서 보이지 않고, 공개 이름은 별칭으로 읽는다.
    modules["vault"] = "int math=1;public int Read(){return math;}";
    ExpectInt(modules, "import vault;int math=50;export int Probe(){return math*10+vault.Read();}",
        501, "a private module variable named math is separate from the entry variable", debug);
    {
        NeoCore::CompileOptions options;
        options.moduleLoader = Loader(modules);
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile("import vault;export int Probe(){return math;}", error, "entry.nc", debug, options);
        Check(!program && error.sourceName == "entry.nc" && error.message.find("unknown variable 'math'") != std::string::npos,
            "a private module variable named math is not visible in the entry file: " + error.message);
    }
    modules["cfg"] = "public int system=4;public int math=6;public struct JobResult{int v;};public int JobPool(){return 8;}"
        "public list<int> coroutine=[1,2];";
    ExpectInt(modules, "import cfg;export int Probe(){cfg.JobResult r=cfg.JobResult(2);cfg.system+=1;"
        "return cfg.system*1000+cfg.math*100+r.v*10+cfg.JobPool()+cfg.coroutine.len();}",
        5630, "public members named like built-in modules and types", debug);

    // 다른 모듈이 그 내장 모듈을 가져와도, 가져온 순서가 어떻든 결과가 같다.
    modules["util"] = "struct P{int x;};public int Three(){int math=3;return math;}"
        "public int Nine(){P system=P(1);system.x=9;return system.x;}"
        "public int Five(){int coroutine=5;if(coroutine<9)return coroutine;return 0;}"
        "struct JobPool{int n;};public int Seven(){JobPool pool=JobPool(7);list<int> jobs=[pool.n];return jobs[0];}"
        "public int All(){return Three()*1000+Nine()*100+Five()*10+Seven();}";
    modules["uses"] = "import math;import system;import coroutine;import jobs;"
        "public int Two(JobPool pool){return system.intOr(\"1\",0)+int(math.sqrt(4.0))-1;}";
    ExpectInt(modules, "import util;import uses;export int Probe(){return util.All()+uses.Two(null);}",
        3959, "own names before a module that imports the built-in modules", debug);
    ExpectInt(modules, "import uses;import util;export int Probe(){return util.All()+uses.Two(null);}",
        3959, "own names after a module that imports the built-in modules", debug);
    ExpectInt(modules, "import math;import util;export int Probe(){return util.All()+int(math.sqrt(4.0));}",
        3959, "own names beside an entry file that imports the built-in module", debug);
    // 가져오지 않아도 쓰는 타입 표기 coroutine<...> 은 그대로 둔다.
    modules["handle"] = "public bool Empty(coroutine<fn(int)->void> c){return c==null;}";
    ExpectInt(modules, "import handle;export int Probe(){return handle.Empty(null)?1:0;}",
        1, "coroutine type notation in a module that does not import coroutine", debug);
    modules["handle"] += "public int Read(){int coroutine=5;if(coroutine<9 && Empty(null))return coroutine;return 0;}";
    ExpectInt(modules, "import uses;import handle;export int Probe(){return handle.Read();}",
        5, "coroutine type and a local named coroutine in the same module", debug);
    // 필드 이름과 멤버 이름은 바꾸지 않는다.
    modules["fields"] = "import math;import jobs;public struct S{int math;int JobPool;};"
        "public int Read(){S s=S(3,4);return s.math+s.JobPool+int(math.sqrt(4.0));}";
    ExpectInt(modules, "import fields;export int Probe(){fields.S s=fields.S(1,2);return fields.Read()*10+s.math+s.JobPool;}",
        93, "field names spelled like built-in names", debug);
    // 진입 파일 하나뿐이면 가져오지 않은 내장 모듈의 이름을 값의 이름으로 쓴다.
    ExpectInt(modules, "struct P{int x;};P math=P(1);export int Probe(){math.x=9;return math.x;}",
        9, "entry variable named math with a field access", debug);

    // 진입 파일의 이름은 접두사를 받지 않는다. 다른 모듈이 가져온 내장 모듈의 이름과 겹치면 여기서 알린다.
    modules["a"] = "import math;import system;import coroutine;import jobs;public int Read(){return 1;}";
    Reject(modules, "import a;int math=3;", "math names a built-in module imported by another module", "entry variable named math");
    Reject(modules, "import a;struct P{int x;};int F(){P system=P(1);return system.x;}",
        "system names a built-in module imported by another module", "entry local named system");
    Reject(modules, "import a;int coroutine=5;", "coroutine names a built-in module imported by another module",
        "entry variable named coroutine");
    Reject(modules, "import a;struct JobPool{int n;};", "JobPool names a type of the built-in module jobs imported by another module",
        "entry structure named JobPool");
    Reject(modules, "import a;enum JobResult{None};", "JobResult names a type of the built-in module jobs imported by another module",
        "entry enum named JobResult");
    // 가져오기를 빠뜨린 호출은 다른 모듈이 가져왔어도, 같은 이름의 값이 없으면 오류다.
    modules["b"] = "public float Root(){return math.sqrt(4.0);}";
    Reject(modules, "import a;import b;", "math must be imported before use", "a missing import is not covered by another module");
    modules["b"] = "public int Text(){return system.intOr(\"1\",0);}";
    Reject(modules, "import a;import b;", "system must be imported before use", "a missing system import is not covered by another module");
    // 모듈이 선언하는 타입은 가져온 파일에서만 타입이다.
    Reject(modules, "import a;bool Empty(JobPool pool){return pool==null;}",
        "jobs must be imported before use of JobPool", "entry parameter needs its own jobs import");
    Reject(modules, "import a;list<JobResult> results=[];",
        "jobs must be imported before use of JobResult", "entry element type needs its own jobs import");
    ExpectInt(modules, "import a;import jobs;export int Probe(){JobPool pool=null;return pool==null?a.Read():0;}",
        1, "explicit jobs import in the entry file", debug);
    ExpectInt(modules, "import a;import cfg;export int Probe(){cfg.JobResult r=cfg.JobResult(2);return r.v+cfg.JobPool();}",
        10, "qualified module members do not require a jobs import", debug);
    modules["b"] = "public bool Empty(JobPool pool){return pool==null;}";
    {
        NeoCore::CompileOptions options;
        options.moduleLoader = Loader(modules);
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile("import a;import b;", error, "entry.nc", debug, options);
        Check(!program && error.sourceName == "b.nc" && error.message.find("__ncmodule_") == std::string::npos,
            "JobPool is not a type in a module that does not import jobs: " + error.sourceName + ": " + error.message);
    }
    // 구조체 이름 coroutine 은 모듈에서도 거부한다.
    modules["b"] = "public struct coroutine{int value;};public int Read(){coroutine c=coroutine(1);return c.value;}";
    {
        NeoCore::CompileOptions options;
        options.moduleLoader = Loader(modules);
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile("import b;", error, "entry.nc", debug, options);
        Check(!program && error.message.find("'coroutine' is reserved and cannot be used as a struct name") != std::string::npos,
            "a structure named coroutine is rejected in a module: " + error.message);
    }
    Reject(modules, "import cfg as math;", "module alias conflicts with a built-in or host name", "module alias named math");
}

void CheckEnumModules(bool debug)
{
    // 같은 타입은 두 별칭 사이에서도 공유한다. 항목과 상수의 철자가 같아도 상수 쪽만 모듈 접두사를 받는다.
    Sources modules;
    modules["base"] = "public const int START=10;";
    modules["fleet"] = "import base as b;const int Moving=2;enum Hidden{None};"
        "public enum State{Idle,Moving=b.START+Moving,Returning,};"
        "public State current=State.Idle;public void Change(State s){current=s;}";
    modules["control"] = "import fleet as ship;public ship.State Next(ship.State s){"
        "switch(s){case ship.State.Moving:return ship.State.Returning;default:return ship.State.Idle;}}";
    ExpectInt(modules, "import fleet as a;import fleet as b;import control;"
        "export int Probe(){list<a.State> states=[b.State.Moving];a.Change(control.Next(states[0]));"
        "if(b.current!=a.State.Returning)return -1;return int(a.current)+int(b.State(999));}",
        1012, "public enum has one identity through aliases, signatures and a transitive import", debug);
    Reject(modules, "import fleet;fleet.Hidden x;", "not public: Hidden", "private enum type name");
    Reject(modules, "import fleet;int x=int(fleet.Hidden.None);", "not public: Hidden", "private enum member");
    Reject(modules, "import fleet as enum;", "reserved", "enum keyword is not a module alias");

    // 서로 다른 모듈의 이름과 정숫값이 같아도 타입은 다르고 오류에는 원래 모듈 이름이 나온다.
    modules["other"] = "public enum State{Idle,Moving=12};";
    NeoCore::CompileOptions options;
    options.moduleLoader = Loader(modules);
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile("import fleet;import other;other.State bad=fleet.State.Moving;",
        error, "entry.nc", debug, options);
    Check(!program && error.sourceName == "entry.nc" && error.message.find("fleet.State") != std::string::npos &&
        error.message.find("other.State") != std::string::npos && error.message.find("__ncmodule_") == std::string::npos,
        "separate enum types use module names in diagnostics: " + error.message);
    modules["leak"] = "enum PrivateMode{Off,On};\npublic int Read(list<PrivateMode> modes){return modes.len();}";
    program = NeoCore::Program::Compile("import leak;", error, "entry.nc", debug, options);
    Check(!program && error.sourceName == "leak.nc" && error.line == 2 && error.message.find("private enum") != std::string::npos,
        "private enum in a public parameter is rejected in its declaring module: " + error.message);
}

void CheckImportedDiagnostics()
{
    const struct Case { const char* source; int line, column; const char* message; } cases[] = {
        {"int count=1;\nint count=2;", 2, 5, "duplicate variable 'count'"},
        {"int F(){int total=1;\nint total=2;return 0;}", 2, 5, "duplicate variable 'total'"},
        {"int Step(){return 1;}\nint Step(){return 2;}", 2, 5, "duplicate function 'Step'"},
        {"int start = ReadLater();\nint later=1;\nint ReadLater(){return later;}", 1, 13,
            "function 'ReadLater' can access a global before its initializer completes"}
    };
    Sources modules;
    NeoCore::CompileOptions options;
    options.moduleLoader = Loader(modules);
    for (const auto& test : cases)
    {
        modules["bad"] = test.source;
        NeoCore::Error error;
        const auto program = NeoCore::Program::Compile("import bad as lib;", error, "root.nc", false, options);
        Check(!program && error.sourceName == "bad.nc" && error.line == test.line && error.column == test.column &&
            error.message == test.message && !error.diagnostics.empty() && error.diagnostics.front().message == test.message,
            "imported declaration diagnostic: " + error.message);
    }
    NeoCore::Error error;
    modules["bad"] = "public string? label=null;";
    auto invalid = NeoCore::Program::Compile("import bad;print(bad.label);", error, "root.nc", false, options);
    Check(!invalid && error.sourceName == "bad.nc" && error.message.find("remove '?'") != std::string::npos,
        "an invalid public type is diagnosed in its module: " + error.message);
}

void CheckRejections()
{
    Sources modules;
    modules["a"] = "int hidden=1;export int HostOnly(){return 2;}public int Read(){return hidden;}";
    Reject(modules, "import a;int value=a.hidden;", "not public", "private variable inaccessible");
    Reject(modules, "import a;int value=a.HostOnly();", "not public", "export is not public");
    Reject(modules, "import a;int value=a.Absent();", "no member", "missing member");
    modules["branch"] = "if(true) int local=3;else print(2);";
    Reject(modules, "import branch;print(branch.local);", "module has no member: local", "branch local is not a member");
    Reject(modules, "import branch;branch.print(1);", "module has no member: print", "else call is not a member");
    modules["branch"] = "int Pick(int n){return n;}bool ready=true;int first=ready ? Pick(1) : 0;";
    Reject(modules, "import branch;branch.Pick(2);", "module member is not public: Pick",
        "a private function stays private after a conditional");
    Reject(modules, "import absent;", "missing module", "loader failure");
    Reject(modules, "int value=a.Read();import a;", "before use", "module alias declaration order");
    Reject(modules, "import a;int F(int a){return a;}", "cannot be hidden", "module aliases cannot be shadowed");
    Reject(modules, "import math as m;", "built-in module aliases", "builtin alias unsupported explicitly");
    Reject(modules, "import a as return;", "reserved", "reserved words cannot become aliases");
    Reject(modules, "import a as system;", "conflicts", "module aliases cannot replace builtin modules");
    Reject(modules, "import a as Vector3;", "conflicts", "module aliases cannot replace builtin types");
    NeoCore::CompileOptions options;
    options.moduleLoader = Loader(modules);
    for (const std::string name : {"badName", "Missing"})
    {
        modules["bad"] = name == "Missing" ? "public int Read(int value=Missing){return value;}"
            : "public int Read(){return badName;}";
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile("import bad;", error, "root.nc", false, options);
        const std::string expected = "unknown variable '" + name + "'";
        Check(!program && error.sourceName == "bad.nc" && error.message == expected &&
            !error.diagnostics.empty() && error.diagnostics[0].message == expected,
            "module diagnostics use source spelling: " + error.message);
    }
    modules["a"] = "import a;public int Read(){return 1;}";
    Reject(modules, "import a;", "cyclic", "self import");
    modules["a"] = "import b;public int Read(){return 1;}";
    modules["b"] = "import a;public int Read(){return 2;}";
    Reject(modules, "import a;", "cyclic", "indirect cycle");
    modules["a"] = "public int Read(){return int(math.cos(0));}";
    Reject(modules, "import math;import a;", "must be imported", "builtin imports do not leak between modules");
    Reject(modules, "export int Probe(){return jobs.open(\"w\",1).workers();}", "must be imported", "jobs module requires its import");
    modules["a"] = "import jobs;public int Read(){return 1;}";
    Reject(modules, "import a;list<int> jobs=[];", "built-in module imported by another module", "entry global cannot hide an imported jobs module");
    Reject(modules, "import a;int F(){list<int> jobs=[];return jobs.len();}", "built-in module imported by another module",
        "entry local cannot hide an imported jobs module");
    modules["a"] = "export const int value=1;";
    Reject(modules, "import a;", "export const", "export stripping cannot accept invalid const declaration");
    Reject(modules, "if(true) import a;", "file scope", "unbraced conditional import is rejected");
    modules["a"] = "public int Read(){return 1;";
    Reject(modules, "import a;}", "delimiter", "module delimiters cannot close in importer");
    modules["a"] = "public int value=1";
    Reject(modules, "import a;+2;", "incomplete statement", "module expressions cannot continue in importer");
    modules["a"] = "if(true) export int hidden=1;public int Read(){return 1;}";
    Reject(modules, "import a;", "file scope", "export removal cannot accept a nested declaration");

    NeoCore::ModuleBundle bundle;
    NeoCore::Error error;
    Check(!NeoCore::BundleModules("import a;", "root.nc", NeoCore::ModuleLoader(), bundle, error), "loader must be explicit");
    Check(error.message.find("ModuleLoader") != std::string::npos, "missing loader diagnostic");
    Check(NeoCore::BundleModules("import coroutine;coroutine<fn(int)->void> task;", "root.nc", NeoCore::ModuleLoader(), bundle, error),
        "builtin coroutine type is not an alias value");

    modules["isolated"] = "public int Read(){return rootValue;}";
    Check(NeoCore::BundleModules("int rootValue=99;import isolated;export int Probe(){return isolated.Read();}",
        "root.nc", Loader(modules), bundle, error), "undeclared module name bundle");
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(bundle.source, error, "bundle.nc");
    Check(!program, "undeclared module name cannot capture root globals");
    bundle.Translate(error);
    Check(error.sourceName == "isolated.nc" && error.line == 1, "isolated module error source location");
    Sources shapes;
    shapes["shape"] = "public struct Target{int id;};struct Hidden{int v;};public Hidden MakeHidden(){return Hidden(1);}";
    Reject(shapes, "import shape;shape.Hidden h=shape.MakeHidden();", "module member is not public: Hidden", "private struct type name");
    Reject(shapes, "import shape;list<shape.Hidden> items=[];", "module member is not public: Hidden", "private struct type in a generic argument");
}

void CheckModuleTypeDiagnostics()
{
    NeoCore::CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string& importer, NeoCore::ModuleSource& out, NeoCore::Error&) {
        if (name == "state")
        {
            out.sourceName = importer.substr(0, importer.rfind('/') + 1) + "state.nc";
            out.source = "public struct Item{int code;};";
        }
        else if (name == "left" || name == "right")
        {
            out.sourceName = name == "left" ? "/a/wrapper.nc" : "/b/wrapper.nc";
            out.source = "import state;public state.Item Make(){return state.Item(1);}public int Read(state.Item i){return i.code;}";
        }
        else return false;
        return true;
    };
    for (bool debug : {false, true})
    {
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile("import left;import right;right.Read(left.Make());", error, "entry.nc", debug, options);
        Check(!program && error.message == "cannot convert '/a/state.nc.Item' to '/b/state.nc.Item'",
            "distinct same-name source types in conversion error: " + error.message);
        program = NeoCore::Program::Compile("import left as x;import left as y;export int Same(){return y.Read(x.Make());}",
            error, "entry.nc", debug, options);
        Check(program && program->Call("Same").value.asInt() == 1, "two aliases of one source share the type");
    }
}

void CheckLargeModuleGraphs()
{
    Sources modules;
    NeoCore::CompileOptions options;
    options.moduleLoader = Loader(modules);
    NeoCore::Error error;
    const int width = 1200;
    std::string root = "int total=0;\n";
    for (int i = 0; i < width; ++i)
    {
        const std::string id = std::to_string(i);
        modules["part" + id] = "public int value=" + id + ";";
        root += "import part" + id + " as p" + id + "; total+=p" + id + ".value;\n";
    }
    root += "export int Probe(){return total;}";
    auto program = NeoCore::Program::Compile(root, error, "wide.nc", false, options);
    Check(program != nullptr, "wide graph compiles without debug information: " + error.message);
    if (program)
    {
        const auto result = program->Call("Probe");
        Check(result.ok() && result.value.asInt() == width * (width - 1) / 2, "all wide graph aliases resolve");
    }

    modules["shared"] = "public struct Item{int id;};";
    const std::string last = std::to_string(width - 1);
    modules["part" + last] += "import shared as types;public types.Item Get(){return types.Item(1);}";
    root += "import shared as first;import shared as second;";
    NeoCore::ModuleBundle bundle;
    NeoCore::ModuleEnumHints hints;
    hints.sourceName = "wide.nc";
    const bool bundled = NeoCore::BundleModules(root, hints.sourceName, options.moduleLoader, bundle, error,
        {}, nullptr, 100, nullptr, {}, &hints);
    Check(bundled && hints.globals.size() == width && hints.functionResults["p" + last + ".Get"] == "first.Item",
        "editor resolves the first visible alias of a shared type: " + error.message);
}

void CheckModuleCountLimit()
{
    // 모든 파일이 디버그 줄 표에 나타나도록 실행 코드가 없는 모듈에도 주석 한 줄을 둔다.
    NeoCore::CompileOptions options;
    options.moduleLoader = [](const std::string& name, const std::string&, NeoCore::ModuleSource& file, NeoCore::Error&) {
        file.sourceName = name + ".nc";
        file.source = name == "part65535" ? "public int Crash(int n){\nreturn 1/n;\n}" : "// module\n";
        return true;
    };
    std::string root;
    for (int i = 1; i <= 65535; ++i)
    {
        root += "import part" + std::to_string(i) + ";";
        if (i % 32 == 0) root += '\n';
    }
    root += "\nimport part65535 as last;\nexport int Probe(){return last.Crash(0);}\n";
    NeoCore::Error error;
    std::vector<std::uint8_t> image;
    const bool compiled = NeoCore::Program::CompileImage(root, image, error, "root.nc", true, options);
    Check(compiled, "65536 distinct files including entry and a repeated import: " + error.message);
    if (compiled)
    {
        auto runtime = NeoCore::Runtime::Create(error);
        auto program = runtime ? runtime->LoadImage(image, error) : nullptr;
        Check(program != nullptr, "load image with all 16-bit file IDs: " + error.message);
        if (program)
        {
            std::vector<std::string> files;
            Check(runtime->GetDebugger()->GetSourceFiles(*program, files) && files.size() == 65536 &&
                files.front() == "root.nc" && files.back() == "part65535.nc", "debugger lists all 65536 files once");
            const auto result = program->Call("Probe");
            Check(!result.ok() && result.error.sourceName == "part65535.nc" && result.error.line == 2,
                "last debug file ID survives image reload: " + result.error.message);
        }
    }

    NeoCore::ModuleBundle bundle;
    const int extraLine = 1 + static_cast<int>(std::count(root.begin(), root.end(), '\n'));
    const bool bundled = NeoCore::BundleModules(root + "  import extra;", "root.nc", options.moduleLoader, bundle, error);
    Check(!bundled && error.message.find("module count exceeds compiler limit") != std::string::npos &&
        error.sourceName == "root.nc" && error.line == extraLine && error.column == 3 &&
        bundle.source.empty() && bundle.lines.empty(),
        "65537th distinct file fails at the excess import: " + error.message);
}

void CheckImportCache()
{
    Sources modules;
    modules["left"] = "import shared;public int Read(){return shared.n;}";
    modules["right"] = modules["left"];
    modules["shared"] = "public int n=1;";
    const std::string source = "import left;import right;export int Probe(){return left.Read()+right.Read();}";
    int reads = 0;
    NeoCore::CompileOptions options;
    options.moduleLoader = [&](const std::string& name, const std::string& importer, NeoCore::ModuleSource& out, NeoCore::Error& error)
    {
        if (name == "shared") ++reads;
        return Loader(modules)(name, importer, out, error);
    };
    NeoCore::Error error;
    for (int pass = 0; pass < 3; ++pass)
    {
        if (pass == 1) options.moduleCacheKey = [](const std::string& name, const std::string&) { return name; };
        if (pass == 2) modules["shared"] = "public int n=2;";
        reads = 0;
        auto program = NeoCore::Program::Compile(source, error, "root.nc", false, options);
        Check(program != nullptr, "diamond compile: " + error.message);
        if (program)
        {
            const auto result = program->Call("Probe");
            Check(result.ok() && result.value.asInt() == (pass == 2 ? 4 : 2), "diamond import uses current source");
        }
        Check(reads == (pass == 0 ? 2 : 1), "shared module reads per compilation");
    }
    modules["shared"] = "import left;public int n=1;";
    Check(!NeoCore::Program::Compile(source, error, "root.nc", false, options) &&
        error.message.find("cyclic") != std::string::npos && error.sourceName == "shared.nc", "cached back edge reports cycle at importer");

    options.moduleCacheKey = [](const std::string& name, const std::string& importer) { return importer + "/" + name; };
    options.moduleLoader = [&](const std::string& name, const std::string& importer, NeoCore::ModuleSource& out, NeoCore::Error& error)
    {
        if (name != "shared") return Loader(modules)(name, importer, out, error);
        out.sourceName = importer + "/shared.nc";
        out.source = importer == "left.nc" ? "public int n=7;" : "public int n=11;";
        return true;
    };
    auto program = NeoCore::Program::Compile(source, error, "root.nc", false, options);
    Check(program != nullptr, "importer-specific compile: " + error.message);
    if (program)
    {
        const auto result = program->Call("Probe");
        Check(result.ok() && result.value.asInt() == 18, "importer-specific resolutions stay distinct");
    }
}

void CheckNewlines()
{
    const char* endings[] = {"\r", "\n", "\r\n"};
    for (const std::string newline : endings)
    {
        const std::string root = "// heading" + newline + "import worker;" + newline +
            "export string Probe(){return worker.Read();}";
        Sources modules;
        modules["worker"] = "/* one" + newline + "two */" + newline + "// ignored" + newline +
            "public string Read(){return \"a\\r\\nb\";}" + newline;
        NeoCore::CompileOptions options;
        options.moduleLoader = Loader(modules);
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile(root, error, "root.nc", true, options);
        Check(bool(program), "comments end in in-memory entry and imported module: " + error.message);
        if (program)
        {
            const auto result = program->Call("Probe");
            Check(result.ok() && result.value.asString() == "a\r\nb", "escaped string preserves CR and LF");
        }

        modules["worker"] = "// heading" + newline + "public int Read(){" + newline + "    return \"bad\";" + newline + "}";
        program = NeoCore::Program::Compile(root, error, "root.nc", false, options);
        Check(!program && error.sourceName == "worker.nc" && error.line == 3 && error.column == 12,
            "typed diagnostic retains module, line and byte column: " + error.message);

        modules["worker"] = "// heading" + newline + "public string Read(){return \"a" + newline + "b\";}";
        program = NeoCore::Program::Compile(root, error, "root.nc", true, options);
        Check(!program && error.sourceName == "worker.nc" && error.line == 2 && error.column == 29 &&
            error.message.find("raw newline") != std::string::npos, "raw newline in a string is rejected at opening quote");
    }

    const std::string mixed = "// one\r\n\r/* three\nfour */\rexport int Probe(){return missing;}";
    NeoCore::StaticCompileResult checked;
    Check(!NeoCore::CompileStaticSource(mixed, checked) && checked.errorLine == 5 && checked.errorColumn == 27,
        "direct frontend reports mixed newline error at the original location");
    std::vector<NeoCore::StaticDeclaration> declarations;
    NeoCore::CollectStaticDeclarations(mixed, declarations);
    Check(declarations.size() == 1 && declarations[0].offset == mixed.find("Probe"),
        "tooling declaration offset is an original byte offset after mixed line endings");
}

void CheckLocations()
{
    Sources modules;
    modules["bad"] = "// heading\npublic int Bad(){\n    return \"wrong\";\n}\n";
    NeoCore::ModuleBundle bundle;
    NeoCore::Error error;
    Check(NeoCore::BundleModules("int before=1;\nimport bad;\nexport int Probe(){return bad.Bad();}", "root.nc", Loader(modules), bundle, error),
        "invalid typed module reaches checker");
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(bundle.source, error, "bundle.nc", true);
    Check(!program, "module return type is checked");
    bundle.Translate(error);
    Check(error.sourceName == "bad.nc" && error.line == 3 && error.column == 12,
        "type error original file line and column: " + error.sourceName + ":" + std::to_string(error.line) + ":" + std::to_string(error.column));

    modules["bad"] = "public int Crash(){\n    int zero=0;\n    return 1/zero;\n}\n";
    Check(NeoCore::BundleModules("import bad;\nexport int Probe(){return bad.Crash();}", "root.nc", Loader(modules), bundle, error), "runtime error bundle");
    program = NeoCore::Program::Compile(bundle.source, error, "bundle.nc", true);
    Check(program != nullptr, "runtime error typed compile");
    if (program)
    {
        NeoCore::Result result = program->Call("Probe");
        Check(!result.ok(), "module runtime division error");
        bundle.Translate(result.error);
        Check(result.error.sourceName == "bad.nc" && result.error.line == 3, "runtime error original module line");
    }

    const std::string key = "note : IP(7), Line(3)\nScript Call Stack:\nend";
    const std::string reason = "map key not found: " + key;
    modules["data"] = "public int Read(string key){\nmap<string,int> values={};\nreturn values[key];\n}";
    NeoCore::CompileOptions options;
    options.moduleLoader = Loader(modules);
    program = NeoCore::Program::Compile("import data;\nexport int Probe(string key){return data.Read(key);}",
        error, "root.nc", true, options);
    Check(bool(program), "compile imported map lookup: " + error.message);
    if (program)
    {
        const auto result = program->Call("Probe", {NeoCore::Scalar::String(key)});
        Check(!result.ok() && result.error.sourceName == "data.nc" && result.error.line == 3 &&
            !result.error.stackTrace.empty() && result.error.stackTrace.front().line == 3,
            "map lookup points to the imported source line");
        Check(result.error.message.find(reason + " : IP(") == 0 &&
            result.error.message.find(", Line(3)\nCall stack (innermost first):", reason.size()) != std::string::npos,
            "map key is preserved and the VM header is mapped once: " + result.error.message);
    }

    NeoCore::ModuleBundle rawBundle;
    rawBundle.lines.resize(3);
    rawBundle.lines[2].line = 17;
    NeoCore::Error raw;
    raw.line = 3;
    raw.message = reason + " : IP(5), Line(3)\nScript Call Stack:\n  #0 Read : IP(5), File(0), Line(3), SP(0)";
    rawBundle.Translate(raw);
    Check(raw.line == 17 && raw.message == reason + " : IP(5), Line(17)\nScript Call Stack:\n  #0 Read : IP(5), File(0), Line(17), SP(0)",
        "raw VM trace maps the header and frame and preserves the reason");

    modules["external"] = "public int Read(){return hostValue;}";
    std::vector<std::string> externalNames(1, "hostValue");
    Check(NeoCore::BundleModules("import external;", "root.nc", Loader(modules), bundle, error, externalNames), "explicit external names accepted");
    Check(bundle.source.find("return hostValue;") != std::string::npos, "host identifier remains unchanged");
    Check(!NeoCore::BundleModules("import external as hostValue;", "root.nc", Loader(modules), bundle, error, externalNames),
        "module alias cannot hide a host global");
}

}

static void CheckNativeModuleNames()
{
    NeoCore::HostSchema schema;
    const NeoCore::TypeId globalType = schema.AddObject("GlobalOnly");
    const NeoCore::TypeId argumentType = schema.AddObject("ArgumentOnly");
    const NeoCore::TypeId returnType = schema.AddObject("ReturnOnly");
    schema.AddObject("UnusedNative");
    const NeoCore::TypeId ownerType = schema.AddObject("ServiceOnly");
    const NeoCore::HostBindingId method = schema.AddMethod(ownerType, "Make", returnType, {argumentType});
    Check(method != NeoCore::InvalidHostBinding && schema.AddGlobal("hostGlobal", globalType), "native module schema");
    int nativeObject = 1;
    NeoCore::HostBindings bindings(schema, [](void* context, NeoCore::TypeId, NeoCore::ObjectHandle object) -> void* {
        return object.value == 1 ? context : nullptr;
    }, &nativeObject);
    Check(bindings.Bind(method, [](NeoCore::HostCall& call) {
        call.ReturnObject(NeoCore::ObjectHandle(1));
        return true;
    }) && bindings.BindGlobal("hostGlobal", NeoCore::ObjectHandle(1)), "native module bindings");
    Sources sources;
    sources["native"] = "public int Read(){GlobalOnly copy=hostGlobal;ArgumentOnly argument=null;"
        "ReturnOnly result=null;UnusedNative unused=null;"
        "if(!(copy is GlobalOnly)||(copy as GlobalOnly)!=hostGlobal)return -1;"
        "if(copy==hostGlobal&&argument==null&&result==null&&unused==null)return 1;return 0;}";
    NeoCore::CompileOptions options;
    options.moduleLoader = Loader(sources);
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(
        "import native;export int Probe(){return native.Read();}", bindings, error, "root.nc", true, options);
    Check(program != nullptr, "Program::Compile preserves native names without members: " + error.message);
    if (program)
    {
        const NeoCore::Result result = program->Call("Probe");
        Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == 1,
            "module native global argument return and unused types");
    }
}

void CheckConsoleAccess(bool debug)
{
    Sources sources;
    sources["private"] = "int hidden=3;const int LIMIT=4;struct Hidden{int value;};"
        "int Read(){return hidden;}public int PublicRead(){return hidden;}";
    NeoCore::CompileOptions options;
    options.moduleLoader = Loader(sources);
    NeoCore::Error error;
    const char* entry = "import private as p;export int Probe(){p.Hidden h=p.Hidden(p.LIMIT);p.hidden+=1;return p.Read()+h.value;}";
    auto allowed = NeoCore::ConsoleCompileAccess::Compile(entry, nullptr, error, "entry.nc", debug, options, "entry.nc");
    Check(bool(allowed), "console internal entry accepts private symbols: " + error.message);
    if (allowed)
    {
        const auto result = allowed->Call("Probe");
        Check(result.ok() && result.value.asInt() == 8, "console entry private state and type identity");
    }
    for (const std::string& name : {std::string("entry.nc"), std::string()})
    {
        auto regular = NeoCore::Program::Compile(entry, error, name, debug, options);
        Check(!regular && error.message.find("not public") != std::string::npos,
            "Program::Compile retains normal visibility after a console compile");
        auto runtime = NeoCore::Runtime::Create(error);
        Check(bool(runtime), "normal embedding runtime");
        if (!runtime) continue;
        regular = runtime->Compile(entry, error, name, debug, options);
        Check(!regular && error.message.find("not public") != std::string::npos,
            "Runtime::Compile cannot enable console private access");
        regular = runtime->Compile("import private;export int Probe(){return private.PublicRead();}", error, name, debug, options);
        Check(bool(regular), "public access remains valid after private access rejection");
    }
    sources["intruder"] = "import private;public int Leak(){return private.hidden;}";
    allowed = NeoCore::ConsoleCompileAccess::Compile("import intruder;print(intruder.Leak());", nullptr,
        error, "entry.nc", debug, options, "entry.nc");
    Check(!allowed && error.sourceName == "intruder.nc" && error.message.find("not public") != std::string::npos,
        "console entry does not grant imported modules private access");
    allowed = NeoCore::ConsoleCompileAccess::Compile("print(1);", nullptr, error, "entry.nc", debug, options, "");
    Check(!allowed && error.message.find("requires an entry source name") != std::string::npos,
        "console exception requires an explicit entry identity");
}

int main()
{
    CheckExecution(false);
    CheckExecution(true);
    CheckEnumModules(false);
    CheckEnumModules(true);
    CheckBuiltinNames(false);
    CheckBuiltinNames(true);
    CheckImportedDiagnostics();
    CheckRejections();
    CheckModuleTypeDiagnostics();
    CheckLargeModuleGraphs();
    CheckModuleCountLimit();
    CheckImportCache();
    CheckNewlines();
    CheckLocations();
    CheckNativeModuleNames();
    CheckConsoleAccess(false);
    CheckConsoleAccess(true);
    std::printf("NeoCore module regression: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
