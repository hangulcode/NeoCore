#include "NeoCore.h"
#include "NeoCoreCompiler.h"
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

static int checks = 0;
static int failures = 0;
static void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", label.c_str()); }
}

static void Reject(const std::string& source, const std::string& label)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, label);
    Check(!program && !error.ok(), "reject " + label);
}

static NeoCore::Result Invoke(const std::string& source, const std::string& label, bool debug)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, label, debug);
    Check(program != nullptr, label + " compile: " + error.message);
    if (!program) { NeoCore::Result result; result.error = error; return result; }
    NeoCore::Result result = program->Call("Probe");
    Check(result.ok(), label + " execute: " + result.error.message);
    return result;
}

static void ExpectInt(const std::string& source, std::int64_t expected, const std::string& label, bool debug)
{
    NeoCore::Result result = Invoke(source, label, debug);
    Check(result.ok() && result.value.kind() == NeoCore::Scalar::Kind::Int &&
        result.value.asInt() == expected, label + " result");
}

static void CheckKeywordBoundaries(bool debug)
{
    // return과 피연산자가 합쳐져도 같은 이름이 있으면 컴파일 오류 없이 다른 값이 나온다.
    ExpectInt("int hp=5;int returnhp=1;fn()->int f=fn()->int{return(hp);};"
        "export int Probe(){return(f());}", 5, "lambda return before an existing name", debug);
    ExpectInt(R"(int x=3;
        fn()->int neg=fn()->int{return-x;};
        fn()->bool flag=fn()->bool{return!false;};
        fn()->list<int> pair=fn()->list<int>{return[x,2];};
        fn()->string text=fn()->string{return"n" .. x;};
        export int Probe(){
            list<int> items=[4,2];
            items.sort(fn(int a,int b)->bool{return(a<b);});
            if(!flag() || text()!="n3") return 0;
            return(neg()+pair()[0]+items[0]);
        })", 2, "lambda returns next to punctuation", debug);
    ExpectInt(R"(int start=1; int x=0;
        if(false) x=100; else++x;
        for(int i in(start),3) x+=i;
        list<int> values=[2,3];
        foreach(int v in(values)) x+=v;
        switch(x){case(9): x+=10; break; default: x=0; break;}
        export int Probe(){return(x);})", 19, "file scope keyword boundaries", debug);
}

