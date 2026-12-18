#include "NeoCore.h"
#include "NeoCoreHost.h"
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {
int checks = 0;
void Check(bool value, const std::string& message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}
void Integer(const NeoCore::Result& result, std::int64_t expected, const char* label) {
    Check(result.ok() && !result.suspended() && result.value.asInt() == expected,
        std::string(label) + ": " + result.error.message +
        " (actual " + std::to_string(result.value.asInt()) + ", expected " + std::to_string(expected) + ")");
}
std::int64_t Owned() {
    const auto s = NeoCore::GetAllocationStats();
    return s.strings + s.maps + s.lists + s.sets + s.coroutines + s.modules +
        s.asyncs + s.vectors + s.arrays + s.closures;
}
struct Probe {
    NeoCore::HostSchema schema;
    std::unique_ptr<NeoCore::HostBindings> bindings;
    NeoCore::Runtime* runtime = nullptr;
    static void* Resolve(void* data, NeoCore::TypeId, NeoCore::ObjectHandle id) {
        return id.value == 1 ? data : nullptr;
    }
    Probe() {
        const auto type = schema.AddObject("StorageProbe");
        const auto live = schema.AddMethod(type, "Live", schema.Types().Int(), {});
        Check(schema.AddGlobal("Probe", type), "probe global");
        bindings.reset(new NeoCore::HostBindings(schema, Resolve, this));
        Check(bindings->Bind(live, [this](NeoCore::HostCall& call) {
            runtime->CollectCycles(true);
            runtime->TrimMemory(true);
            call.ReturnInt(Owned());
            return true;
        }), "probe binding");
        Check(bindings->BindGlobal("Probe", NeoCore::ObjectHandle(1)), "probe instance");
    }
};
const char* source = R"nc(
export list<string> saved = null;
StorageProbe savedObject = null;
StorageProbe CopyObject(StorageProbe value) { StorageProbe local = value; return local; }
export int ObjectCopies() {
    StorageProbe empty;
    if (empty != null) return -1;
    StorageProbe local = CopyObject(Probe); StorageProbe alias = local;
    local = null; alias = alias; savedObject = alias;
    if (savedObject != Probe || local != null || savedObject.Live() < 0) return -2;
    savedObject = null;
    return 1;
}
int Add(int x) { int result = x + 1; return result; }
int Recurse(int n) {
    string held = string(n);
    if (n == 0) return held.len();
    int next = Recurse(n - 1);
    return next + held.len();
}
void Allocate(int n) {
    string s = string(n);
    list<string> a = [s]; list<string> alias = a;
    alias = alias; a = null;
    array<int> values = array<int>(2, n);
    array<int> other = values; values = null;
    map<int,string> m = {n:s}; map<int,string> peer = m; m = peer;
    if (other[0] != n || alias[0] != s || m[n] != s) { int z=0; print(1/z); }
}
export int Churn(int n) {
    int sum = 0;
    for (int i in 0,n) { Allocate(i); sum = Add(sum); }
    if (sum != n) { int z=0; print(1/z); }
    return Probe.Live();
}
Vector3 VectorWork(int n) {
    Vector3 initial = Vector3(n, 2, 3);
    array<Vector3> values = array<Vector3>(2, initial);
    values.resize(3);
    Vector3 held = values[0];
    values[1] = held;
    values[0].x += 1;
    held.z = 7;
    if (initial.x != n || values[1].x != n || values[1].z != 3 ||
        values[2].x != n || values[2].z != 3 || held.x != n || held.z != 7) {
        int zero = 0; print(1 / zero);
    }
    return values[0];
}
export int VectorChurn(int n) {
    int live = 0;
    for (int i in 0,n) {
        Vector3 value = VectorWork(i);
        if (value.x != i + 1 || value.y != 2 || value.z != 3) return -1;
        if (i == 7) live = Probe.Live();
        if (i > 7 && (i & 63) == 7 && Probe.Live() != live) return -2;
    }
    return n;
}
export int BlockChurn(int n) {
    int sum = 0; int live = 0;
    list<string> escaped = null;
    fn()->string first = null; fn()->string current = null;
    for (int i in 0,n) {
        {
            string value = string(i);
            list<string> payload = [value]; list<string> alias = payload;
            payload = null; payload = alias;
            escaped = payload;
            current = fn()->string { return value; };
            if (i == 0) first = current;
        }
        {
            int value = i; list<int> payload = [value];
            sum += payload[0];
        }
        {
            string value; list<int> payload; fn()->int action;
            if (value != null || payload != null || action != null) return -1;
            value = string(i); payload = [i];
            action = fn()->int { return i; };
            if (action() != i) return -2;
        }
        if ((i & 1) == 0) {
            string branch = string(i);
            if (branch != escaped[0]) return -3;
        } else {
            array<int> branch = array<int>(2, i);
            if (branch[0] != i) return -4;
        }
        if (current() != string(i) || first() != "0" || escaped[0] != string(i)) return -5;
        if (i == 7) live = Probe.Live();
        if (i > 7 && (i & 63) == 7) {
            int currentLive = Probe.Live();
            if (currentLive != live) return -6;
        }
    }
    return sum;
}
export string BlockReturn(bool choose) {
    string saved = string(31);
    if (choose) { list<string> item = [saved]; return item[0]; }
    else { array<int> item = array<int>(1, 7); if (item[0] != 7) return "bad"; }
    return saved;
}
export int BlockControl() {
    int count = 0;
    for (int i in 0,10) {
        string value = string(i); list<string> payload = [value];
        if (i == 2) continue;
        if (i == 5) break;
        count += payload[0].len();
    }
    return count;
}
export int BlockFail(bool choose) {
    if (choose) {
        string value = string(1); list<string> payload = [value];
        int zero = 0; return payload[0].len() / zero;
    } else {
        list<int> value = [1]; string payload = string(2);
        int zero = 0; return (value[0] + payload.len()) / zero;
    }
}
fn()->string Capture(string text) {
    string local = text .. "!";
    return fn()->string { return local; };
}
export string Captured() {
    fn()->string f = Capture("kept");
    Allocate(4); return f();
}
export string Keep() { string local = "value" .. string(42); return local; }
export int Recursive() { return Recurse(12); }
export int Skip(bool condition) {
    if (condition) { string skipped=string(12); list<string> items=[skipped]; }
    return 42;
}
export int Fail() {
    string s = string(42); list<string> a = [s];
    int zero = 0; return a[0].len() / zero;
}
export int Wait() {
    string s = string(1234); list<string> a = [s];
    sleep(0); return a[0].len();
}
export void Fill(int n) { saved = [string(n)]; }
string MakeName(int i) { return "n" .. string(i); }
Vector3 MakePosition(float x) { return Vector3(x, 1.0, 2.0); }
list<int> MakeList(int i) { return [i, i + 1]; }
export int DiscardedResults(int n) {
    int live = 0;
    for (int i in 0, n) {
        MakeName(i); MakePosition(1.0); MakeList(i);
        if (i == 7) live = Probe.Live();
    }
    if (Probe.Live() != live) return -1;
    return n;
}
)nc";

