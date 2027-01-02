#include "NeoCore.h"

#include <algorithm>
#include <cstdio>
#include <string>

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

static NeoCore::Result Invoke(const char* source, const char* label, bool debug)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, label, debug);
    Check(program != nullptr, std::string(label) + " compile: " + error.message);
    if (!program)
    {
        NeoCore::Result result;
        result.error = error;
        return result;
    }
    NeoCore::Result result = program->Call("Probe");
    Check(result.ok(), std::string(label) + " execute: " + result.error.message);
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

static void CheckDeclarationSpacing(bool debug)
{
    const struct { const char* label; const char* source; int expected; } cases[] = {
        {"global collections", R"(
            list<int> values=[2];
            map<string,list<int>> rows={"first":values};
            export int Probe(){return rows["first"][0];}
        )", 2},
        {"local arrays and sets", R"(
            import system;
            export int Probe(){
                array<int> values=array<int>(1,4);
                array32<int> small=array32<int>(1,5);
                set<int> keys=set<int>([6]);
                return values[0]*100+small[0]*10+keys.len();
            }
        )", 451},
        {"nested collection parameters", R"(
            int Read(map<string,list<int>> groups,list<list<int>> rows){
                return groups["x"][0]+rows[1][0];
            }
            export int Probe(){return Read({"x":[4]},[[5],[6]]);}
        )", 10},
        {"collection return type", R"(
            list<int> Make(){return [17];}
            export int Probe(){return Make()[0];}
        )", 17},
        {"collection foreach variable", R"(
            export int Probe(){
                int sum=0;
                list<list<int>> rows=[[7],[11]];
                foreach(list<int> row in rows)sum+=row[0];
                return sum;
            }
        )", 18}
    };
    for (const auto& sample : cases)
    {
        const std::string label = sample.label;
        ExpectInt(sample.source, sample.expected, (label + " with space").c_str(), debug);
        std::string compact = sample.source;
        for (std::size_t pos = compact.find("> "); pos != std::string::npos; pos = compact.find("> ", pos + 1))
            compact.erase(pos + 1, 1);
        ExpectInt(compact.c_str(), sample.expected, (label + " without space").c_str(), debug);
    }
}

static void CheckListIndexDiagnostics(bool debug)
{
    const struct { const char* statement; const char* reason; } cases[] = {
        {"list<int> x=[9];x[-1]=9;", "list index out of range on assign"},
        {"list<string> x=[];x[0]=\"z\";", "list index out of range on assign"},
        {"list<int> x=[];print(x[0]);", "list index out of range on read"},
        {"list<string> x=[];print(x[0]);", "list index out of range on read"},
        {"list<int> x=[9];x.append(1,2);", "list append index out of range"},
        {"list<int> x=null;x.append(1);", "cannot call 'list.append' on a null list"},
        {"list<int> x=null;x.pop();", "cannot call 'list.pop' on a null list"},
        {"list<int> x=[];x.pop();", "cannot pop an empty list"},
        {"list<int> x=[1,2];foreach(int i in x)x.append(i);", "collection was modified during foreach"},
        {"list<int> x=[1,2];foreach(int i in x)x.pop();", "collection was modified during foreach"},
        {"list<int> x=[9];x.insert(-1,1);", "list insert index out of range"},
        {"list<int> x=[];x.swap(0,0);", "list swap index out of range"},
        {"list<int> x=[9];x.swap(-1,-1);", "list swap index out of range"},
        {"array<int> x=array<int>(1,9);x[-1]=9;", "array index out of range on assign"}
    };
    for (const auto& test : cases)
    {
        NeoCore::Error error;
        auto p = NeoCore::Program::Compile(std::string("export void Probe(){\n") + test.statement + "\n}", error, "indices.nc", debug);
        Check(bool(p), std::string(test.statement) + ": " + error.message);
        if (!p) continue;
        const auto r = p->Call("Probe");
        Check(!r.ok() && r.error.message.find(test.reason) != std::string::npos && (!debug || r.error.line == 2),
            std::string(test.statement) + ": " + r.error.message);
    }
}

static void CheckIntegerListEnds(bool debug)
{
    ExpectInt(R"nc(
        list<int> values=[1,2,3,4];
        int calls=0;
        list<int> Get(){calls+=1;return values;}
        export int Probe(){
            list<int> alias=values;
            Get().append(alias[0]+4294967296);
            if(alias.pop()!=4294967297 || calls!=1)return -1;
            for(int i in 0,1025)alias.append(-4294967296-i);
            for(int i in 0,1025)if(values.pop()!=-4294967296-1024+i)return -2;
            values.append(alias.pop());
            alias.pop();
            values.append(8,1);
            if(values.len()!=4 || values[1]!=8)return -3;
            return alias.pop()*100+values.pop()*10+alias.pop();
        }
    )nc", 328, "integer list growth, alias, nested and discarded pop, indexed append", debug);
}

static void CheckListSwap(bool debug)
{
    ExpectInt(R"nc(
        int trace=0;
        list<int> values=[1,2,3];
        list<int> Rows(){trace=trace*10+1;return values;}
        int Index(int n){trace=trace*10+n;return n-2;}
        export int Probe(){
            Rows().swap(Index(2),Index(3));
            if(trace!=123 || values.len()!=3) return -1;
            foreach(int n in values) values.swap(2,2);
            return values[0]*100+values[1]*10+values[2];
        }
    )nc", 213, "list swap evaluates the receiver and indices once in order", debug);
    ExpectInt(R"nc(
        int Add(int n){return n+10;}
        export int Probe(){
            list<Vector4> v=[Vector4(1,2,3,4),Vector4(5,6,7,8)];
            v.swap(1,0);
            if(v[0].x!=5 || v[0].w!=8 || v[1].z!=3 || v[1].w!=4) return -1;
            list<Quaternion> q=[Quaternion(1,2,3,4),Quaternion(5,6,7,8)];
            q.swap(0,1);
            if(q[0].w!=5 || q[0].z!=8 || q[1].w!=1 || q[1].z!=4) return -2;
            list<string> names=["hello",null];
            names.swap(0,1);
            if(names[0]!=null || names[1]!="hello") return -3;
            list<int> held=[1];
            list<list<int>> nested=[held,[2]];
            nested.swap(0,1);
            held[0]=7;
            if(nested[0][0]!=2 || nested[1][0]!=7) return -4;
            list<fn(int)->int> f=[Add,null];
            f.swap(0,1);
            return f[1](5);
        }
    )nc", 15, "swap preserves both slots and reference identities", debug);
}

static void CheckLists(bool debug)
{
    ExpectInt("export int Probe(){list<int> a=[];return a.len();}", 0,
        "contextual empty list", debug);
    ExpectInt("export int Probe(){list<int> a=[1,2,3];return a.len()*100+a[0]*10+a[2];}", 313,
        "integer list literal and length", debug);
    ExpectFloat("export float Probe(){list<float> a=[1,2.5];return a[0]+a[1];}", 3.5,
        "float list literal promotes integer elements", debug);
    ExpectInt("export int Probe(){list<bool> a=[true,false];if(a[0]&&!a[1])return 1;return 0;}", 1,
        "boolean list literal", debug);
    ExpectString("export string Probe(){list<string> a=[\"a\",\"b\"];a[1]=\"c\";return a[0]..a[1];}", "ac",
        "string list values", debug);
    ExpectInt("export int Probe(){list<int> a=[];a.resize(3);a[1]=7;return a[0]+a[1]+a[2]+a.len();}", 10,
        "integer resize initializes every new element", debug);
    ExpectFloat("export float Probe(){list<float> a=[];a.resize(2);a[0]=3;return a[0]+a[1];}", 3.0,
        "float resize and writes retain float storage", debug);
    ExpectInt("export int Probe(){list<bool> a=[];a.resize(2);if(a[0]||a[1])return 99;a[1]=true;if(a[1])return 1;return 0;}", 1,
        "boolean resize initializes false", debug);
    ExpectInt("export int Probe(){list<int> a=[3,4,5];a.resize(1);a.resize(3);return a[0]*100+a[1]*10+a[2];}", 300,
        "resize preserves retained elements and resets growth", debug);
    ExpectInt("export int Probe(){list<int> a=[1,2];a.resize(0);return a.len();}", 0,
        "resize to zero", debug);
    ExpectString("export string Probe(){list<string> a=[\"a\"];a.resize(3,\"b\");return a[0]..a[1]..a[2];}", "abb",
        "string resize uses explicit nonnull fill", debug);
    ExpectFloat("export float Probe(){list<float> a=[];a.resize(2,1);return a[0]+a[1];}", 2.0,
        "resize fill materializes float promotion", debug);
    ExpectInt("int calls=0;int Fill(){calls++;return 7;}export int Probe(){list<int> a=[];a.resize(3,Fill());return a[0]+a[1]+a[2]+calls;}", 22,
        "resize fill evaluates once", debug);
    ExpectInt("export int Probe(){list<int> a=[1];list<int> b=a;b[0]=7;return a[0];}", 7,
        "list assignment aliases storage", debug);
    ExpectInt("void Change(list<int> a){a[0]=8;}export int Probe(){list<int> a=[1];Change(a);return a[0];}", 8,
        "list parameter aliases caller storage", debug);
    ExpectInt("list<int> values=[1];list<int> Read(){return values;}export int Probe(){list<int> a=Read();a[0]=9;return values[0];}", 9,
        "returned list aliases existing storage", debug);
    ExpectInt("export int Probe(){list<int> a=[1];list<int> b=a;b=[2];return a[0]*10+b[0];}", 12,
        "list rebinding does not replace another alias", debug);
    ExpectInt("void Change(list<int> a){a.resize(2);a[1]=5;}export int Probe(){list<int> a=[1];Change(a);return a.len()*10+a[1];}", 25,
        "resize is observable through list aliases", debug);
    ExpectInt("export int Probe(){list<int> a=[2];a[0]+=3;int old=a[0]++;return old*10+a[0];}", 56,
        "indexed integer assignment operators", debug);
    ExpectFloat("export float Probe(){list<float> a=[1.0];a[0]=2;a[0]+=3;return a[0];}", 5.0,
        "indexed float assignments materialize widening", debug);
    ExpectInt("int count=0;int Index(){count++;return 0;}export int Probe(){list<int> a=[3];int x=a[Index()];return x*10+count;}", 31,
        "list read evaluates the index once", debug);
}

