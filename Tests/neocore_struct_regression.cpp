#include "NeoCore.h"
#include "NeoCoreCompiler.h"

#include <cstdio>
#include <string>
#include <vector>

static int checks = 0;
static int failures = 0;

static void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition)
    {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label.c_str());
    }
}

static NeoCore::Result Invoke(const std::string& source, const std::string& label, bool debug)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, label, debug);
    Check(program != nullptr, label + " compile: " + error.message);
    if (!program)
    {
        NeoCore::Result result;
        result.error = error;
        return result;
    }
    NeoCore::Result result = program->Call("Probe");
    Check(result.ok(), label + " execute: " + result.error.message);
    return result;
}

static void ExpectInt(const char* source, std::int64_t expected, const char* label, bool debug)
{
    const NeoCore::Result result = Invoke(source, label, debug);
    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == expected,
        std::string(label) + " result");
}

static void ExpectFloat(const char* source, double expected, const char* label, bool debug)
{
    const NeoCore::Result result = Invoke(source, label, debug);
    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::Float && result.value.asFloat() == expected,
        std::string(label) + " result");
}

static void ExpectString(const char* source, const char* expected, const char* label, bool debug)
{
    const NeoCore::Result result = Invoke(source, label, debug);
    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::String && result.value.asString() == expected,
        std::string(label) + " result");
}

static void CheckReturnedRecords(bool debug)
{
    const char* source = R"nc(
        struct Part { int n; };
        struct Row { Part part; list<int> shared; };
        struct Reader { fn()->Row read; };
        Row original = Row(Part(7), [1]);
        list<Row> rows = [original];
        map<int,Row> table = {1:original};
        Row FromGlobal(){ return original; }
        Row FromList(){ return rows[0]; }
        Row FromMap(){ return table[1]; }
        Row Relay(int n){ if(n==0) return FromGlobal(); return Relay(n-1); }
        Row Identity(Row value){ return value; }
        export int Probe(){
            Row saved = FromGlobal();
            fn()->Row capture = fn()->Row { return saved; };
            Reader reader = Reader(FromList);
            Row a = Relay(3);
            Row b = reader.read();
            Row c = Identity(FromMap());
            Row d = capture();
            Row e = d;
            a.part.n=11; b.part.n=12; c.part.n=13; d.part.n=14; e.part.n=15;
            if(original.part.n!=7 || rows[0].part.n!=7 || table[1].part.n!=7) return -1;
            if(saved.part.n!=7 || capture().part.n!=7 || d.part.n!=14) return -2;
            e.shared[0]=20;
            return a.part.n+b.part.n+c.part.n+d.part.n+e.part.n+original.shared[0];
        }
    )nc";
    ExpectInt(source, 85, "returned records isolate nested fields and share collections", debug);
    NeoCore::Error error;
    std::vector<std::uint8_t> image;
    Check(NeoCore::Program::CompileImage(source, image, error, "returns.nc", debug),
        "save returned records: " + error.message);
    auto program = NeoCore::Program::LoadImage(image, error);
    Check(program != nullptr, "load returned records: " + error.message);
    if (!program) return;
    const auto result = program->Call("Probe");
    Check(result.ok() && result.value.asInt() == 85, "returned records after image reload");
}

