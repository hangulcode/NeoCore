#include "NeoCore.h"
#include "NeoCoreImage.h"
#include "NeoVMProgram.h"
#include "Jit/NeoC1.h"
#include "Jit/NeoJitCodeCache.h"
#include <chrono>
#include <cmath>
#include <thread>
#include <cstdio>
#include <limits>
#include <stdexcept>

namespace {
using namespace NeoCore;
using Args = std::vector<Scalar>;
int checks = 0;

void Check(bool ok, const std::string& text)
{
    ++checks;
    if (!ok) throw std::runtime_error(text);
}

const char source[] = R"nc(
array<float> heights = array<float>(8);
export int Sum(int n) { int s=0; for (int i in 0,n) { s+=i; } return s; }
export int Choose(int n, string key) {
    int x=(n+2)*3;
    switch (n) {
        case 0, 2: x+=7; break;
        case 1: x-=3; break;
        default: x*=4;
    }
    switch (key) {
        case "a": return x;
        case "b": return x*2;
        default: return x+7;
    }
}
export int Count(int n) { int s=0; while(n>0){ if(n%2==0){ s+=n; } n-=1; } return s; }
export int Branch(int a,int b) { if(a>0) return a*b+1; return b-a; }
export int Bits(int a,int b) { return ((a >> b) ^ (a << b)) | (a & b); }
export int Quot(int a,int b) { return a/b; }
export int Rem(int a,int b) { return a%b; }
export float F(float a,float b) { float v=-a; while(v<b) { v+=1.25; } return (v-2.0)*3.0/2.0; }
export float RealChain(float a,float b) {
    float t = -(a*b+1.25)/b;
    t += a*0.5;
    return (t-b)*0.25;
}
export float LongChain(int n,float x) {
    heights[n]=x;
    return ((((heights[n]*1.5+0.25)*x-0.5)*2.0+1.25)*x-0.25)*0.5+x;
}
export float Mixed(int n,float x) {
    float sum=0.0;
    for(int i in 0,n) {
        int j=(i*3+1)&7;
        float y=(x*0.5+1.0)*0.25;
        if(j<4) y+=x*0.125;
        heights[j]=y;
        sum+=heights[j];
    }
    return sum;
}
export float Widen(int x, float y) { return x+y; }
export int Narrow(float x) { return int(x); }
export bool Compare(float a,float b) { return !(a<b); }
export bool Equal(float a,float b) { return a==b; }
export bool Greater(float a,float b) { return a>=b; }
export bool Test(int a,int b) { return a!=b; }
export int Outer(int n) { return Sum(n)+1; }
export string Text(string s) { return s .. "!"; }
array<int> cells = array<int>(32768);
export int Fill(int n) {
    int s=0;
    for(int i in 0,n) { cells[i]=(i*31+17)&255; s+=cells[i]; }
    return s;
}
export int Local(int n) {
    array<int> a=array<int>(n);
    for(int i in 0,n) a[i]=i*3;
    return a[n-1];
}
export float Heights(int n) { heights[n]=n*0.25; return heights[n]; }
export int ReadCell(int n) { return cells[n]; }
export int WriteCell(int n) { cells[n]=234; return n; }
int Twice(int n) { return n*2; }
export int Calls(int n) { int s=0; for(int i in 0,n) s+=Twice(i); return s; }
int PlusThree(int n) { return n*2+3; }
export int Nested(int n) { int s=0; for(int i in 0,n) s+=PlusThree(i); return s; }
export int Recursive(int n) { if(n<2) return n; return Recursive(n-1)+Recursive(n-2); }
export int ListSum(int n) {
    list<int> a=[]; a.resize(n);
    for(int i in 0,n) a[i]=i*3+1;
    int sum=0;
    for(int i in 0,n) sum+=a[i];
    return sum;
}
export float ListMotion(int n, float v) {
    list<float> a=[]; a.resize(n);
    float total=0.0;
    for(int i in 0,n) {
        a[i]=v*0.25+1.0;
        float x=a[i];
        if(x<0.0 || x>64.0) a[i]=-x;
        total+=a[i];
    }
    return total;
}
list<int> items=[10,20,30];
export int ReadList(int n) { return items[n]; }
export int WriteList(int n) { items[n]=42; return items[n]; }
export float ConvertLoop(int n, float x) {
    float total=0.0;
    for(int j in 0,n) {
        int a=(j+int(x))&15;
        float b=a*0.25;
        total+=b*2.0-b*0.125;
    }
    return total;
}
export int MapSum(int n) {
    map<string,int> m={};
    m["left"]=n;
    m["right"]=3;
    int sum=0;
    for(int j in 0,n) { sum+=m["left"]; sum+=m["right"]; }
    return sum;
}
export float RealMap(int n) {
    map<string,float> m={};
    m["k"]=0.125;
    float sum=0.0;
    for(int j in 0,n) { sum+=m["k"]; m["k"]=sum+0.125; }
    return sum;
}
export int LookupFlags(int id, string key) {
    map<int,int> amounts={1:0};
    map<string,string> names={"left":"right"};
    int amount=7;
    string name="old";
    int flags=0;
    if(amounts.contains(id)) flags+=1;
    if(amounts.try_get(id,out amount)) flags+=2;
    if(names.contains(key)) flags+=4;
    names.try_get(key,out name);
    return flags*100+amount*10+(name=="right"?1:0);
}
map<string,int> lookup={};
export int Missing(int n) { return lookup["missing"]+n; }
export int Length(string x) { return x.len(); }
export int Descend(int n) { if(n<3) return n; return Descend(n-1)+1; }
struct UnitRow {int value; float weight; bool active;};
list<UnitRow> units=[UnitRow(1,2.5,true),UnitRow(2,0.25,false)];
int ReadScore(UnitRow a,int b) { return a.value*100+b; }
int MutateRow(list<UnitRow> alias) { alias[0].value=90; return 1; }
export int RowSnapshots() {
    UnitRow saved=units[0];
    int result=MutateRow(units)+saved.value;
    if(units[0].value!=90) return -1;
    units[0].value=1;
    foreach(UnitRow u in units) {
        MutateRow(units);
        result+=u.value;
    }
    for(int j in 0,64) {
        UnitRow local=units[j&1];
        result+=local.value;
    }
    units[0].value=1;
    return result;
}
export int ArgumentSnapshots() {
    UnitRow a=UnitRow(10,0,true);
    int result=ReadScore(a,a.value=7);
    if(a.value!=7) return -1;
    for(int j in 0,64) result+=ReadScore(a,j);
    return result;
}
export int IndirectScore() {
    UnitRow a=UnitRow(10,0,true);
    fn(UnitRow,int)->int read=ReadScore;
    return read(a,3);
}
UnitRow ReadUnit() { return units[0]; }
UnitRow ForwardUnit() { return ReadUnit(); }
export int ReturnedUnits() {
    fn()->UnitRow read = ReadUnit;
    fn()->UnitRow viaLambda = fn()->UnitRow { return ForwardUnit(); };
    UnitRow a = ForwardUnit();
    UnitRow b = read();
    UnitRow c = viaLambda();
    a.value=10; b.value=20; c.value=30;
    return units[0].value+a.value+b.value+c.value;
}
export void Advance(int n) {
    for(int j in 0,n) {
        int k=j&1;
        units[k].value=j+7;
        units[k].weight+=0.25;
        units[k].active=(k==0);
    }
}
export int RowScore(int k) {
    int score=units[k].value+int(units[k].weight*4.0);
    if(units[k].active) score+=1000;
    return score;
}
export int BadRow(int k) { return units[k].value; }
list<int> BuildList(int n) {
    list<int> result=[];
    for(int j in 0,n) result.append(j*3+1);
    return result;
}
export int LastItem(int n) {
    list<int> values=BuildList(n);
    return values[n-1];
}
Vector2 axis=Vector2(-0.5,2.25);
export float AxisSum(int n) {
    float sum=0.0;
    for(int j in 0,n) sum+=axis.x+axis.y;
    return sum;
}
list<bool> bits=[true,false];
export int FlagLoop(int n) {
    int sum=0;
    for(int j in 0,n) {
        int k=j&1;
        bits[k]=j<3;
        if(bits[k]) sum+=1;
    }
    return sum;
}
export int RangeCount(int n) {
    int sum=0;
    for(int j in 0,n) { if(j<2 || j>5) sum+=1; }
    return sum;
}
float Distance2(float x,float y,float a,float b) {
    float dx=x-a; float dy=y-b; return dx*dx+dy*dy;
}
float Scale(float x,float scale) { float s=scale<=0.0 ? 1.0 : scale; return x/s+0.25; }
export float Geometry(float x,float scale) { return Scale(Distance2(x,4.0,0.0,0.0),scale); }
int Select(int a,int b) { if (a<0) return b-a; return a*b+1; }
export int SelectLoop(int n) {
    int sum=0;
    for(int j in 0,n) sum+=Select(j-1,3);
    return sum;
}
array<bool> mask=array<bool>(17);
list<int> indices=[0,7,8,16,17];
bool Masked(int k) { return k>=0 && mask[indices[k]]; }
export bool LookupFlag(int k) {
    mask[7]=true; mask[16]=true;
    return Masked(k);
}
int Divide(int a,int b) { b-=1; return a/b; }
export int DivideCall(int n) { return Divide(42,n); }
int fallback=5;
list<UnitRow> guards=[UnitRow(51,1.5,true),UnitRow(8,2.25,false)];
int DefaultValue() { return fallback; }
int GuardedRead(int k) {
    if(k<0) return -7;
    if(k>1) return fallback;
    if(!guards[k].active) return -3;
    return guards[k].value;
}
export int ReadWithDefault(int k,int value) {
    fallback=value;
    return DefaultValue()+GuardedRead(k);
}
float Score(int k) {
    int a=guards[k].value;
    float b=guards[k].weight;
    if(a<0) return -1.0;
    if(b<0.0) return 0.0;
    if(guards[k].active) return b*2.0+a;
    return b+1.0;
}
export float RowScoreCall(int k) { int idx=k*2-k; return Score(idx); }
bool FlagAt(int k) { return guards[k].active; }
export bool FlagAtCall(int k) { return FlagAt(k); }
int SetFlag(int k,bool value) { guards[k].active=value; return k; }
export int SetFlagCall(int k,bool value) { return SetFlag(k,value); }
int initial = Sum(11);
)nc";