static void CheckExecution(bool debug)
{
    ExpectInt("export int Probe(){int x; int y=7; bool b; if(b) return 99; return x+y;}",
        7, "default values", debug);
    ExpectInt("export int Probe(){return Fib(10);} int Fib(int n){if(n<2)return n; return Fib(n-1)+Fib(n-2);}",
        55, "forward recursion", debug);
    ExpectInt("export int Probe(){if(Even(8)) return 1; else return 0;} bool Even(int n){if(n==0)return true;return Odd(n-1);} bool Odd(int n){if(n==0)return false;return Even(n-1);}",
        1, "mutual recursion", debug);
    ExpectInt("int count=0; void Tick(){count+=1;return;} export int Probe(){Tick();Tick();return count;}",
        2, "void functions", debug);
    ExpectInt("export int Probe(){int x=0; while(x<5){x+=1;if(x==3)continue;if(x==4)break;}return x;}",
        4, "while control", debug);
    ExpectInt("export int Probe(){int sum=0;for(int i in 0,5){sum+=i;}return sum;}",
        10, "typed range", debug);
    ExpectInt("export int Probe(){int sum=0;list<int> a=[1,2,3];foreach(int x in a)sum+=x;return sum;}",
        6, "list foreach", debug);
    ExpectInt("export int Probe(){int n=0;bool keep=true;while(keep){n+=1;keep=n<3;}return n;}",
        3, "while with a bool variable", debug);
    ExpectInt("export int Probe(){int x=2;{int x=8;x+=1;}return x;}",
        2, "block shadowing", debug);
    ExpectInt("int x=1; int Change(){x=5;return 2;} export int Probe(){int y=x+Change();return y*10+x;}",
        35, "left operand snapshot", debug);
    ExpectInt("int x=1; int Change(){x=5;return 2;} int Pair(int a,int b){return a*10+b;} export int Probe(){return Pair(x,Change());}",
        12, "argument snapshot", debug);
    ExpectInt("export int Probe(){string x; list<int> s=null; if(x==null && s==null)return 1;return 0;}",
        1, "reference defaults are null", debug);
    ExpectInt("export int Probe(){return int(3.75);}", 3, "explicit narrowing", debug);
    ExpectInt("export int Probe(){string s=string(int(float(\"-7.75\")));"
        "if(s!=\"-7\"||string(true)!=\"true\"||string(null)!=\"null\")return 0;return int(s);}",
        -7, "nested scalar conversions use type names", debug);
    ExpectInt("export int Probe(){string s=\"a\"..\"b\"; if(s==\"ab\")return 1;return 0;}",
        1, "typed strings", debug);
    ExpectInt("export int Probe(){int x=1; x<<=4;return ~x;}", -17, "integer operators", debug);

    NeoCore::Result promoted = Invoke("float Id(float v){return v;} export float Probe(){float x=1; x+=2; return Id(x)+1;}",
        "numeric promotion", debug);
    Check(promoted.ok() && promoted.value.kind() == NeoCore::Scalar::Kind::Float &&
        promoted.value.asFloat() == 4.0, "promotion writes actual float value");
    NeoCore::Result returned = Invoke("export float Probe(){return 3;}", "return promotion", debug);
    Check(returned.ok() && returned.value.kind() == NeoCore::Scalar::Kind::Float &&
        returned.value.asFloat() == 3.0, "return promotion materialized");
    NeoCore::Result literals = Invoke("export float Probe(){return .5+1.+1.e1+.5e1;}", "fractional literal spellings", debug);
    Check(literals.ok() && literals.value.kind() == NeoCore::Scalar::Kind::Float &&
        literals.value.asFloat() == 16.5, "fractional spellings preserve value");

    // 인자는 값으로 전달하고 변경 결과는 반환값으로 명시적으로 대입한다.
    ExpectInt("int Change(int a,int b){a=4;b+=a;return b;} export int Probe(){int x=1;return Change(x,x)*10+x;}",
        51, "repeated arguments are independent values", debug);
    ExpectInt("int Add(int x){return x+1;} int Relay(int x){return Add(x);} export int Probe(){int x=5;x=Relay(x);return x;}",
        6, "forwarded value return", debug);
    ExpectInt("int x=3;void Set(){x=9;} export int Probe(){Set();return x;}",
        9, "explicit global mutation", debug);
    ExpectInt("int Local(int a){a=7;return a;} export int Probe(){int x=3;return Local(x)*10+x;}",
        73, "parameter mutation preserves caller value", debug);
    ExpectInt("int x=3;int Change(){x=8;return 2;} int Pair(int a,int b){return a*10+b;} export int Probe(){return Pair(x,Change());}",
        32, "snapshot before global mutation call", debug);
    ExpectInt("export int Probe(){int x=1;int y=7;int copy=x;copy=y;y=9;return x*100+copy*10+y;}",
        179, "local copies do not alias", debug);
    ExpectInt("export int Probe(){int x=1;int copy=x;{int x=9;copy=x;}return x*10+copy;}",
        19, "copied value with shadowed name", debug);
    ExpectInt("int count=0;bool Bump(){count+=1;return true;} export int Probe(){bool a=false&&Bump();bool b=true||Bump();return count;}",
        0, "short circuit excludes global mutation", debug);
    NeoCore::Result valueFloat = Invoke("float Add(float x){return x+0.5;} export float Probe(){float x=1;x=Add(x);return x;}",
        "float value return", debug);
    Check(valueFloat.ok() && valueFloat.value.kind() == NeoCore::Scalar::Kind::Float &&
        valueFloat.value.asFloat() == 1.5, "float return retains promoted storage");
    NeoCore::Result valueString = Invoke("string Set(string s){s=\"new\";return s;} export string Probe(){string s=\"old\";return Set(s);}",
        "string value return", debug);
    Check(valueString.ok() && valueString.value.kind() == NeoCore::Scalar::Kind::String &&
        valueString.value.asString() == "new", "string return owns updated value");
}