static void CheckArgumentSnapshots(bool debug)
{
    const char* source = R"nc(
        struct Part { int hp; };
        struct Item { Part part; string name; };
        int Read(Item a,int b){ return a.part.hp*100+b; }
        int Pair(Item a,Item b){ return a.part.hp*100+b.part.hp; }
        int Edit(Item a,Item b){ b.part.hp++; return Pair(a,b); }
        int FromOut(Item a,bool found){ return found && a.name=="old" ? a.part.hp : -1; }
        int Id(int n){ return n; }
        export int Probe(){
            Item a=Item(Part(10),"old");
            if(Read(a,a.part.hp=7)!=1007 || a.part.hp!=7) return -1;
            if(Read(a,Id(a.part.hp++))!=707 || a.part.hp!=8) return -2;
            if(Pair(a,a=Item(Part(12),"old"))!=812 || a.part.hp!=12) return -3;
            if(Edit(a,a)!=1213 || a.part.hp!=12) return -4;
            map<int,Item> items={1:Item(Part(19),"new")};
            if(FromOut(a,items.try_get(1,out a))!=12 || a.name!="new") return -5;
            return a.part.hp;
        }
    )nc";
    ExpectInt(source, 19, "struct argument snapshots across later writes and out", debug);
    NeoCore::Error error;
    std::vector<std::uint8_t> image;
    Check(NeoCore::Program::CompileImage(source, image, error, "snapshots.nc", debug), "save argument snapshots");
    auto program = NeoCore::Program::LoadImage(image, error);
    Check(program != nullptr, "load argument snapshots: " + error.message);
    if (!program) return;
    const auto result = program->Call("Probe");
    Check(result.ok() && result.value.asInt() == 19, "argument snapshots after image reload");
}

static void CheckRowSnapshots(bool debug)
{
    const char* source = R"nc(
        import math;
        struct Part { int hp; };
        struct Row { int id; float x; Vector3 pos; string label; Part part; list<int> ids; };
        int Index(list<int> calls) { calls[0]++; return 0; }
        int Change(list<Row> alias) {
            alias[0].id=90;
            alias[0].pos.x=88.0;
            alias[0].label="changed";
            alias[0].part.hp=99;
            alias[0].ids[0]=17;
            return 1;
        }
        export int Probe(){
            list<Row> rows=[Row(7,4,Vector3(3,4,5),"old",Part(5),[6])];
            list<int> calls=[0];
            Row saved=rows[Index(calls)];
            if(Change(rows)+saved.id!=8 || saved.pos.x!=3.0 || saved.label!="old") return -1;
            if(calls[0]!=1 || rows[0].id!=90 || saved.id!=7) return -2;
            rows[0].id=7;
            foreach(Row r in rows) {
                Change(rows);
                if(r.id!=7 || rows[0].id!=90) return -3;
            }
            rows[0].part.hp=3;
            rows[0].ids[0]=4;
            Row nested=rows[0];
            Change(rows);
            if(nested.part.hp!=3 || nested.ids[0]!=17) return -4;
            Row writable=rows[0];
            writable.id++;
            if(rows[0].id!=90 || writable.id!=91) return -5;
            Row captured=rows[0];
            fn()->int get=fn()->int{return captured.id;};
            rows[0].id=22;
            if(get()!=90) return -6;
            array<float> output=array<float>(0,0.0);
            Vector3 total;
            foreach(Row r in rows){
                total=total+r.pos;
                output.append(math.sqrt(r.x));
                output.append(r.part.hp);
                output.append(r.ids.len());
                output[0]=output[0]+r.pos.y;
            }
            if(total.x!=88.0 || output[0]!=6.0 || output[1]!=99.0 || output[2]!=1.0) return -7;
            Row last=rows[0];
            rows.clear();
            return last.id+int(last.pos.x);
        }
    )nc";
    ExpectInt(source, 110, "list row field snapshots", debug);
    NeoCore::Error error;
    std::vector<std::uint8_t> image;
    Check(NeoCore::Program::CompileImage(source, image, error, "rows.nc", debug), "save list row snapshots");
    auto program = NeoCore::Program::LoadImage(image, error);
    Check(program != nullptr, "load list row snapshots: " + error.message);
    if (!program) return;
    const auto result = program->Call("Probe");
    Check(result.ok() && result.value.asInt() == 110, "list row snapshots after image reload");
}

