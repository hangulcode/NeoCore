#include "NeoCore.h"
#include <cstdio>
#include <string>
#include <vector>

static int checks = 0;
static int failures = 0;

static void Check(bool condition, const std::string& message)
{
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message.c_str()); }
}

static void Expect(const char* source, long long expected, const char* label, bool debug, bool checkImage = false)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, label, debug);
    Check(program != nullptr, std::string(label) + " compile: " + error.message);
    if (!program) return;
    for (int pass = 0; pass < (checkImage ? 2 : 1); ++pass)
    {
        if (pass == 1)
        {
            std::vector<std::uint8_t> image;
            bool saved = NeoCore::Program::CompileImage(source, image, error, label, debug);
            Check(saved, std::string(label) + " save: " + error.message);
            if (!saved) return;
            program = NeoCore::Program::LoadImage(image, error);
            Check(program != nullptr, std::string(label) + " load: " + error.message);
            if (!program) return;
        }
        NeoCore::Result result = program->Call("Probe");
        const std::string context = std::string(label) + (pass ? " (image)" : " (source)");
        Check(result.ok() && !result.suspended(), context + " run: " + result.error.message);
        if (!result.ok() || result.suspended()) return;
        Check(result.value.kind() == NeoCore::Scalar::Kind::Int && result.value.asInt() == expected, context);
    }
}

static void Reject(const char* source, const char* label)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, label);
    Check(!program && !error.message.empty(), std::string(label) + " must reject");
}

// 컴파일은 통과하지만 실행이 지정한 메시지로 실패해야 하는 경우.
static void FailsAtRuntime(const char* source, const char* messagePart, const char* label, bool debug)
{
    NeoCore::Error error;
    std::unique_ptr<NeoCore::Program> program = NeoCore::Program::Compile(source, error, label, debug);
    Check(program != nullptr, std::string(label) + " compile: " + error.message);
    if (!program) return;
    NeoCore::Result result = program->Call("Probe");
    Check(!result.ok() && result.error.message.find(messagePart) != std::string::npos,
        std::string(label) + " runtime failure: " + result.error.message);
}

// 첨자는 지역 슬롯에 두고, 같은 함수의 전역 목록과 지역 별칭에서 모두 행을 읽고 쓴다.
static void CheckRowFields(bool debug)
{
    Expect(R"(
        struct Row { int hp; float x; bool active; list<int> cargo; };
        list<Row> rows = [Row(5, 0.5, true, [1]), Row(8, 2.0, false, [2])];
        export int Probe() {
            int i = 1;
            list<Row> alias = rows;
            Row copy = rows[i];
            rows[i].hp = rows[i-1].hp;
            alias[i].hp += 4;
            rows[i].hp -= 2;
            rows[i].x = rows[i-1].x;
            rows[i].x += 2;
            alias[i].x -= 0.25;
            rows[i].active = !alias[i].active;
            copy.cargo[0] = 7;
            if (copy.hp != 8 || copy.x != 2.0 || copy.active || rows[i].cargo[0] != 7) return 0;
            if (rows[0].hp != 5 || rows[0].x != 0.5 || rows[0].cargo[0] != 1) return 0;
            if (alias[i].hp == 7 && rows[i].x == 2.25 && alias[i].active) return 1;
            return 0;
        }
    )", 1, "row fields preserve struct copies, list aliases and shared collection fields", debug, true);

    // 우변이 행과 첨자를 바꾸면 새 행을 갱신한다. 첨자 계산 중에 바뀐 우변 변수는 이전 값을 쓴다.
    Expect(R"(
        struct Row { int hp; bool active; };
        list<Row> rows = [Row(1, false), Row(2, false)];
        int i = 0; int calls = 0; bool flag = true;
        int Swap() { i = 1; rows[i] = Row(40, false); return 2; }
        int Key() { calls++; flag = false; return i; }
        export int Probe() {
            rows[Key()].hp += Swap();
            flag = true;
            bool stored = (rows[Key()].active = flag);
            if (calls != 2 || flag || !stored || !rows[1].active || rows[0].hp != 1) return 0;
            return rows[1].hp;
        }
    )", 42, "row updates evaluate the RHS before the key and preserve the result", debug, true);

    Expect("struct Row{int n;};export int Probe(){int i=0;list<Row> rows=[Row(9223372036854775807)];"
        "rows[i].n+=1;if(rows[i].n>=0)return 0;rows[i].n-=1;return rows[i].n;}",
        9223372036854775807LL, "row integer addition and subtraction wrap", debug, true);

    // 반환값·중첩 목록·람다 캡처에서 꺼낸 수신자의 정확한 타입이 이미지에도 남아야 한다.
    Expect(R"(
        enum Mode { Off, On };
        struct Row { int hp; bool alive; Mode mode; };
        list<Row> rows = [Row(1, true, Mode.Off)];
        list<Row> GetRows(){return rows;}
        export int Probe() {
            int i = 0;
            list<list<Row>> grid=[rows];
            list<Row> local = rows;
            fn(int)->int read = fn(int k)->int { return local[k].hp; };
            GetRows()[i].hp += 2;
            grid[0][i].mode = Mode.On;
            while (rows[i].alive) { rows[i].alive = false; grid[i][i].hp += 1; }
            if (rows[i].mode != Mode.On) return 0;
            return read(i);
        }
    )", 4, "row list types survive calls, nested lists and captures", debug, true);

    // 필드 번호 4·5·6비트의 마지막 값과 바로 다음 값을 함께 써서 잘린 번호의 이웃 필드 덮어쓰기를 잡는다.
    std::string wide = "struct Wide{";
    for (int i = 0; i <= 64; ++i)
        wide += (i == 31 || i == 32 ? "bool f" : "int f") + std::to_string(i) + ";";
    wide += "};export int Probe(){Wide w;list<Wide> rows=[w];int i=0;"
        "rows[i].f15+=3;rows[i].f16-=4;rows[i].f31=true;rows[i].f32=rows[i].f31;rows[i].f31=false;"
        "rows[i].f63=17;rows[i].f64=23;"
        "if(rows[i].f0!=0||rows[i].f15!=3||rows[i].f16!=-4||rows[i].f31||!rows[i].f32)return 0;"
        "return rows[i].f63*100+rows[i].f64;}";
    Expect(wide.c_str(), 1723, "row field encoding boundaries and fallback", debug, true);

    FailsAtRuntime("struct S{int n;};export int Probe(){list<S> l=[S(1)];int i=-1;return l[i].n;}",
        "list index out of range on read", "row load rejects a negative local index", debug);
    FailsAtRuntime("struct S{float n;};export int Probe(){list<S> l=[S(1.0)];int i=1;l[i].n=0.5;return 0;}",
        "list index out of range on read", "row store rejects an index equal to length", debug);
    FailsAtRuntime("struct S{bool b;};export int Probe(){list<S> l;int i=0;l[i].b=true;return 0;}",
        "from null", "boolean field store rejects a null list", debug);
    FailsAtRuntime("struct S{int n;};export int Probe(){list<S> l=[];int i=0;l[i].n+=1;return 0;}",
        "list index out of range on read", "row update rejects an empty list", debug);
}

static void CheckClosureAfterUnwind(bool debug)
{
    const char* source = R"(
        fn(int)->int callback;
        fn(int)->int Make(int state) {
            return fn(int depth)->int {
                if (depth < 0) return state;
                state += 1;
                if (depth > 0) return callback(depth - 1);
                int zero = 0;
                return state / zero;
            };
        }
        export int Fail() { callback = Make(0); return callback(2); }
        export int Read() { return callback(-1); }
    )";
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(source, error, "recursive closure unwind", debug);
    Check(program != nullptr, "recursive closure unwind compile: " + error.message);
    if (!program) return;
    NeoCore::Result failure = program->Call("Fail");
    Check(!failure.ok() && failure.error.message.find("division by zero") != std::string::npos,
        "recursive closure reports the inner failure");
    NeoCore::Result read = program->Call("Read");
    Check(read.ok() && read.value.kind() == NeoCore::Scalar::Kind::Int && read.value.asInt() == 3,
        "unwinding preserves the innermost capture write: " + read.error.message);
}