CompileOptions JitOptions()
{
    CompileOptions options;
    options.enableJit = true;
    return options;
}

void CheckFixedCode(const JitStats& before, const JitStats& after, const std::string& label)
{
    Check(before.compiledFunctions == after.compiledFunctions &&
        before.prepareNanoseconds == after.prepareNanoseconds &&
        before.optimizedFunctions == after.optimizedFunctions &&
        before.codeBytes == after.codeBytes && !after.compileFailures, label);
}

void CheckLoadLimit(const std::vector<std::uint8_t>& bytes, bool fits)
{
    Error err;
    Image::Data image;
    Check(Image::Read(bytes, nullptr, image, err), "read cache limit image");
    using NeoScript::CNeoVMProgram;
    std::string message;
    auto release = [](CNeoVMProgram* p) { p->Release(); };
    std::unique_ptr<CNeoVMProgram, decltype(release)> p(CNeoVMProgram::Create(
        image.bytecode.data(), image.bytecode.size(), &message, &image.checked.types), release);
    Check(p != nullptr, "cache limit program " + message);
    const auto page = Jit::CodeCache(0).PageSize();
    Check(Jit::PrepareProgram(*p, &message, page) == fits, "single-page baseline capacity");
    const auto stats = Jit::ReadStats(*p);
    if (fits)
    {
        Check(stats.compiledFunctions == p->functions.size() && !stats.optimizedFunctions &&
            stats.codeBytes == page && !stats.nativeCalls, "optional code cannot displace baseline");
        Check(Jit::PrepareProgram(*p, &message, page), "reuse prepared program");
    }
    else
    {
        Check(!message.empty() && !p->jitState.load() && !stats.compiledFunctions &&
            !stats.codeBytes && !stats.nativeCalls, "reject incomplete baseline before execution");
    }
}

void CheckDebugPreparation()
{
    Error err;
    auto vm = Runtime::Create(err, JitOptions());
    Check(vm != nullptr, "create JIT runtime for debug rejection");
    const std::string src = "import values as v; export int Value(){return v.Read();}";
    int loads = 0;
    CompileOptions options;
    options.moduleLoader = [&](const std::string& name, const std::string&, ModuleSource& module, Error&) {
        ++loads;
        module.sourceName = name + ".nc";
        module.source = "public int Read(){return 42;}";
        return true;
    };
    Check(!vm->Prepare(src, err, "prepare.nc", true, options) && !loads &&
        err.sourceName == "prepare.nc" && err.message == "JIT does not support debugging",
        "reject debug Prepare before loading imports");
    Check(!vm->Compile(src, err, "compile.nc", true, options) && !loads &&
        err.sourceName == "compile.nc" && err.message == "JIT does not support debugging",
        "reject debug Compile before loading imports");

    std::vector<std::uint8_t> image;
    Check(vm->CompileImage(src, image, err, "debug.nc", true, options) && loads,
        "debug bytecode generation still loads imports");
    Check(!vm->LoadImage(image, err) && err.message == "JIT does not support debugging" &&
        !vm->HasJitFailure(), "debug option and image rejection keep the JIT runtime usable");

    auto normal = vm->Prepare(src, err, "valid.nc", false, options);
    Check(normal != nullptr, "prepare after rejecting debug mode " + err.message);
    auto instance = normal->CreateInstance(err);
    Check(instance && instance->Call("Value").value.asInt() == 42, "JIT runs after debug rejection");

    auto interpreter = Runtime::Create(err);
    Check(interpreter != nullptr, "create interpreter for debug preparation");
    auto debug = interpreter->Prepare(src, err, "debug.nc", true, options);
    Check(debug != nullptr, "interpreter accepts debug Prepare " + err.message);
    auto debugInstance = debug->CreateInstance(err);
    Check(debugInstance && debugInstance->Call("Value").value.asInt() == 42, "run prepared debug source");
}

void CheckPreparedPrograms()
{
    for (bool jit : {false, true})
    {
        Error err;
        RuntimeOptions options;
        options.enableJit = jit;
        auto vm = Runtime::Create(err, options);
        Check(vm != nullptr, "create preparation runtime");
        auto p = vm->Prepare("int x=10; export int Next(){x+=1;return x;} int Unused(){return 9;}", err);
        Check(p != nullptr, "prepare without default instance " + err.message);
        const auto ready = p->GetJitStats();
        Check((ready.prepareNanoseconds > 0) == jit, "only JIT preparation records elapsed time");
        Check(!ready.nativeCalls && (jit ? ready.compiledFunctions >= 3 : !ready.compiledFunctions),
              "prepare compiles without running");
        Check(!p->Run().ok() && !p->Call("Next").ok() && !p->Reset(err) &&
              !p->IsExecuting() && !p->IsSuspended(), "no implicit execution");
        Check(!vm->Prepare("int invalid=;", err) && !vm->HasJitFailure(), "ordinary error while preparing");
        auto a = p->CreateInstance(err);
        auto b = p->CreateInstance(err);
        Check(a && b && a->Call("Next").value.asInt() == 11 && a->Call("Next").value.asInt() == 12 &&
              b->Call("Next").value.asInt() == 11, "prepared instances have private globals");
        CheckFixedCode(ready, p->GetJitStats(), "instances reuse prepared code");
        p.reset();
        Check(b->Call("Next").value.asInt() == 12, "instance keeps prepared code alive");
    }
}

void CheckEagerCompilation()
{
    Error err;
    std::string src = "int Unused(int x){return (x*3+1)*x;}\n"
        "export int Calc(int x){return (x*5+2)*x;}\n";
    // 내보내지 않은 함수, 호출하지 않는 함수, 뒤쪽 블록의 첫 호출을 모두 검사한다.
    const int count = 256;
    for (int n = 0; n < count; ++n)
        src += "export int F" + std::to_string(n) + "(){return " + std::to_string(n) + ";}\n";
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(src, image, err), "save eager image " + err.message);
    CheckLoadLimit(image, false);
    std::vector<std::uint8_t> small;
    Check(Program::CompileImage("export int Calc(int x){return (x*5+2)*x;}", small, err),
        "save single page image");
    CheckLoadLimit(small, true);
    for (bool fromImage : {false, true})
    {
        auto p = fromImage ? Program::LoadImage(image, err, JitOptions()) :
            Program::Compile(src, err, "eager.nc", false, JitOptions());
        Check(p != nullptr, "eager load " + err.message);
        const auto loaded = p->GetJitStats();
        Check(loaded.compiledFunctions == count + 3 && loaded.optimizedFunctions == 2 &&
            !loaded.nativeCalls, "all functions and both optimizations ready before Run");
        Check(loaded.codeBytes > 0 && loaded.codeBytes < count * 4096, "small functions share pages");
        Check(p->Run().ok(), "eager global code");
        for (int i = 0; i < 32; ++i)
        {
            const auto r = p->Call("Calc", {Scalar::Int(i)});
            Check(r.ok() && r.value.asInt() == (i*5+2)*i, "optimized on first call");
        }
        auto peer = p->CreateInstance(err);
        Check(peer && peer->Reset(err), "share code after reset " + err.message);
        const auto last = peer->Call("F255");
        Check(last.ok() && last.value.asInt() == 255, "first call in later block");
        CheckFixedCode(loaded, p->GetJitStats(), "no compilation after load");
    }
}

void Compare(Program& interpreter, Program& program, const std::string& name, const Args& args)
{
    const auto before = program.GetJitStats();
    const Result slow = interpreter.Call(name, args);
    Check(slow.ok() && !slow.suspended(), name + " interpreter " + slow.error.message);
    Check(interpreter.GetJitStats().nativeCalls == 0, name + " off");
    const Result fast = program.Call(name, args);
    Check(fast.ok() && !fast.suspended(), name + " C1 " + fast.error.message);
    const auto after = program.GetJitStats();
    CheckFixedCode(before, after, name + " fixed code");
    Check(after.nativeCalls == before.nativeCalls + 1 + (after.directCalls - before.directCalls), name + " entry count");
    const Scalar& a = slow.value;
    const Scalar& b = fast.value;
    Check(a.kind() == b.kind(), name + " return type");
    switch (a.kind())
    {
    case Scalar::Kind::Int: Check(a.asInt() == b.asInt(), name + " integer result"); break;
    case Scalar::Kind::Float:
        Check((std::isnan(a.asFloat()) && std::isnan(b.asFloat())) ||
            (a.asFloat() == b.asFloat() && std::signbit(a.asFloat()) == std::signbit(b.asFloat())), name + " float result");
        break;
    case Scalar::Kind::Bool: Check(a.asBool() == b.asBool(), name + " bool result"); break;
    default: Check(false, name + " unexpected type");
    }
}