static void CheckMaps(bool debug)
{
    ExpectInt(R"(
import system;
export int Probe(){
    map<string,list<int>> rows={};
    set<string> names=set<string>();
    for(int i in 0,512){
        string key="k"..string(i);
        rows[key]=[i];
        names.add(key);
    }
    map<string,list<int>> alias=rows;
    set<string> other=names;
    list<int> kept=rows["k511"];
    for(int i in 0,511){
        string key="k"..string(i);
        if(!alias.remove(key)||!other.remove(key))return -1;
    }
    kept[0]=23;
    if(rows.len()!=1||names.len()!=1||!names.contains("k511")||rows["k511"][0]!=23)return -2;
    if(rows.keys()[0]!="k511"||names.values()[0]!="k511")return -3;
    alias.clear();other.clear();
    for(int i in 0,128){string key="a"..string(i);rows[key]=[i];names.add(key);}
    int sum=0;
    foreach(string key,list<int> v in alias){if(!other.contains(key))return -4;sum+=v[0];}
    return sum+kept[0];
}
)", 8151, "map and set shrink preserve shared values and support regrowth", debug);
    ExpectInt(R"(
import system;
export int Probe(){
    map<string,int> rows={};
    set<string> other=set<string>();
    for(int i in 0,2048){rows["npc"..string(i)]=i;other.add("other"..string(i));}
    string saved=system.jsonEncode(rows);
    rows.clear();
    rows=system.jsonDecode<map<string,int>>(saved);
    if(rows.len()!=2048)return -1;
    for(int i in 0,2048){
        string key="npc"..string(i);
        if(!rows.contains(key)||rows[key]!=i||!other.contains("other"..string(i)))return -2;
        other.add(key);
    }
    rows={};
    for(int i in 0,2048)if(!other.remove("npc"..string(i)))return -3;
    other.clear();
    rows=system.jsonDecode<map<string,int>>(saved);
    return rows["npc2047"];
}
)", 2047, "JSON map keys survive clear, shared set ownership and reload", debug);
    ExpectInt("export int Probe(){map<string,int> m={};m[\"x\"]=2;m[\"x\"]=3;return m[\"x\"];}", 3,
        "map indexed insert and overwrite", debug);
    ExpectInt("export int Probe(){map<string,int> m={};m[\"x\"]=2;m[\"y\"]=4;return m.len();}", 2,
        "map length counts distinct keys", debug);
    ExpectInt("export int Probe(){map<int,int> m={1:2,-3:4};return m[1]*10+m[-3];}", 24,
        "integer map keys", debug);
    ExpectFloat("export float Probe(){map<string,float> m={};m[\"x\"]=2;return m[\"x\"];}", 2.0,
        "map float values promote on write", debug);
    ExpectInt("export int Probe(){map<int,bool> m={1:false};if(m[1])return 99;if(m.contains(1)&&!m.contains(2))return 1;return 0;}", 1,
        "false map value is present", debug);
    ExpectString("export string Probe(){map<string,string> m={\"x\":\"\"};if(m.contains(\"x\"))return m[\"x\"];return \"bad\";}", "",
        "empty string map value is present", debug);
    ExpectInt("import system;export int Probe(){map<string,string> m=system.jsonDecode<map<string,string>>(\"{\\\"x\\\":null}\");if(m.contains(\"x\")&&m[\"x\"]==null&&!m.contains(\"absent\"))return 1;return 0;}", 1,
        "present null differs from an absent key", debug);
    ExpectInt("export int Probe(){map<string,int> a={\"x\":1};map<string,int> b=a;b[\"x\"]=9;return a[\"x\"];}", 9,
        "map assignment aliases storage", debug);
    ExpectInt("void Change(map<string,int> m){m[\"x\"]=6;}export int Probe(){map<string,int> m={\"x\":1};Change(m);return m[\"x\"];}", 6,
        "map parameter aliases caller storage", debug);
    ExpectInt("int calls=0;string Key(){calls++;return \"x\";}export int Probe(){map<string,int> m={\"x\":2};int value=m[Key()];return value*10+calls;}", 21,
        "map read evaluates key once", debug);
    ExpectInt("map<string,int> m={\"x\":2};string Replace(){m={\"x\":9};return \"x\";}export int Probe(){return m[Replace()];}", 2,
        "map receiver is captured before key rebinds it", debug);
    ExpectInt("map<string,int> m={\"x\":2};string Replace(){m={};return \"x\";}export int Probe(){if(m.contains(Replace()))return 1;return 0;}", 1,
        "contains captures receiver before key rebinds it", debug);
    ExpectInt("map<string,int> m={\"x\":2};string Change(){m[\"x\"]=9;return \"x\";}export int Probe(){return m[Change()];}", 9,
        "map key effects happen before lookup", debug);
    ExpectInt("int calls=0;string Key(){calls++;return \"x\";}export int Probe(){map<string,int> m={\"x\":2};if(m.contains(Key()))return calls;return 0;}", 1,
        "contains evaluates key once", debug);
    ExpectInt("export int Probe(){map<string,int> m={\"get\":5,\"len\":7};return m[\"get\"]*10+m[\"len\"];}", 57,
        "method-like keys remain readable", debug);
    ExpectInt("export int Probe(){map<string,int> m={\"contains\":99};if(m.contains(\"contains\"))return m.len();return 0;}", 1,
        "stored method key does not shadow typed contains", debug);
    ExpectInt("export int Probe(){map<string,int> m={\"x\":2};string key=null;if(!m.contains(key))return 1;return 0;}", 1,
        "contains null string key is false", debug);
    ExpectInt("struct Item{int x;};export int Probe(){map<string,Item> m={\"x\":Item(3)};Item v=m[\"x\"];v.x=9;return m[\"x\"].x;}", 3,
        "map struct reads preserve value copies", debug);
    for (const char* source : {
        "export int Probe(){map<string,int> m={};return m[\"absent\"];}",
        "export string Probe(){map<string,string> m={};return m[\"absent\"];}",
        "export list<int> Probe(){map<int,list<int>> m={};return m[7];}"
    })
    {
        NeoCore::Error error;
        auto program=NeoCore::Program::Compile(source,error,"strict map read",debug);
        Check(program!=nullptr,"strict map read compiles: "+error.message);
        const NeoCore::Result result=program?program->Call("Probe"):NeoCore::Result();
        Check(program && !result.ok() && result.error.message.find("map key not found")!=std::string::npos,
            "absent key fails for every value type: "+result.error.message);
    }
    for (const char* source : {
        "export int Probe(){map<string,int> m=null;return m[\"x\"];}",
        "export bool Probe(){map<int,int> m=null;return m.contains(1);}"
    })
    {
        NeoCore::Error error;
        auto program=NeoCore::Program::Compile(source,error,"null map",debug);
        const NeoCore::Result result=program?program->Call("Probe"):NeoCore::Result();
        Check(program && !result.ok() && result.error.message.find("null map")!=std::string::npos,
            "null map receiver fails: "+result.error.message);
    }
}

static void CheckStrings(bool debug)
{
    ExpectInt("export int Probe(){string s=\"abc\";return s.len();}", 3,
        "ASCII string length", debug);
    ExpectInt("export int Probe(){string s=\"A\\uD83D\\uDE42\\uAC00\";return s.len();}", 3,
        "Unicode length counts code points", debug);
    ExpectInt("export int Probe(){string s=\"e\\u0301\";return s.len();}", 2,
        "Unicode length does not merge combining code points", debug);
    ExpectInt("export int Probe(){string s=\"\";return s.len();}", 0,
        "empty string length", debug);
}