void Exercise(bool debug, int iterations) {
    Probe probe; NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(*probe.bindings, error);
    Check(runtime && error.ok(), "create runtime"); probe.runtime = runtime.get();
    auto program = runtime->Compile(source, error, "storage.nc", debug);
    Check(program && error.ok(), "compile: " + error.message);
    std::vector<std::uint8_t> image;
    Check(program->SaveImage(image, error), "save layout: " + error.message);
    auto loaded = runtime->LoadImage(image, error);
    Check(loaded && error.ok(), "load layout: " + error.message);
    auto instance = loaded->CreateInstance(error);
    auto peer = loaded->CreateInstance(error);
    Check(instance && peer && error.ok(), "shared instances");
    Check(instance->Run().ok() && peer->Run().ok(), "initialize instances");
    Integer(instance->Call("ObjectCopies"), 1, "host IDs copy without pointer ownership");
    const auto warm = instance->Call("Churn", {NeoCore::Scalar::Int(10)});
    Check(warm.ok(), "warm ownership paths: " + warm.error.message);
    const auto baseline = instance->Call("Churn", {NeoCore::Scalar::Int(0)});
    Check(baseline.ok(), "live baseline");
    Integer(instance->Call("Churn", {NeoCore::Scalar::Int(iterations)}), baseline.value.asInt(),
        "returned frames release ownership while caller and VM remain live");
    Integer(instance->Call("VectorChurn", {NeoCore::Scalar::Int(2000)}), 2000,
        "Vector3 array reads, writes, resize and returns retain independent values");
    Integer(instance->Call("Churn", {NeoCore::Scalar::Int(0)}), baseline.value.asInt(),
        "Vector3 array ownership released before VM destruction");
    Integer(instance->Call("BlockChurn", {NeoCore::Scalar::Int(2000)}), 1999000,
        "sibling scopes, repeated declarations and escaping captures preserve ownership");
    Integer(instance->Call("Churn", {NeoCore::Scalar::Int(0)}), baseline.value.asInt(),
        "block-local ownership released on function return");
    Integer(instance->Call("BlockControl"), 4, "break and continue preserve live block locals");
    Integer(instance->Call("DiscardedResults", {NeoCore::Scalar::Int(2000)}), 2000,
        "statement calls release discarded string, vector and list results");
    for (bool choose : {false, true}) {
        const auto result = instance->Call("BlockReturn", {NeoCore::Scalar::Bool(choose)});
        Check(result.ok() && result.value.asString() == "31", "branch return preserves owned value");
    }
    Integer(instance->Call("Recursive"), 16, "nested owning and numeric frames");
    Integer(instance->Call("ObjectCopies"), 1, "host ID frames reuse previous owning stack slots");
    Check(instance->Call("Captured").value.asString() == "kept!", "capture survives frame cleanup");
    auto held = instance->Call("Keep");
    Check(held.ok() && held.value.asString() == "value42", "return value retains ownership");
    Integer(instance->Call("Skip", {NeoCore::Scalar::Bool(false)}), 42, "skipped declarations");
    Integer(instance->Call("Skip", {NeoCore::Scalar::Bool(true)}), 42, "initialized declarations");
    Check(held.value.asString() == "value42", "later calls preserve retained result");
    held = NeoCore::Result();
    runtime->CollectCycles(true); runtime->TrimMemory(true);
    const std::int64_t settled = Owned();
    for (int i=0;i<20;++i) {
        Check(!instance->Call("Fail").ok(), "failed initializer frame unwinds");
        Check(!instance->Call("BlockFail", {NeoCore::Scalar::Bool((i & 1) != 0)}).ok(),
            "failure unwinds only initialized branches");
    }
    runtime->CollectCycles(true); runtime->TrimMemory(true);
    Check(Owned() == settled, "failure does not retain owning locals");
    Check(instance->Call("Wait").suspended(), "sleep retains locals");
    Integer(instance->Resume(), 4, "resume reads retained values");
    Check(instance->Call("Wait").suspended(), "sleep before cancel");
    Check(instance->Cancel(error), "cancel");
    runtime->CollectCycles(true); runtime->TrimMemory(true);
    Check(Owned() == settled, "cancel releases locals once: " +
        std::to_string(Owned()) + " vs " + std::to_string(settled));
    Check(instance->Call("Fill", {NeoCore::Scalar::Int(7)}).ok(), "global assignment");
    Check(instance->ReadGlobal("saved").value.At(0).asString() == "7", "global survives return");
    Check(peer->ReadGlobal("saved").value.kind() == NeoCore::Scalar::Kind::Null, "peer globals are independent");
    for (int i=0;i<20;++i) Check(instance->Call("Fill", {NeoCore::Scalar::Int(i)}).ok(), "global replacement");
    Check(instance->Reset(error), "reset");
    Check(instance->ReadGlobal("saved").value.kind() == NeoCore::Scalar::Kind::Null, "reset reinitializes globals");
    Integer(instance->Call("Skip", {NeoCore::Scalar::Bool(false)}), 42, "reset remains callable");
    instance.reset(); peer.reset(); loaded.reset(); program.reset();
    runtime->CollectCycles(true);
}