static void CheckDetachedRecords(bool debug)
{
    const char* source = R"nc(
        import system;
        struct Part { int n; };
        struct Row { Part part; string name; list<int> ids; };
        Row Take(list<Row> rows){return rows.pop();}
        export int Probe(){
            list<int> ids=[3];
            Row seed=Row(Part(7),"before",ids);
            list<Row> rows=[];
            rows.resize(3,seed);
            rows[0].part.n=11;
            rows[1].part.n=22;
            rows.swap(0,1);
            Row first=rows.remove(0);
            Row last=Take(rows);
            Row other=rows.remove_swap(0);
            if(rows.len()!=0 || first.part.n!=22 || last.part.n!=7 || other.part.n!=11) return -1;
            Row copy=first;
            first.part.n=99;
            first.name="after";
            first.ids[0]=8;
            if(copy.part.n!=22 || copy.name!="before" || seed.part.n!=7 || other.ids[0]!=8) return -2;
            Row decoded=system.jsonDecode<Row>("{\"part\":{\"n\":4},\"name\":\"ok\",\"ids\":[5]}");
            Row saved=decoded;
            decoded.part.n=42;
            decoded.ids[0]=6;
            if(saved.part.n!=4 || saved.ids[0]!=6) return -3;
            Row fallback=system.jsonDecodeOr<Row>("bad",seed);
            fallback.part.n=111;
            if(seed.part.n!=7 || system.jsonError().len()==0) return -4;
            return saved.part.n+other.part.n+ids[0];
        }
    )nc";
    ExpectInt(source, 23, "detached rows keep nested values and share collection fields", debug);
    NeoCore::Error error;
    std::vector<std::uint8_t> image;
    Check(NeoCore::Program::CompileImage(source, image, error, "detached.nc", debug), "save detached rows");
    auto p=NeoCore::Program::LoadImage(image, error);
    Check(p!=nullptr, "load detached rows: " + error.message);
    if (!p) return;
    p->SetDeferredDestruction(true);
    const auto before=p->GetObjectStats();
    const auto result=p->Call("Probe");
    Check(result.ok() && result.value.asInt()==23, "detached rows after image reload");
    p->CollectGarbage(true);
    const auto after=p->GetObjectStats();
    Check(after.plainRecords.Outstanding()==before.plainRecords.Outstanding() &&
        after.ownedRecords.Outstanding()==before.ownedRecords.Outstanding(), "detached rows released");
}