static void CheckRejections(bool debug)
{
    const struct { const char* source; const char* label; } invalid[] = {
        {"list a=[];", "list requires an element type"},
        {"list<int> a=[1,true];", "heterogeneous list literal"},
        {"list<int> a=[1,2.5];", "list literal narrowing"},
        {"list<float> a=[true];", "boolean is not a numeric list element"},
        {"list<string> a=[1];", "string list requires explicit string conversion"},
        {"list<int> a=[null];", "nonnull list element"},
        {"list<int> a=[1];a[0]=2.5;", "list write narrowing"},
        {"list<int> a=[1];a[0]+=2.5;", "list compound narrowing"},
        {"list<int> a=[1];int n=a[0.0];", "floating list read index"},
        {"list<int> a=[1];a[\"0\"]=2;", "string list write index"},
        {"list<int> a=[1];int n=a[true];", "boolean list read index"},
        {"list<int> a=[];a.resize(1.5);", "resize requires integer length"},
        {"list<int> a=[];a.resize();", "resize requires one length"},
        {"list<int> a=[1];int n=a.len(1);", "list length takes no arguments"},
        {"list<int> a=[];a.resize(1,2.5);", "resize fill narrowing"},
        {"list<int?> a=[];", "nullable marker on list elements"},
        {"list<int> a=[1];list<float> b=a;", "lists are invariant"},
        {"list<int> a=[1];int& r=a[0];", "list element reference is not implemented"},
        {"void Set(int& r){}list<int> a=[1];Set(a[0]);", "list element reference argument is not implemented"},
        {"import system;set<string> s=set<string>([\"x\"]);s[\"x\"]=null;", "sets do not support indexed assignment"},
        {"map<string,int> m={};m[1]=2;", "map write key type"},
        {"map<int,int> m={};m[\"x\"]=2;", "integer map key does not accept string"},
        {"map<string,int> m={};m[\"x\"]=2.5;", "map write narrowing"},
        {"map<string,int> m={};m[\"x\"]=null;", "nonnull map value cannot be null"},
        {"map<string,int> m={};int n=m.get(\"x\",0);", "removed map.get fallback"},
        {"map<string,int> m={};int n=m.get(\"x\");", "removed map.get"},
        {"map<string,int> m={};int n=m[1];", "map read key type"},
        {"map<string,int> m={};bool found=m.contains(1);", "contains key type"},
        {"map<string,int> m={};bool found=m.contains();", "contains requires a key"},
        {"map<string,int> m={};bool found=m.contains(\"x\",\"y\");", "contains rejects extra arguments"},
        {"map<string,int> m={};map<string,float> other=m;", "maps are invariant"},
        {"map<string,int?> m={};", "nullable marker on map values"},
        {"map<float,int> m={};", "floating map keys are deferred"},
        {"map<string,int> m={};int& r=m[\"x\"];", "map element reference is not implemented"},
        {"string s=\"a\";int n=s.len(1);", "string length takes no arguments"},
        {"list<int> a=[1];int n=a.unknown();", "unknown collection method does not bypass checking"}
    };
    for (const auto& item : invalid)
    {
        NeoCore::Error error;
        const std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(item.source, error, item.label, debug);
        Check(!program && !error.ok(), std::string("reject ") + item.label);
    }
}