// 닫힌 블록의 지역과 끝난 문장의 임시는 같은 저장형의 다음 선언·문장이 슬롯을 다시 쓴다.
// 다시 쓴 슬롯에 앞 변수의 값이 남아 있어도 선언은 기본값이나 초기값으로 시작해야 한다.
const char* reuseSource = R"nc(
struct P { int x; string n; };
int G(int a) { return a + 1; }
export int Blocks() {
    int c = 0;
    { int v = 1; c += v; }
    { int v; c += v; }
    { int w = 40; c += w; }
    { int z; c += z; }
    { string s = "abc"; c += s.len(); }
    { string t = ""; c += t.len(); }
    { float f = 2.5; c += int(f * 2.0); }
    { float g; c += int(g); }
    { bool b = true; if (b) c += 1; }
    { bool d; if (d) c += 100; }
    { P p = P(7, "q"); p.x += 1; c += p.x; }
    { P q = P(1, "r"); c += q.x + q.n.len(); }
    { list<int> l = [1, 2]; l.append(3); c += l.len(); }
    { list<int> m = [9]; c += m.len(); }
    if (c > 0) { int a = G(c); c = a; } else { int b = 5; c -= b; }
    { int outer = 3; { int inner = 4; c += inner; } { int other = 5; c += other; } c += outer; }
    return c;
}
export int Loops() {
    int c = 0;
    list<int> src = [1, 2, 3];
    map<string, int> m = {"k": 4, "kk": 5};
    for (int i in 0, 3) { int q = i * 2; c += q; }
    for (int j in 0, 2) { c += j; }
    foreach (int e in src) { if (e == 2) break; c += e; }
    foreach (int e in src) { c += e; }
    foreach (string k, int v in m) { c += v + k.len(); }
    foreach (string k, int v in m) { c += v; }
    for (int i in 0, 3) { for (int j in 0, 2) { c += 1; } foreach (int e in src) { c += 1; } }
    foreach (int e in m.values()) { c += e; }
    return c;
}
export int Closures() {
    int c = 5;
    fn()->int keep = fn()->int { return 0; };
    { int a = 11; keep = fn()->int { return a; }; }
    { int b = 22; c += b; }
    { fn()->int h = fn()->int { return c; }; c += h() - 27; }
    return c + keep();
}
)nc";