void CheckInlineLimits()
{
    // 마지막 반환을 포함해 각각 20개와 21개 명령이다. 필드 32는 일반 n3 위치 비트와 겹친다.
    std::string src;
    for (int length : {20, 21})
    {
        src += "int Add" + std::to_string(length) + "(int x) {";
        for (int n = 1; n < length; ++n) src += "x+=1;";
        src += "return x;}\n";
    }
    src += "struct Wide {";
    for (int n = 0; n <= 32; ++n) src += "int f" + std::to_string(n) + ";";
    src += "};\nlist<Wide> wide=[Wide(";
    for (int n = 0; n < 32; ++n) src += "1,";
    src += R"nc(41)];
        int Fields(int k) { return wide[k].f32 + wide[k].f0; }
        int Shared(int x) { return x*2+3; }
        export int MaxBody(int x) { return Add20(x); }
        export int OverBody(int x) { return Add21(x); }
        export int AtField(int k) { return Fields(k); }
        export int Budget(int x) {
            int n=Add20(x)+Add20(x)+Add20(x);
            return n+Shared(x)+Shared(x);
        }
    )nc";
    Error err;
    auto p = Program::Compile(src, err, "inline.nc", false, JitOptions());
    Check(p && p->Run().ok(), "inline limits setup " + err.message);
    const auto calls = p->GetJitStats().directCalls;
    Check(p->Call("MaxBody", {Scalar::Int(2)}).value.asInt() == 21 &&
        p->GetJitStats().directCalls == calls, "inline 20 instructions");
    Check(p->Call("OverBody", {Scalar::Int(2)}).value.asInt() == 22 &&
        p->GetJitStats().directCalls == calls + 1, "keep 21 instructions separate");
    Check(p->Call("AtField", {Scalar::Int(0)}).value.asInt() == 42 &&
        p->GetJitStats().directCalls == calls + 1, "preserve high field bit and relocate index once");
    // 기존 두 호출이 먼저 6개를 차지하므로 나머지 셋 중 둘만 확장한다.
    Check(p->Call("Budget", {Scalar::Int(2)}).value.asInt() == 77 &&
        p->GetJitStats().directCalls == calls + 2, "reserve shared sites before extending to 63 instructions");
}

void CheckEarlyReturnsAndText()
{
    Error err;
    const char* src = R"nc(
        list<string> keys=["red","blue","other","green"];
        int fallback=23;
        int writes=0;
        int SideEffect(int k) { writes+=1; return k; }
        int Id(int mode,int k) {
            if(mode==0) return k>=1 && k<=fallback ? k-1 : -1;
            for(int j in 0,7) if(j==k) return j+10;
            return -1;
        }
        export int Index(int mode,int k) { return Id(mode,k); }
        export int Once(int mode,int k) {
            writes=0;
            int result=Id(mode,SideEffect(k));
            return writes*100+result;
        }
        int Quotient(int mode,int k) {
            if(mode==0) { k-=1; return 60/k; }
            for(int j in 0,k) if(j==2) return 20;
            return 0;
        }
        export int Checked(int mode,int k) { return Quotient(mode,k); }
        int Select(int k) {
            switch(keys[k]) {
                case "red": return 11;
                case "blue": return -2;
                case "green": return fallback;
            }
            return 42;
        }
        int SelectWithMode(int mode,int k) {
            if(mode==4) {
                if(keys[k]=="green") return 3;
                if(keys[k]=="violet") return 5;
            }
            return Select(k);
        }
        int Pair(int k) {
            if(keys[k]=="red") return 20;
            if(keys[k]=="blue") return 21;
            return fallback;
        }
        export int Pick(int mode,int k) { return SelectWithMode(mode,k); }
        export int Lookup(int k) { return Select(k); }
        export int Value(int k) { return Pair(k); }
        export int Loop(int mode,int k) {
            int sum=0;
            for(int j in 0,8) sum+=SelectWithMode(mode,k)+j*2;
            return sum;
        }
        export int Replace(string key,int n) { keys[0]=key; fallback=n; return fallback; }
        int Change(int k) { if(keys[k]=="red") { writes+=1; return 7; } return -1; }
        export int Changed(int k) { writes=0; int v=Change(k); return v+writes; }
    )nc";
    auto plain = Program::Compile(src, err);
    Check(plain && plain->Run().ok(), "interpreter setup " + err.message);
    auto p = Program::Compile(src, err, "jit.nc", false, JitOptions());
    Check(p && p->Run().ok(), "entry and text setup " + err.message);
    const auto i = Scalar::Int;
    const auto start = p->GetJitStats();
    for (int k : {-1,0,1,7,23,24}) Compare(*plain, *p, "Index", {i(0),i(k)});
    Compare(*plain, *p, "Checked", {i(0),i(4)});
    for (int k = 0; k < 4; ++k)
    {
        Compare(*plain, *p, "Lookup", {i(k)});
        Compare(*plain, *p, "Value", {i(k)});
        for (int mode : {0,4}) Compare(*plain, *p, "Pick", {i(mode),i(k)});
    }
    for (int j = 0; j < 20; ++j) Compare(*plain, *p, "Loop", {i((j & 1)*4),i(j%4)});
    Check(start.optimizedFunctions > 0, "text selection ready at load");
    Check(p->GetJitStats().directCalls == start.directCalls, "early returns and text paths are inline");
    Compare(*plain, *p, "Index", {i(1),i(3)});
    Compare(*plain, *p, "Index", {i(1),i(8)});
    Compare(*plain, *p, "Changed", {i(0)});
    Check(p->GetJitStats().directCalls == start.directCalls+3, "ordinary loop and mutating text calls");
    for (int mode : {0,1})
    {
        const auto once = p->Call("Once", {i(mode),i(3)});
        Check(once.ok() && once.value.asInt() == (mode ? 113 : 102), "evaluate call arguments once");
    }
    for (const auto* key : {"violet", "green", "blue", "", "red"})
    {
        Check(plain->Call("Replace", {Scalar::String(key),i(88)}).ok(), "replace interpreter list item");
        Check(p->Call("Replace", {Scalar::String(key),i(88)}).ok(), "replace list item");
        Compare(*plain, *p, "Lookup", {i(0)});
        Compare(*plain, *p, "Value", {i(0)});
        for (int mode : {0,4}) Compare(*plain, *p, "Loop", {i(mode),i(0)});
    }
    // 범위 오류가 나는 읽기는 원래 호출로 진입한다. 인라인한 나눗셈은 실패 지점에서 프레임을 복원한다.
    const auto failure = [&](const char* fn, Args args, size_t frames) {
        const auto slow = plain->Call(fn, args);
        const auto fast = p->Call(fn, args);
        Check(!slow.ok() && !fast.ok() && slow.error.message == fast.error.message &&
            slow.error.stackTrace.size() == frames && fast.error.stackTrace.size() == frames, fn);
        for (size_t j = 0; j < frames; ++j)
        {
            const auto& a = slow.error.stackTrace[j];
            const auto& b = fast.error.stackTrace[j];
            Check(a.functionId == b.functionId && a.instruction == b.instruction, "early return error location");
        }
    };
    failure("Checked", {i(0),i(1)}, 2);
    failure("Lookup", {i(-1)}, 2);
    failure("Pick", {i(4),i(4)}, 2);
    failure("Pick", {i(0),i(4)}, 3);
    Compare(*plain, *p, "Pick", {i(0),i(0)});
}

void CheckScalarMath()
{
    // 각 반환값을 따로 검사한다. 합산하면 한 함수의 NaN이 다른 함수의 오류를 가릴 수 있다.
    std::string src = "import math;\n";
    const char* unary[] = {"acos", "asin", "atan", "round", "tan", "log", "log10", "exp",
        "deg", "rad", "trunc", "fract", "sinh", "cosh", "tanh", "Sign", "WrapAngle"};
    const char* binary[] = {"pow", "Repeat", "fmod"};
    const char* ternary[] = {"Clamp", "Lerp", "MoveToward", "InverseLerp", "SmoothStep"};
    for (const char* name : unary)
        src += std::string("export float Test") + name + "(float x){return math." + name + "(x);}\n";
    for (const char* name : binary)
        src += std::string("export float Test") + name + "(float x,float y){return math." + name + "(x,y);}\n";
    for (const char* name : ternary)
        src += std::string("export float Test") + name + "(float x,float y,float z){return math." + name + "(x,y,z);}\n";

    Error err;
    auto plain = Program::Compile(src, err);
    Check(plain && plain->Run().ok(), "scalar math setup " + err.message);
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(src, image, err), "scalar math image " + err.message);
    auto p = Program::LoadImage(image, err, JitOptions());
    Check(p && p->Run().ok(), "scalar math JIT image " + err.message);
    const auto f = Scalar::Float;
    const double inf = std::numeric_limits<double>::infinity();
    for (double x : {-0.0, 0.0, 0.25, -1.5, -1e-300, 1e308, -inf, inf, std::numeric_limits<double>::quiet_NaN()})
    {
        for (const char* name : unary) Compare(*plain, *p, std::string("Test") + name, {f(x)});
        for (const char* name : binary)
            for (double y : {-0.0, 0.0, 2.0, -0.5, inf})
                Compare(*plain, *p, std::string("Test") + name, {f(x), f(y)});
        for (const char* name : ternary)
            for (double t : {0.0, 0.25, 1.0})
                Compare(*plain, *p, std::string("Test") + name, {f(x), f(-x), f(t)});
    }
    for (double divisor : {-0.0, 0.0})
    {
        const Result result = p->Call("Testfmod", {f(5.0), f(divisor)});
        Check(result.ok() && std::isnan(result.value.asFloat()), "fmod with either signed zero returns NaN");
    }
}