static void CheckOperatorDiagnostics(bool debug)
{
    using namespace NeoCore;
    for (const std::string expression : {"++m[0]", "m[0]++", "--m[0]", "m[0]--"})
    {
        Error error;
        const std::string source = "void Run(){map<int,int> m={0:3};\n" + expression + ";}";
        const int column = expression[0] == 'm' ? 5 : 1;
        const std::string op = expression.substr(column - 1, 2);
        Check(!Program::Compile(source, error, "update.nc", debug) && error.line == 2 && error.column == column &&
            error.message == "operator '" + op + "' is not supported on a map element. Read with map[key] and assign the result",
            "map update suggests indexed access at " + expression + ": " + error.message);
    }
    ExpectInt("export int Probe(){map<int,int> m={0:3};m[0]=m[0]+1;return m[0];}", 4,
        "indexed replacement for a map increment", debug);
    for (const std::string type : {"list<int>", "map<string, int>", "set<int>", "array<int>", "array32<float>"})
    {
        for (const std::string op : {"==", "!="})
        {
            Error error;
            const std::string source = "bool Same(" + type + " a," + type + " b){\nreturn a " + op + " b;\n}";
            const std::string expected = "operator '" + op + "' is not supported for '" + type + "' and '" + type + "'";
            Check(!Program::Compile(source, error, "compare.nc", debug) && error.message.find(expected) != std::string::npos &&
                error.line == 2 && error.column == 10, "reject " + type + " comparison at " + op + ": " + error.message);
        }
        for (const std::string method : {"contains", "find"})
        {
            Error error;
            const std::string search = "void Probe(list<" + type + "> items," + type + " value){\nitems." + method + "(value);\n}";
            Check(!Program::Compile(search, error, "search.nc", debug) &&
                error.message.find("collection equality is not supported by list search") != std::string::npos &&
                error.line == 2 && error.column == 7, "reject list<" + type + ">." + method + ": " + error.message);
        }
        const std::string source = "export int Probe(){" + type + " a=null;"
            "return a==null && null==a && !(a!=null) && !(null!=a) ? 1 : 0;}";
        ExpectInt(source.c_str(), 1, "keep null comparisons on both sides", debug);
    }
    ExpectInt("export int Probe(){list<int> a=[1];return a!=null && null!=a && !(a==null) && !(null==a) ? 1 : 0;}",
        1, "non-null collection comparisons", debug);
    ExpectInt("export int Probe(){list<int> items=[4,9];return items.contains(9) ? items.find(9) : -1;}",
        1, "scalar search remains available", debug);
    for (const std::string method : {"contains", "find"})
    {
        Error error;
        const std::string source = "list<list<int>> items=[];items." + method + "(null);";
        Check(!Program::Compile(source, error, "null-search.nc", debug) &&
            error.message.find("collection equality") != std::string::npos, "reject null search with " + method);
    }
    ExpectInt("export int Probe(){return (6&3)*100+(6|3)*10+(6-3);}", 273, "integer operators unchanged", debug);
    const struct { const char* type; const char* op; const char* method; const char* value; } methods[] = {
        {"list<int>", "+", "concat", "[1]"}, {"list<Item>", "+", "concat", "[Item(1)]"},
        {"set<int>", "|", "union", "set<int>([1])"}, {"set<int>", "&", "intersection", "set<int>([1])"},
        {"set<int>", "-", "difference", "set<int>([1])"}
    };
    for (const auto& test : methods)
    {
        const std::string type = test.type, kind = type.substr(0, type.find('<'));
        const std::string method = kind + "." + test.method;
        const std::string prefix = "import system;\nstruct Item{int n;};\n";
        Error error;
        for (const char* suffix : {"", "="})
        {
            const std::string op = std::string(test.op) + suffix;
            const std::string bad = prefix + "void Bad(" + type + " a," + type + " b){\na " + op + " b;\n}";
            auto program = Program::Compile(bad, error, "operator.nc", debug);
            const std::string expected = "operator '" + op + "' is not supported for '" + type + "' and '" + type + "'";
            Check(!program && error.message == expected &&
                error.sourceName == "operator.nc" && error.line == 4 && error.column == 3,
                "reject " + expected + " at the operator: " + error.message);
        }
        const std::string mismatch = prefix + "void Bad(" + type + " a," + kind + "<string> b){a." + test.method + "(b);}";
        Check(!Program::Compile(mismatch, error, "mismatch.nc", debug) && error.message.find(method) != std::string::npos,
            "reject incompatible " + method + " argument");
        const std::string empty = kind == "list" ? "[]" : "set<int>()";
        const std::string source = prefix + "int Combine(" + type + " a," + type + " b){\n" + type + " c=a." +
            test.method + "(b);\nreturn c.len();}\nexport int Left(){return Combine(null," + test.value +
            ");}\nexport int Right(){return Combine(" + test.value + ",null);}\nexport int Empty(){return Combine(" +
            empty + ",null);}\nexport int Both(){return Combine(" + test.value + "," + test.value + ");}";
        auto program = Program::Compile(source, error, "methods.nc", debug);
        Check(bool(program), "compile " + method + ": " + error.message);
        if (!program) continue;
        std::vector<std::uint8_t> bytes;
        Check(Program::CompileImage(source, bytes, error, "methods.nc", debug), "save " + method + ": " + error.message);
        for (int image = 0; image != 2; ++image)
        {
            if (image) program = Program::LoadImage(bytes, error);
            Check(bool(program), "load " + method + ": " + error.message);
            if (!program) break;
            const auto both = program->Call("Both");
            Check(both.ok() && both.value.asInt() == (kind == "list" ? 2 : method == "set.difference" ? 0 : 1),
                "same members in " + method + ": " + both.error.message);
            for (const char* name : {"Left", "Right", "Empty"})
            {
                const Result result = program->Call(name);
                const std::string expected = std::string(name) == "Left" ? "cannot call '" + method + "' on a null " + kind
                    : method + ": argument 'other' cannot be null";
                const Error& failure = result.error;
                Check(!result.ok() && failure.message.find(expected) != std::string::npos &&
                    failure.message.find("$neocore_") == std::string::npos && failure.stackTrace.size() == 2 &&
                    (!debug || (failure.sourceName == "methods.nc" && failure.line == 4 && failure.stackTrace[0].line == 4)),
                    type + " " + expected + ": " + failure.message);
            }
        }
    }

    ExpectInt(R"(
import system;
enum E{A,B,C};
export int Probe(){
    set<E> a=set<E>([E.A,E.B]);
    int seen=0;
    foreach(E item in a){if(a.contains(item))seen++;}
    if(seen!=2)return -3;
    set<E> b=set<E>([E.B,E.C]);
    set<E> u=a.union(b);
    set<E> i=a.intersection(b);
    set<E> d=a.difference(b);
    if(!u.contains(E.C) || !i.contains(E.B) || !d.contains(E.A))return -1;
    if(a.difference(a).len()!=0 || a.intersection(set<E>()).len()!=0)return -2;
    u.clear();i.clear();d.clear();
    return a.len()*10+b.len();
}
)", 22, "set methods preserve enum types and input sets", debug);
    ExpectInt(R"(
import system;
export int Probe(){
    set<string> s=set<string>();
    string name="key" .. string(7);
    if(!s.add(name) || s.add("key7"))return -1;
    s.contains("key7");
    if(!s.contains("key7") || s.contains("missing"))return -2;
    foreach(string v in s)if(v!=name)return -3;
    if(!s.remove(name) || s.contains("key7"))return -4;
    return s.len();
}
)", 0, "set lookup retains string ownership and normalized keys", debug);
    ExpectInt(R"(
struct Row{Vector3 v;string name;int count;};
export int Probe(){
    list<Row> rows=[Row(Vector3(1,2,3),"old",4)];
    list<Vector3> vectors=[rows[0].v];
    vectors[0].z=7;
    rows[0].v=vectors[0];
    string before=rows[0].name;
    rows[0].name=before .. "!";
    if(before!="old" || rows[0].name!="old!")return -1;
    return rows[0].count+int(rows[0].v.z);
}
)", 11, "packed fixed fields and wide list writeback", debug);
    ExpectInt(R"(
struct Inner{int n;};
struct Row{Inner field; list<int> shared;};
export int Probe(){
    list<Row> a=[Row(Inner(1),[2])];
    list<Row> b=[Row(Inner(3),[4])];
    list<Row> c=a.concat(b);
    if(c[0].field.n!=1 || c[1].field.n!=3)return -1;
    c[0].field.n=9;c[1].field.n=8;c[1].shared[0]=5;
    return a[0].field.n*100+b[0].field.n*10+b[0].shared[0];
}
)", 135, "concat copies struct fields and shares nested lists", debug);
    ExpectInt("export int Probe(){list<int> a=[1,2];a=a.concat(a);return a.len()*10+a[3];}",
        42, "concat handles self assignment", debug);

    for (const std::string source : {"list<int> a=[1];a+=3;", "import system;set<int> a=set<int>();a-=3;"})
    {
        Error error;
        const bool list = source[0] == 'l';
        const std::string expected = list ? "operator '+=' is not supported for 'list<int>' and 'int'"
            : "operator '-=' is not supported for 'set<int>' and 'int'";
        Check(!Program::Compile(source, error, "scalar.nc", debug) && error.message == expected,
            "operator diagnostic names both operands without a recommendation: " + error.message);
    }
    const struct { const char* left; const char* op; const char* right; const char* lhs; const char* rhs; } operands[] = {
        {"a", "+", "1", "list<int>", "int"}, {"1", "+", "a", "int", "list<int>"},
        {"a", "+", "[2]", "list<int>", "list<int>"}, {"[2]", "+", "a", "list<int>", "list<int>"},
        {"a", "==", "[]", "list<int>", "list<int>"}, {"[]", "!=", "a", "list<int>", "list<int>"},
        {"m", "!=", "{}", "map<int, int>", "map<int, int>"}, {"{}", "==", "m", "map<int, int>", "map<int, int>"},
        {"1", "|", "s", "int", "set<int>"}, {"1", "&", "s", "int", "set<int>"}, {"1", "-", "s", "int", "set<int>"},
        {"a", "+", "(true?[1]:[2])", "list<int>", "list<int>"},
        {"(false?[]:a)", "==", "a", "list<int>", "list<int>"},
        {"m", "!=", "(true?{}:m)", "map<int, int>", "map<int, int>"},
        {"(true?(false?{}:m):m)", "==", "m", "map<int, int>", "map<int, int>"},
        {"a", "==", "1", "list<int>", "int"}, {"1", "!=", "a", "int", "list<int>"},
        {"i", "+=", "a", "int", "list<int>"}, {"i", "|=", "s", "int", "set<int>"},
        {"i", "&=", "s", "int", "set<int>"}, {"i", "-=", "s", "int", "set<int>"}
    };
    for (const auto& test : operands)
    {
        const std::string prefix = std::string("print(") + test.left + " ";
        const std::string source = "void F(list<int> a, map<int,int> m, set<int> s, int i){\n" + prefix + test.op + " " + test.right + ");}";
        const std::string expected = std::string("operator '") + test.op + "' is not supported for '" + test.lhs + "' and '" + test.rhs + "'";
        Error error;
        Check(!Program::Compile(source, error, "operands.nc", debug) && error.message == expected &&
            error.line == 2 && error.column == static_cast<int>(prefix.size() + 1), expected + " at operator: " + error.message);
    }
    ExpectInt(R"(
import math;
export int Probe(){
    list<Vector2> points=[Vector2(0,1),Vector2(2,3)];
    if(!points.contains(Vector2(-0.0,1)) || points.find(Vector2(2,3))!=1)return -1;
    if(points.contains(Vector2(0,1.000001)) || !points.contains(Vector2(0,1.000000001)))return -2;
    array<Vector3> rows=array<Vector3>(1,Vector3(1,2,3));
    if(!rows.contains(Vector3(1,2,3)) || rows.find(Vector3(1,2,4))!=-1)return -3;
    list<Vector4> values=[Vector4(1,2,3,4)];
    if(values.find(Vector4(1,2,3,4))!=0 || values.contains(Vector4(1,2,3,5)))return -4;
    array<Quaternion> q=array<Quaternion>(1,Quaternion(1,0,0,0));
    if(q.find(Quaternion(1,0,0,0))!=0 || q.contains(Quaternion(-1,0,0,0)))return -5;
    Vector2 nan=Vector2(math.sqrt(-1),0);
    points.append(nan);
    return points.contains(nan)?-6:1;
}
)", 1, "vector search compares stored components exactly", debug);
    for (const char* type : {"Vector2", "Vector3", "Vector4", "Quaternion"})
    {
        for (const char* op : {"==", "!="})
        {
            const std::string source = std::string("bool Equal(") + type + " a," + type + " b){return a" + op + "b;}";
            Error error;
            Check(!Program::Compile(source, error, "vector-compare.nc", debug), "reject vector comparison " + source);
        }
    }
    const struct { const char* statement; const char* message; } direct[] = {
        {"map<int,int> m={1:1,2:2};m.reserve(1024);foreach(int k,int v in m){m.remove(k);}",
            "collection was modified during foreach"},
        {"set<int> s=set<int>();for(int i in 0,49){s.add(i);}for(int i in 0,32){s.remove(i);}"
            "foreach(int k in s){s.remove(k);}", "collection was modified during foreach"},
        {"list<int> a=null; a.clone();", "cannot call 'list.clone' on a null list"},
        {"list<int> a=null; a.swap(0,0);", "cannot call 'list.swap' on a null list"},
        {"list<int> a=[1,1];foreach(int n in a){a.swap(0,1);}", "collection was modified during foreach"},
        {"set<int> a=null; a.contains(1);", "cannot call 'set.contains' on a null set"},
        {"map<int,int> a=null; a.contains(1);", "cannot call 'map.contains' on a null map"},
        {"map<string,string> a=null; string v=null; string key=null; a.try_get(key,out v);", "cannot call 'map.try_get' on a null map"},
        {"list<int> a=null; foreach(int n in a){}", "foreach does not support null"},
        {"list<Item> a=[Item(1)];a\n.concat(a)\n.concat(null);", "list.concat: argument 'other' cannot be null"},
        {"list<Item> a=null;\na\n.clone();", "cannot call 'list.clone' on a null list"},
        {"map<int,Item> a=null;\na\n.values();", "cannot call 'map.values' on a null map"},
        {"map<int,Item> a=null;\na\n.clone();", "cannot call 'map.clone' on a null map"},
        {"list<Item> a=null; a.clone();", "cannot call 'list.clone' on a null list"},
        {"list<int> a=null; a.resize(2);", "cannot call 'list.resize' on a null list"},
        {"list<Item> a=null; a.resize(2,Item(1));", "cannot call 'list.resize' on a null list"},
        {"map<int,Item> a=null; a.clone();", "cannot call 'map.clone' on a null map"},
        {"map<int,Item> a=null; a.values();", "cannot call 'map.values' on a null map"}
    };
    for (const auto& test : direct)
    {
        const std::string source = std::string("import system; struct Item{int n;}; export void Probe(){\n") +
            test.statement + "\n}";
        Error error;
        auto program = Program::Compile(source, error, "direct.nc", debug);
        Check(bool(program), "compile direct collection operation: " + error.message);
        if (!program) continue;
        std::vector<std::uint8_t> bytes;
        Check(Program::CompileImage(source, bytes, error, "direct.nc", debug), "save collection helper names");
        for (int image = 0; image < 2; ++image)
        {
            if (image) program = Program::LoadImage(bytes, error);
            Check(bool(program), "reload collection helper names");
            if (!program) break;
            const Result result = program->Call("Probe");
            const std::string statement(test.statement);
            const int line = 2 + static_cast<int>(std::count(statement.begin(), statement.end(), '\n'));
            Check(!result.ok() && result.error.message.find(test.message) != std::string::npos &&
                (!debug || result.error.line == line), std::string(test.statement) + " retains its own error: " + result.error.message);
        }
    }
}