static void CheckEnum(bool debug)
{
    // 이름만 같은 다른 타입이나 정수는 자동 변환하지 않는다. 명시한 변환은 등록 여부와 관계없이 64비트를 유지한다.
    const std::string mode =
        "const int Base=1<<32;enum Mode{Failed=-1,Idle,Active=Base+1,Done,};"
        "const Mode Initial=Mode.Active;const Mode Other=Mode(999);";
    ExpectInt(mode +
        "struct Task{Mode state=Initial;Mode previous;};Mode global;"
        "Mode Next(Mode m=Mode.Done){return m;}"
        "export int Probe(){Task t;if(global!=Mode.Idle||t.state!=Initial||t.previous!=Mode.Idle)return -1;"
        "t.state=Next();Mode s=true?t.state:Mode.Failed;if(s!=Mode.Done)return -2;return int(s);}",
        4294967298LL, "enum fields, defaults, parameters and conditional", debug);
    ExpectInt(mode +
        "int Pick(Mode m){switch(m){case Mode.Idle,Initial:return 1;case Mode(999):return 2;case Mode.Failed:return 3;default:return 4;}}"
        "int ByCode(int n){switch(n){case int(Mode.Active):return 5;default:return 6;}}"
        "export int Probe(){return Pick(Mode.Active)*10000+Pick(Other)*1000+Pick(Mode.Failed)*100+Pick(Mode(7))*10+ByCode(int(Initial));}",
        12345, "enum and int switch labels use explicit casts in both directions", debug);
    ExpectInt(mode +
        "int calls;Mode Read(){calls++;return Mode.Done;}"
        "export int Probe(){string text=string(Read())..\"!\";if(text!=\"Done!\"||calls!=1)return -1;"
        "if((\"mode=\"..Mode.Failed)!=\"mode=Failed\"||string(Other)!=\"999\")return -2;"
        "if((Read()..\"?\")!=\"Done?\")return -3;return calls;}",
        2, "enum text uses symbolic names or decimal integers with single evaluation", debug);
    ExpectInt(mode +
        "export int Probe(){Mode current=Mode.Failed;fn(Mode)->Mode take=fn(Mode next)->Mode{Mode old=current;current=next;return old;};"
        "if(take(Mode.Active)!=Mode.Failed)return 0;return int(take(Other));}",
        4294967297LL, "enum capture and function values", debug);
    ExpectInt("enum E{Low=-9223372036854775808,Zero=0,High=9223372036854775807};"
        "export int Probe(){if(string(E.Low)!=\"Low\"||string(E.High)!=\"High\")return -1;"
        "if(int(E(-9223372036854775808))!=int(E.Low))return -2;return int(E.High);}",
        (std::numeric_limits<std::int64_t>::max)(), "enum int64 endpoints", debug);
}

static void CheckEnumErrors()
{
    const std::string prefix = "enum E{Zero,One};enum F{Zero,One};E e=E.One;int i=1; ";
    const char* invalid[] = {
        "E x=1;", "int x=e;", "float x=e;", "E x=F.One;", "E x=null;", "E x=One;", "E x=E.Bad;",
        "E x=E(1.0);", "E x=E(true);", "E x=E(F.One);", "float x=float(e);", "E x=E();",
        "e++;", "e+=1;", "if(e);", "if(e<i);", "if(e<E.One);", "if(e==1);", "if(e==F.One);",
        "E.One=e;", "int x=e&1;", "list<E> xs=[1];", "array32<E> a;", "map<E,int> m={1:5};",
        "switch(e){case 1:;}", "switch(i){case E.One:;}", "switch(e){case F.One:;}",
        "switch(e){case E.One:;case E(1):;}", "switch(e){case E(i):;}",
        "public E exposed;", "public void Show(list<E> x){}", "public struct S{E x;};",
        "public E Read(){return e;}", "enum E{A};", "struct E{int x;};",
        "enum Bad{};", "enum Bad{A=1};", "enum Bad{A,A};", "enum Bad{A,B=0};",
        "enum Bad{A,B=i};", "enum Bad{A,B=1.0};", "enum Bad{A,B=9223372036854775807,C};",
        "enum math{A};", "enum system{A};", "enum jobs{A};", "enum coroutine{A};",
        "export enum Bad{A};", "void Bad(){enum Local{A};}"
    };
    for (const char* source : invalid) Reject(prefix + source, std::string("enum: ") + source);
}