static void CheckExecution(bool debug)
{
    ExpectFloat("struct S{int x;float y;};export float Probe(){S s=S(2,3);return s.x+s.y;}",
        5.0, "constructor field promotion", debug);
    ExpectInt("struct S{int x;float y;bool active;string name;list<int> values;};export int Probe(){S s;if(s.x==0&&s.y==0.0&&!s.active&&s.name==null&&s.values==null)return 1;return 0;}",
        1, "scalar and reference field defaults", debug);
    ExpectInt("struct S{int x;float y;};export int Probe(){S s=S();s.x=3;return s.x+int(s.y);}",
        3, "empty constructor defaults", debug);
    ExpectInt("struct Empty{};export int Probe(){Empty a;Empty b=Empty();a=b;return 1;}",
        1, "empty struct values", debug);
    ExpectInt("struct I{int x;};struct O{I inner;bool active;};export int Probe(){O o;o.inner.x=4;if(o.active)return 99;return o.inner.x;}",
        4, "recursive default construction", debug);
    ExpectInt("struct S{string name;float fraction;list<int> values;};export int Probe(){S s=S(null,2,null);if(s.name==null&&s.fraction==2.0&&s.values==null)return 1;return 0;}",
        1, "reference constructor fields accept null", debug);
    ExpectInt("const int NO_TARGET=-1;struct S{int version=3;int gold;int target=NO_TARGET;int mode=1*2+1;bool on=true;};"
        "export int Probe(){S s;S t=S();int on=0;if(s.on)on=1;return s.version*10000+s.gold*1000+(s.target+1)*100+s.mode*10+on+t.version;}",
        30034, "declared field defaults apply to declarations and the empty constructor", debug);
    ExpectFloat("struct S{float best=999.0;float ratio=2;};export float Probe(){S s;return s.best+s.ratio;}", 1001.0, "float field defaults widen integers", debug);
    ExpectString("const string NAME=\"ab\\tc\";struct S{string name=NAME;string label=\"x\\\"y\";};export string Probe(){S s;return s.name..s.label;}",
        "ab\tcx\"y", "string field defaults keep escapes", debug);
    ExpectFloat("struct S{Vector3 spawn=Vector3(0,1.5,-2);Quaternion q;Vector2 uv=Vector2();};export float Probe(){S s;return s.spawn.y*10+s.spawn.z+s.q.w+s.uv.x;}",
        14.0, "vector field defaults and the identity quaternion", debug);
    ExpectInt("struct I{int slots=20;};struct O{I inner;int n=5;};export int Probe(){O o=O();return o.inner.slots+o.n;}", 25, "nested struct defaults", debug);
    ExpectInt("struct S{int a=7;int b;};export int Probe(){S s=S(1,2);return s.a*10+s.b;}", 12, "positional constructor still sets every field", debug);
    ExpectFloat("struct S{float x;};export float Probe(){S s=S(1);s.x=2;s.x+=3;return s.x;}",
        5.0, "field assignment materializes float", debug);
    ExpectInt("struct S{int x;};export int Probe(){S s=S(2);int a=s.x++;int b=++s.x;s.x*=3;s.x-=1;return a*100+b*10+s.x;}",
        251, "field compound and increment values", debug);
    ExpectInt("struct S{int x;};S Make(){return S(7);}export int Probe(){return Make().x+S(3).x;}",
        10, "temporary struct field reads", debug);

    // 모든 값 전달 경계에서 복사하여 호출자와 복사본의 필드가 독립적인지 확인한다.
    ExpectInt("struct S{int x;};export int Probe(){S a=S(1);S b=a;b.x=2;return a.x*10+b.x;}",
        12, "declaration copy", debug);
    ExpectInt("struct S{int x;};export int Probe(){S a=S(1);S b=S(0);b=a;a.x=3;return a.x*10+b.x;}",
        31, "assignment copy", debug);
    ExpectInt("struct S{int x;};void Change(S s){s.x=9;}export int Probe(){S s=S(1);Change(s);return s.x;}",
        1, "by-value argument copy", debug);
    ExpectInt("struct S{int x;};S Make(){S s=S(1);return s;}export int Probe(){S s=Make();s.x+=1;return s.x;}",
        2, "returned local struct lifetime", debug);
    ExpectInt("struct S{int x;};S source=S(1);S Read(){return source;}export int Probe(){S copy=Read();copy.x=9;return source.x*10+copy.x;}",
        19, "returned global value copy", debug);
    ExpectInt("struct I{int x;};struct O{I inner;};export int Probe(){I i=I(1);O o=O(i);i.x=7;return i.x*10+o.inner.x;}",
        71, "constructor copies nested value", debug);
    ExpectInt("struct I{int x;};struct O{I inner;};export int Probe(){O a=O(I(1));O b=a;b.inner.x=2;return a.inner.x*10+b.inner.x;}",
        12, "nested declaration deep copy", debug);
    ExpectInt("struct I{int x;};struct O{I inner;};export int Probe(){O a=O(I(1));O b=O(I(0));b.inner=a.inner;a.inner.x=3;return a.inner.x*10+b.inner.x;}",
        31, "nested field assignment copy", debug);
    ExpectString("struct S{string text;};export string Probe(){S a=S(\"old\");S b=a;b.text=\"new\";return a.text..\"|\"..b.text;}",
        "old|new", "string field value copy", debug);
    ExpectString("struct S{string text;};S source=S(\"old\");S Read(){return source;}export string Probe(){S a=Read();source=S(\"new\");return a.text;}",
        "old", "string field return independence", debug);
    ExpectInt("struct I{int x;};struct O{I inner;};export int Probe(){O o=O(I(3));o=o;return o.inner.x;}",
        3, "whole value self assignment", debug);

    ExpectInt("struct S{int x;};S g=S(1);int Replace(){g=S(9);return 0;}int Read(S s,int unused){return s.x;}export int Probe(){return Read(g,Replace());}",
        1, "argument snapshot before whole replacement", debug);
    ExpectInt("struct S{int x;};S g=S(1);int Change(){g.x=9;return 0;}int Read(S s,int unused){return s.x;}export int Probe(){return Read(g,Change());}",
        1, "argument snapshot before field mutation", debug);
    ExpectInt("struct S{int x;};struct Pair{S first;int second;};S g=S(1);int Replace(){g=S(9);return 2;}export int Probe(){Pair p=Pair(g,Replace());return p.first.x*10+p.second;}",
        12, "constructor argument snapshot", debug);
    ExpectInt("struct S{int x;};S g=S(1);S Next(){g=S(2);return g;}int Read(S a,S b){return a.x*10+b.x;}export int Probe(){return Read(g,Next());}",
        12, "each struct argument has its own snapshot", debug);
    ExpectFloat("struct S{float x;int y;};int i=1;int Change(){i=4;return 2;}export float Probe(){S s=S(i,Change());return s.x*10+s.y+i;}",
        16.0, "constructor preserves child promotion before global mutation", debug);
    ExpectInt("struct S{int x;};S Change(S s){s=S(9);return s;}export int Probe(){S s=S(1);S copy=Change(s);return s.x*10+copy.x;}",
        19, "whole parameter replacement leaves caller value unchanged", debug);
    ExpectInt("struct S{int x;};int Inc(int x){return ++x;}export int Probe(){S s=S(1);return Inc(s.x)*10+s.x;}",
        21, "field argument is a scalar value copy", debug);
    ExpectInt("struct S{int x;};export int Probe(){S s=S(1);s=S(5);s.x+=2;return s.x;}",
        7, "field writes after whole assignment", debug);
    ExpectInt("struct I{int x;};struct O{I inner;};export int Probe(){O o=O(I(1));o.inner=I(5);o.inner.x+=2;return o.inner.x;}",
        7, "field writes after nested assignment", debug);
    ExpectInt("struct I{int x;};struct O{I inner;};export int Probe(){O o=O(I(1));I copy=o.inner;o=O(I(5));copy.x+=2;return o.inner.x*10+copy.x;}",
        53, "nested copy stays independent after root replacement", debug);
    ExpectInt("struct S{int x;};S Change(S a,S b){a.x=3;b.x+=a.x;return b;}export int Probe(){S s=S(1);S result=Change(s,s);return s.x*10+result.x;}",
        14, "repeated struct arguments have independent storage", debug);
    ExpectInt("struct I{int x;};struct O{I inner;};int Change(I i,O o){o=O(I(5));i.x+=2;return i.x*10+o.inner.x;}export int Probe(){O o=O(I(1));return Change(o.inner,o)*10+o.inner.x;}",
        351, "nested and root arguments are independent values", debug);
    ExpectInt("struct S{int x;};S Inc(S s){s.x++;return s;}S Relay(S s){return Inc(s);}export int Probe(){S s=S(1);S result=Relay(s);return result.x*10+s.x;}",
        21, "forwarded struct values do not mutate the caller", debug);
    ExpectInt("struct S{int x;};int Local(S s){s.x=9;return s.x;}export int Probe(){S s=S(1);return Local(s)*10+s.x;}",
        91, "field update in a by-value struct parameter", debug);
    ExpectInt("struct S{int x;};export int Probe(){S s=S(1);int result=0;{S s=S(9);result=s.x;}return result*10+s.x;}",
        91, "shadowed struct roots retain separate storage", debug);
    ExpectInt("struct S{int x;};S g=S(1);int Replace(){g=S(9);return 0;}int Read(int x,int unused){return x;}export int Probe(){return Read(g.x,Replace());}",
        1, "field value argument snapshots before source replacement", debug);
    ExpectInt("struct S{int x;int y;};export int Probe(){S s=S(1,2);S t=S(3,4);s.x=(s=t).y;return s.x*10+s.y;}",
        44, "field target resolved after whole assignment RHS", debug);
    ExpectInt("struct I{int x;int y;};struct O{I inner;};export int Probe(){O o=O(I(1,2));I t=I(3,4);o.inner.x=(o.inner=t).y;return o.inner.x*10+o.inner.y;}",
        44, "nested field target resolved after RHS", debug);
    ExpectInt("struct S{string x;};export int Probe(){S s=S(\"a\");s=S(\"b\");s.x=null;if(s.x==null)return 1;return 0;}",
        1, "reference field write after replacement", debug);
    ExpectString("struct S{string text;};export string Probe(){S s=S(\"a\");string copy=s.text;s=S(\"b\");s.text=\"c\";return copy..s.text;}",
        "ac", "string field copy survives root replacement", debug);
    ExpectFloat("struct Position{float x;float y;};struct Particle{Position position;int age;};Particle Advance(Particle p,float dt){p.position.x+=dt;p.age+=1;return p;}export float Probe(){Particle p=Particle(Position(1,2),0);Particle copy=p;p=Particle(Position(10,20),3);p.position.x+=2;p=Advance(p,0.5);if(p.age!=4||copy.position.x!=1.0)return -1.0;return p.position.x;}",
        12.5, "particle update returns a new value", debug);
    ExpectInt("struct S{int x;};export int Probe(){S s=S(1);return s.x;}// trailing comment without newline",
        1, "generated helpers after final line comment", debug);
    ExpectInt("struct S{int clone;int assign;};int __neocore_1=5;export int Probe(){S s=S(1,2);s=S(3,4);s.clone+=__neocore_1;return s.clone*10+s.assign;}",
        84, "field and helper-like user names remain distinct", debug);
}