static void CheckAssignmentOrder(bool debug)
{
    const char* source = R"NC(
import system;
int trace=0;
int F(){trace=trace*10+1;return 0;}
int G(){trace=trace*10+2;return 10;}
export int List(){trace=0;list<int> x=[10];x[F()]=x[F()]+G();return trace*100+x[0];}
export int Array(){trace=0;array<int> x=array<int>(1,10);x[F()]=x[F()]+G();return trace*100+x[0];}
export int Compact(){trace=0;array32<int> x=array32<int>(1,10);x[F()]=x[F()]+G();return trace*100+x[0];}
export int Map(){trace=0;map<int,int> x={0:10};x[F()]=x[F()]+G();return trace*100+x[0];}
list<int> values=[1];
list<int> previous=values;
int Replace(){values=[9];return 4;}
export int Rebind(){values[0]=Replace();return values[0]*10+previous[0];}
int value=7;
int Key(){value=11;return 0;}
export int Snapshot(){list<int> x=[1];int result=(x[Key()]=value);return result*100+x[0]*10+value;}
export int Results(){list<int> x=[1];int sum=(x[0]=2)+(x[0]=3);return sum*10+x[0];}
export int Nested(){trace=0;list<list<int>> x=[[1]];x[F()][F()]=G();return trace*10+x[0][0];}
export int StringMap(){trace=0;map<string,string> x={};x[string(F())]=string(G());return trace*10+x["0"].len();}
int Named(){return 7;}
export int Functions(){list<fn()->int> a=[null];map<string,fn()->int> m={};a[0]=Named;m["f"]=Named;return a[0]()*10+m["f"]();}
struct Copy {int n;};
export int StructCopy(){Copy value=Copy(1);list<Copy> a=[Copy(0)];Copy result=(a[0]=value);value.n=2;result.n=3;return a[0].n;}
export int NullListSlot(){
    list<string> a=["first","old","last"];
    string result=(a[1]=null);
    if(result!=null || a.len()!=3 || a[0]!="first" || a[1]!=null || a[2]!="last")return -1;
    if(a.remove(1)!=null)return -2;
    return a.len()==2 && a[1]=="last" ? 1 : 0;
}
export int NullMapSlot(){
    map<string,string> m={"null":"old"};
    m["null"]=null;
    if(m.len()!=1 || !m.contains("null") || m["null"]!=null)return -1;
    string value="old";
    if(!m.try_get("null",out value) || value!=null)return -2;
    if(!m.remove("null") || m.contains("null") || m.remove("null"))return -3;
    m["new"]=value;
    return m.len()==1 && m.contains("new") && m["new"]==null ? 1 : 0;
}
struct Labels {map<string,string> names;};
string Missing(){return null;}
export int NullLiteral(){
    string n=null;
    Labels row=Labels({"a":"x","b":null,"c":n,"d":Missing()});
    map<string,string> m=row.names;
    if(m.len()!=4 || m["a"]!="x" || m["b"]!=null || m["c"]!=null || m["d"]!=null)return -1;
    map<int,string> repeated={1:"old",1:null,2:null,2:"new"};
    return repeated.len()==2 && repeated[1]==null && repeated[2]=="new" ? 1 : 0;
}
export int NullReferenceValues(){
    map<int,list<int>> lists={1:null,2:[7]};
    map<int,fn()->int> handlers={1:null,2:Named};
    lists[2]=null;
    handlers[2]=null;
    if(lists.len()!=2 || lists[1]!=null || lists[2]!=null)return -1;
    if(handlers.len()!=2 || handlers[1]!=null || handlers[2]!=null)return -2;
    handlers[1]=Named;
    return handlers[1]();
}
export int CopyNullEntries(){
    map<string,string> src=system.jsonDecode<map<string,string>>("{\"a\":\"x\",\"b\":null}");
    map<string,string> dst={};
    foreach(string key,string value in src)dst[key]=value;
    return dst.len()==2 && dst["a"]=="x" && dst.contains("b") && dst["b"]==null ? 1 : 0;
}
export int LocalSnapshot(){list<int> a=[0];int value=7;a[(value=0)]=value;return a[0]*10+value;}
int shared=5;
int Change(){shared=9;return 3;}
export int ConsumedSnapshot(){list<int> a=[0];int result=(a[0]=shared)+Change();return result*100+a[0]*10+shared;}
export int ConsumedLocalSnapshot(){list<int> a=[0];int value=5;int result=(a[0]=value)+(value=9);return result*100+a[0]*10+value;}
)NC";
    NeoCore::Error error;
    auto program=NeoCore::Program::Compile(source,error,"collection-order.nc",debug);
    Check(bool(program),"assignment order compile: "+error.message);
    if(!program) return;
    std::vector<std::uint8_t> image;
    Check(NeoCore::Program::CompileImage(source, image, error, "collection-order.nc", debug),"assignment order image: "+error.message);
    for(int pass=0;pass<2;++pass)
    {
        if(pass) program=NeoCore::Program::LoadImage(image,error);
        Check(bool(program),"assignment order load: "+error.message);
        if(!program) return;
        const struct Case { const char* name; std::int64_t expected; } cases[]={
            {"List",12120},{"Array",12120},{"Compact",12120},{"Map",12120},
            {"Rebind",41},{"Snapshot",781},{"Results",53},{"Nested",2120},{"StringMap",212},
            {"Functions",77},{"StructCopy",1},{"NullListSlot",1},{"NullMapSlot",1},
            {"NullLiteral",1},{"NullReferenceValues",7},{"CopyNullEntries",1},
            {"LocalSnapshot",70},{"ConsumedSnapshot",859},{"ConsumedLocalSnapshot",1459}
        };
        for(const auto& test:cases)
        {
            const auto result=program->Call(test.name);
            Check(result.ok() && result.value.kind()==NeoCore::Scalar::Kind::Int && result.value.asInt()==test.expected,
                std::string("assignment order ")+test.name+": "+result.error.message);
        }
    }
    const auto failing=NeoCore::Program::Compile(
        "int calls=0;int Key(){calls+=1;return 0;}export int Probe(){list<int> x=[1];\nx[Key()]=1/0;return 0;}"
        "export int State(){return calls;}",error,"collection-write-error.nc",debug);
    Check(bool(failing),"failing assignment compile: "+error.message);
    if(failing)
    {
        const auto failure=failing->Call("Probe");
        Check(!failure.ok() && failure.error.message.find("integer division by zero")!=std::string::npos &&
            (!debug || failure.error.line==2),"RHS error precedes index and retains source line");
        const auto state=failing->Call("State");
        Check(state.ok() && state.value.asInt()==0,"failed RHS does not evaluate target index");
    }
}