void CheckNestedMath()
{
    Error err;
    const char* src = R"nc(
        import math;
        struct Cell { float amount; };
        list<Cell> rows=[Cell(6.0),Cell(8.0)];
        float scale=2.0;
        float Value(float n) { float d=scale<=0.0 ? 1.0 : scale; return n/d+1.0; }
        float Radius(int k) { if(k<0) return 0.25; return Value(rows[k].amount); }
        float Distance(float x,float y,float r,float s) { return math.hypot(r-x,s-y); }
        float Root(float x) { return math.sqrt(x); }
        export float Geometry(int k,float x) {
            float t=x*x+1.0;
            return Radius(k)+Distance(x,2.0,4.0,6.0)+Root(t);
        }
        export float Length(float a,float b) { return Distance(0.0,0.0,a,b); }
        export float Direct(float a,float b) { return math.hypot(a,b); }
        export float Unary(float a) {
            return math.sin(a)+math.cos(a)+math.abs(a)+math.floor(a)+math.ceil(a)
                +math.Clamp01(a)+math.SmoothStep01(a);
        }
        export float Binary(float a,float b) {
            return math.atan2(a,b)+math.Min(a,b)+math.Max(a,b)+math.fmod(a,b);
        }
        export float Literal(float a) { return math.hypot(a,2.0); }
        export float Alias(float a,float b) { a=math.hypot(a,b); return a; }
        float Three(float x) { return math.Clamp(x,-1.0,1.0); }
        export float Clamped(float x) { return Three(x); }
        float SquareRoot(float x,float y) { return math.sqrt(x*x+y*y); }
        export float Norm(float x,float y) { return SquareRoot(x,y); }
        float Adjust(float a,float b,float t) { return math.Clamp(a+b*t,-1.0,1.0); }
        export float Step(float a,float b,float t) { return Adjust(a,b,t); }
        float Five(float x,float y) { return math.sin((x+y)*(x-y)+y*y); }
        export float Limit(float x,float y) { return Five(x,y); }
        float Six(float x,float y) { return math.sin((x+y)*(x-y)+y*y+x); }
        export float OverLimit(float x,float y) { return Six(x,y); }
        float Four(float x) { return math.Distance2(0.0,0.0,x,x); }
        export float Ordinary(float x) { return Four(x); }
        export float Mixed(float a,float b,float t) {
            a=math.Lerp(-a*b,b+scale*t,t);
            return math.MoveToward(a,b,t/scale);
        }
        export float Reuse(float a,float b,float t) {
            b=math.Lerp(a*b+t,b-t*scale,t);
            return b;
        }
        float Change() { scale=5.0; return 1.0; }
        export float Ordered(float x) {
            scale=2.0;
            return math.Clamp(scale*x+0.25,Change(),8.0);
        }
        export float Checked(int i) { return math.sqrt(rows[i].amount*scale); }
        int Divide(int k) { k-=1; return 100/k; }
        int Next(int k) { if(k<0) return -5; return Divide(k)+5; }
        export int Nested(int k) { return Next(k); }
        int Lookup(int k) { return int(rows[k].amount); }
        int Offset(int k) { return Lookup(k+1)+1; }
        export int Row(int k) { return Offset(k); }
    )nc";
    auto plain = Program::Compile(src, err);
    Check(plain && plain->Run().ok(), "interpreter setup " + err.message);
    auto p = Program::Compile(src, err, "jit.nc", false, JitOptions());
    Check(p && p->Run().ok(), "nested math setup " + err.message);
    const auto initial = p->GetJitStats();
    const auto i = Scalar::Int;
    const auto f = Scalar::Float;
    for (int n = 0; n < 20; ++n) Compare(*plain, *p, "Geometry", {i(n % 3 - 1), f(n * 0.25)});
    Check(initial.optimizedFunctions > 0, "nested math ready at load");
    const double inf = std::numeric_limits<double>::infinity();
    for (double x : {-0.0, 0.0, 0.25, -2.0, 1e-300, 1e308, -inf, inf, std::numeric_limits<double>::quiet_NaN()})
    {
        Compare(*plain, *p, "Unary", {f(x)});
        Compare(*plain, *p, "Literal", {f(x)});
        for (double y : {0.0, -0.5, x})
            for (const auto* fn : {"Length", "Direct", "Binary", "Alias"}) Compare(*plain, *p, fn, {f(x), f(y)});
    }
    // 인터프리터가 이미 연 호출 창은 재개 위치 이후의 원래 명령으로 마친다.
    for (int budget = 1; budget <= 3; ++budget)
    {
        ExecutionLimits limited;
        limited.instructionBudget = budget;
        auto result = plain->Call("Direct", {f(3.0), f(4.0)}, limited);
        Check(result.suspended(), "pause inside math arguments");
        result = plain->Resume();
        Check(result.ok() && result.value.asFloat() == 5.0, "resume inside math arguments");
    }
    Compare(*plain, *p, "Nested", {i(-1)});
    Compare(*plain, *p, "Nested", {i(3)});
    Compare(*plain, *p, "Row", {i(0)});
    // 짧은 래퍼는 수학 호출을 직접 생성할 수 있어야 별도 스크립트 프레임이 사라진다.
    Compare(*plain, *p, "Clamped", {f(4.0)});
    Compare(*plain, *p, "Norm", {f(3.0), f(4.0)});
    Compare(*plain, *p, "Step", {f(-0.5), f(3.0), f(0.25)});
    Compare(*plain, *p, "Limit", {f(0.75), f(-0.5)});
    Check(p->GetJitStats().directCalls == initial.directCalls, "no separate nested or math wrapper entries");
    Compare(*plain, *p, "Ordinary", {f(4.0)});
    Check(p->GetJitStats().directCalls == initial.directCalls + 1, "four arguments keep the wrapper frame");
    Compare(*plain, *p, "OverLimit", {f(0.75), f(-0.5)});
    Check(p->GetJitStats().directCalls == initial.directCalls + 2, "long expression keeps the wrapper frame");
    for (const char* name : {"Mixed", "Reuse"})
        for (double t : {-0.0, 0.25, 1.0, 1.75})
            Compare(*plain, *p, name, {f(3.0), f(-4.0), f(t)});
    Compare(*plain, *p, "Checked", {i(1)});
    const auto slow = plain->Call("Checked", {i(2)});
    const auto fast = p->Call("Checked", {i(2)});
    Check(!slow.ok() && !fast.ok() && slow.error.message == fast.error.message, "math argument index error");
    Compare(*plain, *p, "Ordered", {f(1.0)});
    for (const auto* fn : {"Nested", "Row"})
    {
        const auto expected = plain->Call(fn, {i(1)});
        const auto before = p->GetJitStats();
        const auto actual = p->Call(fn, {i(1)});
        const auto after = p->GetJitStats();
        Check(!expected.ok() && !actual.ok() && expected.error.message == actual.error.message &&
            actual.error.stackTrace.size() == 3 && expected.error.stackTrace.size() == 3, "nested error");
        for (int j = 0; j < 3; ++j)
        {
            const auto& a = expected.error.stackTrace[j];
            const auto& b = actual.error.stackTrace[j];
            Check(a.functionId == b.functionId && a.instruction == b.instruction, "nested call location");
        }
        Check(after.guardFailures == before.guardFailures + 1 && after.directCalls == before.directCalls,
            "nested guard without replay");
        Compare(*plain, *p, "Row", {i(0)});
    }
}