std::string Repeat(const std::string& text, int count) {
    std::string result;
    result.reserve(text.size() * static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) result += text;
    return result;
}

void SlotReuse(bool debug) {
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(runtime && error.ok(), "create slot reuse runtime");
    const std::string mode = debug ? " (debug)" : "";
    auto Load = [&](const std::string& text, const std::string& label) {
        auto program = runtime->Compile(text, error, "reuse.nc", debug);
        Check(program && error.ok(), label + mode + " compiles: " + error.message);
        // 디버그 이미지는 슬롯을 나눠 쓴 선언마다 범위와 이름을 따로 싣는다.
        std::vector<std::uint8_t> image;
        Check(program->SaveImage(image, error), label + mode + " saves: " + error.message);
        auto loaded = runtime->LoadImage(image, error);
        Check(loaded && error.ok(), label + mode + " loads: " + error.message);
        auto instance = loaded->CreateInstance(error);
        Check(instance && error.ok() && instance->Run().ok(), label + mode + " runs");
        return instance;
    };
    auto Total = [&](const std::string& label, const std::string& text, std::int64_t expected) {
        auto instance = Load(text, label);
        Integer(instance->Call("Total"), expected, (label + mode).c_str());
    };

    auto shared = Load(reuseSource, "shared slots");
    for (int round = 0; round < 3; ++round) {
        Integer(shared->Call("Blocks"), 77, "sibling blocks start from their own initial values");
        Integer(shared->Call("Loops"), 59, "sibling loops restart their hidden slots");
        Integer(shared->Call("Closures"), 38, "a capture keeps its value after the slot is reused");
    }

    // 슬롯 번호가 문장 수만큼 늘던 형태들. 문장 수는 이전에 컴파일이 멈추던 개수보다 많다.
    Total("built-in void calls in a function",
        "export int Total() {\n\tlist<int> l = [];\n" + Repeat("\tl.append(1);\n", 6000) + "\treturn l.len();\n}\n", 6000);
    Total("built-in void calls at file scope",
        "list<int> l = [];\n" + Repeat("l.append(1);\n", 6000) + "export int Total() { return l.len(); }\n", 6000);
    Total("left null operands reuse the other operand's storage",
        "int calls=0;\nstring Get(){calls+=1;return null;}\n"
        "export int Total(){\n\tstring missing=null;list<int> live=[1];bool a=false;bool b=false;\n" +
        Repeat("\ta = null == missing;\n\tb = null != live;\n", 3000) +
        "\tif (a && b && null == null && null == Get() && Get() == null) return calls;\n\treturn -1;\n}\n", 2);
    Total("vector statements",
        "export int Total() {\n\tVector3 v = Vector3(0, 0, 0);\n" + Repeat("\tv = v + Vector3(1, 2, 3);\n", 1200) +
        "\treturn int(v.x + v.y + v.z);\n}\n", 7200);
    Total("range loops",
        "export int Total() {\n\tint c = 0;\n" + Repeat("\tfor (int i in 0, 2) { c += i; }\n", 3000) + "\treturn c;\n}\n", 3000);
    Total("blocks with a local",
        "export int Total() {\n\tint c = 0;\n" + Repeat("\t{ int v = 1; c += v; }\n", 11000) + "\treturn c;\n}\n", 11000);
    Total("list loops",
        "export int Total() {\n\tint c = 0;\n\tlist<int> l = [1, 2, 3];\n" +
        Repeat("\tforeach (int v in l) { c += v; }\n", 3000) + "\treturn c;\n}\n", 18000);
    Total("map loops",
        "export int Total() {\n\tint c = 0;\n\tmap<string, int> m = {\"a\": 1, \"bb\": 2};\n" +
        Repeat("\tforeach (string k, int v in m) { c += v + k.len(); }\n", 3000) + "\treturn c;\n}\n", 18000);
    // 저장형이 다른 선언은 슬롯을 나누지 않는다. 섞여 있어도 각자 같은 저장형끼리만 다시 쓴다.
    Total("blocks of different types",
        "struct P { int x; string n; };\nexport int Total() {\n\tint c = 0;\n" +
        Repeat("\t{ int v = 1; c += v; }\n\t{ string s = \"ab\"; c += s.len(); }\n\t{ float f = 1.5; c += int(f); }\n"
            "\t{ P p = P(2, \"z\"); c += p.x; }\n\t{ list<int> l = [1, 2]; c += l.len(); }\n", 2500) + "\treturn c;\n}\n", 20000);
    // 문장마다 임시를 하나씩 새로 잡던 형태들을 한 함수에 모았다. 임시 슬롯 수(5,000)보다 많이 되풀이하므로
    // 어느 한 형태라도 임시를 다시 쓰지 못하면 컴파일이 멈춘다: 맵 읽기의 소유자, 중첩 구조체 필드의 소유자,
    // null 비교·인자·필드·원소·선언, 벡터 성분 쓰기, 벡터 배열 원소, 배열 생성.
    // 최적화하지 않은 빌드에서 컴파일이 오래 걸리므로 긴 쪽은 한 번만 돌리고, 디버그 정보 쪽은 값만 확인한다.
    const int rounds = debug ? 300 : 5100;
    Total("temporaries of statements",
        "struct P { int x; string n; list<int> items; };\nstruct Q { P p; int y; };\n"
        "int G(string a) { return a == null ? 1 : 2; }\n"
        "export int Total() {\n\tint c = 0;\n\tfloat f = 0.0;\n\tstring ns = null;\n"
        "\tmap<string, list<int>> ml = {\"a\": [1]};\n\tmap<string, map<string, int>> mm = {\"a\": {\"b\": 2}};\n"
        "\tQ q = Q(P(1, \"a\", [2]), 3);\n\tlist<Q> lq = [q];\n\tP p = P(1, \"a\", [1]);\n"
        "\tVector3 v = Vector3(0, 0, 0);\n\tlist<Vector3> lv = [Vector3(0, 0, 0)];\n"
        "\tarray<Vector3> av = array<Vector3>(2, Vector3(0, 0, 0));\n\tarray<int> ai = array<int>(1, 0);\n"
        "\tfn(int)->int h = fn(int k)->int { return k; };\n\tlist<string> names = [\"x\"];\n" +
        Repeat("\tc += ml[\"a\"][0] + mm[\"a\"][\"b\"];\n"
            "\tq.p.x += 1; c += q.p.items[0] + lq[0].p.x;\n"
            "\tif (ns == null && h != null) c += G(null);\n"
            "\tp.n = null; p = P(c, null, []); names[0] = null;\n"
            "\tv.x += 1.0; lv[0].y = v.x;\n"
            "\tav[0] = av[1] + Vector3(1, 0, 0); av[1].y = av[0].x; f += av[1].y;\n"
            "\t{ string s = null; list<int> r = null; if (s == null && r == null) c += 1; }\n"
            "\tai = array<int>(2, 3); c += ai[1];\n", rounds) +
        "\treturn c + q.p.x + int(f) + int(v.x + lv[0].y) + (p.n == null ? 1 : 0) + (names[0] == null ? 1 : 0);\n}\n",
        15 * rounds + 3);
    // null 은 받는 슬롯을 직접 비운다: 지역·전역 변수 대입, 호출 인자(창에 바로 놓는 인자와 뒤 인자의 호출 때문에
    // 미뤄 둔 인자), 생성자 인자, 함수 값 호출 인자. 이전 값은 해제되고 받는 쪽은 null 을 본다.
    Total("null written into its receiving slot",
        "struct Q { int a; string n; list<int> r; };\nstring gs = \"g\";\nlist<int> gr = [1];\n"
        "int G(string s) { return s == null ? 1 : 2; }\n"
        "int G3(string s, int k, list<int> r) { return (s == null ? 1 : 0) + (r == null ? 2 : 0) + k; }\n"
        "int K(int k) { return k + 1; }\nstring Echo(string s) { return s; }\n"
        "export int Total() {\n\tint c = 0;\n\tstring a = \"a\"; string b = \"b\";\n\ta = b = null;\n"
        "\tif (a == null && b == null) c += 1;\n"
        "\tlist<int> r = [1, 2]; r = null; if (r == null) c += 2;\n"
        "\tgs = null; gr = null; if (gs == null && gr == null) c += 4;\n"
        "\tc += G3(null, 8, null);\n\tc += G3(null, K(15), null);\n\tc += G(Echo(null)) * 32;\n"
        "\tQ q = Q(K(0), null, null); if (q.a == 1 && q.n == null && q.r == null) c += 64;\n"
        "\tfn(string, int)->int f = fn(string s, int k)->int { return s == null ? k : 0; };\n"
        "\tc += f(null, K(127));\n"
        "\tlist<string> names = [\"x\", \"y\"]; names[1] = null; names.append(null);\n"
        "\tif (names.len() == 3 && names[0] == \"x\" && names[1] == null && names[2] == null) c += 256;\n"
        "\tfor (int i in 0, 3) { string t = \"t\"; if (i > 0) t = null; if (t == null) c += 512; }\n"
        "\treturn c;\n}\n", 1541);
}
}
int main(int argc, char** argv) {
    try {
        const bool stress = argc > 1 && std::strcmp(argv[1], "--stress") == 0;
        Exercise(false, stress ? 10000000 : 2000);
        if (!stress) Exercise(true, 2000);
        if (!stress) { SlotReuse(false); SlotReuse(true); }
        std::printf("storage: %d checks passed%s\n", checks, stress ? "; 10M allocating calls and 10M numeric calls" : "");
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "storage: %s\n", ex.what()); return 1;
    }
}