static void CheckTryGet(bool debug)
{
    ExpectInt(R"nc(
        import system;
        export int Probe() {
            map<int,int> m = {};
            set<int> s = set<int>();
            for (int i in 0,8) { m[i*64]=i+1; s.add(i*64); }
            if (!m.remove(192) || !s.remove(192) || !m.remove(0) || !s.remove(0)) return -1;
            int total = 0;
            for (int i in 0,9) {
                int key=i*64;
                bool present=i!=0 && i!=3 && i<8;
                int v=-1;
                if (m.contains(key)!=present || s.contains(key)!=present) return -2;
                if (m.try_get(key,out v)!=present) return -3;
                if (present) {
                    if (v!=i+1 || v!=m[key]) return -4;
                    total+=v;
                } else if (v!=-1) return -5;
            }
            return total;
        }
    )nc",31,"map and set lookups after removing a chained key and the bucket head",debug);
    ExpectInt(R"nc(
        export int Probe() {
            map<string,string> words = {"left":"right", "right":"left"};
            string key = "left";
            string missing = null;
            for (int i in 0,129) {
                if (!words.contains(key) || words.contains(missing)) return -1;
                words.try_get(key, out key);
                if (words.try_get(missing, out key)) return -2;
            }
            if (key != "right") return -3;
            map<int,Vector4> vectors = {};
            int id = 4294967297;
            vectors[id] = Vector4(2,3,4,5);
            Vector4 result;
            if (!vectors.contains(id) || vectors.contains(1)) return -4;
            vectors.try_get(id, out result);
            if (vectors.try_get(1, out result)) return -5;
            return int(result.x + result.w);
        }
    )nc",7,"repeat aliased string lookups and preserve wide output across a miss",debug);
    ExpectInt("export int Probe(){map<string,int> m={\"x\":7};int v=99;if(!m.try_get(\"x\",out v))return -1;int a=v;if(m.try_get(\"missing\",out v))return -2;return a*100+v;}",707,
        "try_get hits and misses preserve output",debug);
    ExpectInt("int v=8;export int Probe(){map<int,int> m={3:0};if(!m.try_get(3,out v))return -1;return v;}",0,
        "try_get zero value and global output",debug);
    ExpectInt("export int Probe(){map<int,bool> m={3:false};bool v=true;if(!m.try_get(3,out v)||v)return -1;return 1;}",1,
        "try_get false is a present value",debug);
    ExpectFloat("export float Probe(){map<int,float> m={3:1.25};float v=9.0;m.try_get(3,out v);return v;}",1.25,
        "try_get floating output and discarded result",debug);
    ExpectString("import system;export string Probe(){map<string,string> m=system.jsonDecode<map<string,string>>(\"{\\\"x\\\":null}\");string v=\"old\";if(!m.try_get(\"x\",out v)||v!=null)return \"bad\";v=\"keep\";string k=null;if(m.try_get(k,out v))return \"bad key\";return v;}","keep",
        "try_get present null and null query key",debug);
    ExpectString("export string Probe(){map<string,string> m={\"x\":\"result\"};string key=\"x\";if(!m.try_get(key,out key))return \"bad\";return key;}","result",
        "try_get output may also be the key variable",debug);
    ExpectInt("export int Probe(){map<int,list<int>> m={1:[2]};list<int> v=[];if(!m.try_get(1,out v))return -1;v[0]=9;return m[1][0];}",9,
        "try_get collections retain shared identity",debug);
    ExpectFloat("export float Probe(){map<int,Vector3> m={1:Vector3(2,3,4)};Vector3 v=Vector3(0,0,0);if(!m.try_get(1,out v))return -1.0;v.x=9;return m[1].x+v.x;}",11,
        "try_get vectors copy by value",debug);
    ExpectInt("struct Inner{int n;};struct Item{Inner i;list<int> shared;};export int Probe(){map<int,Item> m={1:Item(Inner(2),[3])};Item v=Item();if(!m.try_get(1,out v))return -1;v.i.n=9;v.shared[0]=7;return m[1].i.n*100+v.i.n*10+m[1].shared[0];}",297,
        "try_get structs copy nested values and share collection fields",debug);
    ExpectInt("map<int,int> m={1:3};int calls=0;int Key(){calls++;m={1:9};return 1;}export int Probe(){int v=0;m.try_get(Key(),out v);return v*10+calls;}",31,
        "try_get captures receiver before evaluating key once",debug);
    ExpectInt("int v=0;int Key(){v=6;return 2;}export int Probe(){map<int,int> m={};m.try_get(Key(),out v);return v;}",6,
        "try_get miss preserves key evaluation effects",debug);
    ExpectInt("export int Probe(){map<int,int> m={1:3};int v=8;if(false&&m.try_get(1,out v))return -1;bool b=true?m.try_get(1,out v):false;return b?v:99;}",3,
        "try_get obeys conditional and short circuit execution",debug);
    ExpectInt("export int Probe(){map<int,int> m={1:4};int output=0;if(!m.try_get(1,out output))return -1;return output;}",4,
        "out prefix in a variable name",debug);
    ExpectInt("export int Probe(){map<int,fn(int)->int> m={1:fn(int n)->int{return n+2;}};fn(int)->int v=null;if(!m.try_get(1,out v))return -1;return v(3);}",5,
        "try_get function values",debug);
    ExpectInt("import system;export int Probe(){list<int> items=[2];map<int,set<int>> m={1:system.set(items)};set<int> v=null;if(!m.try_get(1,out v))return -1;return v.contains(2)?1:0;}",1,
        "try_get set values",debug);
    ExpectInt("int Read(int v){map<int,int> m={1:7};m.try_get(1,out v);return v;}export int Probe(){int v=3;return Read(v)*10+v;}",73,
        "try_get parameter output remains by value",debug);
    ExpectInt("export int Probe(){map<int,int> m={1:7};int v=2;fn()->int f=fn()->int{m.try_get(1,out v);return v;};return f()*10+v;}",72,
        "try_get captured output uses the closure snapshot",debug);
    const struct {const char* source;const char* diagnostic;} invalid[]={
        {"void F(out int x){}","out parameters belong to registered API signatures only"},
        {"void F(int x){}int x=0;F(out x);","out is only allowed for an API parameter declared out"},
        {"fn(out int)->void f=null;","out parameters belong to registered API signatures only"},
        {"fn(int)->void f=fn(out int x)->void{};","out parameters belong to registered API signatures only"},
        {"map<int,int> m={};int x=0;m.try_get(1,x);","'map.try_get' argument 2 'value' is an out parameter"},
        {"map<int,int> m={};float x=0.0;m.try_get(1,out x);","requires an out variable of type 'int', not 'float'"},
        {"map<int,int> m={};const int x=0;m.try_get(1,out x);","cannot modify a const value"},
        {"map<int,int> m={};for(int i in 0,2)m.try_get(1,out i);","for loop variable 'i' is read-only"},
        {"map<int,int> m={};list<int> x=[0];m.try_get(1,out x[0]);","requires a variable after 'out'"},
        {"struct S{int x;};map<int,int> m={};S s=S();m.try_get(1,out s.x);","requires a variable after 'out'"},
        {"map<int,int> m={};int x=0;m.try_get(\"bad\",out x);","'map.try_get' argument 1 'key' requires 'int', not 'string'"},
        {"map<int,int> m={};int x=0;m.contains(out x);","'map.contains' argument 1 'key' is not an out parameter"},
        {"list<int> m=[];int x=0;m.try_get(1,out x);","unknown or unsupported typed method 'try_get'"},
        {"list<int> m=[];m.swap(0);","'list.swap' requires 2 arguments, not 1"},
        {"list<int> m=[];m.swap(0,true);","'list.swap' argument 2 'second' requires 'int', not 'bool'"},
        {"void F(int x){}fn(int)->void f=F;int x=0;f(out x);","out is only allowed for an API parameter declared out"},
        {"struct out{int n;};","'out' is reserved and cannot be used as a struct name"},
        {"struct S{int n;};list<S> l=[];l.sort(fn(S a,S b)->bool{return a.n<b.n;});","sort a list of indices"},
        {"struct S{int n;};map<int,S> m={};m.sort(fn(S a,S b)->bool{return a.n<b.n;});","map keys instead"},
        {"map<int,int> m={};int n=m.get(1,0);","use try_get(key, out value)"},
        {"map<int,int> m={};m.try_get(1,out);","expected a variable after 'out'"},
        {"map<int,int> m={};m.try_get(1,out out);","'out' is reserved"},
        {"map<int,int> m={};int x=0;m.try_get(out x,1);","'map.try_get' argument 1 'key' is not an out parameter"},
        {"map<int,int> m={};int x=0;m.try_get(1);","'map.try_get' requires 2 arguments, not 1"},
        {"import math;float x=0.0;float y=math.sin(out x);","'math.sin' argument 1 'radian' is not an out parameter"},
        {"struct S{int x;};S s=S(1,out s);","out is only allowed for an API parameter declared out"}
    };
    for(const auto& test:invalid)
    {
        NeoCore::Error error;
        auto program=NeoCore::Program::Compile(test.source,error,"try-get-error.nc",debug);
        Check(!program && error.message.find(test.diagnostic)!=std::string::npos,
            std::string("try_get rejected: ")+test.source+" => "+error.message);
    }
    NeoCore::Error error;
    auto nullMap=NeoCore::Program::Compile("export int Probe(){int v=7;map<int,int> m=null;\nm.try_get(1,out v);return v;}",error,"try-get-null.nc",debug);
    Check(bool(nullMap),"null try_get compile: "+error.message);
    if(nullMap)
    {
        const auto result=nullMap->Call("Probe");
        Check(!result.ok() && result.error.message.find("null map")!=std::string::npos && (!debug||result.error.line==2),"try_get null map error and source line");
    }
    NeoCore::CompileOptions options;
    options.moduleLoader=[](const std::string& name,const std::string&,NeoCore::ModuleSource& module,NeoCore::Error&)->bool{
        module.sourceName=name+".nc";
        module.source=name=="helper" ? "public int target=1;int Value(int v){return v;}public int Read(){map<int,int> m={1:7};int value=0;m.try_get(1,out value);return value+Value(2);}"
            : name=="badcall" ? "void F(int x){}public int Read(){int x=0;F(out x);return x;}"
            : name=="baddecl" ? "public void G(out int x){}"
            : "public int Read(){map<int,int> m={1:7};int output=0;m.try_get(1,out output);return output;}";
        return true;
    };
    const std::string imageSource = "import helper as h;import vars as v;export int Probe(){map<int,int> m={1:9};m.try_get(1,out h.target);return h.Read()+v.Read()+h.target;}";
    auto program=NeoCore::Program::Compile(imageSource,error,"try-get-entry.nc",debug,options);
    Check(bool(program),"try_get imported module compile: "+error.message);
    if(program)
    {
        std::vector<std::uint8_t> bytes;
        Check(NeoCore::Program::CompileImage(imageSource, bytes, error, "try-get-entry.nc", debug, options),"try_get image save: "+error.message);
        auto loaded=NeoCore::Program::LoadImage(bytes,error);
        Check(bool(loaded),"try_get image load: "+error.message);
        if(loaded){const auto result=loaded->Call("Probe");Check(result.ok()&&result.value.asInt()==25,"try_get imported module image result: "+result.error.message);}
    }
    const struct {const char* source;const char* diagnostic;} modules[]={
        {"import badcall as b;export int Probe(){return b.Read();}","out is only allowed for an API parameter declared out"},
        {"import baddecl as b;export int Probe(){return 0;}","out parameters belong to registered API signatures only"}
    };
    for(const auto& test:modules)
    {
        NeoCore::Error moduleError;
        auto rejected=NeoCore::Program::Compile(test.source,moduleError,"try-get-module-error.nc",debug,options);
        Check(!rejected && moduleError.message.find(test.diagnostic)!=std::string::npos,
            std::string("out rejected inside an imported module: ")+test.source+" => "+moduleError.message);
    }
}