// 이름 있는 함수가 같은 클로저에 재진입해도 이미 평가한 값은 유지하고 다음 읽기에는 변경을 반영한다.
static void CheckReentrantOperands(bool debug)
{
    const std::string scalar = R"(
        fn(int)->int callback;
        int Reenter() { return callback(1); }
        int Pair(int a, int b) { return a * 10 + b; }
        fn(int)->int Make(int x) {
            return fn(int mode)->int {
                if (mode == 0) return x + Reenter();
                if (mode == 1) { x = 9; return 2; }
                if (mode == 2) return x;
                return Pair(x, Reenter());
            };
        }
        int Run(int mode) {
            callback = Make(3);
            int result = callback(mode);
            return result * 10 + callback(2);
        }
    )";
    Expect((scalar + "export int Probe(){return Run(0);}").c_str(), 59,
        "capture as left operand before reentry", debug, true);
    Expect((scalar + "export int Probe(){return Run(3);}").c_str(), 329,
        "capture as earlier argument before reentry", debug, true);

    // 첨자를 계산하는 동안 캡처가 다른 컬렉션을 가리켜도 원래 컬렉션을 읽고 쓴다.
    struct Collection { const char* type; const char* initial; const char* replacement; };
    const Collection collections[] = {
        { "list<int>", "[30]", "[90]" },
        { "array<int>", "array<int>(1,30)", "array<int>(1,90)" },
        { "array32<int>", "array32<int>(1,30)", "array32<int>(1,90)" },
        { "map<int,int>", "{0:30}", "{0:90}" }
    };
    for (const auto& item : collections)
    {
        const std::string type = item.type;
        const std::string source =
            "fn(int)->int callback; int Reenter(){return callback(1);}"
            "fn(int)->int Make(" + type + " a){return fn(int mode)->int{"
            "if(mode==1){a=" + item.replacement + ";return 0;}"
            "if(mode==2)return a[Reenter()];" + type + " original=a;"
            "a[Reenter()]=7;return original[0]*100+a[0];};}"
            "int Run(int mode){callback=Make(" + item.initial + ");return callback(mode);}";
        Expect((source + "export int Probe(){return Run(0);}").c_str(), 790,
            (type + " store keeps receiver across reentry in index").c_str(), debug, true);
        Expect((source + "export int Probe(){return Run(2);}").c_str(), 30,
            (type + " load keeps receiver across reentry in index").c_str(), debug, true);
    }

    Expect(R"(
        fn(int)->int callback;
        int Reenter() { return callback(1); }
        fn(int)->int Make(list<string> xs) {
            return fn(int mode)->int {
                if (mode == 1) { xs = ["new"]; return 0; }
                string s = xs[Reenter()];
                if (s == "old" && xs[0] == "new") return 1;
                return 0;
            };
        }
        export int Probe() { callback = Make(["old"]); return callback(0); }
    )", 1, "string list load keeps captured receiver across reentry", debug, true);

    // 우변과 수신자를 모두 보존한다. 우변의 캡처는 out 인자로만 변경한다.
    Expect(R"(
        fn(int)->int callback;
        int Reenter() { return callback(1); }
        fn(int)->int Make(int x, list<int> a) {
            return fn(int mode)->int {
                if (mode == 1) {
                    a = [90];
                    map<int,int> m = {1:9};
                    m.try_get(1, out x);
                    return 0;
                }
                list<int> original = a;
                a[Reenter()] = x;
                if (original[0] != 7 || a[0] != 90) return 0;
                return x;
            };
        }
        export int Probe() { callback = Make(7, [30]); return callback(0); }
    )", 9, "reentry rebinds the receiver and changes the captured RHS through out", debug, true);
}