void CheckInlineChains()
{
    Error err;
    const char* src = R"nc(
        int visits=0;
        int Read(bool dirty,float x,float y,int d) {
            if (dirty==false && x==3.5 && y==0.0) return 84/d;
            visits+=1;
            return d+17;
        }
        export int Pick(bool dirty,float x,float y,int d) {
            visits=0;
            int a=Read(dirty,x,y,d);
            return a+visits*100;
        }
        int Arg() { visits+=1; return 2; }
        export int Once(float y) {
            visits=0;
            int a=Read(false,3.5,y,Arg());
            return a+visits*100;
        }
        int Leaf(int x,int d) { return (x*3+1)/d; }
        int Middle(int x,int d) { return Leaf(x+1,d)+31; }
        int Outer(int x,int d) { return Middle(x+1,d)*7; }
        export int Deep(int x,int d) { return Outer(x-1,d)+5; }
        export int Beyond(int x,int d) { return Deep(x,d); }
        export int Priority(int x) {
            int sum=0;
            sum+=Outer(x,2); sum+=Outer(x,2); sum+=Outer(x,2); sum+=Outer(x,2);
            sum+=Outer(x,2); sum+=Outer(x,2); sum+=Outer(x,2); sum+=Outer(x,2);
            for (int j in 0,40) sum+=Outer(j,2);
            return sum;
        }
    )nc";
    auto plain = Program::Compile(src, err);
    Check(plain && plain->Run().ok(), "interpreter setup " + err.message);
    auto p = Program::Compile(src, err, "jit.nc", false, JitOptions());
    Check(p && p->Run().ok(), "inline chain setup " + err.message);
    const auto i = Scalar::Int;
    const auto f = Scalar::Float;
    const auto b = Scalar::Bool;
    const auto initial = p->GetJitStats();
    for (int n = 0; n < 24; ++n)
    {
        Compare(*plain, *p, "Pick", {b(false), f(3.5), f(-0.0), i(2)});
        Compare(*plain, *p, "Deep", {i(4294967296LL+n), i(n+1)});
    }
    Check(p->GetJitStats().directCalls == initial.directCalls, "inline three tests and three bodies");
    Compare(*plain, *p, "Pick", {b(true), f(3.5), f(0.0), i(0)});
    Compare(*plain, *p, "Pick", {b(false), f(2.5), f(0.0), i(0)});
    Compare(*plain, *p, "Pick", {b(false), f(3.5), f(std::numeric_limits<double>::quiet_NaN()), i(0)});
    Compare(*plain, *p, "Beyond", {i(7), i(3)});
    Check(p->GetJitStats().directCalls == initial.directCalls + 4, "each failed test and depth limit");
    for (int n : {0,1})
    {
        const auto answer = p->Call("Once", {f(n)});
        Check(answer.ok() && answer.value.asInt() == (n ? 219 : 142), "evaluate arguments once across tests");
    }
    for (int n = 0; n < 20; ++n)
    {
        const auto before = p->GetJitStats().directCalls;
        Compare(*plain, *p, "Priority", {i(n)});
        const auto calls = p->GetJitStats().directCalls - before;
        Check(calls > 0 && calls <= 8, "reserve loop chain before earlier one-shot chains");
    }
    const auto failure = [&](const char* name, const Args& args, size_t frames) {
        const auto before = p->GetJitStats();
        const auto slow = plain->Call(name, args);
        const auto fast = p->Call(name, args);
        Check(!slow.ok() && !fast.ok() && slow.error.message == fast.error.message &&
            slow.error.stackTrace.size() == frames && fast.error.stackTrace.size() == frames, "chain error");
        for (size_t j = 0; j < frames; ++j)
        {
            const auto& a = slow.error.stackTrace[j];
            const auto& z = fast.error.stackTrace[j];
            Check(a.functionId == z.functionId && a.instruction == z.instruction, "chain frame location");
        }
        const auto after = p->GetJitStats();
        Check(after.directCalls == before.directCalls && after.guardFailures == before.guardFailures + 1,
            "restore inlined frames without reentry");
    };
    failure("Pick", {b(false), f(3.5), f(0.0), i(0)}, 2);
    failure("Deep", {i(8), i(0)}, 4);
    Compare(*plain, *p, "Deep", {i(14), i(5)});
}

void CheckFinalGlobalStores()
{
    Error err;
    const char* src = R"nc(
        int state=7;
        float saved=0.0;
        int Next(int d) {
            int x=state;
            x+=d;
            if (x==0) x=71;
            state=x;
            return x;
        }
        int Wrap(int d) { return Next(d)*2; }
        export int Sequence(int seed,int d) {
            state=seed;
            int a=Wrap(d);
            int b=Next(3);
            return a+b+state;
        }
        float Save(float x) { saved=x; return x; }
        export float RoundTrip(float x,bool read) {
            float r=Save(x);
            if (read) return saved;
            return r;
        }
        int Divide(int d) { return Next(1)/d; }
        export int Checked(int d) { state=8; return Divide(d); }
        export int Current() { return state; }
        int Different(int d) { int x=d+1; state=x; return d; }
        int Earlier(int d) { state=d; return d+1; }
        export int Other(int d) { return Different(d)+Earlier(d); }
    )nc";
    auto plain = Program::Compile(src, err);
    Check(plain && plain->Run().ok(), "interpreter setup " + err.message);
    auto p = Program::Compile(src, err, "jit.nc", false, JitOptions());
    Check(p && p->Run().ok(), "global store setup " + err.message);
    const auto i = Scalar::Int;
    const auto start = p->GetJitStats().directCalls;
    for (int n = 0; n < 24; ++n)
    {
        Compare(*plain, *p, "Sequence", {i(n & 1 ? -5 : 4294967297LL), i(5)});
        Compare(*plain, *p, "RoundTrip", {Scalar::Float(n - 0.25), Scalar::Bool((n & 1) != 0)});
        Compare(*plain, *p, "Checked", {i(3)});
    }
    for (double x : {-0.0, std::numeric_limits<double>::quiet_NaN()})
        Compare(*plain, *p, "RoundTrip", {Scalar::Float(x), Scalar::Bool(true)});
    Check(p->GetJitStats().directCalls == start, "inline final numeric stores and nested return");
    const auto slow = plain->Call("Checked", {i(0)});
    const auto fast = p->Call("Checked", {i(0)});
    Check(!slow.ok() && !fast.ok() && slow.error.message == fast.error.message &&
        slow.error.stackTrace.size() == 2 && fast.error.stackTrace.size() == 2 &&
        slow.error.stackTrace[0].instruction == fast.error.stackTrace[0].instruction,
        "nested store before guard");
    const auto value = p->Call("Current", {});
    Check(value.ok() && value.value.asInt() == 9 && p->GetJitStats().directCalls == start,
        "guard preserves exactly one global update");
    Compare(*plain, *p, "Other", {i(40)});
    Check(p->GetJitStats().directCalls == start + 2, "retain nonfinal and unrelated stores");
}

void CheckLoopsAndRows()
{
    std::string src = "struct Wide {";
    for (int k = 0; k < 65; ++k)
    {
        src += k == 1 ? "bool " : k == 63 ? "float " : "int ";
        src += "f" + std::to_string(k) + ";";
    }
    src += R"nc(};
        list<Wide> rows=[Wide(),Wide()];
        int order=0;
        int Amount() { order=order*10+1; return 5; }
        int Key(int k) { order=order*10+2; return k; }
        export int Branches(int k,bool flag,float x) {
            rows[0].f0=11;
            rows[1].f0=22;
            rows[k].f63=x;
            rows[k].f1=(k==0);
            if (rows[k].f63<0.0) return -1;
            if (rows[k].f0<1) return -2;
            if (flag) return 10;
            if (rows[k].f1) rows[k].f32=rows[k].f0+10;
            else rows[k].f32=rows[k].f0+20;
            if (rows[k].f32>40) k=0;
            return rows[k].f0+rows[k].f32;
        }
        export int Update(int k) {
            order=0;
            rows[k].f16=12;
            rows[Key(k)].f16+=Amount();
            rows[k].f63=7.5;
            rows[k].f63-=2.25;
            rows[k].f64=42;
            rows[k].f64-=2;
            if (rows[k].f63!=5.25) return -1;
            if (17!=rows[k].f16) return -2;
            return rows[k].f64+100*order;
        }
        export int Chain(int k, int b, float x) {
            rows[k].f0=8;
            rows[k].f1=(k==0);
            rows[k].f63=x;
            rows[k].f32=3;
            rows[k].f32+=b;
            rows[k].f0-=2;
            if (rows[k].f63<0.0) return -6;
            if (rows[k].f1) return rows[k].f32+rows[k].f0;
            if (x!=rows[k].f63) return -7;
            return rows[k].f32-rows[k].f0;
        }
        export int Change(int k, bool flag) {
            rows[0].f0=1;
            rows[1].f0=0;
            rows[0].f32=77;
            rows[1].f32=33;
            k=rows[k].f0;
            if (flag) rows[k].f32+=4;
            return rows[k].f32;
        }
        export int Loop(int n, float x) {
            int sum=0;
            for (int j in -2,n) {
                int a=j*3+1;
                if (a<0) continue;
                float t=x+float(j)*0.5;
                if (t>5.0) break;
                if (t!=t) return a;
                sum+=a;
            }
            return sum;
        }
        export int Bad(int k) {
            rows[1].f16=10;
            rows[k].f16=3;
            k+=1;
            rows[k].f16+=4;
            return rows[k].f16;
        }
    )nc";
    Error err;
    std::vector<std::uint8_t> bytes;
    if (!Program::CompileImage(src, bytes, err)) throw std::runtime_error(err.message);
    auto plain = Program::LoadImage(bytes, err);
    Check(plain && plain->Run().ok(), "interpreter setup " + err.message);
    auto p = Program::LoadImage(bytes, err, JitOptions());
    Check(p && p->Run().ok(), "wide row setup " + err.message);
    const auto i = Scalar::Int;
    const auto f = Scalar::Float;
    for (int n = 0; n < 24; ++n)
    {
        const auto updated = p->Call("Update", {i(n & 1)});
        Check(updated.ok() && updated.value.asInt() == 1240, "wide update order and upper field boundary");
        Compare(*plain, *p, "Branches", {i(n & 1), Scalar::Bool((n & 2) != 0), f(n - 5.25)});
        Compare(*plain, *p, "Change", {i(n & 1), Scalar::Bool((n & 2) != 0)});
        Compare(*plain, *p, "Chain", {i(n & 1), i(n), f(n - 21.5)});
        Compare(*plain, *p, "Loop", {i(n), f(0.25)});
        Compare(*plain, *p, "Bad", {i(0)});
    }
    Check(p->GetJitStats().optimizedFunctions >= 4, "optimized row and loop paths");
    for (double x : {-0.0, -1.0, 3.25, std::numeric_limits<double>::quiet_NaN()})
    {
        Compare(*plain, *p, "Branches", {i(1), Scalar::Bool(false), f(x)});
        Compare(*plain, *p, "Chain", {i(1), i((std::numeric_limits<std::int64_t>::max)()), f(x)});
        for (int n : {-4, -2, -1, 1, 8, 35}) Compare(*plain, *p, "Loop", {i(n), f(x)});
    }
    const auto slow = plain->Call("Bad", {i(1)});
    const auto fast = p->Call("Bad", {i(1)});
    Check(!slow.ok() && !fast.ok() && slow.error.message == fast.error.message &&
        !slow.error.stackTrace.empty() && !fast.error.stackTrace.empty() &&
        slow.error.stackTrace[0].instruction == fast.error.stackTrace[0].instruction, "changed index guard");
}