// 비교 함수가 정렬 중인 컬렉션을 바꾸면 오류로 끝나고, 바꾼 값은 그대로 남는다.
static void CheckSortChanges(bool debug)
{
    const struct { const char* data; const char* sort; const char* kept; int expected; } changes[] = {
        {"list<int> g=[5,3,9,1];", "g.sort(fn(int a,int b)->bool{g[0]=100;return a<b;});", "g[0]*1000+g[1]*100+g[2]*10+g[3]", 100391},
        {"list<int> g=[5,3,9,1];void Store(){g[3]+=6;}", "g.sort(fn(int a,int b)->bool{if(g[3]==1)Store();return a<b;});", "g[3]", 7},
        {"list<int> g=[5,3];", "g.sort(fn(int a,int b)->bool{g.append(1);return a<b;});", "g.len()", 3},
        {"list<int> g=[5,3];", "g.sort(fn(int a,int b)->bool{g.clear();return a<b;});", "g.len()", 0},
        {"list<int> g=[5,3];", "g.sort(fn(int a,int b)->bool{g.swap(0,1);return a<b;});", "g[0]*10+g[1]", 35},
        {"list<int> g=[5,3,9];int n=0;", "g.sort(fn(int a,int b)->bool{if(n++==0)g.sort(fn(int x,int y)->bool{return x>y;});return a<b;});", "g[0]*100+g[1]*10+g[2]", 953},
        {"list<bool> g=[true,false];", "g.sort(fn(bool a,bool b)->bool{g[1]=true;return b;});", "g[1]?1:0", 1},
        {"list<float> g=[2.0,1.0];", "g.sort(fn(float a,float b)->bool{g[1]=4.0;return a<b;});", "int(g[1])", 4},
        {"list<string> g=[\"c\",\"a\"];", "g.sort(fn(string a,string b)->bool{g[1]=\"zz\";return a<b;});", "g[1].len()", 2},
        {"list<string> g=[\"c\",\"a\"];", "g.sort(fn(string a,string b)->bool{g[0]=null;return a<b;});", "g[0]==null?1:0", 1},
        {"list<Vector2> g=[Vector2(3.0,0.0),Vector2(1.0,0.0)];", "g.sort(fn(Vector2 a,Vector2 b)->bool{g[0].y=8.0;return a.x<b.x;});", "int(g[0].y)", 8},
        {"list<Vector3> g=[Vector3(3.0,0.0,0.0),Vector3(1.0,0.0,0.0)];", "g.sort(fn(Vector3 a,Vector3 b)->bool{g[0].z=8.0;return a.x<b.x;});", "int(g[0].z)", 8},
        {"list<list<int>> g=[[3],[1]];", "g.sort(fn(list<int> a,list<int> b)->bool{g[1]=[7];return a[0]<b[0];});", "g[1][0]", 7},
        {"int One(int n){return n+1;}int Two(int n){return n+2;}list<fn(int)->int> g=[Two,One];", "g.sort(fn(fn(int)->int a,fn(int)->int b)->bool{g[1]=Two;return a(0)<b(0);});", "g[1](0)", 2},
        {"map<string,int> m={\"a\":5,\"b\":3};", "m.sort(fn(int a,int b)->bool{m[\"a\"]=100;return a<b;});", "m[\"a\"]*10+m[\"b\"]", 1003},
        {"map<int,string> m={1:\"c\",2:\"a\"};", "m.sort(fn(string a,string b)->bool{m[2]=\"zz\";return a<b;});", "m[2].len()", 2},
        {"map<int,Vector3> m={1:Vector3(3.0,0.0,0.0),2:Vector3(1.0,0.0,0.0)};", "m.sort(fn(Vector3 a,Vector3 b)->bool{m[2]=Vector3(1.0,0.0,8.0);return a.x<b.x;});", "int(m[2].z)", 8},
        {"map<int,int> m={1:5,2:3};", "m.sort(fn(int a,int b)->bool{m[3]=1;return a<b;});", "m.len()", 3},
        {"map<int,int> m={1:5,2:3,3:9};int n=0;", "m.sort(fn(int a,int b)->bool{if(n++==0)m.sort(fn(int x,int y)->bool{return x>y;});return a<b;});", "m.values()[0]*100+m.values()[1]*10+m.values()[2]", 953}
    };
    for (const auto& change : changes)
    {
        const std::string source = std::string(change.data) + "\nexport int Sort(){\n" + change.sort +
            "\nreturn 1;}\nexport int Kept(){return " + change.kept + ";}";
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile(source, error, "sort-change.nc", debug);
        Check(bool(program), "compile sort change: " + source + " => " + error.message);
        if (!program) continue;
        const std::string message = std::string(change.data).compare(0, 3, "map") == 0 ?
            "map was modified during sort" : "list was modified during sort";
        const auto sorted = program->Call("Sort");
        Check(!sorted.ok() && sorted.error.message.find(message) == 0 && (!debug || sorted.error.line == 3),
            "sort reports the change: " + source + " => " + sorted.error.message);
        const auto kept = program->Call("Kept");
        Check(kept.ok() && kept.value.asInt() == change.expected,
            "sort keeps the assigned value: " + source + " => " + kept.error.message);
    }

    // 원소 자체를 바꾸지 않은 비교 함수는 정렬을 끝낸다.
    ExpectInt("list<list<int>> rows=[[3,0],[1,0],[2,0]];export int Probe(){"
        "rows.sort(fn(list<int> a,list<int> b)->bool{a[1]=a[0]*2;b[1]=b[0]*2;return a[0]<b[0];});"
        "return rows[0][1]*100+rows[1][1]*10+rows[2][1];}", 246, "comparator can cache values inside rows", debug);
    ExpectInt("list<int> g=[5,3,9,1];map<int,int> cache={};export int Probe(){"
        "g.sort(fn(int a,int b)->bool{cache[a]=a+g[0]+g.len();return a+g[0]<b+g[0];});"
        "return cache.len()>0?g[0]*1000+g[1]*100+g[2]*10+g[3]:0;}", 1359, "comparator can read the sorted list", debug);
    ExpectInt("list<int> g=[5,3,9,1];list<Vector3> v=[Vector3(3.0,1.0,2.0),Vector3(1.0,1.0,2.0)];export int Probe(){"
        "g.sort(fn(int a,int b)->bool{int old=g[0];g[0]=50;g[0]=old;return a<b;});"
        "v.sort(fn(Vector3 a,Vector3 b)->bool{v[0]=Vector3(3.0,1.0,2.0);v[1].z=2.0;return a.x<b.x;});"
        "return g[0]*1000+g[1]*100+g[2]*10+g[3]+int(v[0].x)*10000;}", 11359, "restored and equal values do not stop the sort", debug);
    ExpectInt("int One(int n){return n+1;}int Two(int n){return n+2;}"
        "bool Less(fn(int)->int a,fn(int)->int b){if(a==null)return false;if(b==null)return true;return a(0)<b(0);}"
        "export int Probe(){int zero=0;list<fn(int)->int> f=[null,Two,One,fn(int n)->int{return n+zero;}];f.sort(Less);"
        "map<int,fn(int)->int> m={1:Two,2:One};m.sort(Less);"
        "return f[3]==null?f[0](0)*10000+f[1](0)*1000+f[2](0)*100+m.values()[0](0)*10+m.values()[1](0):0;}",
        1212, "function values and null keep their storage while sorting", debug);
    ExpectInt("import math;export int Probe(){list<float> f=[2.0,math.sqrt(-1.0),0.0,-0.0,1.0];"
        "f.sort(fn(float a,float b)->bool{return a<b;});list<bool> b=[true,false,true];b.sort(fn(bool x,bool y)->bool{return !x&&y;});"
        "list<string> s=[\"b\",null,\"a\"];s.sort(fn(string x,string y)->bool{return x!=null&&(y==null||x<y);});"
        "return f.len()*100+(b[0]?0:10)+(s[2]==null&&s[0]==\"a\"?1:0);}", 511, "NaN, bool and null strings sort without a false change", debug);
}