int main()
{
    for (int mode = 0; mode != 2; ++mode)
    {
        const bool debug = mode != 0;
        Expect("int Add(int a,int b){return a+b;}export int Probe(){fn(int,int)->int f=Add;return f(2,3);}", 5, "named function value", debug);
        Expect("int Apply(fn(int)->int f,int x){return f(x);}export int Probe(){return Apply(fn(int x)->int{return x*3;},7);}", 21, "higher order function", debug);
        Expect("fn()->int Make(int value){return fn()->int{value+=1;return value;};}export int Probe(){fn()->int a=Make(3);fn()->int b=Make(10);return a()*100+a()*10+b();}", 461, "independent persistent captures", debug);
        Expect(R"(
            fn(int)->int counter;
            int digits = 0;
            fn(int)->int Make(int state, int step) {
                return fn(int depth)->int {
                    if (depth < 0) return state;
                    state += step;
                    digits = digits * 10 + state;
                    if (depth > 0) counter(depth - 1);
                    return state;
                };
            }
            export int Probe() {
                counter = Make(0, 1);
                int result = counter(2);
                return digits * 100 + result * 10 + counter(-1);
            }
        )", 12333, "recursive counter shares writes with every activation", debug, true);
        Expect(R"(
            struct Box { int value; };
            fn(int)->int callback;
            int Forward(int mode) { return callback(mode); }
            fn(int)->int Make(int state, Box box, Vector3 v, list<int> items) {
                return fn(int mode)->int {
                    if (mode == 1) Forward(2);
                    if (mode == 2) {
                        state = 9; box = Box(8); v = Vector3(7, 0, 0); items = [6];
                    }
                    return state * 1000 + box.value * 100 + int(v.x) * 10 + items[0];
                };
            }
            export int Probe() {
                callback = Make(1, Box(2), Vector3(3, 0, 0), [4]);
                int result = callback(1);
                return result * 10000 + callback(0);
            }
        )", 98769876, "read-only caller retains rebindings through a named function", debug, true);
        Expect(R"(
            fn(int,int)->bool callback;
            int result = 0;
            fn(int,int)->bool Make(int state, map<int,int> updates) {
                return fn(int x, int y)->bool {
                    if (x == 99) {
                        updates.try_get(1, out state);
                        list<int> items = [2, 1];
                        items.sort(callback);
                        result = state * 10 + items[0];
                    } else if (state == 4) updates.try_get(2, out state);
                    return x < y;
                };
            }
            export int Probe() {
                callback = Make(0, {1:4, 2:9});
                callback(99, 0);
                return result;
            }
        )", 91, "sort reentry preserves a capture written only through out", debug, true);
        const NeoCore::AllocationStats beforeReadOnly = NeoCore::GetAllocationStats();
        Expect(R"(
            fn(int)->int visit;
            int Forward(int depth) { return visit(depth); }
            fn(int)->int Make(string key, map<string,int> counts) {
                return fn(int depth)->int {
                    if (depth > 0) Forward(depth - 1);
                    counts[key] = counts[key] + 1;
                    return counts[key];
                };
            }
            export int Probe() {
                string key = "key" .. string(4);
                map<string,int> counts = {};
                counts[key] = 0;
                visit = Make(key, counts);
                int result = visit(2);
                visit = null;
                return result * 10 + counts[key];
            }
        )", 33, "read-only captures keep shared contents across indirect reentry", debug, true);
        const NeoCore::AllocationStats afterReadOnly = NeoCore::GetAllocationStats();
        Check(beforeReadOnly.strings == afterReadOnly.strings && beforeReadOnly.maps == afterReadOnly.maps &&
            beforeReadOnly.closures == afterReadOnly.closures, "read-only capture references are released");
        Expect(R"(
            import coroutine;
            fn(int)->void callback;
            int seen = 0;
            fn(int)->void Make(int state) {
                return fn(int mode)->void {
                    if (mode == 1) { state = 4; yield; seen = state; }
                    if (mode == 2) state += 5;
                };
            }
            export int Probe() {
                callback = Make(0);
                coroutine<fn(int)->void> task = coroutine.create(callback);
                coroutine.resume(task, 1);
                callback(2);
                coroutine.resume(task, 1);
                return seen;
            }
        )", 9, "parked coroutine observes writes by the same closure", debug);
        // 호출 뒤 캡처를 다시 읽을지는 보관함 판 번호로 정한다. 일반 함수 호출로 대기하던 프레임은, 그 사이에
        // 다른 문맥에서 같은 클로저가 실행됐으면 복귀할 때 그 값을 읽어야 한다.
        Expect(R"(
            import coroutine;
            fn(int)->int step;
            int seen = 0;
            void Park() { yield; }
            fn(int)->int Make(int state) {
                return fn(int mode)->int {
                    if (mode == 1) { state = 4; Park(); return state; }
                    state += 5;
                    return state;
                };
            }
            void Task(int mode) { seen = step(mode); }
            export int Probe() {
                step = Make(0);
                coroutine<fn(int)->void> task = coroutine.create(Task);
                coroutine.resume(task, 1);
                int direct = step(2);
                coroutine.resume(task, 1);
                return seen * 100 + direct * 10 + (step(2) - 10);
            }
        )", 994, "a frame waiting on a call reads writes made by another context", debug, true);
        // 같은 클로저가 다시 실행되지 않은 호출은 캡처를 다시 읽지 않는다. 호출 전후에 쓴 값이 그대로 이어져야 한다.
        Expect(R"(
            int Twice(int value) { return value * 2; }
            export int Probe() {
                int total = 1;
                string tag = "a";
                list<int> xs = [3, 1, 2];
                fn()->int run = fn()->int {
                    total += 10;
                    tag = tag .. "b";
                    xs.sort(fn(int a, int b)->bool { return a < b; });
                    total += Twice(xs[0]);
                    tag = tag .. "c";
                    return total * 10 + tag.len();
                };
                return run() * 1000 + run();
            }
        )", 133255, "calls without reentry keep the caller's captures", debug, true);
        CheckClosureAfterUnwind(debug);
        CheckReentrantOperands(debug);
        Expect("export int Probe(){int x=3;fn()->int f=fn()->int{return x;};x=9;return f()*10+x;}", 39, "capture snapshot", debug);
        Expect("fn()->fn()->int Make(int value){return fn()->fn()->int{return fn()->int{value+=1;return value;};};}export int Probe(){fn()->int f=Make(5)();return f()*10+f();}", 67, "nested capture lifetime", debug);
        Expect("struct Inner{int x;};struct Outer{Inner value;};export int Probe(){Outer original=Outer(Inner(3));fn()->int f=fn()->int{original.value.x+=1;return original.value.x;};original.value.x=9;return f()*100+f()*10+original.value.x;}", 459, "nested struct capture copies", debug);
        Expect("export int Probe(){Vector3 v=Vector3(1,2,3);fn()->float f=fn()->float{v.x+=1;return v.x;};v.x=8;return int(f()+f()+v.x);}", 13, "boxed vector capture copies", debug);
        Expect("struct S{int x;};export int Probe(){S original=S(3);fn(S)->S f=fn(S item)->S{item.x+=4;return item;};S result=f(original);return original.x*10+result.x;}", 37, "indirect struct argument return copies", debug);
        // return 뒤의 도달하지 못하는 문장은 그대로 명령이 되지만 함수는 여전히 종결 명령으로 끝나야 한다.
        Expect("void F(){return;print(1);}export int Probe(){F();return 7;}", 7, "unreachable statement after void return", debug);
        Expect("int G(){return 1;print(1);}export int Probe(){return G()+1;}", 2, "unreachable statement after value return", debug);
        Expect("int H(int x){if(x>0){return 1;print(1);}else{return 2;print(2);}}export int Probe(){return H(1)*10+H(-1);}", 12, "unreachable statements in both branches", debug);
        Expect("int F(int k){return 1;if(k==0){return 2;}}export int Probe(){return F(0);}", 1,
            "unreachable trailing if with return", debug);
        Expect("int F(int k){return 1;if(k==0){print(1/k);}}export int Probe(){return F(0);}", 1,
            "unreachable trailing if skips print and its argument", debug);
        Expect("int next=0;string Next(){next+=1;return string(next);}export int Probe(){"
            "string text=(Next() .. Next()) .. (Next() .. Next()) .. Next();if(text!=\"12345\")return -1;return next;}",
            5, "iterative concatenation keeps grouping and call order", debug);
        // 루프 안에서 쓰인 구조체 필드 키 상수는 숨은 지역 슬롯으로 옮겨진다. 루프 밖의 같은 필드 읽기도 필드 타입을 유지해야 한다.
        Expect("struct Inner{list<int> state;list<int> order;};struct Outer{int a;int b;Inner bld;};"
            "int Apply(Outer p){int sum=0;list<int> s=p.bld.state;for(int i in 0,p.bld.order.len())sum+=p.bld.order[i];return sum*100+s[0];}"
            "export int Probe(){Outer p=Outer(1,2,Inner([5,6],[7,8]));return Apply(p);}", 1505, "hoisted struct field key keeps the field type", debug);
        // 오른쪽이 16비트 정수 상수인 정수 산술·비교 점프는 로드 시 즉값 형식이 된다. 넘침·부호·반전 의미가 같아야 한다.
        Expect("int Add1(int x){return x+1;}int Sub2(int x){return x-2;}int Mul3(int x){return x*-3;}int Mask(int x){return x&-16;}"
            "int Or5(int x){return x|5;}int Xor7(int x){return x^7;}int Shl3(int x){return x<<3;}int Shr2(int x){return x>>2;}"
            "export int Probe(){int big=9223372036854775807;int r=0;if(Add1(big)==-big-1)r+=1;if(Sub2(1)==-1)r+=2;if(Mul3(5)==-15)r+=4;"
            "if(Mask(37)==32)r+=8;if(Or5(8)==13)r+=16;if(Xor7(5)==2)r+=32;if(Shl3(3)==24)r+=64;if(Shr2(40)==10)r+=128;return r;}",
            255, "immediate integer arithmetic keeps wraparound and sign", debug);
        Expect("int Lt(int x){if(x<-2)return 1;return 0;}int Ge(int x){if(!(x<5))return 1;return 0;}int Eq(int x){if(x==32767)return 1;return 0;}"
            "int Big(int x){if(x<40000)return 1;return 0;}"
            "export int Probe(){return Lt(-3)*1000+Lt(-2)*100+Ge(5)*10+Ge(4)+Eq(32767)*10000+Big(39999)*100000;}",
            111010, "immediate integer comparison jumps keep inversion and range", debug);
        Expect("export int Probe(){int s=0;for(int i in 0,1000)s+=(i&255)+1;return s;}", 125716, "loop integer constants stay immediate", debug);
        // 로드가 인접 명령 쌍(MOVI·MOVI, ADD·ADD2, MOVI·정수 비교 점프)을 한 디스패치로 묶어도, 둘째 명령으로 들어오는
        // 점프(건너뛴 if 뒤의 대입)는 둘째만 실행해야 하고 continue 는 반복 점검으로 바로 가야 한다.
        Expect("export int Probe(){int x=0;int y=0;int s=0;for(int i in 0,5){if((i&1)==0)x=1;y=2;s+=x+y;x=0;}return s;}", 13, "paired instructions keep incoming jump targets", debug);
        Expect("export int Probe(){int s=0;for(int i in 0,10){if(i==3)continue;s+=i;}return s;}", 42, "continue advances the counter exactly once", debug);
        // 순수 수학 네이티브는 창 슬롯에서 바로 계산한다(NeoLib kScalarNatives). 인자 1·2·3개, 정수 인자, fmod의 0 제수 결과를 함께 본다.
        Expect("import math;export int Probe(){float h=math.hypot(3,4);float c=math.Clamp(5,0,3);float f=math.fmod(1,0);float m=math.Min(2,1.5);"
            "float l=math.Lerp(0,10,0.25);float s=math.sqrt(16);float a=math.abs(-2.5);return int(h*1000)+int(c*100)+(math.IsNaN(f)?0:1)+int(m*10)+int(l*10)+int(s)+int(a*2);}",
            5349, "scalar natives compute in place", debug);
        // if/while 조건의 중첩 논리식(`a||b||c`, `a&&b||c`, `a&&(b||c)`)은 불린 값을 만들지 않고 분기 점프로만 컴파일된다.
        // 진리표와 단락 평가(함수 호출 횟수)가 그대로여야 한다.
        Expect("int K(int a,int b){if(a==1||a<0||a>=10)return 1;if(a<3&&b<3||a>8)return 2;if(a<3&&(b<3||b>8))return 3;return 0;}"
            "export int Probe(){return K(1,9)*1000+K(5,1)*100+K(9,9)*10+K(2,9);}", 1023, "nested condition groups branch directly", debug);
        Expect("int calls=0;bool T(bool v){calls+=1;return v;}int W(int a){int n=0;while(a<5||a==7){a+=1;n+=1;}return n;}"
            "export int Probe(){int r=0;if(T(true)||T(false)||T(true))r+=1;if(T(false)&&T(true)||T(true))r+=10;return r*1000+calls*100+W(0)*10+W(7)+W(6);}",
            11351, "nested condition groups keep short-circuit order", debug);
        // 호출 인자 중 뒤쪽에 호출이 없는 것은 임시 없이 창 슬롯에 바로 계산된다. 값, 왼쪽부터의 평가 순서, 중첩 호출과
        // 섞인 자리, 소유 인자(PREPARE_CALL) 뒤의 직접 계산을 함께 본다.
        Expect("int F(int a,int b){return a*10+b;}int H(int y){return y+1;}list<int> arr=[1,2,3];int c=0;int Next(){c+=1;return c;}"
            "int G3(int a,int b,int d){return a*100+b*10+d;}export int Probe(){int i=1;int x=5;int r=F(x+1,x*2);r=r*100+F(arr[i],x);"
            "r=r*100+F(x,H(x));r=r*100+F(H(x),x);r=r*1000+G3(x-4,Next(),x+Next()*10);return r;}",
            70255665135LL, "arguments computed in the call window", debug);
        Expect("int S(string s,int n){return s.len()+n;}float G(float a,float b){return a*b;}export int Probe(){string s=\"ab\";int n=2;"
            "float c=-3;return S(s..\"a\",n+1)*100+int(G(1.0+2.0,c>0?c:-c));}", 609, "owned and conditional arguments keep staging order", debug);
        // 네이티브·선택자 호출(레거시 경로)도 같은 규칙으로 인자를 창에 바로 만든다. 호출이 섞인 인자(F(1), Next())는 임시로 남는다.
        Expect("import math;float Dist(float x0,float y0,float x1,float y1){return math.hypot(x1-x0,y1-y0);}int F(int a){return a*2;}"
            "int c=0;int Next(){c+=1;return c;}export int Probe(){list<int> lst=[];string s=\"abcdef\";float x=3;float y=4;int n=2;"
            "int r=int(Dist(0,0,x,y)*100);r=r*10+int(math.Clamp(x*2,1,n+3));r=r*10+int(math.Max(F(1),x+2));r=r*10+int(math.Min(x+Next(),F(Next())));"
            "lst.append(n*3);lst.append(F(n)+1);lst.append(lst[0]+lst[1]);r=r*100000+lst[0]*10000+lst[1]*100+lst[2];return r*100+s.find(\"c\")+s.len()*10;}",
            5005546051162LL, "native and selector arguments computed in the call window", debug);
        // 이름 붙은 숫자·불린 상수는 타입 IR의 리터럴이다. 색인 산술에 상수가 끼어도 앞서 읽은 지역 변수와 전역 배열을
        // 복사하지 않고, 값과 평가 순서(상수 뒤의 대입·호출)는 그대로다.
        Expect("const int K=8;const float H=0.5;const bool ON=true;array<int> g=array<int>(64,0);int c=0;int Next(){c+=1;return c;}"
            "export int Probe(){int s=0;for(int f in 0,4){for(int r in 0,K)g[f*K+r]=f+r;}for(int i in 0,32)s+=g[i];float x=3;"
            "if(ON&&x*H>1.0)s+=1000;int i=2;int v=i*K+(i=5);int w=i*K+Next();return s*10000+v*100+w;}",
            11602141, "named constants are literals in typed expressions", debug);
        // bool 상수와의 ==, != 는 값 검사로, `!x` 뒤의 조건 점프는 반대 점프 하나로 컴파일된다(비디버그). 진리표, 값 문맥,
        // while 조건(뒤로 가는 점프), 배열 원소, 단락 평가의 호출 횟수가 디버그 컴파일과 같아야 한다.
        Expect("int A(bool f){if(f==true)return 1;return 2;}int B(bool f){if(f==false)return 1;return 2;}int C(bool f){if(!f)return 1;return 2;}"
            "int E(bool f){if(true!=f)return 1;return 2;}int G(bool f){bool r=f==false;bool s=(f==true);bool t=!f;int v=0;if(r)v+=1;if(s)v+=10;if(t)v+=100;return v;}"
            "export int Probe(){int r=A(true)*10+A(false);r=r*100+B(true)*10+B(false);r=r*100+C(true)*10+C(false);r=r*100+E(true)*10+E(false);"
            "return r*100000+G(true)*1000+G(false);}", 1221212110101LL, "bool constant comparisons and negations test the value", debug);
        Expect("array<bool> flags=array<bool>(8,false);int calls=0;bool T(bool v){calls+=1;return v;}"
            "int J(int n){int c=0;bool done=false;while(!done){c+=1;if(c>=n)done=true;}while(done==true){c+=10;done=false;}return c;}"
            "int K(int k){int s=0;for(int i in 0,8){if(flags[i]==true)s+=1;if(!flags[i])s+=10;if(flags[i]!=false&&i>k)s+=100;}return s;}"
            "int N(){calls=0;int r=0;if(T(true)==true||T(false)==true)r+=1;if(T(false)==true&&T(true)==false)r+=10;if(!T(false)&&!T(true))r+=100;return r*100+calls;}"
            "export int Probe(){flags[1]=true;flags[4]=true;flags[6]=true;return J(3)*1000000+K(3)*1000+N();}",
            13253104, "folded bool conditions keep loops, elements and short-circuit order", debug);
        // 범위 점프 합치기(`x < 0 || x > 10`)는 둘째 비교로 들어오는 점프가 없을 때만 한다. `a && x < 0 || x > 10` 에서
        // a 가 거짓이면 둘째 비교만 봐야 한다(합치면 몸통으로 떨어졌다).
        Expect("int K(bool a,int x){if(a&&x<0||x>10)return 1;return 0;}int M(bool a,int dx,int dy){if(a&&dx>0||dy<0)return 1;return 0;}"
            "int P(bool a,int x){if((a&&x<0)||x>10)return 1;return 0;}int Q(int x){if(x<0||x>10)return 1;return 0;}"
            "export int Probe(){return K(false,5)*10000000+M(false,3,3)*1000000+P(false,5)*100000+K(true,-1)*10000+K(false,11)*1000+K(true,5)*100+Q(-1)*10+Q(5);}",
            11010, "range jump fusion leaves a targeted second comparison alone", debug);
        // 즉값으로 창에 놓은 리터럴은 상수 풀에서 되돌린다. 같은 리터럴을 아직 방출되지 않은 바깥 피연산자가 들고
        // 있으면 되돌리지 않는다(되돌리면 바깥 피연산자가 다음 상수를 읽었다).
        Expect("int A1(int a){return a*3;}int A2(int a,int b){return a*3+b;}int A3(int a,int b,int c){return a+b*2+c*5;}int R(){return 41+A2(41,77);}"
            "export int Probe(){int x=1;if(43<A2(43,79))x=5;int y=A2(45,A2(45,81));"
            "return (7+A3(7,255,0))*1000000000+R()*1000000+x*100000+(9+A1(9))*1000+y;}",
            524241536351LL, "immediate arguments keep a literal shared with a pending operand", debug);
        // 삼항식: 조건의 비교는 점프와 합쳐지고, 결과는 선언·대입·인자 창의 목적지에 바로 쓰인다. 값과 가지가 읽는
        // 목적지의 옛 값(`x = x > 3 ? x * 2 : x`)은 그대로다.
        Expect("float g=0.0;int n=7;float A(float amt){float sc=g<=0.0?100.0:g;return 2.25+amt*100.0/sc/480.0;}int B(int a,int b){int m=a>b?a:b;return m;}"
            "int C(int a,bool f){int v=f?a+1:a-1;return v;}int D(int x){x=x>3?x*2:x;return x;}int E(int a,int b){return (a<b?a:b)+(a==n?1:0);}"
            "int F2(int a,int b){return a+b;}int G(int a){return F2(a>0?a:-a,a<5?1:2);}"
            "export int Probe(){int r=int(A(480.0)*100);r=r*100+B(3,9)*10+B(9,3);r=r*100+C(5,true)*10+C(5,false);r=r*1000+D(2)*100+D(5);"
            "r=r*100+E(7,9)*10+E(9,7);return r*100+G(-4)*10+G(7);}", 32599642108759LL, "conditional results go straight to their destination", debug);
        // 소유 슬롯이 있는 프레임의 반환은 빈 슬롯을 건너뛴다. 조기 반환(임시가 아직 비어 있음)과 늦은 반환이 섞여도
        // 값과 인자 참조의 수명은 그대로다.
        Expect("int calls=0;int Early(int k,string s,list<int> l){if(k<0)return 0;string t=s..\"x\";list<int> c=l;calls+=1;return t.len()+c.len();}"
            "void Skip(int k,string s){if(k<0)return;string t=s..\"y\";calls+=t.len();}"
            "export int Probe(){string s=\"ab\";list<int> l=[1,2,3];int r=0;for(int i in 0,200){r+=Early(i%2==0?-1:1,s,l);Skip(i%3==0?-1:1,s);}"
            "return r*1000+calls+s.len()*1000000+l.len()*10000000;}", 32600499, "frames with owned slots return early and late", debug);
        // 순수 수학 네이티브는 PREPARE_CALL 없이 호출한다. 결과를 지역(전용 명령)·전역·버림(일반 경로)으로 받는 경우와
        // 정수 인자, 중첩 호출을 함께 본다.
        Expect("import math;float gf=0.0;export int Probe(){int n=16;gf=math.sqrt(n);math.sqrt(2.0);float h=math.hypot(3,n-12);"
            "float c=math.Clamp(n,0,10)+math.atan2(0,1);float m=math.Max(math.abs(-3.5),math.Min(2,9));return int(gf*1000+h*100+c*10+m);}",
            4603, "scalar natives run without a call plan", debug);
        // 반복 점검으로 가는 조건 점프(`continue`, 몸통 끝을 건너뛰는 if)는 점프했을 때 점검을 제자리에서 한다.
        // 떨어지는 경우와 섞여도 반복 횟수와 값은 그대로다.
        Expect("export int Probe(){array<int> a=array<int>(8);for(int i in 0,8)a[i]=i%3;int s=0;int k=1;"
            "for(int i in 0,8){if(a[i]==k)continue;s+=i;}float lim=2.5;float f=0.0;int c=0;for(int i in 0,6){f=i*1.0;if(f<lim)continue;c+=i;}"
            "for(int i in 0,8){if(a[i]!=k){s+=100;}}return s*100+c;}", 51612, "conditional jumps to the loop test", debug);
        // 로드 시 묶이는 배열 쌍과 3~4개 명령 묶음: 배열 쓰기+반복 점검, 곱·더하기·쓰기·점검, 더하기 둘+점검,
        // float 읽기+호출, float 읽기 둘, bool 읽기+조건 점프, 곱·나누기·더하기, 전역 끝값 반복 진입.
        Expect("array<int> gi=array<int>(16);array<float> gf=array<float>(8);array<bool> gb=array<bool>(8,false);int gn=4;float H(float a){return a*2.0;}"
            "export int Probe(){for(int i in 0,8){gf[i]=i*0.5;gb[i]=(i%2)==0;}for(int y in 0,gn){for(int x in 0,4){gi[y*4+x]=y*10+x;}}"
            "int s=0;for(int i in 0,16){s+=gi[i];}int t=0;int u=3;for(int i in 0,16){t+=i+u;}float f=0.0;for(int i in 0,8){f=f+H(gf[i]);}"
            "float d=0.0;for(int i in 0,7){d=d+gf[i+1]-gf[i];}int c=0;for(int i in 0,8){if(gb[i])c+=1;}float q=1.5;float w=4.0;float e=0.0;"
            "for(int i in 0,4){e=q*w/2.0+e;}return s+t*1000+int(f)*1000000+int(d*10.0)*100000000+c*10000000000+int(e)*100000000000;}",
            1243528168264LL, "array pairs and instruction chains keep their results", debug);
        // 쌍의 첫 명령(배열 접근)이 실패하면 둘째 명령을 실행하지 않고 오류를 알린다.
        FailsAtRuntime("export int Probe(){array<int> a=array<int>(4);for(int i in 0,6){a[i]=i;}return a[0];}", "out of range", "array store before a loop test reports its index error", debug);
        FailsAtRuntime("array<int> g=array<int>(8);export int Probe(){for(int y in 0,4){for(int x in 0,4){g[y*4+x]=1;}}return g[0];}", "out of range", "chained array store reports its index error", debug);
        FailsAtRuntime("export int Probe(){array<int> a=array<int>(4);int k=9;int s=0;for(int i in 0,6){if(a[i]==k)continue;s+=1;}return s;}", "out of range", "array read before a compare jump reports its index error", debug);
        FailsAtRuntime("float H(float a){return a;}export int Probe(){array<float> a=array<float>(2);float f=0.0;for(int i in 0,4){f=f+H(a[i]);}return int(f);}", "out of range", "array read before a call reports its index error", debug);
        FailsAtRuntime("export int Probe(){array<float> a=array<float>(3);float f=0.0;for(int i in 0,4){f=f+a[i+1]-a[i];}return int(f);}", "out of range", "paired array reads report an index error", debug);
        FailsAtRuntime("export int Probe(){array<bool> a;int c=0;for(int i in 0,2){if(a[i])c+=1;}return c;}", "null array", "array read before a bool jump reports a null array", debug);
        // float→int 변환의 끝값: NaN은 0, 범위 초과는 부호에 맞는 끝값, 정확한 최소 정수는 그대로다.
        Expect("export int Probe(){float z=0.0;float n=z/z;float p=1.0/z;float m=-1.0/z;int a=int(n);int b=int(p);int c=int(m);"
            "float big=-9223372036854775808.0;int d=int(big);int r=0;if(a==0)r+=1;if(b==9223372036854775807)r+=10;if(c<0&&c-1>0)r+=100;if(d==c)r+=1000;return r;}",
            1111, "float to int keeps NaN and range edges", debug);
        // while 조건은 본문 뒤로 옮겨 쓴다. 조건 안의 직접 호출(PREPARE_CALL 없음) 계획도 함께 옮겨야
        // 본문의 문자열 인자 호출 계획이 조건의 float 인자 복사에 쓰이지 않는다.
        Expect("float Gap(float a,float b){return a-b;}int notes=0;void Note(string s){notes+=s.len();}"
            "export int Probe(){int t=0;float x=10.0;while(t<20&&Gap(x,1.0)>2.0){Note(\"fly\");x-=1.0;t++;}return t*100+notes;}",
            721, "relocated while condition keeps its own call plan", debug);
        // 본문이 비면 옮긴 조건의 마지막 명령을 본문의 것으로 잘못 지우기 쉽다. 호출 결과로 끝나는 조건도 반복마다 한 번만 부른다.
        Expect("int calls=0;bool Step(int limit){calls+=1;return calls<limit;}"
            "int Direct(){calls=0;while(Step(3)){}return calls;}"
            "int Value(){calls=0;fn(int)->bool f=Step;while(f(4)){}return calls;}"
            "int Closure(){int n=0;fn(int)->bool f=fn(int limit)->bool{n+=1;return n<limit;};while(f(5)){}calls=0;while(f(8)){calls+=1;}return calls;}"
            "int Method(){list<int> xs=[1,2];while(xs.contains(9)){}return xs.len();}"
            "int Nested(){int total=0;for(int i in 0,2){calls=0;fn(int)->bool f=Step;while(f(3)){}total+=calls;}return total;}"
            "export int Probe(){return Direct()*10000+Value()*1000+Closure()*100+Method()*10+Nested();}",
            34226, "empty while bodies call the condition once per iteration", debug, true);
        Expect("int calls=0;bool Step(){calls+=1;return calls>=3;}"
            "export int Probe(){while(!Step()){}bool done=false;while(!done){done=true;calls+=1;}return calls;}",
            4, "negated while conditions with empty and nonempty bodies", debug, true);
        Expect("export int Probe(){int s=0;for(int i in 2,7){if(i==3)continue;if(i==5)break;s=s*10+i;}return s;}",
            24, "unit increments across continue and break", debug, true);
        Expect("int calls=0;int limit=3;int Start(){calls=calls*10+1;return -1;}"
            "int End(){calls=calls*10+2;return limit;}"
            "export int Probe(){int s=0;for(int i in Start(),End()){s+=i;limit=0;}return 100*calls+s;}",
            1202, "bounds evaluated once in order before the body", debug, true);
        Expect("export int Probe(){int n=0;for(int i in 4,4)n++;for(int i in 4,1)n++;"
            "for(int i in 9223372036854775805,9223372036854775807)n++;return n;}",
            2, "empty ranges and the exclusive int64 upper bound", debug, true);
        Expect("export int Probe(){int n=0;for(int i in -9223372036854775808,-9223372036854775806){"
            "if(i==-9223372036854775808)continue;n++;}"
            "for(int i in 9223372036854775807,9223372036854775807)return -1;return n;}",
            1, "first value at int64 minimum and empty range at maximum", debug, true);
        Expect("export int Probe(){int i=4;int sum=0;for(int i in i,6){int copy=i;copy++;sum+=copy;"
            "for(int i in 0,2)sum+=i;}i++;return sum*10+i;}",
            135, "only the counter is read-only and nested loops restore outer names", debug, true);
        Expect("export int Probe(){list<fn()->int> fs=[];for(int i in 1,4)fs.append(fn()->int{return i;});"
            "return fs[0]()*100+fs[1]()*10+fs[2]();}",
            123, "each closure reads the counter captured on its iteration", debug, true);
        Expect("list<string> xs=[\"old\"];int calls=0;int Key(){calls+=1;xs=[\"new\"];return 0;}"
            "export int Probe(){string s=xs[Key()];if(s==\"old\"&&xs[0]==\"new\")return calls;return -1;}",
            1, "string list receiver is read before the index call", debug, true);
        Expect("struct Row{int n;};list<Row> xs=[Row(4)];int Key(){xs[0].n=5;xs=[Row(9)];return 0;}"
            "export int Probe(){Row saved=xs[Key()];return saved.n;}",
            5, "index call can mutate the original list before replacing it", debug, true);
        Expect("list<Vector3> xs=[Vector3(0,4,0)];int Key(){xs=[Vector3(0,9,0)];return 0;}"
            "export int Probe(){Vector3 v=xs[Key()];return int(v.y);}",
            4, "vector list receiver survives index evaluation", debug, true);
        Expect("list<list<int>> xs=[[4]];int Key(){xs=[[9]];return 0;}"
            "export int Probe(){list<int> saved=xs[Key()];return saved[0];}",
            4, "nested list receiver survives index evaluation", debug, true);
        Expect("list<list<string>> xs=[[\"old\"]];int Key(){xs[0]=[\"new\"];return 0;}"
            "export int Probe(){if(xs[0][Key()]==\"old\")return 1;return 0;}",
            1, "a chained read resolves the inner list before the second index", debug, true);
        Expect("int Old(){return 4;}int New(){return 9;}list<fn()->int> xs=[Old];int Key(){xs=[New];return 0;}"
            "export int Probe(){fn()->int f=xs[Key()];return f();}",
            4, "function list receiver survives index evaluation", debug, true);
        Expect("int\vStep(int\fx){\vreturn\fx+1;}\nexport\fint\vProbe(){list<int> xs=[1,2];return\vStep\f(xs.\vlen());}",
            3, "vertical tab and form feed separate tokens", debug, true);
        // `x += c[k];` 문장은 읽기와 제자리 덧셈을 합친 명령 하나가 된다. 결과·오류·감싸기는 두 명령일 때와 같아야 한다.
        Expect("int total=0;export int Probe(){map<string,int> m={\"a\":1,\"b\":2};list<int> l=[3,4];map<int,int> mi={7:5};int s=0;"
            "for(int i in 0,3){s+=m[\"a\"];s+=m[\"b\"];s+=l[1];s+=mi[7];total+=m[\"b\"];}return s*10+total;}",
            366, "fused container load add into local and global", debug);
        Expect("export int Probe(){map<string,float> m={\"a\":1.5};list<float> l=[2.5];map<int,float> mi={1:0.25};float f=0.0;"
            "for(int i in 0,4){f+=m[\"a\"];f+=l[0];f+=mi[1];}return int(f*100);}",
            1700, "fused float container load add", debug);
        Expect("export int Probe(){map<string,int> m={\"a\":1};int s=9223372036854775807;s+=m[\"a\"];if(s<0)return 1;return 0;}",
            1, "fused load add wraps like the in-place add", debug);
        Expect("export int Probe(){map<string,int> m={\"a\":2};int s=3;int t=(s+=m[\"a\"]);return s*10+t;}", 55, "used compound result stays a plain load and add", debug);
        Expect("export int Probe(){map<string,int> m={\"a\":2};float f=0.5;f+=m[\"a\"];return int(f*10);}", 25, "widened element keeps conversion before the add", debug);
        FailsAtRuntime("export int Probe(){map<string,int> m={\"a\":1};int s=0;s+=m[\"zz\"];return s;}", "map key not found", "fused load add reports a missing map key", debug);
        FailsAtRuntime("export int Probe(){map<string,Vector3> m={};m[\"gone\"].z=9;return 0;}",
            "map key not found: gone", "vector component assignment requires an existing string key", debug);
        FailsAtRuntime("export int Probe(){map<int,Vector2> m={};m[-3].y++;return 0;}",
            "map key not found: -3", "vector component increment requires an existing integer key", debug);
        FailsAtRuntime("export int Probe(){map<string,Vector4> m=null;m[\"a\"].w=1;return 0;}",
            "cannot access a null map", "vector component write checks for a null map", debug);
        FailsAtRuntime("struct S{int hp;};export int Probe(){map<string,S> m={};m[\"gone\"].hp+=2;return 0;}",
            "map key not found: gone", "map field addition requires an existing string key", debug);
        FailsAtRuntime("struct S{int hp;};export int Probe(){map<int,S> m={};return m[-3].hp++;}",
            "map key not found: -3", "map field increment requires an existing integer key", debug);
        FailsAtRuntime("struct S{int hp;};export int Probe(){map<int,S> m={};m[42].hp=7;return 0;}",
            "map key not found: 42", "plain field assignment cannot create a map row", debug);
        FailsAtRuntime("struct S{int hp;};map<int,S> m={1:S(4)};int Reset(){m={};return 8;}"
            "export int Probe(){m[1].hp+=Reset();return 0;}",
            "map key not found: 1", "lookup observes a key removed by the RHS", debug);
        FailsAtRuntime("struct S{list<int> items;};map<int,S> m={1:S([4])};list<int> Reset(){m={};return [8];}"
            "export int Probe(){m[1].items=Reset();return 0;}",
            "map key not found: 1", "aggregate field assignment checks the key after the RHS", debug);
        FailsAtRuntime("struct S{int hp;};export int Probe(){map<int,S> m;return --m[0].hp;}",
            "null map", "map field decrement checks a null receiver", debug);
        Reject("struct S{int hp;};export int Probe(){map<int,S> m={};m[1].hp+=true;return 0;}",
            "map integer field rejects bool operand");
        CheckRowFields(debug);
        FailsAtRuntime("struct Ship{int hp;};export int Probe(){list<Ship> l=[Ship(1)];l[-1].hp+=2;return 0;}",
            "list index out of range on read", "compound field write checks the list index", debug);
        FailsAtRuntime("struct Ship{int hp;};export int Probe(){list<Ship> l;return l[0].hp++;}",
            "from null", "postfix field update checks a null list", debug);
        Reject("struct Ship{int hp;};export int Probe(){list<Ship> l=[Ship(1)];l[0].hp+=true;return 0;}",
            "bool delta rejected for an integer list element field");
        FailsAtRuntime("export int Probe(){list<int> l=[1];int s=0;s+=l[3];return s;}", "out of range", "fused load add reports a list index error", debug);
        FailsAtRuntime("export int Probe(){map<string,int> m;int s=0;s+=m[\"a\"];return s;}", "null map", "fused load add reports a null map", debug);
        // 참조 하나뿐인 문자열에 .. 결과를 쓰면 버퍼를 다시 쓴다. 별칭·인자·캡처·상수가 보는 값은 바뀌지 않아야 한다.
        Expect("export int Probe(){string s=\"\";for(int i in 0,1000)s=s..\"x\";return s.len();}", 1000, "in-place string accumulation", debug);
        Expect("export int Probe(){string s=\"ab\";string t=s;s=s..\"c\";return t.len()*10+s.len();}", 23, "aliased string keeps its value when the other is appended", debug);
        Expect("void F(string a){a=a..\"!\";}export int Probe(){string s=\"hi\";F(s);if(s!=\"hi\")return 0;return s.len();}", 2, "argument copy is not appended in place", debug);
        Expect("export int Probe(){string s=\"a\";fn()->string f=fn()->string{return s;};s=s..\"b\";if(f()!=\"a\")return 0;return s.len();}", 2, "capture keeps the value before the append", debug);
        Expect("export int Probe(){string s=\"k\";s=s..\"x\";string c=\"k\";if(s!=\"kx\"||c!=\"k\")return 0;return s.len();}", 2, "constant string is not rewritten", debug);
        Expect("export int Probe(){string s=\"ab\";s=s..s;s=s..s;if(s!=\"abababab\")return 0;s=\"<\"..s;if(s!=\"<abababab\")return 0;return s.len();}", 9, "self and prepend concatenation", debug);
        Expect("export int Probe(){string s=\"\";for(int i in 0,3)s=s..\"a\"..string(i)..\"b\";if(s!=\"a0ba1ba2b\")return 0;return s.len();}", 9, "chain into target keeps order and content", debug);
        Expect("export int Probe(){string s=\"ab\";s=s..\"-\"..s;if(s!=\"ab-ab\")return 0;return s.len();}", 5, "chain whose right side is the target stays separate", debug);
        Expect("export int Probe(){string s=\"가\";for(int i in 0,3)s=s..\"나\"..string(i);string t=\"é\";t=t..\"x\";return s.len()*10+t.len();}", 72, "character counts after appends", debug);
        Expect("export int Probe(){string s=\"hp \"..string(12)..\" / 100\";if(s!=\"hp 12 / 100\")return 0;return s.len();}", 11, "literal-led chain builds the full text", debug);
        Expect("export int Probe(){int tick=12;float dt=0.25;bool ready=true;"
            "string s=\"tick : \"..tick..\", dt : \"..dt..\", ready : \"..ready;"
            "return s==\"tick : 12, dt : 0.25, ready : true\"?1:0;}", 1, "implicit scalar display in mixed chains", debug);
        Expect("const int N=42;string text=\"tick : \"..N;export int Probe(){"
            "string s=12 .. \"|\" .. 0.25 .. \"|\" .. true;"
            "return text==\"tick : 42\"&&s==\"12|0.25|true\"?1:0;}", 1, "scalar literals and constants concatenate in ordinary initializers", debug);
        Expect("export int Probe(){string s=\"\";for(int i in 0,3)s=s..\"a\"..i..\"b\";"
            "return s==\"a0ba1ba2b\"?1:0;}", 1, "implicit conversion keeps in-place append chains", debug);
        Expect("int order=0;int Next(){order+=1;return order;}export int Probe(){"
            "string s=(Next()..\":\")..(Next()..\":\")..Next();"
            "if(s!=\"1:2:3\")return -1;return order;}", 3, "implicit scalar calls evaluate once from left to right", debug);
        Expect("export int Probe(){int n=1;string s=n..(\":\"..++n)..\":\"..n;"
            "return s==\"1:2:2\"?1:0;}", 1, "nested implicit conversion snapshots the earlier scalar", debug);
        Expect("export int Probe(){int n=3;string s=\"\"..(n=4)..\":\"..n;"
            "return s==\"4:4\"?1:0;}", 1, "assignment results can be concatenated", debug);
        Expect("export int Probe(){list<int> a=[7];map<string,int> m={\"k\":8};array<bool> b=array<bool>(1,true);"
            "Vector3 v=Vector3(1.5,2,3);string s=\"\"..a[0]..m[\"k\"]..b[0]..v.x;"
            "return s==\"78true1.5\"?1:0;}", 1, "typed element and vector component reads can be concatenated", debug);
        Expect("export int Probe(){bool b=true;string s=\"\"..(b?2:3)..\":\"..(b?0.5:1.5);"
            "return s==\"2:0.5\"?1:0;}", 1, "conditional scalar expressions can be concatenated", debug);
        Expect("export int Probe(){int n=0;bool b=false;string s=(b?\"\"..++n:\"skip\")..(b&&++n>0);"
            "return s==\"skipfalse\"&&n==0?1:0;}", 1, "implicit conversion preserves short-circuit evaluation", debug);
        // 숫자·bool·문자열을 양쪽에 놓고, 새 문자열을 만드는 경우와 목적지 버퍼를 다시 쓰는 경우를 모두 지난다.
        Expect("export int Probe(){int lo=-9223372036854775808;float f=-0.5;bool t=true;bool b=false;string x=\"x\";string none=null;int n=0;"
            "for(int i in 0,2){string s=x..lo;if(s==\"x-9223372036854775808\"&&s.len()==21)n++;s=lo..x;if(s==\"-9223372036854775808x\"&&s.len()==21)n++;"
            "s=x..f;if(s==\"x-0.5\"&&s.len()==5)n++;s=f..x;if(s==\"-0.5x\"&&s.len()==5)n++;"
            "s=x..t;if(s==\"xtrue\"&&s.len()==5)n++;s=b..x;if(s==\"falsex\"&&s.len()==6)n++;"
            "s=x..none;if(s==\"xnull\"&&s.len()==5)n++;s=none..x;if(s==\"nullx\"&&s.len()==5)n++;"
            "s=none..i;if(s==\"null\"..string(i)&&s.len()==5)n++;s=i..s;if(s.len()==6)n++;"
            "string shared=s;s=s..7;if(shared.len()==6&&s.len()==7)n++;s=7..s;if(s.len()==8)n++;}"
            "return n;}", 24, "every concatenation operand on both sides", debug);
        // 긴 .. 사슬은 항마다 조각 파싱을 중첩하지 않아야 파서 깊이 한도에 걸리지 않는다.
        {
            std::string chain = "export int Probe(){string s=\"x\"";
            for (int i = 0; i < 199; ++i) chain += " .. \"x\"";
            chain += ";return s.len();}";
            Expect(chain.c_str(), 200, "long string concatenation chain", debug);
            std::string calls = "export int Probe(){int v=7;string s=string(v)";
            for (int i = 0; i < 99; ++i) calls += " .. string(v)";
            calls += ";return s.len();}";
            Expect(calls.c_str(), 100, "long concatenation chain of calls", debug);
            std::string implicit = "export int Probe(){int v=7;string s=\"\"";
            for (int i = 0; i < 199; ++i) implicit += " .. v";
            implicit += ";return s.len();}";
            Expect(implicit.c_str(), 199, "long concatenation chain of implicit conversions", debug);
        }
        Expect("int F(int x){return x+1;}export int Probe(){map<string,fn(int)->int> m={\"x\":F};return m[\"x\"](7);}", 8, "function map and result call", debug);
        Expect("struct Box{fn(int)->int callback;};export int Probe(){Box box=Box(fn(int x)->int{return x*2;});return box.callback(7);}", 14, "function-valued struct field", debug);
        Expect("int Twice(int x){return x*2;}int Apply(fn(int)->int f,int v){return f(v);}export int Probe(){return Apply(Twice,4);}", 8, "named function as call argument", debug);
        Expect("int Add(int a,int b){return a+b;}int Apply(fn(int,int)->int f,int v){return f(v,1);}export int Probe(){return Apply(Add,1+2)*10+Apply(Add,5);}", 46, "named function argument mixed with typed arguments", debug);
        Expect("int Three(){return 3;}fn()->int Pick(){return Three;}export int Probe(){return Pick()();}", 3, "named function returned as a value", debug);
        Expect("int Base(){return 7;}fn()->int Choose(bool first,fn()->int other){if(first)return Base;return other;}export int Probe(){return Choose(true,fn()->int{return 1;})()+Choose(false,fn()->int{return 1;})();}", 8, "named function and lambda on different return paths", debug);
        Expect("public struct S{int x;};export int Probe(){S s=S(5);return s.x;}", 5, "public struct accepted at file scope", debug);
        Reject("export struct S{int x;};export int Probe(){return 1;}", "export struct rejected");
        Reject("const struct S{int x;};export int Probe(){return 1;}", "const struct rejected");
        Reject("export int Probe(){public struct S{int x;};return 1;}", "public struct inside a function rejected");
        Expect("export int Probe(){list<list<int>> m=[[1,2],[3]];m.append([4,5]);int sum=0;foreach(list<int> row in m)foreach(int x in row)sum+=x;return sum;}", 15, "nested lists and foreach", debug);
        Expect("export int Probe(){map<string,list<int>> m={\"a\":[1,2]};list<int> a=m[\"a\"];if(a!=null)return a[1];return 0;}", 2, "collection map read without a nullable type", debug);
        Expect("export int Probe(){map<string,list<int>> m={};if(!m.contains(\"missing\"))return 7;return m[\"missing\"][0];}", 7, "contains guards a missing collection map key", debug);
        Expect("export int Probe(){list<int> a=[1,2,3];int total=0;if(a!=null)foreach(int value in a)total+=value;return total;}", 6, "null comparison on a collection", debug);
        Expect("export int Probe(){int count=0;foreach(string c in \"A한글\"){count+=c.len();}return count;}", 3, "foreach characters are strings", debug);
        Expect("struct S{int x;};export int Probe(){list<S> values=[S(3)];foreach(S item in values)item.x=7;S original=values[0];return original.x;}", 3, "foreach struct values copy", debug);
        Expect("struct S{int x;};export int Probe(){list<S> a=[S(3)];list<S> b=a.clone();b[0].x=9;list<S> c=a.concat(b);c[0].x=8;return a[0].x*100+b[0].x*10+c[0].x;}", 398, "struct list clone and concatenation copy", debug);
        Expect("struct S{int x;};export int Probe(){list<S> a=[];S fill=S(2);a.resize(2,fill);a[0].x=9;return fill.x*100+a[0].x*10+a[1].x;}", 292, "struct resize fill copies each element", debug);
        Expect("struct S{int x;};export int Probe(){map<string,S> a={\"x\":S(3)};map<string,S> b=a.clone();list<S> c=a.values();c[0].x=9;S x=b[\"x\"];return x.x*10+c[0].x;}", 39, "struct map materialization copies", debug);
        Expect("import system;export int Probe(){set<int> a=set<int>([1,2]);set<int> b=set<int>([2,3]);set<int> c=a.union(b);set<int> d=a.intersection(b);set<int> e=a.difference(b);return c.len()*100+d.len()*10+e.len();}", 311, "set algebra and typed constructors", debug);
        Expect("import system;export int Probe(){set<string> names=set<string>([\"a\",\"b\",\"a\"]);names.add(\"c\");return names.len();}", 3, "string set elements", debug);
        Reject("import system;export int Probe(){set<float> s=set<float>();return s.len();}", "float set elements rejected");
        Reject("import system;export int Probe(){set<bool> s=set<bool>();return s.len();}", "bool set elements rejected");
        Reject("import system;export int Probe(){list<float> values=[1.0];set<float> s=system.set(values);return s.len();}", "system.set with float list rejected");
        Reject("struct S{int id;};import system;export int Probe(){set<S> s=set<S>();return s.len();}", "struct set elements rejected");
        Expect(R"(
            struct Score { int points; };
            export int Probe() {
                list<Score> scores = [Score(6),Score(11)];
                list<int> order = [0,1];
                order.sort(fn(int i,int j)->bool { return scores[i].points > scores[j].points; });
                return scores[order[0]].points;
            }
        )", 11, "sort indices for struct rows", debug);
        Expect(R"(
            export int Probe() {
                map<int,int> values = {10:0,20:0,30:0};
                list<int> keys = values.keys();
                values[keys[0]]=3; values[keys[1]]=1; values[keys[2]]=2;
                values.sort(fn(int a,int b)->bool { return a < b; });
                return values[keys[0]]*100+values[keys[1]]*10+values[keys[2]];
            }
        )", 123, "map sort reassigns values to the original keys", debug);
        Expect("export int Probe(){list<int> a=[3,1,2];a.sort(fn(int x,int y)->bool{return x<y;});return a[0]*100+a[1]*10+a[2];}", 123, "typed sort comparator", debug);
        // 비교자 안의 정렬이 끝나도 바깥 비교자와 호출자의 실행 위치를 각각 복원해야 한다.
        Expect("bool Less(int a,int b){return a<b;}bool Outer(int a,int b){list<int> inner=[2,1];inner.sort(Less);return a<b;}"
            "export int Probe(){list<int> a=[3,1,2];a.sort(Outer);return a[0]*100+a[1]*10+a[2];}",
            123, "nested named sort comparators restore each parent", debug);
        Expect("export int Probe(){int direction=1;list<int> a=[3,1,2];a.sort(fn(int x,int y)->bool{"
            "list<int> b=[3,1,2];b.sort(fn(int p,int q)->bool{return p*direction<q*direction;});return x*direction<y*direction;});"
            "return a[0]*100+a[1]*10+a[2]+direction*1000;}",
            1123, "nested captured sort comparators preserve captures and caller", debug);
        FailsAtRuntime("bool Fail(int a,int b){int zero=0;return a/zero<b;}bool Outer(int a,int b){list<int> inner=[2,1];inner.sort(Fail);return a<b;}"
            "export int Probe(){list<int> a=[3,1,2];a.sort(Outer);return 123;}",
            "division by zero", "nested sort keeps the failed comparator error trap", debug);
        Expect(R"(
            import coroutine;
            int seen = 0;
            fn(int)->void Make(int state, string label) {
                return fn(int by)->void {
                    if (label == "crew") seen = seen * 100 + state;
                    state += by;
                    if (by == 1) yield;
                };
            }
            export int Probe() {
                fn(int)->void tick = Make(42, "cr" .. "ew");
                coroutine<fn(int)->void> task = coroutine.create(tick);
                coroutine.resume(task, 1);
                coroutine.resume(task, 99);
                coroutine.close(task);
                tick(2);
                return seen;
            }
        )", 4243, "capturing coroutine starts in its own frame and preserves its captures", debug);
        Expect(R"(
            import coroutine;
            coroutine<fn()->void> parent=null;
            coroutine<fn()->void> child=null;
            int seen=0;
            void Child(){
                if(coroutine.status(parent)=="normal" && coroutine.status(child)=="running") seen++;
                coroutine.close(parent);
                coroutine.close(child);
                seen+=10;
            }
            void Parent(){ coroutine.resume(child); seen+=100; }
            export int Probe(){
                parent=coroutine.create(Parent);
                child=coroutine.create(Child);
                if(coroutine.status(child)=="suspended") seen++;
                coroutine.resume(parent);
                if(coroutine.status(parent)=="dead" && coroutine.status(child)=="dead") seen++;
                return seen;
            }
        )", 3, "waiting coroutine state and closing active tasks", debug);
        Expect(R"(
            struct Item { int x; };
            export int Probe(){
                Item coroutine = Item(4);
                array<int> values;
                if (values == null && 'say "hi"' == "say \"hi\"" && 'it\'s' == "it's")
                    return coroutine.x;
                return 0;
            }
        )", 4, "module name as variable, default array and single quotes", debug);
        Expect("import coroutine;int total=0;void Task(int x){total+=x;yield;total+=2;yield;total+=3;}export int Probe(){coroutine<fn(int)->void> c=coroutine.create(Task);coroutine.resume(c,4);int first=total;coroutine.resume(c,4);coroutine.resume(c,4);return first*10+total;}", 49, "typed coroutine suspension", debug);
        Expect("import system;export int Probe(){TimeSpan a=system.time_span_ms(5);TimeSpan b=a.add(system.time_span_ms(7));return b.total_milliseconds();}", 12, "opaque builtin methods", debug);
        Expect("const int Idle=0;const int Moving=Idle+1;int Pick(int state){switch(state){case Idle:return 1;case Moving,2:return 2;case -1:return 3;default:return 9;}}export int Probe(){return Pick(0)*1000+Pick(2)*100+Pick(-1)*10+Pick(7);}", 1239, "int switch with const labels and default", debug);
        Expect("int Pick(int kind){int result=0;switch(kind){case 1:result=10;default:;}return result;}export int Probe(){return Pick(1)*100+Pick(7);}", 1000, "empty statement as a switch default body", debug);
        Expect("int Pick(int kind){switch(kind){case 1:;case 2:return 2;default:return 0;}return 9;}export int Probe(){return Pick(1)*100+Pick(2)*10+Pick(3);}", 920, "empty statement as a case body does not fall through", debug);
        Expect("void Nothing(){;}export int Probe(){Nothing();int x=1;if(x==1);return x+1;}", 2, "empty statements in blocks and if bodies", debug);
        Expect("int Code(string command){int code=0;switch(command){case \"start\",\"resume\":code=1;break;case \"stop\":code=2;break;default:code=9;}return code;}export int Probe(){return Code(\"resume\")*100+Code(\"stop\")*10+Code(\"x\");}", 129, "string switch dispatch", debug);
        Expect("export int Probe(){int total=0;for(int i in 0,6){switch(i%3){case 0:continue;case 1:total+=10;break;default:int local=i*100;total+=local;}total+=1;}return total;}", 724, "switch break and continue inside a loop", debug);
        Expect("export int Probe(){int x=5;int seen=0;switch(x){case 1:seen=1;break;case 2:seen=2;break;}return seen;}", 0, "unmatched switch without default skips", debug);
        // 참조형은 선언만 하면 null 이고, null 비교는 어디서나 가능하며, 가드 없는 접근은 런타임에 실패한다.
        Expect("export int Probe(){string s;list<int> a;map<string,int> m;fn()->int f;int n=0;if(s==null)n+=1;if(a==null)n+=10;if(m==null)n+=100;if(f==null)n+=1000;return n;}", 1111, "reference declarations default to null", debug);
        Expect("string Maybe(bool present){if(present)return \"v\";return null;}export int Probe(){string s=Maybe(true);string t=Maybe(false);int total=0;if(s!=null)total+=s.len();if(t==null)total+=10;return total;}", 11, "string results carry null", debug);
        Expect("export int Probe(){list<int> a=[1,2];int total=0;int i=0;while(i<2){total+=a[i];i+=1;}foreach(int v in a)total+=v;a=null;if(a==null)total+=100;return total;}", 106, "collections accept null after use", debug);
        Expect("export int Probe(){string a=\"ab\";string b=null;if(a!=null&&b!=null)return 1;if(a==null||b==null)return 2;return 3;}", 2, "null comparisons combine with logical operators", debug);
        Expect("struct S{int x;string name;list<int> values;};export int Probe(){S s;if(s.name==null&&s.values==null&&s.x==0)return 1;return 0;}", 1, "struct reference fields default to null", debug);
        FailsAtRuntime("export int Probe(){string s;return s.len();}", "len", "method call on a null string fails at runtime", debug);
        FailsAtRuntime("export int Probe(){list<int> a;return a[0];}", "null", "index read on a null list fails at runtime", debug);
        FailsAtRuntime("export int Probe(){fn()->int f;return f();}", "null", "calling a null function value fails at runtime", debug);
        FailsAtRuntime("export int Probe(){map<string,int> m={\"a\":1};return m[\"b\"];}", "map key not found", "missing key read on a value map fails at runtime", debug);
        FailsAtRuntime("void __neocore_fail(string message){}export int Probe(){map<string,int> m={};return m[\"missing\"];}",
            "map key not found", "a user function cannot intercept an internal failure", debug);
        FailsAtRuntime("int __neocore_fail=7;export int Probe(){map<string,int> m={};return m[\"missing\"];}",
            "map key not found", "a user variable cannot hide an internal failure", debug);
        Expect("int count=0;void __neocore_fail(string text){count+=1;}export int Probe(){__neocore_fail(\"user\");return count;}",
            1, "double underscore names remain valid user declarations", debug);
        Expect("export int Probe(){map<string,int> m={\"a\":1};m[\"b\"]=2;int c=100;if(m.contains(\"c\"))c=m[\"c\"];return m[\"a\"]*10+m[\"b\"]+c;}", 112, "value map reads writes and explicit contains guard", debug);
    }
    Reject("string? s=null;", "nullable marker on a reference type");
    Reject("int? x=null;", "nullable marker on a value type");
    Reject("int x=null;", "null into an int");
    Reject("Vector3 v=null;", "null into a vector");
    Reject("struct S{int x;};S s=null;", "null into a struct");
    Reject("int x=1;bool b=x==null;", "int compared with null");
    Reject("float f=1.0;bool b=null!=f;", "float compared with null");
    Reject("Vector3 v=Vector3();bool b=v==null;", "vector compared with null");
    Reject("struct S{int x;};S s;bool b=s!=null;", "struct compared with null");
    Reject("list<int?> a=[];", "nullable list element");
    Reject("map<string,int?> m={};", "nullable map value");
    Reject("map<string,int> m={};m[\"a\"]+=1;", "compound assignment on a map element");
    Reject("map<string,int> m={};m[\"a\"]++;", "increment on a map element");
    Reject("float f=1.0;switch(f){case 1:print(1);}", "float switch selector");
    Reject("bool b=true;switch(b){case true:print(1);}", "bool switch selector");
    Reject("string s=\"a\";switch(s){case 1:print(1);}", "int label on string selector");
    Reject("int x=1;switch(x){case 1:print(1);case 1:print(2);}", "duplicate case literal");
    Reject("const int A=2;int x=1;switch(x){case A:print(1);case 1+1:print(2);}", "duplicate case through constants");
    Reject("int x=1;switch(x){case \"a\":print(1);}", "case label type mismatch");
    Reject("int x=1;switch(x){case 1:print(1);default:print(2);default:print(3);}", "duplicate default");
    Reject("int x=1;switch(x){case 1:case 2:print(1);}", "empty switch clause");
    Reject("int x=1;int y=2;switch(x){case y:print(1);}", "non-constant case label");
    Reject("string s=null;switch(s){case 1:print(1);}", "switch label type must match a string selector");
    Reject("case 1:print(1);", "case outside switch");
    Reject("int F(int x){switch(x){case 1:return 1;default:break;}}", "switch break path must still return");
    Reject("int x=1;switch(x){case 1:continue;}", "continue needs a loop even inside switch");
    Reject("int x=1;switch(x){case 1:int local=1;}print(local);", "switch clause scope");
    Reject("int F(int x){return x;}fn(string)->int f=F;", "incompatible function assignment");
    Reject("int F(int x){return x;}fn(int)->int f=F;f(\"wrong\");", "indirect argument type");
    Reject("fn()->int f=fn()->int{};", "missing lambda return");
    Reject("fn()->int f=fn()->int{return \"wrong\";};", "lambda return type");
    Reject("list<int> a=[];a.sort(fn(string a,string b)->bool{return a<b;});", "sort comparator type");
    Reject("import system;TimeSpan a=system.time_span_ms(1);a.add(system.stopwatch());", "opaque object mismatch");
    Reject("TimeSpan a=null;print(a);", "opaque values cannot be printed");
    Reject("list<int> a=[];a.append(\"wrong\");", "list append element type");
    Reject("\"abc\".regex_match(1);", "regex argument type");
    Reject("import coroutine;void F(int x){}coroutine<fn(int)->void> c=coroutine.create(F);coroutine.resume(c,\"wrong\");", "coroutine argument type");
    Reject("import coroutine;int F(){return 1;}coroutine.create(F);", "coroutine return signature");
    Reject("import system;system.async_poll(1);", "poll takes no arguments");
    Reject("import system;bool ready=system.async_poll();", "poll has no result");
    Reject("import system;AsyncRequest a=system.async_create();a.get(1,\"url\",fn(int x,string s)->void{});", "http callback signature");
    Reject("for(int i in 0,3)i=4;", "assign a file-scope loop variable");
    Reject("void Run(){for(int i in 0,3){i+=2;}}", "compound assignment to a loop variable");
    Reject("void Run(){for(int i in 0,3)++i;}", "prefix increment of a loop variable");
    Reject("void Run(){for(int i in 0,3)i--;}", "postfix decrement of a loop variable");
    Reject("void Run(){for(int i in 0,3){fn()->int f=fn()->int{return i++;};}}", "write to a captured loop variable");
    Reject("void Run(){for(int i in 0,3,1){}}", "explicit unit step");
    Reject("void Run(){for(int i in 3,0,-1){}}", "negative step");
    Reject("void Run(){for(int i in 0,3,0){}}", "zero step");
    Reject("void Run(int step){for(int i in 0,3,step){}}", "variable step");
    Reject("void Run(){for(int i=0;i<3;++i){}}", "three-clause for is not a range loop");
    Reject("int F(){return later;}fn()->int f=F;int later=1;", "function reference initialization order");
    std::printf("NeoCore language extensions: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