static void CheckStringConcatenation(bool debug)
{
    using namespace NeoCore;
    const auto before = NeoCore::GetAllocationStats();
    Error error;
    const std::string imageSource = "string saved;\n"
        "export string Pair(string a,string b){return a..b;}\n"
        "export string ReplaceLeft(string a,string b){string alias=a;a=a..b;return alias..\"|\"..a;}\n"
        "export string ReplaceRight(string a,string b){string alias=b;b=a..b;return alias..\"|\"..b;}\n"
        "export string Double(string a){string alias=a;a=a..a;return alias..\"|\"..a;}\n"
        "export string Global(string a,string b){saved=a;saved=saved..b;return saved;}\n"
        "export int Length(string a,string b){string s=a..b;return s.len();}\n"
        "export int Key(string a,string b){string key=a..b;map<string,int> m={key:7};return m[a..b];}\n"
        "string Change(){saved=\"changed\";return \"right\";}\n"
        "export string Order(){saved=\"left\";return saved..Change()..\"|\"..saved;}\n"
        "export string Right(int x){return \"v\"..string(x);}\n"
        "export string AppendTwice(int x){saved=\"abc\"..x;string other=saved;"
        "saved=saved..x;saved=saved..x;return other..\"|\"..saved;}\n"
        "export string Left(int x){return string(x)..\"v\";}\n"
        "export string ImplicitRight(int x){return \"v\"..x;}\n"
        "export string ImplicitLeft(int x){return x..\"v\";}\n"
        "export string Both(int x,int y){return string(x)..string(y);}\n"
        "export string Retained(int x){string text=string(x);string joined=text..\"x\";return text..\"|\"..joined;}\n"
        "export string PlainFloat(float x){return string(x);}\n"
        "export string JoinFloat(float x){return \"v\"..string(x);}\n"
        "export string ImplicitFloat(float x){return \"v\"..x;}\n"
        "export string ImplicitFloatLeft(float x){return x..\"v\";}\n"
        "export string JoinBool(bool x){return string(x)..\"v\";}\n"
        "export string ImplicitBool(bool x){return \"v\"..x..\"|\"..x..\"v\";}\n"
        "export string ImplicitBoolLeft(bool x){return x..\"v\";}\n"
        "export string NullableScalar(string x){return x..1..\"|\"..(2..x);}\n"
        "export string JoinNull(string x){return \"v\"..string(x);}\n"
        "int number;string Bump(){number=7;return \"R\";}\n"
        "export string ScalarOrder(){number=1;return string(number)..Bump();}\n"
        "export string ImplicitScalarOrder(){number=1;return number..Bump();}\n";
    auto program = Program::Compile(
        imageSource,
        error, "string-concat.nc", debug);
    Check(bool(program), "string concatenation compile: " + error.message);
    if (!program) return;
    std::vector<std::uint8_t> image;
    Check(Program::CompileImage(imageSource, image, error, "string-concat.nc", debug), "save string concatenation image");
    const std::string values[] = {
        "", "item", std::string(15, 'x'), std::string(16, 'y'), std::string(4096, 'z'),
        "한글🙂", std::string("a\0b", 3), std::string("\xe2", 1), std::string("\x82\xac", 2)
    };
    for (int loaded = 0; loaded != 2; ++loaded)
    {
        if (loaded) program = Program::LoadImage(image, error);
        Check(bool(program), "load string concatenation image: " + error.message);
        if (!program) return;
        for (const auto& a : values) for (const auto& b : values)
        {
            const std::vector<Scalar> arguments = {Scalar::String(a), Scalar::String(b)};
            const char* functions[] = {"Pair", "ReplaceLeft", "ReplaceRight", "Global"};
            const std::string expected[] = {a + b, a + "|" + a + b, b + "|" + a + b, a + b};
            for (int i = 0; i != 4; ++i)
            {
                const Result result = program->Call(functions[i], arguments);
                Check(result.ok() && result.value.kind() == Scalar::Kind::String &&
                    result.value.asString() == expected[i], std::string(functions[i]) + " bytes and alias ownership");
            }
            const Result key = program->Call("Key", arguments);
            Check(key.ok() && key.value.asInt() == 7, "concatenation hash survives pool reuse");
        }
        for (const auto& a : values)
        {
            const Result doubled = program->Call("Double", {Scalar::String(a)});
            Check(doubled.ok() && doubled.value.asString() == a + "|" + a + a, "self concatenation preserves alias");
        }
        // 끝에서 잘린 UTF-8 두 조각은 연결 뒤 완전한 한 글자가 될 수 있다.
        const Result length = program->Call("Length", {Scalar::String(std::string("\xe2", 1)), Scalar::String(std::string("\x82\xac", 2))});
        Check(length.ok() && length.value.asInt() == 1, "joined UTF-8 length is recomputed");
        const Result unicode = program->Call("Length", {Scalar::String("한글"), Scalar::String("🙂")});
        Check(unicode.ok() && unicode.value.asInt() == 3, "Unicode length counts code points");
        const Result nullLeft = program->Call("Pair", {Scalar::Null(), Scalar::String("x")});
        const Result nullRight = program->Call("Pair", {Scalar::String("x"), Scalar::Null()});
        const Result bothNull = program->Call("Pair", {Scalar::Null(), Scalar::Null()});
        Check(nullLeft.ok() && nullLeft.value.asString() == "nullx" &&
            nullRight.ok() && nullRight.value.asString() == "xnull" &&
            bothNull.ok() && bothNull.value.asString() == "nullnull", "null concatenation preserves spelling");
        const Result order = program->Call("Order");
        Check(order.ok() && order.value.asString() == "leftright|changed", "concatenation preserves evaluation order");
        const std::int64_t integers[] = {0, 1, -1, INT64_MIN, INT64_MAX};
        for (const auto n : integers)
        {
            const std::string digits = std::to_string(n);
            const Result appended = program->Call("AppendTwice", {Scalar::Int(n)});
            Check(appended.ok() && appended.value.asString() == "abc" + digits + "|abc" + digits + digits + digits,
                "integer append preserves a global alias and then grows its private buffer");
            const Result left = program->Call("Left", {Scalar::Int(n)});
            const Result right = program->Call("Right", {Scalar::Int(n)});
            const Result both = program->Call("Both", {Scalar::Int(n), Scalar::Int(n)});
            const Result retained = program->Call("Retained", {Scalar::Int(n)});
            const Result implicitLeft = program->Call("ImplicitLeft", {Scalar::Int(n)});
            const Result implicitRight = program->Call("ImplicitRight", {Scalar::Int(n)});
            Check(implicitLeft.ok() && implicitLeft.value.asString() == digits + "v" &&
                implicitRight.ok() && implicitRight.value.asString() == "v" + digits,
                "implicit int concatenation preserves the full int64 range");
            Check(left.ok() && left.value.asString() == digits + "v" && right.ok() &&
                right.value.asString() == "v" + digits && both.ok() && both.value.asString() == digits + digits &&
                retained.ok() && retained.value.asString() == digits + "|" + digits + "x", "integer conversion and retained result");
        }
        for (const double n : {0.0, -0.0, 0.1, 1.0e100,
            std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
            std::numeric_limits<double>::quiet_NaN()})
        {
            const Result plain = program->Call("PlainFloat", {Scalar::Float(n)});
            const Result joined = program->Call("JoinFloat", {Scalar::Float(n)});
            const Result implicit = program->Call("ImplicitFloat", {Scalar::Float(n)});
            const Result implicitLeft = program->Call("ImplicitFloatLeft", {Scalar::Float(n)});
            Check(plain.ok() && implicit.ok() && implicitLeft.ok() &&
                implicit.value.asString() == "v" + plain.value.asString() &&
                implicitLeft.value.asString() == plain.value.asString() + "v",
                "implicit float concatenation matches explicit formatting including nonfinite values");
            Check(plain.ok() && joined.ok() && joined.value.asString() == "v" + plain.value.asString(), "float conversion preserves formatting");
        }
        const Result boolean = program->Call("JoinBool", {Scalar::Bool(true)});
        const Result convertedNull = program->Call("JoinNull", {Scalar::Null()});
        const Result scalarOrder = program->Call("ScalarOrder");
        Check(boolean.ok() && boolean.value.asString() == "truev" && convertedNull.ok() &&
            convertedNull.value.asString() == "vnull", "bool and null conversion");
        Check(scalarOrder.ok() && scalarOrder.value.asString() == "1R", "conversion cannot cross a mutating call");
        const Result implicitOrder = program->Call("ImplicitScalarOrder");
        Check(implicitOrder.ok() && implicitOrder.value.asString() == "1R", "implicit conversion snapshots before a mutating call");
        for (bool flag : {false, true})
        {
            const std::string text = flag ? "true" : "false";
            const Result implicit = program->Call("ImplicitBool", {Scalar::Bool(flag)});
            const Result implicitLeft = program->Call("ImplicitBoolLeft", {Scalar::Bool(flag)});
            Check(implicit.ok() && implicit.value.asString() == "v" + text + "|" + text + "v" &&
                implicitLeft.ok() && implicitLeft.value.asString() == text + "v", "implicit bool conversion on either side");
        }
        const Result nullable = program->Call("NullableScalar", {Scalar::Null()});
        Check(nullable.ok() && nullable.value.asString() == "null1|2null", "nullable strings retain their spelling beside scalars");
    }
    program.reset();
    const auto after = NeoCore::GetAllocationStats();
    Check(before.strings == after.strings, "concatenation releases all owned strings");
}