static void CheckConditionalFieldDefaults(bool debug)
{
    ExpectInt("struct S{int f=true?7:1/0;};export int Probe(){S s;return s.f;}",
        7, "true field default skips division in false arm", debug);
    ExpectInt("const int SEVEN=7;struct S{int f=false?1/0:SEVEN;};export int Probe(){S s;return s.f;}",
        7, "false field default skips division in true arm", debug);
    ExpectFloat("struct S{Vector3 v=true?Vector3(7,2,3):Vector3(1/0,0,0);};export float Probe(){S s;return s.v.x;}",
        7.0, "constant vector constructors are allowed in both arms", debug);

    const struct { const char* source; const char* reason; } invalid[] = {
        {"int Read(){return 6;}\nstruct S{int f=true?7:Read();};", "cannot call this function"},
        {"int n=6;\nstruct S{int f=false?n:7;};", "non-constant variable 'n'"},
        {"int Read(){return 6;}\nstruct S{int f=true?7:(false?Read():3);};", "cannot call this function"},
        {"\nstruct S{float f=true?7.0:Vector3(1,2,3).x;};", "constant expression"},
        {"\nstruct S{int f=true?1/0:7;};", "division by zero in constant expression"}
    };
    for (const auto& test : invalid)
    {
        NeoCore::Error error;
        const auto program = NeoCore::Program::Compile(test.source, error, "conditional_field.nc", debug);
        Check(!program && error.line == 2 && error.message.find(test.reason) != std::string::npos,
            std::string(test.source) + " expected " + test.reason + ", got: " + error.message);
    }
}