void CheckCallWindowsAndBuffers()
{
    Error err;
    const char* src = R"nc(
        list<int> data=[1,2,3,4];
        array<int> grid=array<int>(4,3);
        array<bool> flags=array<bool>(12);
        list<float> weights=[0.5,1.25,2.5];
        int Times(int a, int b) { return a*b+1; }
        int Leaf(int x) { return Times(x,3)+Times(x,4); }
        export int Mixed(int n) {
            grid=array<int>(4,3);
            int s=0;
            for (int i in 0,n) {
                int k=i&3;
                s+=data[k]+grid[k];
                grid[k]=data[k]+1;
                s+=grid[k];
            }
            return s;
        }
        export int Grow(int n) {
            list<int> a=[2];
            array<int> b=array<int>(1,4);
            list<int> alias=a;
            array<int> other=b;
            int s=0;
            for (int i in 0,n) {
                s+=a[i]+b[i];
                alias.append(i+3);
                other.reserve(128+i);
                other.append(i+4);
                s+=a[i+1]+b[i+1];
                s+=a.len()+b.len();
            }
            return s;
        }
        export float Packed(int n) {
            float s=0.0;
            for (int i in 0,n) {
                flags[i]=(i&1)==0;
                if (flags[i]) s+=weights[i%3];
            }
            return s;
        }
        export int Lengths(int n) {
            list<int> a=[3,-4294967297];
            int x=a.remove(1);
            int y=a.len();
            a.len();
            grid.len();
            return x+4294967297+y+grid.len()+Leaf(n);
        }
        void Replace() { data=[7,8,9,10]; }
        export int Rebind(int n) {
            data=[1,2,3,4];
            int sum=0;
            for (int j in 0,n) {
                int i=j&3;
                sum+=data[i];
                if (j==1) Replace();
                sum+=data[i];
            }
            return sum;
        }
        export int Shrink(int n) {
            list<int> a=[2,3,4];
            list<int> alias=a;
            int sum=0;
            for (int i in 0,n) {
                sum+=a[i];
                if (i==1) alias.resize(1);
                sum+=a[i];
            }
            return sum;
        }
        export int EmptyList() { list<int> a=null; return a.len(); }
        export int EmptyArray() { array<int> a=null; return a.len(); }
    )nc";
    auto plain = Program::Compile(src, err);
    Check(plain && plain->Run().ok(), "interpreter setup " + err.message);
    auto p = Program::Compile(src, err, "jit.nc", false, JitOptions());
    Check(p && p->Run().ok(), "buffer setup " + err.message);
    const auto i = Scalar::Int;
    for (int j = 0; j < 24; ++j)
    {
        Compare(*plain, *p, "Mixed", {i(12)});
        Compare(*plain, *p, "Grow", {i(12)});
        Compare(*plain, *p, "Packed", {i(12)});
        Compare(*plain, *p, "Rebind", {i(9)});
        Compare(*plain, *p, "Shrink", {i(1)});
        const auto length = p->Call("Lengths", {i(j)});
        Check(length.ok() && length.value.asInt() == 7*j+7, "full-width window after negative result");
    }
    Check(p->GetJitStats().optimizedFunctions >= 5, "optimized loops with list and array receivers");
    for (const auto* fn : {"Shrink", "EmptyList", "EmptyArray"})
    {
        const Args args = std::string(fn) == "Shrink" ? Args{i(2)} : Args{};
        const auto a = plain->Call(fn, args);
        const auto b = p->Call(fn, args);
        Check(!a.ok() && !b.ok() && a.error.message == b.error.message &&
            !a.error.stackTrace.empty() && !b.error.stackTrace.empty() &&
            a.error.stackTrace[0].instruction == b.error.stackTrace[0].instruction, std::string(fn) + " error location");
    }
}

void CheckListTransfers()
{
    const char* text = R"nc(
        import system;
        struct Row { int n; };
        list<Row> rows=[Row(11),Row(22),Row(33),Row(44)];
        list<int> stack=[];
        export int Stack(int n){
            for(int i in 0,n)stack.append(i+4294967296);
            stack.append(stack[0],1);
            stack.pop();
            int sum=0;
            while(stack.len()>0)sum+=stack.pop()-4294967296;
            return sum;
        }
        export int Empty(){return stack.pop();}
        export int Owned(int index){
            list<list<int>> groups=[];
            groups.append([1,2],index);
            groups.append(groups[0]);
            groups.pop();
            return groups.pop()[1];
        }
        export int Exchange(int a,int b){
            rows.swap(a,b);
            return rows[0].n*100+rows[3].n;
        }
        export int State(){return rows[0].n*100+rows[3].n;}
        Row First(){return rows.remove_swap(0);}
        export int Take(){
            Row a=First();
            Row b=rows.pop();
            Row c=rows.remove(0);
            if(rows.len()!=1 || rows[0].n!=22) return -1;
            return a.n*10000+b.n*100+c.n;
        }
        export int Decode(){
            Row a=system.jsonDecode<Row>("{\"n\":7}");
            Row b=system.jsonDecodeLenient<Row>("{\"n\":8,\"extra\":1}");
            return a.n*10+b.n;
        }
    )nc";
    Error error;
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(text, image, error), "compile list transfers " + error.message);
    for (bool jit : {false,true})
    {
        auto p=Program::LoadImage(image, error, jit ? JitOptions() : CompileOptions());
        Check(p && p->Run().ok(), "load list transfers " + error.message);
        const auto stack=p->Call("Stack",{Scalar::Int(1025)});
        Check(stack.ok() && stack.value.asInt()==1023*1024/2, "integer list growth and pop from image");
        const auto empty=p->Call("Empty");
        Check(!empty.ok() && empty.error.message.find("cannot pop an empty list")!=std::string::npos,
            "empty integer pop keeps the method error");
        const auto again=p->Call("Stack",{Scalar::Int(4)});
        Check(again.ok() && again.value.asInt()==3, "integer list reuse after failed pop");
        const auto live=p->GetObjectStats().lists.Outstanding();
        const auto invalid=p->Call("Owned",{Scalar::Int(1)});
        Check(!invalid.ok() && invalid.error.message.find("list append index out of range")!=std::string::npos &&
            p->GetObjectStats().lists.Outstanding()==live, "failed leaf append releases the owned argument");
        const auto valid=p->Call("Owned",{Scalar::Int(0)});
        Check(valid.ok() && valid.value.asInt()==2 && p->GetObjectStats().lists.Outstanding()==live,
            "used and discarded list results are released after a failed append");
        const auto before=p->GetObjectStats().plainRecords.created;
        const auto calls=p->GetJitStats().nativeCalls;
        for (const auto& indices : {Args{Scalar::Int(-1),Scalar::Int(2)}, Args{Scalar::Int(0),Scalar::Int(4)},
            Args{Scalar::Int(4294967296LL),Scalar::Int(1)}, Args{Scalar::Int(0),Scalar::Int(-4294967295LL)}})
        {
            const auto bad=p->Call("Exchange",indices);
            Check(!bad.ok() && bad.error.message.find("list swap index out of range")!=std::string::npos,
                "swap checks both indices before narrowing");
            const auto kept=p->Call("State");
            Check(kept.ok() && kept.value.asInt()==1144, "invalid swap leaves the list unchanged");
        }
        const auto exchanged=p->Call("Exchange",{Scalar::Int(0),Scalar::Int(3)});
        Check(exchanged.ok() && exchanged.value.asInt()==4411, "swap exchanges whole rows");
        const auto taken=p->Call("Take");
        Check(taken.ok() && taken.value.asInt()==443311, "remove_swap, pop and remove transfer each row");
        Check(p->GetObjectStats().plainRecords.created==before, "swap and removal create no records");
        const auto decoded=p->Call("Decode");
        Check(decoded.ok() && decoded.value.asInt()==78 && p->GetObjectStats().plainRecords.created==before+2,
            "each successful decode creates just its result");
        Check(!jit || p->GetJitStats().nativeCalls>calls, "list transfers run through native code");
    }
}