int main()
{
    const struct { const char* source; const char* label; } invalid[] = {
        {"var x=1;", "no inferred declaration"},
        {"fun F(){return 1;}", "no fun syntax"},
        {"int32 x=1;", "no int32 scalar"},
        {"float32 x=1.0;", "no float32 scalar"},
        {"any x=1;", "no any"},
        {"int F(float32 x){return 1;}", "no float32 parameter"},
        {"int x=1.5;", "no implicit narrowing"},
        {"string s=string();", "missing string conversion argument"},
        {"string s=string(1,2);", "excess string conversion arguments"},
        {"list<int> xs=[1];string s=string(xs);", "no collection conversion to string"},
        {"int x=true;", "bool is not int"},
        {"float x=false;", "bool is not float"},
        {"string s=1;", "no implicit string assignment"},
        {"void F(string s){} F(1);", "no implicit string argument"},
        {"string F(){return 1;}", "no implicit string return"},
        {"string s=\"v\"+1;", "plus is not string concatenation"},
        {"string s=1 .. 2;", "concatenation needs a string operand"},
        {"string s=true .. false;", "bool concatenation needs a string operand"},
        {"string s=1 .. 2 .. \"v\";", "later string does not convert earlier non-string operands"},
        {"string s=\"v\" .. (1 .. 2);", "outer string does not convert a non-string subexpression"},
        {"string s=\"v\" .. null;", "no implicit null literal concatenation"},
        {"list<int> a=[1];string s=\"v\" .. a;", "no implicit list concatenation"},
        {"map<string,int> a={};string s=a .. \"v\";", "no implicit map concatenation"},
        {"array<int> a=array<int>(1);string s=\"v\" .. a;", "no implicit array concatenation"},
        {"struct S{int n;};string s=\"v\" .. S(1);", "no implicit struct concatenation"},
        {"string s=Vector3(1,2,3) .. \"v\";", "no implicit vector concatenation"},
        {"int F(){return 1;}string s=\"v\" .. F;", "no implicit function concatenation"},
        {"void F(){} string s=\"v\" .. F();", "no void concatenation"},
        {"int x=null;", "nonnull int"},
        {"int? x=1;", "no nullable marker"},
        {"string? s=null;", "no nullable marker on references"},
        {"void x;", "no void variable"},
        {"int F(){int x=1;}", "nonvoid missing return"},
        {"int F(bool b){if(b)return 1;}", "partial return"},
        {"void F(){return 1;}", "void return value"},
        {"int F(){return;}", "nonvoid bare return"},
        {"int F(){return 1.2;}", "return narrowing"},
        {"void F(){} int x=F();", "void expression"},
        {"int F(int x){return x;} int x=F();", "missing argument"},
        {"int F(int x){return x;} int x=F(1,2);", "excess argument"},
        {"int F(int x){return x;} int x=F(1.2);", "argument narrowing"},
        {"int F(int x){return x;} int F(float x){return 1;}", "no overload"},
        {"int F();", "no prototype"},
        {"if(1){}", "boolean condition"},
        {"int x=3.0%2.0;", "integer remainder"},
        {"int x=y; int y=1;", "declaration order"},
        {"int F(){return x;} int x=1;", "global declaration order"},
        {"int x=unknown(1);", "unknown function"},
        {"int x=1; x.nope();", "no dynamic member"},
        {"int x=[1,2];", "no unchecked list"},
        {"import unknown_module;", "no unchecked import"},
        {"break;", "break outside loop"},
        {"continue;", "continue outside loop"},
        {"return;", "return outside function"},
        {"int x=1; int x=2;", "duplicate variable"},
        {"{int x=1;} x=2;", "scope escape"},
        {"const int X=1; X=2;", "const assignment"},
        {"const bool X=1<2;", "const comparison explicitly deferred"},
        {"const string X=\"a\"..\"b\";", "const string operation explicitly deferred"},
        {"int x=9223372036854775808;", "positive decimal overflow"},
        {"int x=-9223372036854775809;", "negative decimal overflow"},
        {"int x=0x10000000000000000;", "hexadecimal overflow"},
        {"int& r;", "reference requires binding"},
        {"int& r=1;", "no reference temporary"},
        {"int x=1;float& r=x;", "no reference conversion"},
        {"void F(int& r){} F(1);", "no temporary reference argument"},
        {"int& F(){int x=1;return x;}", "no reference return"},
        {"const int x=1;int& r=x;", "no mutable const reference"},
        {"int x=0;int* p=x;", "no pointer"}
    };
    for (const auto& item : invalid) Reject(item.source, item.label);
    // 옛 변환 이름을 쓴 위치에서 새 타입 이름까지 안내해야 한다.
    for (const std::string type : {"int", "float", "string"})
    {
        const std::string oldName = "to" + type;
        NeoCore::Error error;
        auto program = NeoCore::Program::Compile("\nprint(" + oldName + "(1));", error, "conversion.nc");
        Check(!program && error.line == 2 && error.column == 7 &&
            error.message.find(oldName) != std::string::npos && error.message.find("'" + type + "'") != std::string::npos,
            "replacement for " + oldName + " at call site: " + error.message);
    }
    CheckEnumErrors();
    CheckEnum(false);
    CheckEnum(true);
    CheckExecution(false);
    CheckExecution(true);
    CheckKeywordBoundaries(false);
    CheckKeywordBoundaries(true);
    CheckStringConcatenation(false);
    CheckStringConcatenation(true);

    NeoCore::Error error;
    auto program = NeoCore::Program::Compile("int n=0;n+=1;int Private(){return 0;} export int Count(){return n;} export float Add(float x){return x+0.5;}", error);
    Check(program != nullptr, "host API compile");
    if (program)
    {
        Check(!program->Call("Private").ok(), "host cannot invoke private function");
        Check(!program->Call("Add").ok(), "host arity validation");
        Check(!program->Call("Add", {NeoCore::Scalar::String("bad")}).ok(), "host type validation");
        NeoCore::Result sum = program->Call("Add", {NeoCore::Scalar::Int(2)});
        Check(sum.ok() && sum.value.kind() == NeoCore::Scalar::Kind::Float && sum.value.asFloat() == 2.5,
            "host int-to-float conversion");
        Check(program->Run().ok() && program->Run().ok(), "global init once");
        NeoCore::Result count = program->Call("Count");
        Check(count.ok() && count.value.kind() == NeoCore::Scalar::Kind::Int && count.value.asInt() == 1,
            "repeated Run does not repeat initialization");
    }
    auto failing = NeoCore::Program::Compile("int zero=0;int x=1/zero;export int F(int x){return x;}", error);
    Check(failing != nullptr, "Compile does not execute initialization");
    if (failing)
    {
        NeoCore::Result wrong = failing->Call("F", {NeoCore::Scalar::String("bad")});
        Check(!wrong.ok() && wrong.error.message.find("requires int") != std::string::npos,
            "host checks arguments before initialization");
        Check(!failing->Run().ok() && !failing->Run().ok(), "failed initialization stays failed");
        Check(!failing->Call("F", {NeoCore::Scalar::Int(1)}).ok(), "init failure blocks exports");
    }
    NeoCore::Scalar retained;
    {
        auto values = NeoCore::Program::Compile("export string Text(){return \"owned\";} export void Empty(){} export string Missing(){return null;} export float Present(){return 2;} export int Fail(){int zero=0;return 1/zero;}", error);
        Check(values != nullptr, "return boundary program compiles");
        if (values)
        {
            NeoCore::Result text = values->Call("Text");
            Check(text.ok() && text.value.kind() == NeoCore::Scalar::Kind::String, "string result");
            retained = text.value;
            NeoCore::Result empty = values->Call("Empty");
            Check(empty.ok() && empty.value.kind() == NeoCore::Scalar::Kind::Void, "void result");
            NeoCore::Result missing = values->Call("Missing");
            Check(missing.ok() && missing.value.kind() == NeoCore::Scalar::Kind::Null, "null reference result");
            NeoCore::Result present = values->Call("Present");
            Check(present.ok() && present.value.kind() == NeoCore::Scalar::Kind::Float && present.value.asFloat() == 2.0,
                "float result promotion");
            Check(!values->Call("Fail").ok(), "execution failure reported");
            Check(values->Call("Text").ok(), "call after failure");
        }
    }
    Check(retained.kind() == NeoCore::Scalar::Kind::String && retained.asString() == "owned", "result owns string after program destruction");
    auto vectors = NeoCore::Program::Compile("int zero=0;int x=1/zero;export void Use(Vector3 value){}", error);
    Check(vectors != nullptr, "host vector boundary compile");
    if (vectors)
    {
        NeoCore::Result result = vectors->Call("Use", {NeoCore::Scalar::Int(1)});
        Check(!result.ok() && result.error.message.find("requires Vector3") != std::string::npos,
            "host scalar argument mismatch is rejected before init");
    }
    NeoCore::StaticCompileResult diagnostic;
    Check(!NeoCore::CompileStaticSource("int x=1;\nint y=\"bad\";", diagnostic) && diagnostic.errorLine == 2,
        "original source error line");
    std::string deep = "export int Probe(){return 1";
    for (int i = 0; i < 5000; ++i) deep += "+1";
    deep += ";}";
    Check(!NeoCore::CompileStaticSource(deep, diagnostic) && !diagnostic.errorMessage.empty(),
        "flat expression complexity fails without native stack overflow");
    std::printf("NeoCore static regression: %d/%d passed\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