static void CheckRejections(bool debug)
{
    const struct { const char* source; const char* label; } invalid[] = {
        {"struct A{int x;};struct B{int x;};A a=B(1);", "nominal initialization mismatch"},
        {"struct A{int x;};struct B{int x;};A a=A(1);B b=B(2);a=b;", "nominal assignment mismatch"},
        {"struct A{int x;};struct B{int x;};void F(A a){}F(B(1));", "nominal argument mismatch"},
        {"struct A{int x;};struct B{int x;};A F(){return B(1);}", "nominal return mismatch"},
        {"struct S{S child;};", "direct recursive values"},
        {"struct A{B child;};struct B{A child;};", "mutual recursive values"},
        {"struct S{S? child;};", "nullable marker in a field"},
        {"struct S{int x;int x;};", "duplicate field"},
        {"struct S{int x;};struct S{float y;};", "duplicate struct definition"},
        {"struct S{void x;};", "void field"},
        {"struct S{null x;};", "bare null field"},
        {"struct S{int& x;};", "reference field"},
        {"struct S{int32 x;};", "int32 field"},
        {"struct S{float32 x;};", "float32 field"},
        {"struct S{any x;};", "dynamic field"},
        {"struct S{const int x;};", "field modifier"},
        {"struct S{int Method(){return 1;}};", "struct method"},
        {"void F(){struct S{int x;};}", "local struct definition"},
        {"struct S{int x;};S? s=null;", "nullable struct declaration"},
        {"struct S{int x;int y;};S s=S(1);", "constructor missing argument"},
        {"struct S{int x;};S s=S(1,2);", "constructor excess argument"},
        {"struct S{int x;};S s=S(1.5);", "constructor narrowing"},
        {"struct S{int x;};S s=S(null);", "nonnullable field initialization"},
        {"struct S{int a=7;int b;};S s=S(1);", "declared defaults do not shorten the positional constructor"},
        {"struct S{list<int> a=[];};", "collection field default"},
        {"int v=3;struct S{int a=v;};", "non-constant field default"},
        {"struct S{int a=1.5;};", "field default narrowing"},
        {"struct S{int a=true;};", "field default type mismatch"},
        {"struct S{Vector3 v=Vector3(1);};", "vector default component count"},
        {"struct S{string s=\"a\"..\"b\";};", "string default expression"},
        {"struct I{int x;};struct S{I i=I();};", "struct field default"},
        {"struct S{int x;};S s=S(1);s.x=1.5;", "field assignment narrowing"},
        {"struct S{int x;};S s=S(1);s.x+=1.5;", "field compound narrowing"},
        {"struct S{int x;};S s=S(1);s.missing=2;", "unknown field write"},
        {"struct S{int x;};S s=S(1);int x=s.missing;", "unknown field read"},
        {"struct S{int x;};S a=S(1);S b=S(1);bool eq=a==b;", "struct equality"},
        {"struct S{int x;};S a=S(1);S b=S(1);bool eq=a!=b;", "struct inequality"},
        {"struct S{int x;};S s=S(1);s+=s;", "struct arithmetic"},
        {"struct S{int x;};S& r=S(1);", "temporary whole struct reference"},
        {"struct S{int x;};S value=S(1);S& alias=value;", "named whole struct reference"},
        {"struct S{int x;};S value=S(1);int& alias=value.x;", "named field reference"},
        {"struct S{int x;};void Change(S& value){value.x=2;}", "struct reference parameter"},
        {"struct S{int x;};void Change(int& value){value=2;}", "scalar reference parameter"},
        {"struct S{int x;};int& r=S(1).x;", "temporary field reference"},
        {"struct S{int x;};S Make(){return S(1);}int& r=Make().x;", "returned temporary field reference"},
        {"struct S{int x;};void Set(int& x){x=2;}Set(S(1).x);", "temporary field reference argument"},
        {"struct S{int x;};S(1).x=2;", "temporary field assignment"},
        {"struct S{int x;};S Make(){return S(1);}Make().x++;", "temporary field increment"},
        {"struct S{int x;};S s=S(1);float& r=s.x;", "field reference requires exact type"},
        {"struct S{int x;};S& F(){S s=S(1);return s;}", "escaping struct reference return"},
        {"struct S{int x;};int S(){return 1;}", "function conflicts with struct name"}
    };
    for (const auto& item : invalid)
    {
        NeoCore::Error error;
        const std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(item.source, error, item.label, debug);
        Check(!program && !error.ok(), std::string("reject ") + item.label);
    }
}