int main()
{
    for (int mode = 0; mode < 2; ++mode)
    {
        const bool debug = mode != 0;
        CheckDeclarationSpacing(debug);
        CheckLists(debug);
        CheckIntegerListEnds(debug);
        CheckListSwap(debug);
        CheckSortChanges(debug);
        ExpectInt(R"(
import system;
struct Item { int id; string title; list<int> ids; map<string,string> names; set<int> seen; };
export int Probe() {
    list<Item> items = system.jsonDecode<list<Item>>("[{\"id\":1,\"title\":null,\"ids\":[3],\"names\":{\"x\":null},\"seen\":[4,5]}]");
    Item item = items[0];
    item.id = 10;
    item.ids.append(9);
    map<string,string> labels = item.names.clone();
    set<int> keys = item.seen.clone();
    keys.add(7);
    if (item.title != null || labels.len() != 1 || labels["x"] != null) return 0;
    if (keys.len() != 3 || item.seen.len() != 2 || items[0].ids[1] != 9) return 0;
    return items[0].id;
}
)", 1, "typed JSON record storage and nested clones", debug);
        ExpectInt(R"(
int Inc(int n){return n+1;}
export int Probe(){
    list<int> a=[9];a.resize(1000,42);a.resize(2);a.resize(1000);
    list<string> s=["keep"];s.resize(10,s[0]);s[0]=null;
    list<fn(int)->int> f=[];f.resize(8,Inc);f.resize(4);f.resize(10);
    list<Vector3> v=[];v.resize(6,Vector3(3,4,5));v[0].x=8;
    return a[0]==9&&a[1]==42&&a[999]==0&&s[9]=="keep"&&f[3](2)==3&&f[5]==null&&v[5].x==3?1:0;
}
)", 1, "batch list growth preserves values, callable storage and vector sharing", debug);
        ExpectInt(R"(
struct Row {int n;};
export int Probe(){
    list<Row> a=[Row(4)];map<int,Row> m={1:Row(7)};int s=0;
    foreach(Row r in a)s+=r.n;
    foreach(int k,Row r in m)s+=r.n;
    foreach(Row r in a){a[0].n=12;s+=r.n;r.n++;}
    return 100*s+a[0].n;
}
)", 1512, "read-only list and map rows and alias writes", debug);
        ExpectInt(R"(
struct Inner {int n;};
struct Pair {Inner v; list<int> data;};
export int Probe(){
    Inner v=Inner(3); list<int> data=[1];
    Pair p=Pair(v,data); v.n=9; data[0]=4;
    list<Pair> rows=[Pair(p.v,data)]; p.v.n=6;
    return rows[0].v.n*10+rows[0].data[0];
}
)", 34, "fresh constructors retain nested value and shared reference semantics", debug);
        ExpectInt(R"(
import system;
export int Probe(){
    map<int,string> names={};
    set<int> keys=set<int>();
    for(int i in 0,128){names[i]=string(i);keys.add(i);}
    map<int,string> copy=names.clone();
    set<int> saved=keys.clone();
    for(int i in 0,64){int even=i*2;names.remove(even);keys.remove(even);}
    for(int i in 0,128){
        if(copy[i]!=string(i)||!saved.contains(i))return -1;
        if(names.contains(i)!=keys.contains(i))return -2;
    }
    names[43]=null;
    if(names.len()!=64 || !names.contains(43) || names[43]!=null || copy[43]!="43")return -3;
    return names.remove(43)&&names.len()==63&&!names.contains(43)&&keys.len()==64?1:0;
}
)", 1, "map and set compact storage survives growth, clone, erase and null", debug);
        ExpectInt(R"(
struct Entry {int n;string name;bool ready;float x;list<int> data;fn(int)->int f;};
int Inc(int x){return x+1;}
export int Probe(){
    Entry a=Entry(7,"abc",true,0.5,[3],Inc);
    Entry b=a;a.name=null;a.data[0]=9;a.f=null;
    list<Entry> rows=[a,b];rows[1].n+=1;
    if(rows[0].name!=null || rows[1].name!="abc" || rows[1].data[0]!=9)return -1;
    return b.f(rows[1].n);
}
)", 9, "record layout preserves nulls, aliases and function fields", debug);
        ExpectInt(R"(
export int Probe(){
    list<string> a=["a",null,"b","c"];a.append(a[0]);a.insert(1,"new");
    if(a.remove(2)!=null || a.pop()!="a")return -1;
    list<string> copy=a.clone();a.clear();
    if(copy[1]!="new" || copy[3]!="c")return -2;
    list<int> n=[1,2,3,4];n.append(5);n.insert(2,10);n.remove(0);
    n[0]=7;n.resize(9);return n.find(10)==1 && n[8]==0 && n[0]==7?1:0;
}
)", 1, "dense list growth, nulls and ownership after removal", debug);
        ExpectInt(R"(
export int Probe(){
    list<int> a=[1,2];array<int> b=array<int>(2,3);array32<int> c=array32<int>(2,-2);
    array32<float> d=array32<float>(1,0.5);array<bool> flags=array<bool>(2,true);
    map<int,int> m={3:5};list<string> names=["a","b"];int sum=0;
    foreach(int x in a){sum+=x;a[1]=4;}
    foreach(int x in b)sum+=x;
    foreach(int x in c)sum+=x;
    foreach(float x in d)if(x==0.5)sum++;
    foreach(bool x in flags)if(x)sum++;
    foreach(int k,int v in m)sum+=k+v;
    foreach(string name in names)sum+=name.len();
    return sum;
}
)", 20, "foreach over typed sequences and map pairs", debug);
        ExpectInt(R"(
export int Probe(){
    array<int> a=array<int>(4,3);a.fill(9007199254740993);
    if(a.find(9007199254740993)!=0 || a.contains(9007199254740992))return -1;
    array32<float> b=array32<float>(2);b.fill(0.1);
    if(b.contains(0.1)||b.find(b[1])!=0)return -2;
    array32<int> c=array32<int>(2);c.fill(-2147483648);
    if(c.find(-2147483648)!=0 || c.contains(2147483648))return -3;
    array<bool> d=array<bool>(9);d.fill(true);d.resize(10);
    if(d.find(false)!=9)return -4;
    array<Vector3> v=array<Vector3>(2,Vector3(1,2,3));v.fill(v[1]);v[1]=Vector3();
    if(v.find(Vector3())!=1 || !v.contains(Vector3(1,2,3)))return -5;
    a.resize(5);return a[4]==3 ? 1 : -6;
}
)", 1, "array fill and search preserve widths, saved fills and vector ownership", debug);
        CheckListIndexDiagnostics(debug);
        CheckOperatorDiagnostics(debug);
        CheckAssignmentOrder(debug);
        CheckMaps(debug);
        CheckTryGet(debug);
        CheckStrings(debug);
        CheckRejections(debug);
    }
    std::printf("NeoCore collection regression: %d/%d passed\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