void Run()
{
    CheckListTransfers();
    CheckDebugPreparation();
    CheckPreparedPrograms();
    CheckEagerCompilation();
    CheckCallWindowsAndBuffers();
    CheckInlineChains();
    CheckFinalGlobalStores();
    CheckLoopsAndRows();
    CheckInlineLimits();
    CheckScalarMath();
    CheckNestedMath();
    CheckEarlyReturnsAndText();
    Error err;
    std::vector<std::uint8_t> image;
    if (!Program::CompileImage(source, image, err)) throw std::runtime_error(err.message);
    auto plain = Program::LoadImage(image, err);
    Check(plain && plain->Run().ok(), "interpreter setup " + err.message);
    auto program = Program::LoadImage(image, err, JitOptions());
    Check(program && program->GetJitStats().available, "load " + err.message);
    const auto loaded = program->GetJitStats();
    Check(program->Run().ok(), "Run on");
    const auto initial = program->GetJitStats();
    Check(initial.nativeCalls - loaded.nativeCalls == 1 + initial.directCalls - loaded.directCalls && initial.directCalls >= 1 &&
        !initial.guardFailures, "global code and calls");
    auto instance = program->CreateInstance(err);
    Check(instance && instance->Run().ok() && program->GetJitStats().nativeCalls > initial.nativeCalls, "instance inherits JIT");
    Check(instance->Call("Sum", {Scalar::Int(10)}).value.asInt() == 45, "instance on");
    Check(program->GetJitStats().compiledFunctions == initial.compiledFunctions, "shared code");
    const auto i = Scalar::Int;
    const auto f = Scalar::Float;
    for (auto* vm : {plain.get(), program.get()})
    {
        const auto start = vm->GetObjectStats().plainRecords.created;
        const auto rows = vm->Call("RowSnapshots");
        Check(rows.ok() && rows.value.asInt() == 5 + 32*92,
            "indexed and foreach snapshots precede alias writes");
        Check(vm->GetObjectStats().plainRecords.created == start,
            "reading selected row fields creates no temporary records");
        const auto snapshots = vm->Call("ArgumentSnapshots");
        Check(snapshots.ok() && snapshots.value.asInt() == 1007 + 64*700 + 63*32,
            "later writes preserve the first argument and update the caller");
        Check(vm->GetObjectStats().plainRecords.created - start == 2,
            "only the constructor and the argument preceding a write create records");
        const auto indirect = vm->GetObjectStats().plainRecords.created;
        const auto score = vm->Call("IndirectScore");
        Check(score.ok() && score.value.asInt() == 1003 &&
            vm->GetObjectStats().plainRecords.created - indirect == 2,
            "a function value still copies the named argument");
        const auto before = vm->GetObjectStats().plainRecords.created;
        const auto result = vm->Call("ReturnedUnits");
        Check(result.ok() && result.value.asInt() == 61, "script results are independent of the list row");
        Check(vm->GetObjectStats().plainRecords.created - before == 3,
            "one independent copy per row read, none for forwarding or assignment");
    }
    const auto rowsBefore = program->GetJitStats().nativeCalls;
    Check(plain->Call("Advance", {i(10)}).ok(), "interpreter row update");
    Check(program->Call("Advance", {i(10)}).ok(), "void row update");
    Check(program->GetJitStats().nativeCalls == rowsBefore + 1, "void native entry");
    for(int k : {0,1})
    {
        Compare(*plain, *program, "RowScore", {i(k)});
        Check(program->Call("RowScore", {i(k)}).value.asInt() == (k ? 22 : 1030), "row state");
    }
    for(int n : {1, 3, 5, 64, 7}) Compare(*plain, *program, "LastItem", {i(n)});
    for (int n : {0,1,2,6,10000,32})
    {
        Compare(*plain, *program, "AxisSum", {i(n)});
        Compare(*plain, *program, "FlagLoop", {i(n)});
        Compare(*plain, *program, "RangeCount", {i(n)});
    }
    const auto small = (std::numeric_limits<std::int64_t>::min)();
    const auto large = (std::numeric_limits<std::int64_t>::max)();
    for (int n : {-3, 0, 1, 100, 100000}) Compare(*plain, *program, "Sum", {i(n)});
    const auto switchBefore = program->GetJitStats();
    for (int n = 0; n < 24; ++n)
        Compare(*plain, *program, "Choose", {i(n % 4), Scalar::String(n % 3 == 0 ? "a" : n % 3 == 1 ? "b" : "?")});
    const auto switchAfter = program->GetJitStats();
    Check(switchAfter.resumedEntries == switchBefore.resumedEntries &&
        switchAfter.optimizedFunctions == switchBefore.optimizedFunctions, "native switch targets from load");
    Compare(*plain, *program, "Count", {i(200)});
    Compare(*plain, *program, "Outer", {i(101)});
    for (auto a : {small, std::int64_t(-21), std::int64_t(0), std::int64_t(7), large})
    {
        Compare(*plain, *program, "Branch", {i(a), i(17)});
        Compare(*plain, *program, "Test", {i(a), i(7)});
        for (int shift : {0, 1, 12, 63}) Compare(*plain, *program, "Bits", {i(a), i(shift)});
        for (int b : {-7, 1, 5})
        {
            Compare(*plain, *program, "Quot", {i(a), i(b)});
            Compare(*plain, *program, "Rem", {i(a), i(b)});
        }
        Compare(*plain, *program, "Widen", {i(a), f(0.25)});
    }
    Compare(*plain, *program, "F", {f(-1.0), f(4.0)});
    const double inf = std::numeric_limits<double>::infinity();
    for (double a : {-inf, -3.0, -0.0, 0.0, 4.0, inf, std::numeric_limits<double>::quiet_NaN()})
    {
        Compare(*plain, *program, "Narrow", {f(a)});
        for (const char* name : {"Compare", "Equal", "Greater"})
            Compare(*plain, *program, name, {f(a), f(0.0)});
    }
    for (double a : {9223372036854775808.0, -9223372036854775808.0, 1e100, -1e100, 1.9, -1.9})
        Compare(*plain, *program, "Narrow", {f(a)});
    for (double value : {1.5, -2.25, 0.0, inf, -inf, std::numeric_limits<double>::quiet_NaN()})
        Compare(*plain, *program, "ConvertLoop", {i(1025), f(value)});
    for (int n : {0, 1, 7, 99, 4096})
        Compare(*plain, *program, "MapSum", {i(n)});
    Compare(*plain, *program, "RealMap", {i(10)});
    for (int id : {1, 2})
        for (const char* key : {"left", "absent"})
            Compare(*plain, *program, "LookupFlags", {i(id), Scalar::String(key)});
    for (int n : {-5, 2, 3, 4, 31})
        Check(program->Call("Descend", {i(n)}).value.asInt() == n, "recursive identity branch");
    Check(program->Call("Length", {Scalar::String("abc")}).value.asInt() == 3, "string length");
    Check(program->Call("Length", {Scalar::String(std::string("a\0b",3))}).value.asInt() == 3, "embedded zero");
    Check(program->Call("Length", {Scalar::String("\xea\xb0\x80")}).value.asInt() == 1, "unicode length");
    for (int n = 0; n < 20; ++n) Compare(*plain, *program, "Fill", {i(32768)});
    CheckFixedCode(loaded, program->GetJitStats(), "no loop-triggered compilation");
    Check(program->Call("Fill", {i(32768)}).value.asInt() == 4177920, "chunk checksum");
    Compare(*plain, *program, "Heights", {i(7)});
    Compare(*plain, *program, "Local", {i(31)});
    const auto calls = program->GetJitStats().nativeCalls;
    const auto direct = program->GetJitStats().directCalls;
    Check(program->Call("Calls", {i(20)}).value.asInt() == 380, "call loop");
    Check(program->GetJitStats().nativeCalls == calls + 1, "inline one arithmetic operation");
    Check(program->Call("Nested", {i(20)}).value.asInt() == 440, "inline arithmetic chain");
    Check(program->GetJitStats().nativeCalls == calls + 2, "only the two callers enter native code");
    for (int n = 0; n < 20; ++n)
    {
        const auto geometry = program->Call("Geometry", {f(3.0), f(n % 2 ? -1.0 : 2.0)});
        Check(geometry.ok() && geometry.value.asFloat() == (n % 2 ? 25.25 : 12.75), "inline float branch");
        const auto loop = program->Call("SelectLoop", {i(6)});
        Check(loop.ok() && loop.value.asInt() == 39, "inline early return");
        const int k = n % 5 - 1;
        const auto flag = program->Call("LookupFlag", {i(k)});
        Check(flag.ok() && flag.value.asBool() == (k == 1 || k == 3), "inline list and packed bool array");
    }
    for (int n = 0; n < 20; ++n)
    {
        const int k = n % 4 - 1;
        const auto v = program->Call("ReadWithDefault", {i(k), i(n)});
        Check(v.ok() && v.value.asInt() == n + (k < 0 ? -7 : k == 0 ? 51 : k == 1 ? -3 : n),
            "inline mixed constant, mutable global and local returns");
        const auto score = program->Call("RowScoreCall", {i(n % 2)});
        Check(score.ok() && score.value.asFloat() == (n % 2 ? 3.25 : 54.0), "inline long numeric and bool row reads");
        const auto flag = program->Call("FlagAtCall", {i(n % 2)});
        Check(flag.ok() && flag.value.asBool() == (n % 2 == 0), "inline bool row result");
    }
    CheckFixedCode(loaded, program->GetJitStats(), "no row compilation");
    Check(program->GetJitStats().directCalls == direct, "inline leaf calls across both tiers");
    Compare(*plain, *program, "Outer", {i(12)});
    Check(program->GetJitStats().directCalls == direct + 1, "loop callee retains its frame");
    Check(program->Call("SetFlagCall", {i(1), Scalar::Bool(true)}).ok() &&
        program->Call("FlagAtCall", {i(1)}).value.asBool() &&
        program->GetJitStats().directCalls == direct + 2, "row store retains its frame");
    Check(program->Call("Recursive", {i(15)}).value.asInt() == 610, "recursive result");
    const auto deep = program->GetJitStats();
    Check(program->Call("Descend", {i(1024)}).value.asInt() == 1024, "deep recursion");
    Check(program->GetJitStats().resumedEntries > deep.resumedEntries &&
        program->GetJitStats().guardFailures == deep.guardFailures, "deep recursion resumes compiled code");
    Compare(*plain, *program, "ReadList", {i(2)});
    Compare(*plain, *program, "WriteList", {i(0)});
    for (int size : {0, 1, 4, 5, 4096, 128})
        Compare(*plain, *program, "ListSum", {i(size)});
    for (double v : {-inf, -8.0, -4.0, 252.0, 256.0, inf, std::numeric_limits<double>::quiet_NaN()})
        Compare(*plain, *program, "ListMotion", {i(2048), f(v)});
    for (int n = 0; n < 20; ++n)
    {
        Compare(*plain, *program, "RealChain", {f(n * 0.25), f(-1.25)});
        Compare(*plain, *program, "LongChain", {i(n % 8), f(n * 0.125)});
        Compare(*plain, *program, "Mixed", {i(n + 1), f(n * 0.5)});
    }
    CheckFixedCode(loaded, program->GetJitStats(), "no float or mixed compilation");
    for (double a : {-inf, -0.0, 0.0, 1.5, inf, std::numeric_limits<double>::quiet_NaN()})
        for (double b : {-0.0, 0.0, 2.0, inf}) Compare(*plain, *program, "RealChain", {f(a), f(b)});
    Check(program->Call("Text", {Scalar::String("abc")}).value.asString() == "abc!", "text result");
    const auto saved = program->GetJitStats();
    Check(!saved.guardFailures && !saved.compileFailures, "all successful operations stayed compiled");
    for (int mode = 0; mode < 2; ++mode)
    {
        auto restricted = program->CreateInstance(err);
        Check(restricted && restricted->Run().ok(), "restricted setup");
        ExecutionLimits limits;
        if (mode == 0) limits.instructionBudget = 3;
        if (mode == 1) limits.timeoutMs = 10;
        const auto before = program->GetJitStats().nativeCalls;
        auto result = restricted->Call("Sum", {i(50)}, limits);
        Check(!result.ok() && !result.suspended() && result.error.message.find("JIT does not support") != std::string::npos,
            "strict mode " + std::to_string(mode) + " " + result.error.message);
        Check(program->GetJitStats().nativeCalls == before, "rejected before JIT entry");
    }
    Check(!program->SetProfiling(true, err), "reject profiling");
    auto debug = Program::Compile(source, err, "debug.nc", true, JitOptions());
    Check(!debug && err.message.find("debug") != std::string::npos, "reject debug source with isolated JIT runtime");
    ExecutionLimits limited;
    limited.instructionBudget = 3;
    auto result = plain->Call("Sum", {i(50)}, limited);
    Check(result.suspended(), "interpreter budget");
    result = plain->Resume();
    Check(result.ok() && result.value.asInt() == 1225, "interpreter continuation");
    for (const char* name : {"Quot", "Rem", "Bits"})
    {
        const bool shift = std::string(name) == "Bits";
        for (int b : {-1, shift ? 64 : 0})
        {
            Args args{i(small), i(b)};
            auto ref = plain->CreateInstance(err);
            auto trial = program->CreateInstance(err);
            Check(ref && trial && ref->Run().ok() && trial->Run().ok(), "error setup");
            const auto before = program->GetJitStats();
            auto expected = ref->Call(name, args);
            auto actual = trial->Call(name, args);
            Check(!expected.ok() && !actual.ok() && actual.error.message == expected.error.message &&
                actual.error.line == expected.error.line && actual.error.sourceName == expected.error.sourceName,
                std::string(name) + " error mismatch");
            Check(program->GetJitStats().nativeCalls == before.nativeCalls + 1, "error guard");
        }
    }
    const struct { const char* name; int index; } faults[] = {
        {"DivideCall", 1}, {"LookupFlag", 4}, {"LookupFlag", 5}, {"RowScoreCall", -1}, {"FlagAtCall", 2}
    };
    for (const auto& fault : faults)
    {
        const char* name = fault.name;
        const int index = fault.index;
        const auto expected = plain->Call(name, {i(index)});
        const auto before = program->GetJitStats();
        const auto actual = program->Call(name, {i(index)});
        const auto after = program->GetJitStats();
        Check(!expected.ok() && !actual.ok() && expected.error.message == actual.error.message &&
            expected.error.stackTrace.size() == 2 && actual.error.stackTrace.size() == 2, "inline error stack");
        for (int k = 0; k < 2; ++k)
        {
            const auto& a = expected.error.stackTrace[k];
            const auto& b = actual.error.stackTrace[k];
            Check(a.functionId == b.functionId && a.instruction == b.instruction, "inline frame location");
        }
        Check(after.directCalls == before.directCalls && after.guardFailures == before.guardFailures + 1,
            "inline guard restores frames without replay");
        Check(program->Call("DivideCall", {i(3)}).value.asInt() == 21, "inline error recovery");
    }
    for (const char* name : {"ReadCell", "WriteCell", "ReadList", "WriteList", "Missing", "BadRow"})
        for (int index : {-1, 32768})
        {
            auto ref = plain->CreateInstance(err);
            auto trial = program->CreateInstance(err);
            Check(ref && trial && ref->Run().ok() && trial->Run().ok(), "array setup");
            const auto before = program->GetJitStats().nativeCalls;
            auto expected = ref->Call(name, {i(index)});
            auto actual = trial->Call(name, {i(index)});
            Check(!expected.ok() && !actual.ok() && expected.error.message == actual.error.message &&
                expected.error.line == actual.error.line, "array bounds");
            Check(program->GetJitStats().nativeCalls == before + 1, "array guard");
        }
    const char* mixedSource = R"nc(
        import coroutine;
        int value = 0;
        void Add(int n) { value = n; yield; value += 3; }
        string Label(int x) { return "answer=" .. string(x); }
        export string Dispatch(int x) {
            list<int> data = [x, 7];
            fn(int)->int read = fn(int i)->int { return data[i] + x; };
            coroutine<fn(int)->void> task = coroutine.create(Add);
            coroutine.resume(task, read(1));
            coroutine.resume(task, 0);
            return Label(value);
        }
        int Divide(int n) { return 10 / n; }
        export int Fault(int n) { return 3 + Divide(n); }
    )nc";
    auto mixed = Program::Compile(mixedSource, err, "mixed.nc", false, JitOptions());
    Check(mixed && mixed->Run().ok(), "closure and coroutine setup " + err.message);
    for (int n = 0; n < 20; ++n)
    {
        const auto result = mixed->Call("Dispatch", {i(n)});
        Check(result.ok() && result.value.asString() == "answer=" + std::to_string(n + 10),
            "closure and coroutine result " + result.error.message);
    }
    const auto mixedStats = mixed->GetJitStats();
    Check(mixedStats.directCalls >= 20 && mixedStats.resumedEntries >= 20 && !mixedStats.guardFailures,
        "closure and coroutine native continuations");
    auto reference = Program::Compile(mixedSource, err);
    Check(reference && reference->Run().ok(), "nested error setup");
    const auto expectedFault = reference->Call("Fault", {i(0)});
    const auto fault = mixed->Call("Fault", {i(0)});
    Check(!fault.ok() && !expectedFault.ok() && fault.error.message == expectedFault.error.message &&
        fault.error.line == expectedFault.error.line && mixed->GetJitStats().guardFailures == 1,
        "nested guard restores callee");
    for (bool enabled : {false, true})
    {
        auto paused = Program::Compile("int Twice(int x){return x*2;} sleep(1); int v=Twice(9);", err,
            "sleep.nc", false, enabled ? JitOptions() : CompileOptions());
        Check(paused && paused->Run().suspended(), "sleep");
        const auto beforeResume = paused->GetJitStats();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        auto resumed = paused->Resume(1.0);
        CheckFixedCode(beforeResume, paused->GetJitStats(), "no compilation on resume");
        Check(resumed.ok() && !resumed.suspended() &&
            paused->GetJitStats().nativeCalls == beforeResume.nativeCalls + (enabled ? 1u : 0u) &&
            paused->GetJitStats().resumedEntries == (enabled ? 1u : 0u), "resume same mode " + std::to_string(enabled) + " " + resumed.error.message);
    }
    const auto stats = program->GetJitStats();
    std::printf("C1 PASS checks=%d functions=%llu calls=%llu bytes=%zu\n", checks,
        static_cast<unsigned long long>(stats.compiledFunctions),
        static_cast<unsigned long long>(stats.nativeCalls), stats.codeBytes);
}
}

int main()
{
    try { Run(); return 0; }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "C1 FAIL after %d checks: %s\n", checks, error.what());
        return 1;
    }
}