static void CheckHostBoundary(bool debug)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(
        "struct S{int x;};int zero=0;int invalid=1/zero;export S Probe(){return S(1);}",
        error, "host struct return preflight", debug);
    Check(program != nullptr, "host struct return source compiles: " + error.message);
    if (program)
    {
        const NeoCore::Result result = program->Call("Probe");
        Check(!result.ok() && result.error.message.find("division by zero") != std::string::npos,
            "supported host struct return preserves initialization errors");
        const NeoCore::Result initialized = program->Run();
        Check(!initialized.ok() && initialized.error.message.find("division by zero") != std::string::npos,
            "failed struct global initialization is retained");
    }
    program = NeoCore::Program::Compile("struct S{int x;};export S Probe(){return S(7);}", error,
        "host struct return", debug);
    Check(program != nullptr, "host struct value compiles");
    if (program)
    {
        const NeoCore::Result structure = program->Call("Probe");
        Check(structure.ok() && structure.value.kind() == NeoCore::Scalar::Kind::Struct &&
            structure.value.Count() == 1 && structure.value.At(0).asInt() == 7, "host receives typed struct fields");
    }
    program = NeoCore::Program::Compile(
        "struct S{int x;};int zero=0;int invalid=1/zero;export void Whole(S s){}",
        error, "host struct parameter preflight", debug);
    Check(program != nullptr, "host struct parameter source compiles: " + error.message);
    if (program)
    {
        const NeoCore::Result value = program->Call("Whole", {NeoCore::Scalar::Int(1)});
        Check(!value.ok() && value.error.message.find("requires S") != std::string::npos,
            "host scalar cannot initialize a struct parameter");
    }
}

static void CheckDiagnostics(bool debug)
{
    const std::string badField =
        "struct S{int x;};\n"
        "export int Probe(){\n"
        " S s=S(1);\n"
        " return s.missing;\n"
        "}\n";
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(badField, error, "original_field_line.nc", debug);
    Check(!program && error.line == 4 && error.sourceName == "original_field_line.nc",
        "field diagnostic retains original source line");

    const std::string badRhs =
        "struct S{\n"
        " int value;\n"
        "};\n"
        "export int Probe(){\n"
        " S s=S(1);\n"
        " int zero=0;\n"
        " s.value=1/zero;\n"
        " return s.value;\n"
        "}\n";
    program = NeoCore::Program::Compile(badRhs, error, "original_field_rhs.nc", debug);
    Check(program != nullptr, "runtime field RHS source compiles: " + error.message);
    if (program)
    {
        const NeoCore::Result result = program->Call("Probe");
        Check(!result.ok() && result.error.message.find("division by zero") != std::string::npos &&
            result.error.sourceName == "original_field_rhs.nc", "field RHS reports the original runtime error");
        if (debug)
            Check(result.error.line == 7 || result.error.message.find("Line(7)") != std::string::npos,
                "runtime field RHS retains original line after helper generation: " + result.error.message);
    }
    const std::string multiLine =
        "int zero=0;\n"
        "export int Probe(){\n"
        " return 1 +\n"
        "   (8 / zero);\n"
        "}\n";
    program = NeoCore::Program::Compile(multiLine, error, "multiline_expression.nc", debug);
    Check(program != nullptr, "multiline scalar source compiles: " + error.message);
    if (program)
    {
        const NeoCore::Result result = program->Call("Probe");
        Check(!result.ok() && result.error.message.find("division by zero") != std::string::npos,
            "multiline scalar runtime failure");
        if (debug)
            Check(result.error.line == 4 || result.error.message.find("Line(4)") != std::string::npos,
                "multiline operation keeps its original line: " + result.error.message);
    }
}

int main()
{
    for (int mode = 0; mode < 2; ++mode)
    {
        const bool debug = mode != 0;
        CheckExecution(debug);
        CheckReturnedRecords(debug);
        CheckArgumentSnapshots(debug);
        CheckRowSnapshots(debug);
        CheckDetachedRecords(debug);
        CheckConditionalFieldDefaults(debug);
        CheckRejections(debug);
        CheckHostBoundary(debug);
        CheckDiagnostics(debug);
    }
    std::printf("NeoCore struct regression: %d/%d passed\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
