#if defined(_WIN32) && defined(_DEBUG)
#include <crtdbg.h>
#endif
#include "NeoCoreCompiler.h"
#include "NeoCoreIR.h"
#include "NeoCoreScriptHost.h"
#include "NeoScript.h"
#include "NeoVMProgram.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace NeoScript;

namespace
{
int checks = 0;
int failures = 0;

void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition && ++failures <= 60) std::fprintf(stderr, "FAIL: %s\n", label.c_str());
}

struct Value
{
    RunStatus status = RunStatus::Failed;
    ValueType type = ValueType::None;
    std::int64_t integer = 0;
    double number = 0;
    bool boolean = false;
    std::string text;
    Error error;
};

Value Invoke(IRuntime& runtime, InstanceHandle instance, const char* name)
{
    Value result;
    auto call = runtime.Call(instance, name);
    result.status = call.invoke();
    if (result.status != RunStatus::Completed) { result.error = call.error(); return result; }
    result.type = call.retType();
    if (result.type == ValueType::Int) result.integer = call.retInt();
    else if (result.type == ValueType::Float) result.number = call.retFloat();
    else if (result.type == ValueType::Bool) result.boolean = call.retBool();
    else if (result.type == ValueType::String) result.text = call.retString().str();
    return result;
}

CompileDesc Description(const NeoCore::StaticCompileResult& checked, bool debug)
{
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.sourceName = "ir-regression.nc";
    desc.includeDebugInfo = debug;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    return desc;
}

ProgramHandle Compile(IRuntime& runtime, const NeoCore::StaticCompileResult& checked,
    bool debug, bool image, const std::string& label)
{
    CompileDesc desc = Description(checked, debug);
    Error error;
    ProgramHandle program;
    if (image)
    {
        std::vector<uint8_t> bytes;
        error = runtime.CompileToBytecode(desc, bytes);
        if (error.ok()) program = runtime.LoadProgram(bytes, &error);
    }
    else
    {
        const CompileResult compiled = runtime.Compile(desc);
        program = compiled.program;
        error = compiled.error;
    }
    Check(bool(program) && error.ok(), label + " compile/load: " + error.message);
    return program;
}

Value Run(IRuntime& runtime, const std::string& source, bool debug,
    bool image, const std::string& label)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), label + " frontend: " + checked.errorMessage);
    if (!checked.success) return Value();
    ProgramHandle program = Compile(runtime, checked, debug, image, label);
    if (!program) return Value();
    InstanceHandle instance = runtime.CreateInstance(program);
    Check(bool(instance), label + " instance");
    Value value;
    if (instance)
    {
        value = Invoke(runtime, instance, "Probe");
        runtime.DestroyInstance(instance);
    }
    runtime.DestroyProgram(program);
    return value;
}

std::size_t FindOp(const NeoCore::TypedIR& ir, NeoCore::IROp op)
{
    for (std::size_t i = 0; i < ir.nodes.size(); ++i)
        if (ir.nodes[i].op == op) return i;
    return ir.nodes.size();
}

// 작은 실제 스택에서 코루틴의 저장 상태와 정확한 호출 한도를 검사한다.
void CallStackReservations(IRuntime& runtime, bool debug)
{
    static_assert(ValueStackEnd(INT_MAX - 1, 1) == INT_MAX, "exact int slot limit");
    static_assert(ValueStackEnd(INT_MAX, 1) == static_cast<long long>(INT_MAX) + 1,
        "keep an oversized end representable until the limit check");
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(R"nc(
        import coroutine;
        export coroutine<fn(int)->void> task = null;
        export int total = 0;
        export void Child(int value) { yield; total += value; yield; }
        export void Start() { task = coroutine.create(Child); coroutine.resume(task, 7); }
        export void Again() { coroutine.resume(task, 9); }
        export int Depth(int n) { if (n == 0) return 0; return 1 + Depth(n - 1); }
    )nc", checked), "stack reservation frontend: " + checked.errorMessage);
    if (!checked.success) return;
    std::vector<uint8_t> bytes;
    const Error error = runtime.CompileToBytecode(Description(checked, debug), bytes);
    Check(error.ok(), "stack reservation bytecode: " + error.message);
    if (!error.ok()) return;
    std::string message;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), bytes.size(), &message);
    Check(program != nullptr, "stack reservation load: " + message);
    if (!program) return;

    const int child = program->FindFunction("Child");
    const int depth = program->FindFunction("Depth");
    if (child >= 0 && depth >= 0)
    {
        const int levels = 100;
        const SFunctionTable& frame = program->functions[depth];
        const int required = levels * frame.frameCells + frame._stackSlotCount;
        for (const int limit : {required, required - 1})
        {
            NeoExecContextPool pool(limit);
            CNeoVM vm;
            NeoLoadVMParam options;
            options.execPool = &pool;
            INeoVMWorker* worker = vm.LoadVM(&options, program, false, &message);
            Check(worker != nullptr, "stack reservation worker: " + message);
            if (!worker) continue;
            std::vector<BoundaryValue> args;
            for (const char* entry : {"Start", "Again"})
            {
                Check(worker->ExecuteTop(program->FindFunction(entry), args) == NEOEXEC_COMPLETED,
                    std::string("resume and yield: ") + entry);
                const ValueRef task = worker->GetVar("task");
                Check(task != nullptr && task.GetType() == VAR_COROUTINE && task->_cor &&
                    task->_cor->_info._iSP_Vars_Max2 == program->functions[child]._stackSlotCount,
                    std::string("yield saves the child's own reservation: ") + entry);
            }
            const ValueRef total = worker->GetVar("total");
            Check(total != nullptr && total->_int == 7, "second resume preserves the original argument");

            args.emplace_back(static_cast<NS_INT>(levels));
            const int status = worker->ExecuteTop(depth, args);
            Check(status == (limit == required ? NEOEXEC_COMPLETED : NEOEXEC_ERROR),
                "recursive frame fits exactly or exceeds the limit by one slot");
        }
    }
    else Check(false, "stack reservation entry points");
    program->Release();
}

void Structure()
{
    const char* source = "export float Probe(int first,float second){\nreturn (first+3)*second;\n}";
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), "structured numeric frontend");
    if (!checked.success) return;
    const NeoCore::TypedIR& ir = checked.typedIR;
    Check(!ir.prefix.empty() && !ir.nodes.empty(), "numeric expressions retain structured IR");
    const std::size_t add = FindOp(ir, NeoCore::IROp::Add);
    const std::size_t multiply = FindOp(ir, NeoCore::IROp::Multiply);
    const std::size_t widen = FindOp(ir, NeoCore::IROp::ToFloat);
    Check(add < ir.nodes.size() && multiply < ir.nodes.size() && widen < ir.nodes.size(),
        "mixed expression retains add, explicit widening and multiply");
    if (add < ir.nodes.size())
    {
        const NeoCore::IRNode& node = ir.nodes[add];
        Check(node.type == NeoCore::IRValueType::Int && node.typeId == checked.types.Int(),
            "IR integer result carries checked type identity");
        Check(node.source.line == 2 && node.source.column > 0 && node.source.begin < node.source.end,
            "IR operation retains source span");
        Check(node.inputs.size() == 2, "IR binary operands are node references");
    }
    if (multiply < ir.nodes.size())
        Check(ir.nodes[multiply].type == NeoCore::IRValueType::Float &&
            ir.nodes[multiply].typeId == checked.types.Float(), "IR multiplication keeps binary64 result type");
    int symbols = 0;
    for (const auto& node : ir.nodes)
    {
        if (node.op == NeoCore::IROp::Symbol)
        {
            ++symbols;
            Check(!node.backendName.empty(), "resolved symbols carry backend storage names");
        }
        Check(node.op != NeoCore::IROp::LegacyExpression, "plain numeric expression does not retain expression text");
    }
    Check(symbols >= 2, "IR retains both checked parameter bindings");
    Check(checked.loweredSource.find(ir.returnPrefix) != std::string::npos,
        "transitional statement skeleton references an IR root");
    const char* numericSuffixes[] = {"iadd", "fmul", "itof"};
    for (const char* suffix : numericSuffixes)
        Check(checked.loweredSource.find(checked.backendIntrinsicPrefix + suffix) == std::string::npos,
            std::string("migrated expression has no textual numeric intrinsic: ") + suffix);


}

// 바이트코드가 원래 식 문자열이 아니라 IR 상수에서 생성되는지 직접 확인한다.
void MutationAndLifetime(IRuntime& runtime, bool debug)
{
    for (bool image : {false, true})
    {
        ProgramHandle program;
        std::vector<uint8_t> bytes;
        {
            NeoCore::StaticCompileResult checked;
            Check(NeoCore::CompileStaticSource("export int Probe(){int seed=7;return seed+11;}", checked),
                "IR constant mutation frontend");
            if (!checked.success) continue;
            bool changed = false;
            for (auto& node : checked.typedIR.nodes)
                if (node.op == NeoCore::IROp::IntLiteral && node.integer == 11)
                { node.integer = 13; changed = true; }
            Check(changed, "numeric literal is retained as an IR value");
            if (!changed) continue;
            if (image)
            {
                const Error error = runtime.CompileToBytecode(Description(checked, debug), bytes);
                Check(error.ok(), "mutated IR image compiles: " + error.message);
            }
            else program = Compile(runtime, checked, debug, false, "mutated IR");
        }
        // checked와 IR을 파괴한 뒤 로드·실행해 컴파일 데이터 수명 의존을 막는다.
        if (image && !bytes.empty())
        {
            Error error;
            program = runtime.LoadProgram(bytes, &error);
            Check(bool(program) && error.ok(), "image loads after its IR is destroyed");
        }
        if (!program) continue;
        InstanceHandle instance = runtime.CreateInstance(program);
        Check(bool(instance), "mutated IR instance");
        if (instance)
        {
            const Value value = Invoke(runtime, instance, "Probe");
            Check(value.status == RunStatus::Completed && value.type == ValueType::Int && value.integer == 20,
                "IR mutation changes execution independently of original source text");
            runtime.DestroyInstance(instance);
        }
        runtime.DestroyProgram(program);
    }
}

void RejectIR(IRuntime& runtime, const NeoCore::StaticCompileResult& checked,
    bool debug, const std::string& label, bool missing = false)
{
    CompileDesc desc = Description(checked, debug);
    if (missing) desc.coreTypedIR = nullptr;
    const CompileResult direct = runtime.Compile(desc);
    Check(!direct.program && !direct.error.ok(), label + " direct compiler rejects malformed IR");
    if (direct.program) runtime.DestroyProgram(direct.program);
    std::vector<uint8_t> bytes;
    const Error error = runtime.CompileToBytecode(desc, bytes);
    Check(!error.ok() && bytes.empty(), label + " image compiler rejects malformed IR");
}

void EqualityAndListLiterals(IRuntime& runtime, bool debug)
{
    const char* source =
        "struct Pair{int n;};"
        "string current=\"a\";string Change(){current=\"b\";return current;}"
        "int counter=0;int Next(){return ++counter;}"
        "export int Probe(){"
        "if(current==Change())return -1;"
        "list<float> a=[Next(),Next()];"
        "a=[a[1],a[0]];"
        "list<list<string>> names=[[null,\"ok\"],[]];"
        "if(names[0][0]!=null || names[0][1]!=\"ok\" || names[1].len()!=0)return -2;"
        "if((a[0]==2)!=true || null!=null || a[1]!=1)return -3;"
        "Pair p=Pair(3);list<Pair> copies=[p,p];p.n=9;"
        "if(copies[0].n!=3 || copies[1].n!=3)return -4;"
        "return counter;}";
    for (bool image : {false, true})
    {
        const auto value = Run(runtime, source, debug, image, "equality and list literal semantics");
        Check(value.status == RunStatus::Completed && value.integer == 2, "snapshot operands and initialize list elements in order");
    }

    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource("export bool Probe(string s){list<string> a=[s,null];return s==null;}", checked),
        "equality and list literal structure");
    if (!checked.success) return;
    auto& ir = checked.typedIR;
    const auto list = FindOp(ir, NeoCore::IROp::ListLiteral);
    const auto equal = FindOp(ir, NeoCore::IROp::Equal);
    const auto nil = FindOp(ir, NeoCore::IROp::NullLiteral);
    Check(list < ir.nodes.size() && equal < ir.nodes.size() && nil < ir.nodes.size(), "list, equality and null have direct IR");
    Check(FindOp(ir, NeoCore::IROp::LegacyExpression) == ir.nodes.size(), "simple list and equality carry no expression source");
    if (list < ir.nodes.size() && equal < ir.nodes.size() && nil < ir.nodes.size())
    {
        ir.nodes[list].inputs.push_back(equal);
        RejectIR(runtime, checked, debug, "wrong list element type");
        ir.nodes[list].inputs.pop_back();
        ir.nodes[equal].inputs[1] = list;
        RejectIR(runtime, checked, debug, "incompatible equality operands");
    }
}

void DirectCallsAndConcat(IRuntime& runtime, bool debug)
{
    const char* source =
        "import math;list<int> active;int Replace(){active=[8];return 4;}"
        "export string Probe(){list<int> original=[3];active=original;active.append(Replace());"
        "return string(original.len())..\":\"..original[1]..\":\"..math.abs(-2)..\":\"..active[0];}";
    for (bool image : {false, true})
    {
        const Value value = Run(runtime, source, debug, image, "typed API receivers and concatenation");
        Check(value.status == RunStatus::Completed && value.text == "2:4:2:8", "receiver evaluated before rebinding argument");
    }
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), "typed calls and concat structure");
    if (!checked.success) return;
    auto& ir = checked.typedIR;
    const auto concat = FindOp(ir, NeoCore::IROp::Concat);
    const auto call = FindOp(ir, NeoCore::IROp::BuiltinCall);
    Check(concat < ir.nodes.size() && ir.nodes[concat].inputs.size() == 7, "long concat is one ordered IR node");
    Check(call < ir.nodes.size() && FindOp(ir, NeoCore::IROp::ToString) < ir.nodes.size(), "builtin and conversion use checked operands");
    if (call < ir.nodes.size())
    {
        ir.nodes[call].functionIndex = static_cast<std::size_t>(-1);
        RejectIR(runtime, checked, debug, "invalid builtin registration");
    }

    NeoCore::StaticCompileResult declarations;
    Check(NeoCore::CompileStaticSource("export int Probe(){return Later(7);}int Later(int n){return n;}", declarations),
        "forward declaration metadata");
    if (!declarations.success) return;
    declarations.typedIR.functions.back().backendName = "Missing";
    RejectIR(runtime, declarations, debug, "missing or mismatched forward declaration");
    declarations.typedIR.functions.back().backendName = "Later";
    auto orphan = declarations.typedIR.functions.back();
    orphan.backendName = "Orphan";
    declarations.typedIR.functions.push_back(orphan);
    RejectIR(runtime, declarations, debug, "declaration without a body");
}

void InternalNameBoundary(IRuntime& runtime, bool debug)
{
    const char* sources[] = {"var $neocore_user=1;", "fun $neocore_test(){}", "const A=1+2;", "print(1);"};
    for (const char* source : sources)
        for (bool prefixOnly : {false, true})
        {
            CompileDesc desc;
            desc.source = source;
            desc.sourceName = "internal_names.ns";
            desc.includeDebugInfo = debug;
            if (prefixOnly) desc.coreIntrinsicPrefix = "$neocore_op_";
            const std::string label = std::string(source) + (prefixOnly ? " with intrinsic prefix only" : " without IR");
            const CompileResult direct = runtime.Compile(desc);
            Check(!direct.program && !direct.error.ok(), label + " rejects untyped backend input");
            if (direct.program) runtime.DestroyProgram(direct.program);
            std::vector<uint8_t> bytes;
            const Error error = runtime.CompileToBytecode(desc, bytes);
            Check(!error.ok() && bytes.empty(), label + " cannot produce an image");
        }

    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource("export int Probe(){return 1;}", checked), "module boundary fixture");
    if (!checked.success) return;
    const std::string root = "import private_names;\n" + checked.loweredSource;
    CompileDesc desc = Description(checked, debug);
    desc.source = root;
    const CompileResult result = runtime.Compile(desc);
    Check(!result.program && !result.error.ok(), "backend rejects an unbundled file import");
    if (result.program) runtime.DestroyProgram(result.program);
    std::vector<uint8_t> bytes;
    Check(!runtime.CompileToBytecode(desc, bytes).ok() && bytes.empty(), "unbundled file cannot produce an image");
}

void InvalidMetadata(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult valid;
    Check(NeoCore::CompileStaticSource("export int Probe(int a,int b){return a+b;}", valid),
        "malformed IR fixture frontend");
    if (!valid.success) return;
    const std::size_t add = FindOp(valid.typedIR, NeoCore::IROp::Add);
    Check(add < valid.typedIR.nodes.size(), "malformed IR fixture contains add");
    if (add == valid.typedIR.nodes.size()) return;
    RejectIR(runtime, valid, debug, "missing metadata", true);
    for (int change = 0; change < 5; ++change)
    {
        NeoCore::StaticCompileResult altered = valid;
        NeoCore::IRNode& node = altered.typedIR.nodes[add];
        if (change == 0) node.inputs[0] = altered.typedIR.nodes.size();
        else if (change == 1) node.inputs.clear();
        else if (change == 2) node.inputs[0] = add;
        else if (change == 3)
        {
            NeoCore::IRNode& input = altered.typedIR.nodes[node.inputs[0]];
            input.type = NeoCore::IRValueType::Bool;
            input.typeId = altered.types.Bool();
        }
        else node.op = static_cast<NeoCore::IROp>(255);
        RejectIR(runtime, altered, debug, "bad metadata variant " + std::to_string(change));
    }
    const std::size_t symbol = FindOp(valid.typedIR, NeoCore::IROp::Symbol);
    Check(symbol < valid.typedIR.nodes.size() && !valid.typedIR.functions.empty(), "internal identifier metadata fixture");
    if (symbol == valid.typedIR.nodes.size() || valid.typedIR.functions.empty()) return;
    for (std::size_t wrongId : {std::size_t(0), valid.typedIR.storageSymbols.size() + 1,
        valid.typedIR.nodes[symbol].symbolId == 1 ? std::size_t(2) : std::size_t(1)})
    {
        NeoCore::StaticCompileResult altered = valid;
        altered.typedIR.nodes[symbol].symbolId = wrongId;
        RejectIR(runtime, altered, debug, "invalid storage declaration ID on symbol read");
    }
    const char* invalidNames[] = {"$other", "$neocore_bad/name", "$neocore_"};
    for (const char* name : invalidNames)
        for (int field = 0; field < 4; ++field)
        {
            NeoCore::StaticCompileResult altered = valid;
            if (field == 0) altered.typedIR.prefix = name;
            else if (field == 1) altered.typedIR.returnPrefix = name;
            else if (field == 2) altered.typedIR.nodes[symbol].backendName = name;
            else altered.typedIR.functions[0].backendName = name;
            RejectIR(runtime, altered, debug, std::string("invalid private metadata name ") + name + " field " + std::to_string(field));
        }
}

void ConditionalMetadata(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult valid;
    Check(NeoCore::CompileStaticSource("export int Probe(bool c,int a,int b){return c?a:b;}", valid),
        "conditional IR frontend");
    if (!valid.success) return;
    const std::size_t index = FindOp(valid.typedIR, NeoCore::IROp::Conditional);
    Check(index < valid.typedIR.nodes.size(), "conditional keeps a branch IR node");
    if (index == valid.typedIR.nodes.size()) return;
    for (int change = 0; change < 4; ++change)
    {
        NeoCore::StaticCompileResult altered = valid;
        NeoCore::IRNode& node = altered.typedIR.nodes[index];
        if (change == 0) node.inputs.pop_back();
        else if (change == 1) node.inputs[0] = node.inputs[1];
        else if (change == 2) node.inputs[1] = node.inputs[0];
        else node.inputs[2] = index;
        RejectIR(runtime, altered, debug, "conditional malformed metadata " + std::to_string(change));
    }
}

void MapMetadata(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult valid;
    Check(NeoCore::CompileStaticSource("export int Probe(map<string,int> m){int x=1;x+=m[\"key\"];return x;}", valid),
        "numeric map IR frontend");
    if (!valid.success) return;
    const std::size_t read = FindOp(valid.typedIR, NeoCore::IROp::CollectionRead);
    const std::size_t key = FindOp(valid.typedIR, NeoCore::IROp::StringLiteral);
    Check(read < valid.typedIR.nodes.size() && key < valid.typedIR.nodes.size(), "map and constant key retain semantic IR");
    if (read == valid.typedIR.nodes.size() || key == valid.typedIR.nodes.size()) return;
    Check(valid.typedIR.nodes[key].text == "key", "literal key has no unknown legacy-expression effects");
    for (int change = 0; change < 4; ++change)
    {
        NeoCore::StaticCompileResult altered = valid;
        NeoCore::IRNode& node = altered.typedIR.nodes[read];
        if (change == 0) node.inputs.pop_back();
        else if (change == 1) node.inputs[0] = key;
        else if (change == 2) node.inputs[1] = node.inputs[0];
        else { node.type = NeoCore::IRValueType::Float; node.typeId = altered.types.Float(); }
        RejectIR(runtime, altered, debug, "map read type contract " + std::to_string(change));
    }
}

void ScalarRowImage(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "struct Row{int hp;float x;bool alive;string name;};"
        "export int Probe(list<Row> rows,int i,int n,float x,bool flag,list<int> plain){"
        "rows[i].hp=n;rows[i].x=x;rows[i].hp+=n;rows[i].x-=x;rows[i].alive=flag;"
        "if(rows[i].alive)return rows[i].hp;return 0;}", checked), "scalar row fixture");
    if (!checked.success) return;
    std::vector<uint8_t> bytes;
    const Error compiled = runtime.CompileToBytecode(Description(checked, debug), bytes);
    Check(compiled.ok(), "scalar row image: " + compiled.message);
    if (!compiled.ok()) return;
    Error error;
    ProgramHandle valid = runtime.LoadProgram(bytes, &error);
    Check(static_cast<bool>(valid), "valid row operands: " + error.message);
    if (!valid) return;
    runtime.DestroyProgram(valid);
    SNeoVMHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    int loads = 0, stores = 0, updates = 0, bools = 0;
    for (std::size_t offset = 2 * sizeof(SVMOperation); offset < header._iCodeSize; offset += sizeof(SVMOperation))
    {
        SVMOperation op;
        std::memcpy(&op, bytes.data() + sizeof(header) + offset, sizeof(op));
        if (!IsRowOperation(op.op)) continue;
        // 슬롯 번호는 유효하게 두고 타입 또는 필드 번호만 틀리게 만든다.
        const auto reject = [&](const SVMOperation& changed, const char* label) {
            std::vector<uint8_t> invalid = bytes;
            std::memcpy(invalid.data() + sizeof(header) + offset, &changed, sizeof(changed));
            ProgramHandle loaded = runtime.LoadProgram(invalid, &error);
            Check(!loaded && error.message.find("Invalid scalar row operands") != std::string::npos,
                std::string(label) + ": " + error.message);
            if (loaded) runtime.DestroyProgram(loaded);
        };
        SVMOperation bad = op;
        if (op.op == NOP_ROW_LOAD)
        {
            ++loads;
            bad.n2 = 6; reject(bad, "ordinary list as row list");
            bad = op; bad.n3 = 4; reject(bad, "float index");
            bad = op; bad.argFlag |= ROW_NUMBER_MASK; reject(bad, "missing field");
        }
        else if (op.op == NOP_ROW_STORE)
        {
            ++stores;
            bad.n1 = 5; reject(bad, "boolean stored in numeric field");
            bad = op; bad.argFlag |= 3; reject(bad, "numeric store to string field");
        }
        else if (op.op == NOP_ROW_UPDATE)
        {
            ++updates;
            bad.argFlag ^= ROW_UPDATE_FLOAT; reject(bad, "wrong arithmetic width");
        }
        else
        {
            ++bools;
            bad.argFlag &= ~ROW_BOOL_MASK; reject(bad, "boolean access to integer field");
        }
    }
    Check(loads == 1 && stores == 2 && updates == 2 && bools == 2, "one fused opcode per row access");
}

void WideRowUpdates(IRuntime& runtime, bool debug)
{
    std::string src = "struct Row{";
    for (int k = 0; k < 65; ++k)
        src += std::string(k == 63 ? "float f" : "int f") + std::to_string(k) + ";";
    src += "};export void Probe(list<Row> rows,int i,int n,float x){"
           "rows[i].f15+=n;rows[i].f16-=n;rows[i].f63+=x;rows[i].f64-=n;}";
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(src, checked), "wide row frontend");
    if (!checked.success) return;
    std::vector<uint8_t> bytes;
    Error error = runtime.CompileToBytecode(Description(checked, debug), bytes);
    Check(error.ok(), "wide row image: " + error.message);
    if (!error.ok()) return;
    ProgramHandle program = runtime.LoadProgram(bytes, &error);
    Check(bool(program), "load wide row image: " + error.message);
    if (program) runtime.DestroyProgram(program);
    SNeoVMHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    int fields[64] = {}, indexed = 0;
    for (std::size_t offset = 2 * sizeof(SVMOperation); offset < header._iCodeSize; offset += sizeof(SVMOperation))
    {
        SVMOperation op;
        std::memcpy(&op, bytes.data() + sizeof(header) + offset, sizeof(op));
        if (op.op == NOP_CLT_READ) ++indexed;
        if (IsRowOperation(op.op))
            fields[op.argFlag & RowFieldMask(op.op)] |= op.op == NOP_ROW_LOAD ? 1 : op.op == NOP_ROW_STORE ? 2 : 4;
    }
    Check(fields[15] == 4 && fields[16] == 3 && fields[63] == 3 && indexed == 1,
        "compact update, split updates and general field access");
}

void ScalarRowArguments(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "struct Row{int hp;float x;bool alive;};"
        "int Wide(int a,int b,int c,int d){return a+b+c+d;}"
        "int Mix(int hp,float x,bool alive){if(alive&&x==2.5)return hp;return -1;}"
        "export int Probe(){int i=0;int n=Wide(1,2,3,4);list<Row> rows=[Row(n,2.5,true)];"
        "return Mix(rows[i].hp,rows[i].x,rows[i].alive);}", checked), "row argument fixture");
    if (!checked.success) return;
    std::vector<uint8_t> bytes;
    Error error = runtime.CompileToBytecode(Description(checked, debug), bytes);
    Check(error.ok(), "row argument image: " + error.message);
    if (!error.ok()) return;
    ProgramHandle program = runtime.LoadProgram(bytes, &error);
    Check(bool(program), "valid row arguments: " + error.message);
    if (!program) return;
    InstanceHandle instance = runtime.CreateInstance(program);
    Check(bool(instance), "row argument instance");
    if (instance)
    {
        const Value result = Invoke(runtime, instance, "Probe");
        Check(result.status == RunStatus::Completed && result.integer == 10, "row arguments reach the callee");
        runtime.DestroyInstance(instance);
    }
    runtime.DestroyProgram(program);

    SNeoVMHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    // 세 필드를 차례로 인자 창에 읽어 MOV 없이 호출한다. 저장 이미지에서도 같은 슬롯 계약을 지켜야 한다.
    SVMOperation ops[4];
    for (std::size_t offset = 2 * sizeof(SVMOperation); offset + sizeof(ops) <= static_cast<std::size_t>(header._iCodeSize);
        offset += sizeof(SVMOperation))
    {
        std::memcpy(ops, bytes.data() + sizeof(header) + offset, sizeof(ops));
        if (ops[0].op != NOP_ROW_LOAD || ops[1].op != NOP_ROW_LOAD || ops[2].op != NOP_ROW_BOOL ||
            ops[3].op != NOP_CALL) continue;
        Check(ops[3].n23 > 0 && ops[3].n23 < header._iFunctionCount, "row call carries a function ID");
        SVMOperation badCall = ops[3];
        badCall.n23 = header._iFunctionCount;
        std::vector<uint8_t> invalidCall = bytes;
        std::memcpy(invalidCall.data() + sizeof(header) + offset + 3 * sizeof(badCall), &badCall, sizeof(badCall));
        ProgramHandle badTarget = runtime.LoadProgram(invalidCall, &error);
        Check(!badTarget && error.message.find("Invalid call target") != std::string::npos, "reject unknown direct target");
        if (badTarget) runtime.DestroyProgram(badTarget);
        const int first = ops[0].n1;
        Check(ops[1].n1 == first + 1 && ops[2].n1 == first + 2, "consecutive row argument slots");
        const auto reject = [&](int index, int slot, const char* label) {
            SVMOperation bad = ops[index];
            bad.n1 = static_cast<short>(slot);
            std::vector<uint8_t> invalid = bytes;
            std::memcpy(invalid.data() + sizeof(header) + offset + index * sizeof(bad), &bad, sizeof(bad));
            ProgramHandle loaded = runtime.LoadProgram(invalid, &error);
            Check(!loaded && error.message.find("Invalid scalar row operands") != std::string::npos,
                std::string(label) + ": " + error.message);
            if (loaded) runtime.DestroyProgram(loaded);
        };
        reject(0, first - 1, "row load into window return slot");
        reject(0, first + 1, "integer field into float argument");
        reject(2, first, "boolean field into integer argument");
        // Wide 덕분에 프레임에는 네 번째 인자 칸이 있지만 Mix에는 없다.
        reject(0, first + 3, "row argument beyond actual call arity");
        return;
    }
    Check(false, "three direct row loads followed by call without MOV");
}

void LeafMethodMetadata(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "export int Probe(list<int> a){a.append(4);a.append(2,0);"
        "a.sort(fn(int x,int y)->bool{return x<y;});return a.pop()+a.len();}", checked),
        "leaf method frontend");
    if (!checked.success) return;
    std::vector<uint8_t> bytes;
    const Error compiled = runtime.CompileToBytecode(Description(checked, debug), bytes);
    Check(compiled.ok(), "leaf method image: " + compiled.message);
    if (!compiled.ok()) return;
    std::string message;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()), &message);
    Check(program != nullptr, "leaf method load: " + message);
    if (!program) return;
    int append = 0, pop = 0, length = 0, sort = 0;
    for (const auto& op : program->code)
    {
        if (op.op != NOP_APICALL) continue;
        const std::string name = CNeoVM::ApiName(op.n2);
        const bool leaf = (op.argFlag & NEOS_OP_API_LEAF) != 0;
        if (name == "list.append" && leaf) ++append;
        if (name == "list.pop" && leaf) ++pop;
        if (name == "list.len" && leaf) ++length;
        if (name == "list.sort" && !leaf) ++sort;
    }
    Check(append == 2 && pop == 1 && length == 1 && sort == 1,
        "link both append forms, pop and len as leaf methods, keep sort reentrant");
    program->Release();
}

void IndexedFieldMetadata(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult valid;
    Check(NeoCore::CompileStaticSource("struct Health{int hp;};struct S{int hp;Health stats;Vector3 pos;list<int> cargo;};"
        "export void Update(list<S> rows,int i,int n){rows[i].hp+=n;}"
        "export void UpdateMap(map<string,S> rows,string key,int n){rows[key].hp+=n;}"
        "export void StoreMap(map<int,S> rows,int key,int n){rows[key].hp=n;}"
        "export void StoreStruct(list<S> rows,int i,Health s){rows[i].stats=s;}"
        "export void StoreVector(map<int,S> rows,int i,Vector3 p){rows[i].pos=p;}"
        "export void StoreList(map<string,S> rows,string k,list<int> cargo){rows[k].cargo=cargo;}", valid),
        "indexed field IR frontend");
    if (!valid.success) return;
    const auto& ir = valid.typedIR;
    const auto index = FindOp(ir, NeoCore::IROp::AddAssign);
    Check(index < ir.nodes.size() && FindOp(ir, NeoCore::IROp::LoadStorage) == ir.nodes.size(),
        "compound field update carries one target and no separate field read");
    if (index == ir.nodes.size()) return;
    std::vector<uint8_t> bytes;
    const Error compiled = runtime.CompileToBytecode(Description(valid, debug), bytes);
    Check(compiled.ok(), "indexed field update bytecode: " + compiled.message);
    if (!compiled.ok()) return;
    std::string message;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()), &message);
    Check(program != nullptr, "indexed field update image: " + message);
    if (!program) return;
    struct Access { const char* name; OperationCode lookup; int fieldReads; };
    const Access cases[] = { { "Update", NOP_ROW_UPDATE, 0 }, { "UpdateMap", NOP_MAP_STRING_READ, 1 },
        { "StoreMap", NOP_MAP_I64_READ, 0 }, { "StoreStruct", MakeOperation(NOP_CLT_READ, static_cast<unsigned>(AccessPath::SequenceOwned)), 0 },
        { "StoreVector", NOP_MAP_I64_READ, 0 }, { "StoreList", NOP_MAP_STRING_READ, 0 } };
    for (const auto& access : cases)
    {
        const int function = program->FindFunction(access.name);
        Check(function >= 0, access.name);
        if (function < 0) continue;
        int owners = 0, reads = 0, stores = 0;
        for (std::size_t pc = program->functions[function]._entryOp; pc < program->code.size(); ++pc)
        {
            const auto& op = program->code[pc];
            if (op.op == NOP_RETURN || op.op == NOP_RETURN_L) break;
            // 읽기와 저장이 한 명령에서 끝나는 경우 별도 조회가 추가되면 실패해야 한다.
            if (op.op == NOP_ROW_UPDATE && access.lookup == NOP_ROW_UPDATE)
            {
                Check((op.argFlag & ROW_NUMBER_MASK) == 0, "integer add updates field zero");
                ++owners; ++stores;
                continue;
            }
            if (op.Code() == access.lookup) ++owners;
            else if (op.Code() == OP_LIST_I64_LOAD || op.op == NOP_CLT_READ) ++reads;
            if (op.Code() == OP_LIST_I64_STORE || op.op == NOP_CLT_MOV) ++stores;
        }
        Check(owners == 1 && reads == access.fieldReads && stores == 1,
            std::string(access.name) + " looks up the row once and only reads the old field for a compound write");
    }
    program->Release();
    for (int change = 0; change < 4; ++change)
    {
        auto altered = valid;
        auto& node = altered.typedIR.nodes[index];
        if (change == 0) node.inputs.pop_back();
        else if (change == 1) node.inputs[1] = node.inputs[2];
        else if (change == 2) node.inputs[2] = node.inputs[1];
        else node.storage.fields[0] = 4;
        RejectIR(runtime, altered, debug, "invalid list field target " + std::to_string(change));
    }
}

void StorageStructure()
{
    NeoCore::StaticCompileResult checked;
    const char* source = "struct S{int x;};export int Probe(){int value=1;S object=S(2);int direct=3;"
        "direct=7;value+=4;int old=value++;++object.x;bool flag=false;flag=true;string text=\"before\";text=\"after\";"
        "return direct+old+value+object.x;}";
    Check(NeoCore::CompileStaticSource(source, checked), "storage metadata frontend: " + checked.errorMessage);
    if (!checked.success) return;
    bool variable = false, field = false, boolean = false, string = false, read = false;
    for (const auto& node : checked.typedIR.nodes)
    {
        if (node.op == NeoCore::IROp::Assign)
        {
            variable = variable || node.storage.kind == NeoCore::IRStorageKind::Variable;
            boolean = boolean || node.type == NeoCore::IRValueType::Bool;
            string = string || node.type == NeoCore::IRValueType::String;
        }
        if (node.op == NeoCore::IROp::PreIncrement)
            field = field || (node.storage.kind == NeoCore::IRStorageKind::Variable && node.storage.fields.size() == 1);
        if (node.op == NeoCore::IROp::LoadStorage)
            read = read || (node.storage.kind == NeoCore::IRStorageKind::Variable && !node.storage.fields.empty());
        if (node.storage.kind != NeoCore::IRStorageKind::Invalid)
        {
            Check(!node.storage.backendName.empty(), "storage node retains a resolved root binding");
            Check(node.legacySource.empty(), "storage node does not reparse its source expression");
            Check(node.typeId != NeoCore::InvalidType && node.source.line > 0,
                "storage node retains checked type and source position");
        }
    }
    Check(variable && field && read, "IR distinguishes direct storage and struct field paths");
    Check(boolean && string, "boolean and string assignments use storage IR");
}

void InvalidStorageMetadata(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult valid;
    Check(NeoCore::CompileStaticSource("export int Probe(){int value=2;value+=3;return value;}", valid),
        "malformed storage fixture frontend");
    if (!valid.success) return;
    const std::size_t write = FindOp(valid.typedIR, NeoCore::IROp::AddAssign);
    Check(write < valid.typedIR.nodes.size(), "malformed storage fixture contains typed compound assignment");
    if (write == valid.typedIR.nodes.size()) return;
    for (int change = 0; change < 5; ++change)
    {
        NeoCore::StaticCompileResult altered = valid;
        NeoCore::IRNode& node = altered.typedIR.nodes[write];
        if (change == 0) node.storage.kind = static_cast<NeoCore::IRStorageKind>(255);
        else if (change == 1) node.storage.backendName.clear();
        else if (change == 2) node.inputs.clear();
        else if (change == 3) node.storage.kind = NeoCore::IRStorageKind::Invalid;
        else
        {
            NeoCore::IRNode& input = altered.typedIR.nodes[node.inputs[0]];
            input.op = NeoCore::IROp::BoolLiteral;
            input.type = NeoCore::IRValueType::Bool;
            input.typeId = altered.types.Bool();
        }
        RejectIR(runtime, altered, debug, "bad storage metadata variant " + std::to_string(change));
    }
    NeoCore::StaticCompileResult invalidId = valid;
    invalidId.typedIR.nodes[write].storage.symbolId = valid.typedIR.storageSymbols.size() + 1;
    RejectIR(runtime, invalidId, debug, "invalid storage declaration ID on write");
    for (const char* name : {"$other", "$neocore_bad/name"})
    {
        NeoCore::StaticCompileResult altered = valid;
        altered.typedIR.nodes[write].storage.backendName = name;
        RejectIR(runtime, altered, debug, std::string("invalid private storage name ") + name);
    }
}

void EvaluationOrder(IRuntime& runtime, bool debug)
{
    struct Case { const char* source; std::int64_t expected; const char* label; };
    const Case cases[] = {
        {"export int Probe(){int x=1;return x+((x=4)+2);}", 7,
            "outer symbol snapshot sees hidden assignment in IR"},
        {"export int Probe(){int x=1;return (x+2)+((x=9)+3);}", 15,
            "nested completed left expression precedes assignment"},
        {"export int Probe(){int x=1;return x+int(float(x=5)+0.5);}", 6,
            "conversion IR retains nested assignment effects"},
        {"int Pair(int a,int b){return a*10+b;}export int Probe(){int x=3;return Pair(x,(x=7)+2);}", 39,
            "argument snapshot sees assignment hidden behind IR root"},
        {"int x=1;int Replace(){x=8;return 2;}export int Probe(){return x+(Replace()*3);}", 7,
            "global snapshot precedes nested call"},
        {"int x=3;int Bump(){x=8;return 2;}export int Probe(){return x+(Bump()*4);}", 11,
            "global value snapshot precedes nested mutation"},
        {"export int Probe(){int x=2;int total=x+3;{float x=1.5;total+=int(x*4.0);}return total+x;}", 13,
            "shadowed symbols keep distinct numeric types and storage"},
        {"int x=2;int Global(){return x+1;}export int Probe(){int x=4;fn()->int f=fn()->int{return x+1;};"
         "{int x=8;x+=Global();}return 100*Global()+10*f()+x;}", 354,
            "global slots, closure captures and shadowed local slots remain distinct"},
        {"export int Probe(){int x=1;int y=2;return (x+=3)+(y*=4);}", 12,
            "compound assignments execute once in left to right order"},
        {"int trace=0;int A(){trace=trace*10+1;return 3;}int B(){trace=trace*10+2;return 2;}"
            "export int Probe(){if(A()>B())trace=trace*10+3;return trace;}", 123,
            "reversed comparison retains source evaluation order"},
        {"int count=0;int Tick(){count+=1;return count;}export int Probe(){"
            "bool a=false&&(Tick()+1>0);bool b=true||(Tick()*2>0);return count;}", 0,
            "short circuit skips numeric IR roots"},
        {"export int Probe(){int i=0;int sum=0;while(i+1<6){i+=1;if(i==2)continue;sum+=i;}return sum;}", 13,
            "IR condition reevaluates on loop backedges"}
    };
    for (const auto& item : cases)
        for (bool image : {false, true})
        {
            const Value direct = Run(runtime, item.source, debug, image, std::string(item.label) + " IR");
            Check(direct.status == RunStatus::Completed && direct.type == ValueType::Int && direct.integer == item.expected,
                std::string(item.label) + " expected value");
        }
}

void ErrorOrder(IRuntime& runtime, bool debug)
{
    const char* sources[] = {
        "int calls=0;\nint F(){calls+=1;return 2;}\nexport int Probe(){\nreturn (1/0)+F();\n}\nexport int State(){return calls;}",
        "int calls=0;\nint F(){calls+=1;return 2;}\nexport int Probe(){int zero=0;\nreturn (1/zero)+F();\n}\nexport int State(){return calls;}",
        "int calls=0;\nint F(){calls+=1;return 2;}\nexport int Probe(){int zero=0;\nreturn 7 +\n((8/zero)+F());\n}\nexport int State(){return calls;}",
        "int calls=0;\nint F(){calls+=1;return 2;}\nexport int Probe(){\nreturn F()+(1/0);\n}\nexport int State(){return calls;}"
    };
    for (int index = 0; index < 4; ++index)
        for (bool image : {false, true})
        {
            const std::string label = "early IR error " + std::to_string(index);
            NeoCore::StaticCompileResult checked;
            Check(NeoCore::CompileStaticSource(sources[index], checked), label + " frontend");
            if (!checked.success) continue;
            ProgramHandle program = Compile(runtime, checked, debug, image, label);
            if (!program) continue;
            InstanceHandle instance = runtime.CreateInstance(program);
            Check(bool(instance), label + " instance");
            if (instance)
            {
                const Value result = Invoke(runtime, instance, "Probe");
                Check(result.status == RunStatus::Failed && result.error.message.find("integer division by zero") == 0,
                    label + " reports division failure");
                const Value state = Invoke(runtime, instance, "State");
                Check(state.status == RunStatus::Completed && state.type == ValueType::Int && state.integer == (index == 3 ? 1 : 0),
                    label + " preserves effects completed before the failure and permits recovery");
                if (debug)
                {
                    Check(result.error.line == static_cast<uint32_t>(index == 2 ? 5 : 4),
                        label + " reports the failing inner operator source line: " + result.error.message);
                    Check(result.error.message.find("Probe") != std::string::npos,
                        label + " reports the source function frame");
                    if (!image) Check(result.error.sourceName == "ir-regression.nc", label + " retains source filename");
                }
                runtime.DestroyInstance(instance);
            }
            runtime.DestroyProgram(program);
        }
}

// 같은 저장소를 여러 식이 바꾸더라도 각 식의 결과와 우변 평가 순서는 보존한다.
void ScalarWrites(IRuntime& runtime, bool debug)
{
    struct IntCase { const char* source; std::int64_t expected; const char* label; };
    const IntCase integers[] = {
        {"export int Probe(){int x=9;int total=(x+=3);total+=(x-=2);total+=(x*=4);"
            "total+=(x/=5);total+=(x%=3);return total*10+x;}", 722, "integer compound arithmetic"},
        {"export int Probe(){int x=13;int total=(x&=11);total+=(x|=16);total+=(x^=3);"
            "total+=(x<<=2);total+=(x>>=3);return total+x;}", 190, "integer compound bit operations"},
        {"int Rewrite(int x){return (x=7)+(x+=2);}export int Probe(){int x=3;return Rewrite(x)*10+x;}",
            163, "value parameter updates remain local to the callee"},
        {"export int Probe(){int x=1;int y=9;int a=(x=y);y=2;x+=3;return x*100+y*10+a;}",
            1229, "assignment result is independent of later source and target writes"},
        {"int g=1;int Replace(){g=10;return 3;}export int Probe(){int result=(g+=Replace());return result*100+g;}",
            1313, "compound target is read after RHS changes the global"},
        {"export int Probe(){int a=1;int b=2;int c=3;int result=(a=b=c=7);return result*1000+a*100+b*10+c;}",
            7777, "chained assignments return the stored value"},
        {"export int Probe(){int x=1;int result=(x=2)+(x=3)+(x=4);return result*10+x;}",
            94, "assignment results survive later writes to the same variable"},
        {"export int Probe(){int x=3;int result=x++ + ++x + x-- + --x;return result*10+x;}",
            163, "prefix and postfix results snapshot their respective values"},
        {"int Pair(int a,int b){return a*10+b;}export int Probe(){int x=3;int result=Pair(x++,++x);return result*10+x;}",
            355, "increment results in call arguments preserve left to right order"},
        {"int Mutate(int x){return x++ + ++x;}export int Probe(){int x=3;int result=Mutate(x);return result*10+x;}",
            83, "parameter increments preserve expression results and caller value"},
        {"struct S{int x;};S g=S(2);int Replace(){g=S(7);return 3;}"
            "export int Probe(){int result=(g.x+=Replace());return result*100+g.x;}",
            1010, "field target is resolved after whole struct replacement"},
        {"struct I{int x;};struct O{I inner;};O g=O(I(2));int Replace(){g=O(I(7));return 3;}"
            "export int Probe(){int old=g.inner.x++;int result=(g.inner.x+=Replace());return old*1000+result*10+g.inner.x;}",
            2110, "nested field target and postfix value survive replacement"},
        {"export int Probe(){int x=9;bool a=false&&((x/=0)>0);bool b=true||((x<<=64)>0);return x;}",
            9, "short circuit skips failing writes"},
        {"export int Probe(){bool a=false;bool b=true;bool value=(a=b);b=false;"
            "if(value&&a&&!b)return 1;return 0;}", 1, "boolean assignment result"},
        {"export int Probe(){string a=\"a\";string b=\"b\";string value=(a=b);b=\"c\";a=\"d\";"
            "if(value==\"b\"&&a==\"d\"&&b==\"c\")return 1;return 0;}", 1, "string assignment retains its result ownership"},
        {"int Pair(string a,string b){if(a==\"first\"&&b==\"second\")return 1;return 0;}"
            "export int Probe(){string text=\"old\";return Pair(text=\"first\",text=\"second\");}",
            1, "string assignment argument snapshots"},
        {"export int Probe(){int x=9223372036854775807;int a=x++;int b=--x;"
            "if(a==9223372036854775807&&b==a&&x==a)return 1;return 0;}",
            1, "integer increments preserve wrapping behavior"},
        {"export int Probe(){Vector3 value=Vector3(16777216.0,0.0,0.0);value.x+=-16777215.5;if(value.x==0.5)return 1;return 0;}",
            1, "local vector component compound computes in binary64 before float32 storage"},
        // 중간 호출이 창을 재사용하고 행을 바꾼다. 앞 인자는 옛 값, 뒤 인자는 새 값이어야 한다.
        {"struct Row{int n;};list<Row> rows=[Row(2)];int Swap(int x){rows[0]=Row(9);return x;}"
            "int Join(int a,int b,int c){return a*100+b*10+c;}export int Probe(){int i=0;"
            "return Join(rows[i].n,Swap(4),rows[i].n);}", 249, "row arguments around a nested call"},
        {"struct Row{int n;bool ok;};int Read(string s,int n,bool ok){if(ok)return s.len()+n;return 0;}"
            "export int Probe(){list<Row> rows=[Row(8,true)];int i=0;fn(string,int,bool)->int f=Read;"
            "return Read(\"abc\",rows[i].n,rows[i].ok)+f(\"de\",rows[i].n,rows[i].ok);}",
            21, "row arguments in prepared direct and indirect calls"},
        // 앞 삼항식의 분기 점프가 뒤쪽 행 인자의 내장 호출 계획을 지우면 안 된다.
        {"import math;struct R{float x;};int Test(bool b){list<R> rows=[R(3.0)];int i=0;"
            "return int(math.Min(b?1.0:2.0,rows[i].x));}export int Probe(){return Test(true)*10+Test(false);}",
            12, "row argument after branching native argument"},
        {"struct R{int n;};int Test(bool b){list<R> rows=[R(2)];int i=0;string s=\"abcd\";"
            "return s.sub(b?0:1,rows[i].n)==\"bc\"?1:0;}export int Probe(){return Test(true)*10+Test(false);}",
            1, "row argument after branching method argument"},
        {"struct Stats{int hp;};struct Ship{Stats stats;float fuel;};export int Probe(){"
            "list<Ship> ships=[Ship(Stats(10),1.5)];Ship copy=ships[0];"
            "int a=ships[0].stats.hp++;int b=++ships[0].stats.hp;int c=(ships[0].stats.hp+=3);"
            "ships[0].fuel*=2;return a+b+c+ships[0].stats.hp+copy.stats.hp+int(ships[0].fuel);}",
            65, "indexed nested field prefix, postfix, compound and struct copy"},
        {"struct S{int hp;};list<S> old=[S(1)];list<S> rows=old;int trace=0;"
            "int Rhs(){trace=trace*10+1;return 8;}list<S> Owner(){trace=trace*10+2;return rows;}"
            "int Index(){trace=trace*10+3;rows=[S(9)];return 0;}"
            "export int Probe(){Owner()[Index()].hp+=Rhs();return trace*100+old[0].hp*10+rows[0].hp;}",
            12399, "indexed field captures receiver before index and after RHS"},
        {"struct Stats{int hp;};struct Ship{Stats stats;};export int Probe(){"
            "map<string,Ship> ships={\"a\":Ship(Stats(8))};Ship copy=ships[\"a\"];map<string,Ship> alias=ships;"
            "int a=ships[\"a\"].stats.hp++;int b=--ships[\"a\"].stats.hp;int c=(ships[\"a\"].stats.hp+=4);"
            "int d=ships[\"a\"].stats.hp--;int e=++ships[\"a\"].stats.hp;"
            "return a+b+c+d+e+alias[\"a\"].stats.hp+copy.stats.hp;}",
            72, "string map row updates nested field in place while a struct copy stays independent"},
        {"struct S{float f;};export int Probe(){map<int,S> m={-3:S(1.5)};float a=(m[-3].f+=2);"
            "float b=m[-3].f--;return int((a+b+m[-3].f)*10);}",
            95, "integer map key and floating field retain compound and postfix results"},
        {"struct S{int hp;};map<int,S> rows={2:S(1)};map<int,S> old=rows;int trace=0;"
            "int Rhs(){trace=trace*10+1;rows[2]=S(10);return 3;}map<int,S> Owner(){trace=trace*10+2;return rows;}"
            "int Key(){trace=trace*10+3;rows={2:S(50)};return 2;}"
            "export int Probe(){Owner()[Key()].hp+=Rhs();return trace*10000+old[2].hp*100+rows[2].hp;}",
            1231350, "map compound evaluates RHS, receiver and key once in order"},
        {"struct S{int hp;};list<S> rows=[S(2),S(7)];int seq=0;int Next(){return seq++;}"
            "export int Probe(){rows[Next()].hp=rows[Next()].hp+3;return seq*100+rows[0].hp*10+rows[1].hp;}",
            225, "list field assignment evaluates the RHS index before the target index"},
        {"struct S{int hp;};map<int,S> rows={0:S(2),1:S(7)};int seq=0;int Next(){return seq++;}"
            "export int Probe(){rows[Next()].hp=rows[Next()].hp+3;return seq*100+rows[0].hp*10+rows[1].hp;}",
            225, "map field assignment evaluates both source keys in order"},
        {"struct S{int hp;};list<S> rows=[S(7)];map<string,S> ships={\"a\":S(9)};"
            "int Swap(){rows[0]=S(50);ships[\"a\"]=S(60);return 1;}"
            "export int Probe(){int r=(rows[0].hp=Swap());int l=rows[0].hp;"
            "ships[\"a\"].hp=Swap();return r*100+l*10+ships[\"a\"].hp;}",
            111, "plain field stores target the replacement rows after the RHS"},
        {"struct S{string label;bool active;};string value=\"first\";string Key(){value=\"next\";return \"a\";}"
            "export int Probe(){map<string,S> rows={\"a\":S(null,false)};string result=(rows[Key()].label=value);"
            "bool enabled=(rows[\"a\"].active=true);if(enabled&&rows[\"a\"].active&&rows[\"a\"].label==\"first\""
            "&&result==\"first\"&&value==\"next\")return 1;return 0;}",
            1, "plain scalar field assignment retains the RHS and the stored expression result"},
        {"struct H{fn()->int f;int tag;};int One(){return 1;}list<H> hs=[H(One,0)];"
            "fn()->int Swap(int n){hs[0]=H(One,50);return fn()->int{return n;};}"
            "export int Probe(){fn()->int f=(hs[0].f=Swap(9));return hs[0].f()*100+hs[0].tag+f();}",
            959, "list callable field stores the returned closure in the replacement row"},
        {"struct H{fn()->int f;};int One(){return 1;}int Nine(){return 9;}map<int,H> hs={};fn()->int next=Nine;"
            "int Key(){hs[1]=H(null);next=One;return 1;}"
            "export int Probe(){hs[Key()].f=next;int saved=hs[1].f();hs[1].f=One;"
            "int named=hs[1].f();hs[1].f=null;if(hs[1].f!=null)return -1;return saved*10+named;}",
            91, "map callable field snapshots the RHS before key evaluation and accepts named functions and null"},
        {"struct H{fn()->int f;int tag;};struct State{H row;};int One(){return 1;}int Nine(){return 9;}"
            "State s=State(H(One,0));fn()->int Swap(){s=State(H(One,50));return Nine;}"
            "export int Probe(){s.row.f=Swap();return s.row.f()*100+s.row.tag;}",
            950, "nested callable field resolves its struct after the RHS replaces it"},
        {"import coroutine;struct Row{coroutine<fn()->void> job;int tag;};list<Row> rows=[Row(null,0)];"
            "int progress=0;void Work(){progress++;yield;progress+=2;}"
            "coroutine<fn()->void> Swap(){rows[0]=Row(null,50);return coroutine.create(Work);}"
            "export int Probe(){coroutine<fn()->void> saved=(rows[0].job=Swap());if(rows[0].job==null)return -1;"
            "coroutine.resume(saved);coroutine.resume(rows[0].job);return progress*100+rows[0].tag;}",
            350, "list field and assignment result share the coroutine stored in the replacement row"},
        {"import system;struct Row{TimeSpan span;int tag;};map<int,Row> rows={};int order=0;"
            "TimeSpan Swap(){order=order*10+1;rows[1]=Row(null,50);return system.time_span_ms(7);}"
            "map<int,Row> Owner(){order=order*10+2;return rows;}int Key(){order=order*10+3;return 1;}"
            "export int Probe(){Owner()[Key()].span=Swap();if(order!=123)return -1;"
            "return rows[1].span.total_milliseconds()*100+rows[1].tag;}",
            750, "builtin object field evaluates RHS before receiver and key once each"},
        {"struct Data{Vector3 pos;list<int> items;};struct Row{Data data;int tag;};struct State{Row row;};"
            "State s;Data source=Data(Vector3(1,2,3),[4]);"
            "Data Swap(){s=State(Row(Data(Vector3(),[0]),50));return source;}"
            "Vector3 SwapPos(){s.row=Row(Data(Vector3(),[0]),60);return source.pos;}"
            "list<int> SwapItems(){s=State(Row(Data(Vector3(),[0]),70));return source.items;}"
            "export int Probe(){Data copy=(s.row.data=Swap());copy.pos.z=9;copy.items[0]=6;"
            "if(s.row.tag!=50||s.row.data.pos.z!=3||s.row.data.items[0]!=6||source.items[0]!=6)return -1;"
            "s.row.data.pos=SwapPos();source.pos.z=8;if(s.row.tag!=60||s.row.data.pos.z!=3)return -2;"
            "s.row.data.items=SwapItems();source.items[0]=7;return 10*s.row.tag+s.row.data.items[0];}",
            707, "nested struct, vector and collection stores resolve the replacement and retain copy semantics"},
        {"struct Health{int hp;};struct State{Health health;list<int> cargo;};struct Ship{State state;};"
            "State source=State(Health(5),[1]);list<Ship> rows=[Ship(State(Health(2),[0]))];int calls=0;"
            "int Key(){calls++;rows[0]=Ship(State(Health(50),[0]));source.health.hp=70;source.cargo[0]=3;return 0;}"
            "export int Probe(){State result=(rows[Key()].state=source);result.health.hp=8;result.cargo[0]=9;"
            "if(calls!=1||source.health.hp!=70||source.cargo[0]!=9||rows[0].state.cargo[0]!=9)return -1;"
            "return rows[0].state.health.hp*10+result.health.hp;}",
            58, "list field snapshots nested struct values before the key and shares their collections"},
        {"struct Ship{Vector3 pos;};Vector3 source=Vector3(1,2,3);map<string,Ship> rows={};int trace=0;"
            "Vector3 Rhs(){trace=trace*10+1;return source;}"
            "map<string,Ship> Owner(){trace=trace*10+2;return rows;}"
            "string Key(){trace=trace*10+3;rows[\"a\"]=Ship(Vector3(0,0,50));source.z=7;return \"a\";}"
            "export int Probe(){Vector3 result=(Owner()[Key()].pos=Rhs());result.z=90;"
            "if(trace!=123||source.z!=7||result.z!=90)return -1;return int(rows[\"a\"].pos.z);}",
            3, "map vector field evaluates RHS then receiver then key and preserves independent vectors"},
        {"struct Ship{list<int> cargo;};list<int> shared=[2];map<int,Ship> ships={};"
            "list<int> Seed(){ships[1]=Ship([50]);return shared;}"
            "export int Probe(){list<int> result=(ships[1].cargo=Seed());result[0]=7;if(ships[1].cargo[0]!=7)return -1;"
            "ships[1].cargo[0]=8;list<int> empty=(ships[1].cargo=null);"
            "if(empty!=null||ships[1].cargo!=null||result[0]!=8)return -2;return shared[0];}",
            8, "collection assignment can create the target row on the RHS and shares its stored result"},
        {"import system;struct Bag{map<int,int> counts;set<int> ids;array<int> slots;array32<float> weights;};struct Row{Bag bag;};"
            "map<int,int> original={0:5};map<int,int> counts=original;list<Row> rows=[Row(Bag(null,null,null,null))];"
            "int Key(){counts={0:99};return 0;}"
            "export int Probe(){set<int> ids=set<int>();array<int> slots=array<int>(1,0);array32<float> w=array32<float>(1,0.0);"
            "rows[Key()].bag.counts=counts;rows[0].bag.ids=ids;rows[0].bag.slots=slots;rows[0].bag.weights=w;"
            "original[0]=6;ids.add(1);slots[0]=7;w[0]=8.0;"
            "if(!rows[0].bag.ids.contains(1)||counts[0]!=99)return -1;"
            "return rows[0].bag.counts[0]+rows[0].bag.slots[0]+int(rows[0].bag.weights[0]);}",
            21, "nested collection fields retain the RHS reference across rebinding and share mutations"},
        {"struct S{Vector3 value;};export int Probe(){S object=S(Vector3(16777216.0,0.0,0.0));object.value.x+=-16777215.5;if(object.value.x==0.5)return 1;return 0;}",
            1, "struct vector component compound computes in binary64 before float32 storage"},
        {"export int Probe(){array<Vector3> values=array<Vector3>(1,Vector3(16777216.0,0.0,0.0));values[0].x+=-16777215.5;if(values[0].x==0.5)return 1;return 0;}",
            1, "array vector component compound computes in binary64 before float32 storage"}
    };
    for (const auto& item : integers)
        for (bool image : {false, true})
        {
            const Value direct = Run(runtime, item.source, debug, image, std::string(item.label) + " IR");
            Check(direct.status == RunStatus::Completed && direct.type == ValueType::Int && direct.integer == item.expected,
                std::string(item.label) + " expected value");
        }

    struct FloatCase { const char* source; double expected; const char* label; };
    const FloatCase floats[] = {
        {"export float Probe(){float x=2;float total=(x=7);total+=(x+=0.5);total+=(x-=2);"
            "total+=(x*=3);total+=(x/=2);return total+x;}", 53.0, "floating compound arithmetic widens integer RHS"},
        {"export float Probe(){float x=1.5;float result=x++ + ++x + x-- + --x;return result*10+x;}",
            101.5, "floating prefix and postfix values"},
        {"export float Probe(){float x=0;int source=9007199254740993;return (x=source);}",
            9007199254740992.0, "assignment returns the converted binary64 value"},
        {"struct S{float x;};export float Probe(){S value=S(0);int source=9007199254740993;return (value.x=source);}",
            9007199254740992.0, "field assignment returns the converted binary64 value"},
        {"export float Probe(){float x=1;return (x=-0.0);}",
            -0.0, "assignment retains the sign of zero"}
    };
    for (const auto& item : floats)
        for (bool image : {false, true})
        {
            const Value direct = Run(runtime, item.source, debug, image, std::string(item.label) + " IR");
            Check(direct.status == RunStatus::Completed && direct.type == ValueType::Float &&
                std::memcmp(&direct.number, &item.expected, sizeof(double)) == 0, std::string(item.label) + " expected value");
        }
}

// 쓰기 자체가 실패해도 완료된 우변 효과는 남고, 계산 전 대상 값은 덮어쓰지 않는다.
void ScalarWriteErrors(IRuntime& runtime, bool debug)
{
    struct Case { const char* source; const char* error; std::int64_t expected; };
    const Case cases[] = {
        {"import coroutine;struct Row{coroutine<fn()->void> job;};map<int,Row> rows={1:Row(null)};int calls=0;\n"
            "coroutine<fn()->void> Drop(){calls++;rows.clear();return null;}\nexport int Probe(){\nrows[1].job=Drop();return 0;}\n"
            "export int State(){return calls*10+rows.len();}", "map key not found: 1", 10},
        {"int target=9;int calls=0;\nint RHS(){calls+=1;return 0;}\nexport int Probe(){\nreturn target/=RHS();\n}"
            "\nexport int State(){return target*10+calls;}", "integer division by zero", 91},
        {"int target=9;int calls=0;\nint RHS(){calls+=1;target=7;return 0;}\nexport int Probe(){\nreturn target%=RHS();\n}"
            "\nexport int State(){return target*10+calls;}", "integer division by zero", 71},
        {"int target=-9223372036854775808;int calls=0;\nint RHS(){calls+=1;return -1;}\nexport int Probe(){\nreturn target/=RHS();\n}"
            "\nexport int State(){if(target==-9223372036854775808)return 10+calls;return -1;}", "integer division overflow", 11},
        {"struct S{int x;};S target=S(9);int calls=0;\nint RHS(){calls+=1;return 64;}\nexport int Probe(){\nreturn target.x<<=RHS();\n}"
            "\nexport int State(){return target.x*10+calls;}", "shift count must be between 0 and 63", 91}
    };
    for (std::size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); ++index)
            for (bool image : {false, true})
            {
                const std::string label = "scalar write failure " + std::to_string(index) + " IR";
                NeoCore::StaticCompileResult checked;
                Check(NeoCore::CompileStaticSource(cases[index].source, checked), label + " frontend");
                if (!checked.success) continue;
                ProgramHandle program = Compile(runtime, checked, debug, image, label);
                if (!program) continue;
                InstanceHandle instance = runtime.CreateInstance(program);
                Check(bool(instance), label + " instance");
                if (instance)
                {
                    const Value value = Invoke(runtime, instance, "Probe");
                    Check(value.status == RunStatus::Failed && value.error.message.find(cases[index].error) == 0,
                        label + " expected runtime error: " + value.error.message);
                    const Value state = Invoke(runtime, instance, "State");
                    Check(state.status == RunStatus::Completed && state.type == ValueType::Int && state.integer == cases[index].expected,
                        label + " retains completed RHS effects and allows the next call");
                    if (debug)
                    {
                        Check(value.error.line == 4, label + " reports source write line: " + value.error.message);
                        Check(value.error.message.find("Probe") != std::string::npos, label + " retains the caller frame");
                        if (!image) Check(value.error.sourceName == "ir-regression.nc", label + " retains source filename");
                    }
                    runtime.DestroyInstance(instance);
                }
                runtime.DestroyProgram(program);
            }
}

// 문장 위치의 대입·증감은 결과를 버리므로 임시 슬롯 없이 변수에 바로 저장한다.
// 결과를 소비하는 대입, 실패하는 쓰기, 구조체 필드 경로는 기존 규칙을 그대로 지켜야 한다.
void DiscardedWrites(IRuntime& runtime, bool debug)
{
    struct IntCase { const char* source; std::int64_t expected; const char* label; };
    const IntCase cases[] = {
        {"export int Probe(){int sum=0;int bias=1;for(int i in 0,10){sum+=i+bias;}return sum;}",
            55, "discarded compound assignment accumulates"},
        {"export int Probe(){int sum=0;for(int i in 0,10){sum=sum+i;}return sum;}",
            45, "discarded assignment reading its own target"},
        {"export int Probe(){int t=0;int u=5;t=u;u=9;return t*10+u;}",
            59, "discarded copy from a variable does not alias it"},
        {"export int Probe(){int v=6;v=v*2;v+=v;v-=4;v*=2;v/=5;v%=5;return v;}",
            3, "discarded compound chain"},
        {"export int Probe(){int c=0;c++;++c;c--;c++;return c;}",
            2, "discarded increments"},
        {"int a=0;int b=0;export int Probe(){int i=3;a=(b=i+1);return a*10+b;}",
            44, "nested assignment stores both targets"},
        {"int x=0;export int Probe(){int r=(x=1)+(x=2);return r*10+x;}",
            32, "assignment results inside an expression are preserved"},
        {"export int Probe(){int x=1;int y=9;int a=(x=y);y=2;x+=3;return x*100+y*10+a;}",
            1229, "consumed assignment result still independent of later writes"},
        {"int g=0;export int Probe(){int local=4;g=local;local=1;g+=local;return g*10+local;}",
            51, "discarded writes to a global"},
        {"struct S{int x;};export int Probe(){S s=S(1);s.x+=5;s.x=s.x*2;return s.x;}",
            12, "discarded struct field writes keep the field path"},
        {"export int Probe(){float f=1.5;f*=2.0;f+=f;f-=1;int c=0;c++;return int(f)*10+c;}",
            51, "discarded float compound assignment"},
        {"export int Probe(){int x=9;x=x;x+=0;return x;}",
            9, "self assignment"},
        {"int Inc(int v){return v+1;}export int Probe(){int x=1;x=Inc(x);x+=Inc(x);return x;}",
            5, "discarded assignment from call results"}
    };
    for (const auto& item : cases)
        for (bool image : {false, true})
        {
            const Value direct = Run(runtime, item.source, debug, image, std::string(item.label) + " IR");
            Check(direct.status == RunStatus::Completed && direct.type == ValueType::Int && direct.integer == item.expected,
                std::string(item.label) + " expected value");
        }

    // 실패한 쓰기는 변수를 덮어쓰지 않는다. 임시 슬롯이 없으므로 핸들러가 저장 전에 검사해야 한다.
    struct ErrorCase { const char* source; const char* error; std::int64_t expected; };
    const ErrorCase errors[] = {
        {"int target=9;export int Probe(){\nint z=0;\ntarget/=z;\nreturn 0;}\nexport int State(){return target;}",
            "integer division by zero", 9},
        {"int target=9;export int Probe(){\nint z=0;\ntarget%=z;\nreturn 0;}\nexport int State(){return target;}",
            "integer division by zero", 9},
        {"int target=9;export int Probe(){\nint n=64;\ntarget<<=n;\nreturn 0;}\nexport int State(){return target;}",
            "shift count must be between 0 and 63", 9},
        {"int target=-9223372036854775808;export int Probe(){\nint m=-1;\ntarget/=m;\nreturn 0;}"
            "\nexport int State(){if(target==-9223372036854775808)return 1;return 0;}", "integer division overflow", 1},
        {"int target=9;int Zero(){return 0;}export int Probe(){\nint z=0;\ntarget=target/Zero();\nreturn 0;}\nexport int State(){return target;}",
            "integer division by zero", 9}
    };
    for (std::size_t index = 0; index < sizeof(errors) / sizeof(errors[0]); ++index)
        for (bool image : {false, true})
        {
            const std::string label = "discarded write failure " + std::to_string(index) + " IR";
            NeoCore::StaticCompileResult checked;
            Check(NeoCore::CompileStaticSource(errors[index].source, checked), label + " frontend");
            if (!checked.success) continue;
            ProgramHandle program = Compile(runtime, checked, debug, image, label);
            if (!program) continue;
            InstanceHandle instance = runtime.CreateInstance(program);
            Check(bool(instance), label + " instance");
            if (instance)
            {
                const Value value = Invoke(runtime, instance, "Probe");
                Check(value.status == RunStatus::Failed && value.error.message.find(errors[index].error) == 0,
                    label + " expected runtime error: " + value.error.message);
                const Value state = Invoke(runtime, instance, "State");
                Check(state.status == RunStatus::Completed && state.type == ValueType::Int && state.integer == errors[index].expected,
                    label + " leaves the target unchanged");
                if (debug) Check(value.error.line == 3, label + " reports source write line: " + value.error.message);
                runtime.DestroyInstance(instance);
            }
            runtime.DestroyProgram(program);
        }
}

// 결과 폐기 표시는 문장 루트의 대입·증감에만 붙고, 식 안의 대입에는 붙지 않는다.
void DiscardStructure()
{
    const char* source = "int a=0;int b=0;export int Probe(){int i=1;a=(b=i+1);i+=2;i++;int r=(a=3)+i;return r;}";
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), "discard metadata frontend: " + checked.errorMessage);
    if (!checked.success) return;
    int discarded = 0, consumed = 0;
    for (const auto& node : checked.typedIR.nodes)
    {
        const bool mutation = node.op >= NeoCore::IROp::Assign && node.op <= NeoCore::IROp::PostDecrement;
        if (!mutation) { Check(!node.discardResult, "non-mutation nodes carry no discard metadata"); continue; }
        if (node.discardResult) ++discarded; else ++consumed;
    }
    Check(discarded == 3, "statement-level assignment and increments are marked discarded: " + std::to_string(discarded));
    Check(consumed == 2, "nested and expression assignments keep their results: " + std::to_string(consumed));
}

// 명령 삭제만이 아니라 실제 프레임의 임시 슬롯도 줄어드는지 확인한다.
void DirectDestinationStructure(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "int Twice(int value){return value+value;}"
        "export int Arithmetic(int value){int sum=1;sum+=value+2;return sum;}"
        "export int Postfix(int value){value++;return value;}"
        "export int Negate(int value){value=-value;return value;}"
        "export int Convert(float value){int result=0;result=int(value);return result;}"
        "export int Call(int value){value=Twice(value);return value;}"
        "export void Store(list<int> target,int index,int value){target[index]=value;}",checked),
        "direct destination shape frontend: "+checked.errorMessage);
    if(!checked.success) return;
    std::vector<uint8_t> bytes;
    const Error compiled=runtime.CompileToBytecode(Description(checked,debug),bytes);
    Check(compiled.ok(),"direct destination shape image: "+compiled.message);
    if(!compiled.ok()) return;
    std::string message;
    CNeoVMProgram* program=CNeoVMProgram::Create(bytes.data(),static_cast<int>(bytes.size()),&message);
    Check(program!=nullptr,"direct destination shape load: "+message);
    if(!program) return;
    const struct Case { const char* name; int temps; } cases[]={
        {"Arithmetic",1},{"Postfix",0},{"Negate",0},{"Convert",0},{"Call",debug?1:0},{"Store",0}
    };
    for(const auto& test:cases)
    {
        const int function=program->FindFunction(test.name);
        Check(function>=0,"direct destination function exists");
        if(function<0) continue;
        const SFunctionTable& frame=program->functions[function];
        Check(frame._localTempMax==test.temps,std::string(test.name)+" only allocates live temporaries: "+std::to_string(frame._localTempMax));
        for(int offset=frame._entryOp;offset<frame._endOp;++offset)
        {
            const auto& operation=program->code[offset];
            if(std::strcmp(test.name,"Call")==0 && (operation.op==NOP_CALL || operation.op==NOP_CALL_L))
                Check(debug?operation.n1!=1:operation.n1==1,"script return uses the argument destination only outside debug mode");
            if(std::strcmp(test.name,"Store")==0)
                Check(operation.op!=NOP_MOV || IsImmediateMove(operation),"pure list store has no snapshot MOV");
        }
    }
    program->Release();
}

void CaptureWriteLayout(IRuntime& runtime, bool debug)
{
    struct Case { const char* writes; std::vector<u16> syncOrder; std::size_t plainCount; };
    const Case cases[] = {
        {"", {}, 0},
        {"b+=1;", {1}, 1},
        {"a=\"x\";c=\"y\";", {0, 2}, 0},
        {"a=\"x\";b+=1;c=\"y\";d+=1;", {1, 3, 0, 2}, 2}
    };
    for (const Case& test : cases)
    {
        const std::string source = std::string("export int Probe(){string a=\"A\";int b=5;string c=\"C\";int d=8;") +
            "fn()->int f=fn()->int{int sum=a.len()+b+c.len()+d;" + test.writes + "return sum;};return f();}";
        NeoCore::StaticCompileResult checked;
        Check(NeoCore::CompileStaticSource(source,checked), "capture write layout frontend: " + checked.errorMessage);
        if (!checked.success) continue;
        std::vector<uint8_t> bytes;
        const Error compiled = runtime.CompileToBytecode(Description(checked, debug), bytes);
        Check(compiled.ok(), "capture write layout image: " + compiled.message);
        if (!compiled.ok()) continue;
        std::string message;
        CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()), &message);
        Check(program != nullptr, "capture write layout load: " + message);
        if (!program) continue;
        int closures = 0;
        for (const SFunctionTable& frame : program->functions)
        {
            if (frame._captures.empty()) continue;
            ++closures;
            const ClosureCaptureLayout& layout = *frame._captureLayout;
            Check(frame._captures.size() == 4 && layout.policies == std::vector<StoragePolicy>{
                StoragePolicy::String, StoragePolicy::Payload, StoragePolicy::String, StoragePolicy::Payload},
                "all four captures use the expected copy policies");
            Check(layout.plainCount == test.plainCount, "scalar capture synchronization range");
            Check(layout.mutableSlots.size() == test.syncOrder.size(), "only writable captures are synchronized");
            for (std::size_t i = 0; i < layout.mutableSlots.size() && i < test.syncOrder.size(); ++i)
            {
                const u16 expected = test.syncOrder[i];
                const auto& entry = layout.mutableSlots[i];
                Check(entry.capture == expected && expected < frame._captures.size() && entry.slot == frame._captures[expected].second,
                    "synchronize capture with its own frame slot in the correct range");
            }
        }
        Check(closures == 1, "one captured lambda in layout fixture");
        program->Release();

        // 본문 형식이 우연히 같더라도 이전 버전은 명령 검증 전에 거부한다.
        std::vector<uint8_t> oldImage = bytes;
        SNeoVMHeader header;
        std::memcpy(&header, oldImage.data(), sizeof(header));
        for (const char* version : { "0168", "0169", "0170", "0171", "0172", "0173", "0174", "0175", "0176", "0177", "0178", "0179", "0180", "0181", "0182", "0183", "0184", "0185", "0186", "0187", "0188" })
        {
            header._dwNeoVersion = (version[0] << 24) | (version[1] << 16) | (version[2] << 8) | version[3];
            std::memcpy(oldImage.data(), &header, sizeof(header));
            Error error;
            ProgramHandle rejected = runtime.LoadProgram(oldImage, &error);
            Check(!rejected && error.message.find(std::string("bytecode ") + version +
                ", expected 0189). Recompile the script.") != std::string::npos,
                std::string(version) + " capture image rejected by header version: " + error.message);
            if (rejected) runtime.DestroyProgram(rejected);
        }
    }
}

void FunctionKinds(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "struct R{int n;};int prepared=3;int F(){return prepared;}export int Probe(){R r=R(F());"
        "fn()->int f=fn()->int{return r.n;};return f();}", checked), "function kind frontend");
    if (!checked.success) return;
    std::vector<uint8_t> bytes;
    Check(runtime.CompileToBytecode(Description(checked, debug), bytes).ok(), "function kind image");
    std::string message;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), bytes.size(), &message);
    Check(program != nullptr, "function kind load: " + message);
    if (!program) return;
    const auto& functions = program->functions;
    const int probe = program->FindFunction("Probe");
    Check(program->exportFunctions.size() == 1 && probe > 0 && functions[probe]._funType == FUNT_EXPORT,
        "only exported functions have public names");
    int normal = 0, internal = 0, anonymous = 0;
    for (const auto& fun : functions)
    {
        if (fun._funType == FUNT_NORMAL) ++normal;
        if (fun._funType == FUNT_INTERNAL) ++internal;
        if (fun._funType == FUNT_ANONYMOUS) ++anonymous;
    }
    Check(normal == 2 && functions[0]._funType == FUNT_NORMAL && anonymous == 1 && internal >= 2,
        "top-level code, named function and lambda stay visible, record and lambda helpers are internal");
    Check(program->globalInitializer > 0 && functions[program->globalInitializer]._funType == FUNT_INIT &&
        functions[program->globalInitializer].IsCompilerGenerated(), "distinct internal variable preparation function");
    program->Release();

    // 첫 함수의 id, 코드 위치, 인자 수, 임시 수, 지역 수 바로 다음 한 바이트가 함수 종류다.
    static_assert(sizeof(FUNCTION_TYPE) == 1, "one-byte function kind");
    SNeoVMHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    const std::size_t kind = sizeof(header) + header._iCodeSize + sizeof(int) + sizeof(u32) + 2 * sizeof(short) + sizeof(int);
    bytes.at(kind) = FUNT_INIT;
    Error error;
    ProgramHandle duplicate = runtime.LoadProgram(bytes, &error);
    Check(!duplicate && error.message.find("Invalid global initializer") != std::string::npos,
        "reject a second variable preparation function: " + error.message);
    if (duplicate) runtime.DestroyProgram(duplicate);
    bytes.at(kind) = FUNT_INIT + 1;
    ProgramHandle invalid = runtime.LoadProgram(bytes, &error);
    Check(!invalid && error.message.find("Invalid function kind") != std::string::npos,
        "reject unknown function kind: " + error.message);
    if (invalid) runtime.DestroyProgram(invalid);
}

void FunctionRanges(IRuntime& runtime, bool debug)
{
    // 전역 코드는 함수 ID가 0이지만 마지막에 배치된다. 변수 초기화 전용 FUNT_INIT과 구분한다.
    std::string source = "int seed=1;";
    for (int i = 0; i < 129; ++i)
        source += "export int F" + std::to_string(i) + "(int x){if(x>0)return x;return seed;}";
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), "function range frontend");
    if (!checked.success) return;
    std::vector<uint8_t> bytes;
    Check(runtime.CompileToBytecode(Description(checked, debug), bytes).ok(), "function range image");
    std::string message;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), bytes.size(), &message);
    Check(program != nullptr, "function range load: " + message);
    if (!program) return;
    const int size = static_cast<int>(program->code.size());
    for (int pc : {-1, 0, 1, size, size + 1})
        Check(program->FunctionIndexAt(pc) == -1, "reserved and out-of-range instructions have no owner");
    int count = 0;
    for (int id = 0; id < static_cast<int>(program->functions.size()); ++id)
    {
        const auto& fun = program->functions[id];
        Check(fun._entryOp < fun._endOp && fun._endOp <= size, "nonempty function extent");
        for (int pc = fun._entryOp; pc < fun._endOp; ++pc)
        {
            Check(program->FunctionIndexAt(pc) == id, "lookup follows code order through the last instruction");
            ++count;
        }
    }
    Check(count == size - 2 && program->FunctionIndexAt(2) != 0, "ranges cover nonmonotonic function IDs");
    const int id = program->FindFunction("F64");
    Check(id >= 0, "middle function present");
    if (id >= 0)
    {
        const auto& fun = program->functions[id];
        auto reject = [&](int pc, OperationCode code, short offset, u8 flags, const char* reason) {
            SVMOperation op = {};
            op.SetCode(code);
            op.argFlag |= flags;
            op.n1 = offset;
            std::vector<uint8_t> invalid = bytes;
            std::memcpy(invalid.data() + sizeof(SNeoVMHeader) + pc * sizeof(op), &op, sizeof(op));
            Error error;
            ProgramHandle result = runtime.LoadProgram(invalid, &error);
            Check(!result && error.message.find(reason) != std::string::npos, std::string(reason) + ": " + error.message);
            if (result) runtime.DestroyProgram(result);
        };
        reject(fun._entryOp, NOP_JMP, -2, 0, "Invalid branch target");
        reject(fun._endOp - 1, NOP_JMP, 0, 0, "Invalid branch target");
        reject(fun._endOp - 1, NOP_YIELD, 0, 0, "falls through function boundary");
        static_assert(sizeof(SVMOperation) == 8 && NOP_CALL == 22 && NOP_I64_ARITH == 36 && NOP_ERROR == 166,
            "keep the 0189 instruction layout and opcode numbers");
        for (OperationCode retired : {OperationCode(21), OperationCode(35), OperationCode(NOP_NONE)})
            reject(fun._entryOp, retired, 0, 0, "Invalid saved instruction opcode");
        reject(fun._entryOp, NOP_CLT_MOV, 0, NEOS_OP_MODIFIER, "Invalid collection write flags");
    }
    program->Release();
}

// 인자 생산자를 호출 창으로 옮긴 뒤 남은 빈 임시가 재귀 프레임 크기를 늘리지 않아야 한다.
void CompactFrameStructure(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "export int Fib(int n){if(n<2)return n;return Fib(n-1)+Fib(n-2);}"
        "export int Probe(){return Fib(10);}"
        "export void Empty(){}"
        "export Vector4 Wide(Vector4 v){return v;}"
        "export float WideResult(){Vector4 v=Wide(Vector4(0,0,7,9));return v.z+v.w;}"
        "export int MixedFrame(){string s=string(42);Vector3 p=Vector3(0,0,7);"
        "array<int> a=array<int>(1,5);return s.len()+int(p.z)+a[0];}"
        "export int Owned(){string s=string(4);return s.len();}", checked),
        "compact recursive frame frontend: " + checked.errorMessage);
    if (!checked.success) return;
    std::vector<uint8_t> bytes;
    Check(runtime.CompileToBytecode(Description(checked, debug), bytes).ok(), "compact recursive frame image");
    std::string message;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()), &message);
    Check(program != nullptr, "compact recursive frame load: " + message);
    if (!program) return;
    bool sawCompact = false, sawPayloadReturn = false, sawOwnedReturn = false;
    const int emptyFunction = program->FindFunction("Empty");
    const int mixed = program->FindFunction("MixedFrame");
    bool sawVectorAfterReferences = false;
    if (mixed >= 0)
    {
        const SFunctionTable& frame = program->functions[mixed];
        for (int slot = 1; slot < frame._localAddCount; ++slot)
        {
            if (frame.cells[slot + 1] - frame.cells[slot] != 2) continue;
            Check(frame.cells[slot] >= frame.ownedEnd, "separate vector blocks follow references");
            sawVectorAfterReferences = true;
        }
    }
    Check(sawVectorAfterReferences, "mixed frame includes a vector");
    const int fib = program->FindFunction("Fib");
    const int wide = program->FindFunction("Wide");
    const int wideResult = program->FindFunction("WideResult");
    bool wideReturn = false, scalarReturn = false;
    for (std::size_t i = 2; i < program->code.size(); ++i)
    {
        const SVMOperation& op = program->code[i];
        if (op.op != NOP_RETURN && op.op != NOP_RETURN_L) continue;
        Check(op.n2 == 0, "return leaves the reserved operand clear");
        const int owner = program->FunctionIndexAt(static_cast<int>(i));
        const SFunctionTable& frame = program->functions[owner];
        if (owner == emptyFunction)
            Check((op.n3 & RETURN_PAYLOAD_FRAME) != 0, "void result does not force an owning return path");
        if (owner == wide)
        {
            Check((op.n3 & RETURN_PAYLOAD_FRAME) == 0, "wide results require a two-slot copy");
            wideReturn |= frame.resultPolicy == StoragePolicy::Vec;
        }
        if (owner == wideResult)
        {
            Check((op.n3 & RETURN_PAYLOAD_FRAME) != 0, "vector locals need no cleanup for a scalar return");
            scalarReturn |= frame.resultPolicy == StoragePolicy::Payload;
        }
        if (owner == fib)
        {
            Check(frame._localAddCount == 5, "recursive frame holds only argument, result and three used temporaries");
            sawCompact = true;
            sawPayloadReturn |= (op.n3 & RETURN_PAYLOAD_FRAME) != 0;
        }
        if (frame._releaseFirst < frame._releaseCount)
        {
            Check((op.n3 & RETURN_PAYLOAD_FRAME) == 0, "owning frame cannot skip cleanup");
            sawOwnedReturn = true;
        }
    }
    Check(wideReturn && scalarReturn, "value frames keep the declared return width");
    Check(sawCompact && sawPayloadReturn && sawOwnedReturn, "compact and owning return forms exercised");
    Error error;
    ProgramHandle loaded = runtime.LoadProgram(bytes, &error);
    Check(bool(loaded), "compact frame runtime load: " + error.message);
    if (loaded)
    {
        InstanceHandle instance = runtime.CreateInstance(loaded);
        const Value result = Invoke(runtime, instance, "Probe");
        Check(result.status == RunStatus::Completed && result.integer == 55, "compacted recursive calls preserve results");
        const Value mixedResult = Invoke(runtime, instance, "MixedFrame");
        Check(mixedResult.status == RunStatus::Completed && mixedResult.integer == 14, "mixed frame layout preserves values");
        const Value vector = Invoke(runtime, instance, "WideResult");
        Check(vector.status == RunStatus::Completed && vector.number == 16, "wide return preserves both upper lanes");
        runtime.DestroyInstance(instance);
        runtime.DestroyProgram(loaded);
    }
    // 반환 제어값이 저장된 배치와 다르면 실행 전에 거부한다.
    SNeoVMHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    bool checkedWideFrame = false;
    for (std::size_t offset = 2 * sizeof(SVMOperation); offset < header._iCodeSize; offset += sizeof(SVMOperation))
    {
        SVMOperation op;
        std::memcpy(&op, bytes.data() + sizeof(header) + offset, sizeof(op));
        if (op.op != NOP_RETURN) continue;
        if (program->FunctionIndexAt(static_cast<int>(offset / sizeof(SVMOperation))) == wideResult)
        {
            Check((op.n3 & RETURN_PAYLOAD_FRAME) == 0, "saved vector frame retains the original return flag");
            checkedWideFrame = true;
        }
        op.n3 ^= RETURN_PAYLOAD_FRAME;
        std::vector<uint8_t> invalid = bytes;
        std::memcpy(invalid.data() + sizeof(header) + offset, &op, sizeof(op));
        ProgramHandle rejected = runtime.LoadProgram(invalid, &error);
        Check(!rejected && error.message.find("return storage policy") != std::string::npos,
            "altered return policy is rejected: " + error.message);
        if (rejected) runtime.DestroyProgram(rejected);
    }
    program->Release();
    Check(checkedWideFrame, "verified the serialized return hint for a vector frame");
}

void FreshRecordCopies()
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "struct Box{int x;}; int Read(Box b){return b.x;}export int Probe(){Box a=Box(3);return Read(Box())+Read(a);}", checked),
        "fresh record frontend");
    if (!checked.success) return;
    int copies = 0;
    for (const auto& node : checked.typedIR.nodes)
        if (node.op == NeoCore::IROp::CopyStruct) ++copies;
    Check(copies == 0, "the constructor is fresh and Read only borrows the named record");

    NeoCore::StaticCompileResult calls;
    Check(NeoCore::CompileStaticSource(R"nc(
        struct Box { int x; };
        struct Reader { fn()->Box read; };
        Box Make(){ return Box(3); }
        Box Relay(){ return Make(); }
        int Take(Box b){ return b.x; }
        export int Probe(){
            fn()->Box f = Make;
            Reader r = Reader(fn()->Box { return Relay(); });
            Box a = f();
            Box b = r.read();
            return Take(Relay()) + a.x + b.x;
        }
    )nc", calls), "struct results from direct, indirect and function field calls");
    if (!calls.success) return;
    copies = 0;
    for (const auto& node : calls.typedIR.nodes)
        if (node.op == NeoCore::IROp::CopyStruct) ++copies;
    Check(copies == 0, "a fresh script result needs no caller copy");
}

void StructArgumentCopies()
{
    const std::string prefix =
        "struct S {int n;}; S global=S(1); int Read(S x,int y){return x.n+y;}"
        "int Forward(S x){return Read(x,0);} int Change(S x){return ++x.n;}"
        "int Edit(S a,S b){b.n=8;return a.n+b.n;} int Id(int x){return x;}";
    const struct { const char* body; int copies; } cases[] = {
        {"s.n=4;return Read(s,Id(s.n));", 0},
        {"return Forward(s);", 0},
        {"return Read(s,s.n=7);", 1},
        {"return Read(s,Id(++s.n));", 1},
        {"return Change(s);", 1},
        {"return Read(s,Id(s.n+=2));", 1},
        {"return Edit(s,s);", 1},
        {"return Read(global,0);", 1},
        {"list<S> rows=[S(1)];return Read(rows[0],0);", 1},
        {"fn()->int f=fn()->int{return s.n;};return Read(s,f());", 1},
        {"return Later(s);", 1}
    };
    for (const auto& test : cases)
    {
        NeoCore::StaticCompileResult result;
        const std::string source = prefix + "export int Probe(){S s=S(3);" + test.body + "}int Later(S s){return s.n;}";
        Check(NeoCore::CompileStaticSource(source, result), "struct arguments: " + source);
        if (!result.success) continue;
        int copies = 0;
        for (const auto& node : result.typedIR.nodes)
            if (node.op == NeoCore::IROp::CopyStruct) ++copies;
        Check(copies == test.copies, std::string("struct argument copy count: ") + test.body);
    }
}

void DetachedRowResults()
{
    const struct { const char* value; int copies; } cases[] = {
        {"rows.pop()", 0}, {"rows.remove(0)", 0}, {"rows.remove_swap(0)", 0},
        {"system.jsonDecode<Row>(text)", 0}, {"system.jsonDecodeLenient<Row>(text)", 0},
        {"system.jsonDecodeOr<Row>(text,Row(1))", 1},
        {"system.jsonDecodeLenientOr<Row>(text,Row(1))", 1},
        {"rows[0]", 1}
    };
    for (const auto& test : cases)
    {
        const std::string source = std::string("import system;struct Row{int n;};"
            "export Row Probe(list<Row> rows,string text){return ") + test.value + ";}";
        NeoCore::StaticCompileResult checked;
        Check(NeoCore::CompileStaticSource(source, checked), "row return: " + source);
        if (!checked.success) continue;
        int copies = 0;
        for (const auto& node : checked.typedIR.nodes)
            if (node.op == NeoCore::IROp::CopyStruct) ++copies;
        Check(copies == test.copies, std::string("row result copy count: ") + test.value);
    }
}

void IndexedRowFields()
{
    const char* prefix = "struct R{int n;Vector3 v;};int Change(list<R> a){a[0].n=9;return 1;}"
        "export int Probe(list<R> a){R r=a[0];";
    const struct { const char* body; int copies; } cases[] = {
        {"return Change(a)+r.n+r.n+int(r.v.x);", 0},
        {"if(r.n>0)return r.n;return 0;", 0},
        {"r.n++;return r.n;", 1},
        {"r.v.x=3.0;return int(r.v.x);", 1},
        {"fn()->int read=fn()->int{return r.n;};return read();", 1},
        {"R b=r;return b.n;", 1}
    };
    for (const auto& test : cases)
    {
        NeoCore::StaticCompileResult result;
        const std::string source = std::string(prefix) + test.body + "}";
        Check(NeoCore::CompileStaticSource(source, result, nullptr, nullptr, 100, nullptr, {},
            nullptr, nullptr, nullptr, false, false), "indexed row: " + source);
        // 이름 자체의 복사는 기존 텍스트 경로다. 여기서는 색인 식의 IR 복사만 센다.
        int copies = 0;
        for (const auto& node : result.typedIR.nodes)
            if (node.op == NeoCore::IROp::CopyStruct) ++copies;
        Check(copies == test.copies, std::string("indexed row copies: ") + test.body);
    }
}

void BorrowedRows()
{
    const auto clones = [](const std::string& body) {
        NeoCore::StaticCompileResult checked;
        const std::string source = "import math;struct Part{int hp;};"
            "struct Row{int n;Vector3 pos;Part part;list<int> ids;};int Read(Row r){return r.n;}"
            "export int Probe(list<Row> a){int s=0;Vector3 v;array<float> outData=array<float>(0,0.0);"
            "foreach(Row r in a){" + body + "}return s;}";
        Check(NeoCore::CompileStaticSource(source, checked), "row loop frontend " + body);
        const auto start = checked.loweredSource.find("foreach(");
        const auto stop = checked.loweredSource.find("return ", start);
        return checked.loweredSource.find("_clone_", start) < stop;
    };
    Check(!clones("s+=r.n;"), "read-only loop borrows its row");
    Check(!clones("s+=int(math.sqrt(float(r.n)));"), "math reads borrow the row");
    Check(!clones("outData.append(r.n);outData[0]=r.n;"), "numeric array writes cannot replace a row");
    Check(!clones("v=v+r.pos;s+=r.part.hp+r.ids.len();"), "vector, nested and length reads borrow the row");
    Check(clones("r.pos.x++;"), "vector writes keep the copy");
    Check(clones("r.part.hp++;"), "nested writes keep the copy");
    Check(clones("r.n++;"), "field increment keeps the copy");
    Check(clones("a[0].n=9;s+=r.n;"), "alias writes keep the copy");
    Check(clones("s+=Read(r);"), "passing the row keeps the copy");
}

void ScriptHostSignatures()
{
    using namespace NeoCore;
    HostSchema schema;
    auto& types = schema.Types();
    const TypeId node = schema.AddObject("Node"), api = schema.AddObject("HeadlessApi");
    schema.AddGlobal("root", node);
    schema.AddGlobal("Headless", api);
    ScriptHostCompileConfig config;
    config.apiGlobal = "Headless";
    config.apiType = api;
    schema.AddMethod(node, "Get", types.Int(), {types.Int()});
    config.PrepareMembers(schema);
    config.validators[node] = schema.AddMethod(api, "Validate_Node", types.Void(), {node});
    Check(!schema.FindMethod(api, "Bind"), "Bind declarations need no runtime event");

    for (bool stream : {false, true})
    {
        StaticCompileResult result;
        const bool ok = CompileStaticSource(
            "int G(Node self,int a){return a+1;}\nHeadless.Bind(\"Node.Get\",G);\nprint(root.Get(2));",
            result, &schema, nullptr, 100, &config, [](int line) { return line <= 2; },
            nullptr, nullptr, nullptr, stream);
        Check(ok, "compile Bind without other API calls: " + result.errorMessage);
        if (!ok) continue;
        int getters = 0, validators = 0;
        for (const auto& call : result.typedIR.nativeCalls)
        {
            if (call.backendName == result.hostPrefix + "g1" && call.returnType == api && call.parameterTypes.empty())
                ++getters;
            if (call.backendName == result.hostPrefix + "b" + std::to_string(config.validators.at(node)) &&
                call.returnType == types.Void() && call.parameterTypes == std::vector<TypeId>{api, node})
                ++validators;
        }
        Check(getters == 1, "generated host global lookup returns the API handle");
        Check(validators == 1, "generated validator takes the API handle and the bound receiver");
    }
}

void CallStructure()
{
    const char* source = "struct Box{int x;};\nBox Copy(Box value){return value;}\n"
        "string Optional(string value){return value;}\nvoid Empty(){}\n"
        "export float Probe(){int x=1;Box box=Copy(Box(2));Touch(x,box.x);Empty();string n=Optional(null);return Sum(x,2);}\n"
        "void Touch(int left,int right){left+=right;return;}\nfloat Sum(float left,float right){return left+right;}";
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), "call metadata frontend: " + checked.errorMessage);
    if (!checked.success) return;
    const NeoCore::TypedIR& ir = checked.typedIR;
    Check(!ir.returnPrefix.empty() && checked.loweredSource.find(ir.returnPrefix) != std::string::npos,
        "return statements reference structured return metadata");
    int calls = 0, copies = 0, nullable = 0;
    for (const auto& node : ir.nodes)
    {
        if (node.op == NeoCore::IROp::ScriptCall)
        {
            ++calls;
            Check(node.legacySource.empty(), "script call has no reparsed source expression");
            Check(node.functionIndex < ir.functions.size(), "call resolves a checked function signature");
            if (node.functionIndex >= ir.functions.size()) continue;
            const NeoCore::IRFunction& function = ir.functions[node.functionIndex];
            Check(!function.backendName.empty() && node.typeId == function.returnType,
                "call retains resolved callee and exact result type");
            Check(node.inputs.size() == function.parameterTypes.size(), "call retains every formal argument");
            for (std::size_t argument = 0; argument < node.inputs.size() && argument < function.parameterTypes.size(); ++argument)
                Check(node.inputs[argument] < ir.nodes.size() &&
                    ir.nodes[node.inputs[argument]].typeId == function.parameterTypes[argument],
                    "call argument conversion is explicit before transfer");
        }
        else if (node.op == NeoCore::IROp::NullableConvert)
        {
            ++nullable;
            Check(ir.types.AllowsNull(node.typeId) && node.inputs.size() == 1,
                "null transfer into a reference type is represented explicitly");
        }
        else if (node.op == NeoCore::IROp::CopyStruct)
        {
            ++copies;
            Check(node.type == NeoCore::IRValueType::Value && ir.types.Get(node.typeId).kind == NeoCore::TypeKind::Struct &&
                node.inputs.size() == 1 && !node.backendName.empty(), "struct value transfer keeps its copy helper");
        }
    }
    Check(calls == 5 && nullable >= 1, "calls retain scalar widening and null transfers");
    Check(copies == 1, "Copy returns its parameter by value without a second caller copy");
    bool voidReturn = false, valueReturn = false;
    for (const auto& statement : ir.returns)
    {
        Check(statement.functionIndex < ir.functions.size(), "return resolves its owning function");
        if (statement.functionIndex >= ir.functions.size()) continue;
        const NeoCore::IRFunction& function = ir.functions[statement.functionIndex];
        Check(statement.source.line > 0, "return retains its source position");
        if (function.returnType == ir.types.Void())
        {
            voidReturn = true;
            Check(statement.valueIndex == static_cast<std::size_t>(-1), "void return carries no value root");
        }
        else
        {
            valueReturn = true;
            Check(statement.valueIndex < ir.nodes.size() && ir.nodes[statement.valueIndex].typeId == function.returnType,
                "return transfers the exact declared result type");
            if (ir.types.Get(function.returnType).kind == NeoCore::TypeKind::Struct)
                Check(statement.valueIndex < ir.nodes.size() &&
                    ir.nodes[statement.valueIndex].op == NeoCore::IROp::CopyStruct,
                    "the callee copies the named parameter at return");
        }
    }
    Check(voidReturn && valueReturn, "IR retains void and value returns");
}

void InvalidCallMetadata(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult valid;
    Check(NeoCore::CompileStaticSource("int Read(int first,int value){return first+value;}"
        "export int Probe(){int x=2;return Read(x,3);}", valid), "malformed call fixture frontend");
    if (!valid.success) return;
    const std::size_t call = FindOp(valid.typedIR, NeoCore::IROp::ScriptCall);
    Check(call < valid.typedIR.nodes.size() && !valid.typedIR.returns.empty(),
        "malformed fixture contains a call and return");
    if (call == valid.typedIR.nodes.size() || valid.typedIR.returns.empty()) return;
    for (int change = 0; change < 9; ++change)
    {
        NeoCore::StaticCompileResult altered = valid;
        NeoCore::TypedIR& ir = altered.typedIR;
        NeoCore::IRNode& node = ir.nodes[call];
        if (change == 0) node.functionIndex = ir.functions.size();
        else if (change == 1) node.inputs.clear();
        else if (change == 2) ir.functions[node.functionIndex].parameterTypes[0] = ir.types.Bool();
        else if (change == 3) ir.functions[node.functionIndex].backendName.clear();
        else if (change == 4) { node.type = NeoCore::IRValueType::Float; node.typeId = ir.types.Float(); }
        else if (change == 5) ir.returns[0].functionIndex = ir.functions.size();
        else if (change == 6) ir.returns[0].valueIndex = ir.nodes.size();
        else if (change == 7) ir.returns[0].valueIndex = static_cast<std::size_t>(-1);
        else
        {
            NeoCore::IRNode wrong;
            wrong.op = NeoCore::IROp::BoolLiteral;
            wrong.type = NeoCore::IRValueType::Bool;
            wrong.typeId = ir.types.Bool();
            ir.returns[0].valueIndex = ir.nodes.size();
            ir.nodes.push_back(wrong);
        }
        RejectIR(runtime, altered, debug, "bad call metadata variant " + std::to_string(change));
    }
}

void RejectReferences()
{
    const char* sources[] = {
        "export int Probe(){int x=1;int& alias=x;return alias;}",
        "export float Probe(){float x=1;float & alias=x;return alias;}",
        "export bool Probe(){bool x=false;bool& alias=x;return alias;}",
        "export string Probe(){string x=\"x\";string& alias=x;return alias;}",
        "export void Probe(){string x=null;string& alias=x;}",
        "void Change(int& value){value=2;}export void Probe(){int value=1;Change(value);}",
        "int value=1;int& Read(){return value;}",
        "struct S{int value;};export void Probe(){S value=S(1);S& alias=value;}",
        "struct S{int value;};export void Probe(){S value=S(1);int& alias=value.value;}",
        "struct S{int value;};void Change(S& value){}",
        "struct S{int value;};S value=S(1);S& Read(){return value;}",
        "export void Probe(){Vector3 value=Vector3();Vector3& alias=value;}",
        "void Change(Vector3& value){}",
        "export void Probe(){array<int> value=array<int>();array<int>& alias=value;}",
        "void Change(list<int>& value){}",
        "void Change(map<string,int>& value){}"
    };
    for (std::size_t index = 0; index < sizeof(sources) / sizeof(sources[0]); ++index)
        {
            NeoCore::StaticCompileResult checked;
            Check(!NeoCore::CompileStaticSource(sources[index], checked) && !checked.success &&
                !checked.errorMessage.empty() && checked.errorLine > 0,
                "reference syntax is rejected " + std::to_string(index));
        }
}

// 호출 경계마다 인자 순서와 값 소유권을 확인하고, 이미지에서도 같은 결과를 요구한다.
void CallTransfers(IRuntime& runtime, bool debug)
{
    struct Case { const char* source; std::int64_t expected; const char* label; };
    const Case cases[] = {
        {"int Fib(int n){if(n<2)return n;return Fib(n-1)+Fib(n-2);}export int Probe(){return Fib(10);}",
            55, "recursive call results survive the second recursive call"},
        {"export int Probe(){return Later(6);}int Later(int x){return x*7;}",
            42, "forward call resolves the checked function"},
        {"bool Even(int n){if(n==0)return true;return Odd(n-1);}bool Odd(int n){if(n==0)return false;return Even(n-1);}"
            "export int Probe(){if(Even(12)&&Odd(9)&&!Odd(12))return 1;return 0;}",
            1, "mutual calls preserve boolean results"},
        {"int order=0;int Mark(int x){order=order*10+x;return x;}int Pack(int a,int b,int c){return a*100+b*10+c;}"
            "export int Probe(){int value=Pack(Mark(1),Pack(Mark(2),Mark(3),Mark(4)),Mark(5));return order*10000+value;}",
            123452445, "nested arguments execute once from left to right"},
        {"int target=2;int Step(){target=7;return 3;}int Compose(int x,int y){target+=y;return x*100+target;}"
            "export int Probe(){int value=Compose(target,Step());return value*10+target;}",
            2110, "value argument snapshots before a later argument mutates its source"},
        {"int source=1;int Change(){source=9;return 0;}float Read(float first,int unused){return first;}"
            "export int Probe(){return int(Read(source,Change())*10)+source;}",
            19, "widened argument snapshots before a later call"},
        {"struct S{int x;};S source=S(1);int Replace(){source=S(9);return 0;}int Read(S copy,int unused){source.x+=1;return copy.x*100+source.x;}"
            "export int Probe(){return Read(source,Replace())*10+source.x;}",
            1110, "struct argument snapshot survives source replacement and later field mutation"},
        {"struct Inner{int x;};struct Outer{Inner value;string name;};Outer source=Outer(Inner(2),\"old\");"
            "Outer Read(){return source;}Outer Relay(Outer value){value.value.x+=1;return value;}"
            "export int Probe(){Outer copy=Relay(Read());source=Outer(Inner(9),\"new\");if(copy.name!=\"old\")return -1;return source.value.x*10+copy.value.x;}",
            93, "nested struct return copies survive source replacement"},
        {"Vector3 source=Vector3(1,2,3);int Change(){source.x=9;return 0;}Vector3 Read(Vector3 value,int unused){value.z=7;return value;}"
            "export int Probe(){Vector3 result=Read(source,Change());return int(result.x*100+result.z*10+source.x);}",
            179, "inline vector argument and return preserve value copies"},
        {"Vector4 source=Vector4(1,2,3,4);Vector4 Read(){return source;}Vector4 Relay(Vector4 value){value.w+=1;return value;}"
            "export int Probe(){Vector4 result=Relay(Read());source.w=9;return int(result.w*10+source.w);}",
            59, "heap vector argument and return preserve copy on write"},
        {"string source=\"old\";string Read(){return source;}int Change(){source=\"new\";return 0;}string Relay(string text,int unused){return text..\"!\";}"
            "export int Probe(){string result=Relay(Read(),Change());if(result==\"old!\"&&source==\"new\")return 1;return 0;}",
            1, "string return survives later call and concatenation"},
        {"list<int> Maybe(bool present){if(present)return [7];return null;}string Text(bool present){if(present)return \"ok\";return null;}"
            "export int Probe(){list<int> number=Maybe(true);string text=Text(true);if(number[0]==7&&Maybe(false)==null&&text==\"ok\"&&Text(false)==null)return 1;return 0;}",
            1, "reference result transfers retain null and nonnull alternatives"},
        {"list<string> Make(){list<string> value=[\"old\"];return value;}list<string> Relay(list<string> value){value[0]=\"new\";return value;}"
            "export int Probe(){list<string> a=Make();list<string> b=Relay(a);b.resize(2,\"tail\");if(a[0]==\"new\"&&a[1]==\"tail\")return a.len();return 0;}",
            2, "returned list lifetime and shared identity survive local release"},
        {"map<string,int> Make(){map<string,int> value={};value[\"x\"]=3;return value;}map<string,int> Relay(map<string,int> value){value[\"x\"]=7;return value;}"
            "export int Probe(){map<string,int> a=Make();map<string,int> b=Relay(a);b[\"y\"]=9;return a[\"x\"]*10+a[\"y\"];}",
            79, "returned map lifetime and shared identity survive local release"},
        {"array<Vector4> Make(){return array<Vector4>(1,Vector4(1,2,3,4));}array<Vector4> Relay(array<Vector4> value){value[0].w=7;return value;}"
            "export int Probe(){array<Vector4> a=Make();array<Vector4> b=Relay(a);b[0].w=9;return int(a[0].w);}",
            9, "returned vector array retains its element storage"},
        {"int state=0;void Explicit(int value){state=state*10+value;return;}void Implicit(int value){state=state*10+value;}"
            "void Relay(){Explicit(1);Implicit(2);return;}export int Probe(){Relay();Implicit(3);return state;}",
            123, "void calls support explicit and implicit returns"},
        {"int saved=0;int Next(){return 7;}int Assign(){saved=Next();return saved;}export int Probe(){int result=Assign();return result*10+saved;}",
            77, "return after call assignment retains observable global write"},
        {"int calls=0;int Ignored(){calls+=1;return calls;}export int Probe(){Ignored();Ignored();return calls;}",
            2, "discarded scalar call results retain effects"}
    };
    for (const auto& item : cases)
        for (bool image : {false, true})
        {
            const Value direct = Run(runtime, item.source, debug, image, std::string(item.label) + " IR");
            Check(direct.status == RunStatus::Completed && direct.type == ValueType::Int && direct.integer == item.expected,
                std::string(item.label) + " expected value");
        }
    for (const char* source : {"export void Probe(){return;}", "export void Probe(){}"})
        for (bool image : {false, true})
        {
            const Value direct = Run(runtime, source, debug, image, "void host result IR");
            Check(direct.status == RunStatus::Completed && direct.type == ValueType::None, "void host call returns no value");
        }
}

void CallReturnKinds(IRuntime& runtime, bool debug)
{
    struct FloatCase { const char* source; double expected; const char* label; };
    const FloatCase floats[] = {
        {"float Echo(float value){return value;}export float Probe(){return Echo(-0.0);}",
            -0.0, "call and return retain signed zero"},
        {"float Widen(int value){return value;}export float Probe(){return Widen(9007199254740993);}",
            9007199254740992.0, "return widens integer to binary64 once"},
        {"float Echo(float value){return value;}export float Probe(){float zero=0.0;return Echo(zero/zero);}",
            (std::numeric_limits<double>::quiet_NaN)(), "call and return retain NaN"}
    };
    for (const auto& item : floats)
        for (bool image : {false, true})
        {
            const Value direct = Run(runtime, item.source, debug, image, std::string(item.label) + " IR");
            Check(direct.status == RunStatus::Completed && direct.type == ValueType::Float &&
                ((std::isnan(item.expected) && std::isnan(direct.number)) ||
                    std::memcmp(&direct.number, &item.expected, sizeof(double)) == 0), std::string(item.label) + " expected value");
        }
    for (bool image : {false, true})
    {
        const char* text = "string Make(){return \"ret\"..\"urn\";}string Relay(string value){return value;}export string Probe(){return Relay(Make());}";

        const Value direct = Run(runtime, text, debug, image, "owned string return IR");
        Check(direct.status == RunStatus::Completed && direct.type == ValueType::String && direct.text == "return",
            "returned string remains alive until copied across the host boundary");
        const char* nullable = "string Maybe(){return null;}string Relay(){return Maybe();}export string Probe(){return Relay();}";

        const Value directNull = Run(runtime, nullable, debug, image, "null return IR");
        Check(directNull.status == RunStatus::Completed && directNull.type == ValueType::None,
            "null reference return is null at the host boundary");
    }
}

// 앞선 인자나 함수 본문이 실패하면 뒤 인자와 호출자 후속 문장이 실행되지 않아야 한다.
void CallErrors(IRuntime& runtime, bool debug)
{
    struct Case { const char* source; std::int64_t expected; const char* frame; };
    const Case cases[] = {
        {"int state=0;\nint Fail(){\nstate=1;int zero=0;\nreturn 1/zero;\n}\n"
            "int Later(){state=2;return 2;}int Take(int a,int b){state=3;return a+b;}\n"
            "export int Probe(){int result=Take(Fail(),Later());state=4;return result;}\nexport int State(){return state;}", 1, "Fail"},
        {"int state=0;\nint Take(int a,int b){\nstate=3;int zero=0;\nreturn 1/zero;\n}\n"
            "int Mark(int value){state=state*10+value;return value;}\n"
            "export int Probe(){int result=Take(Mark(1),Mark(2));state=4;return result;}\nexport int State(){return state;}", 3, "Take"},
        {"int state=0;int target=2;\nint Fail(){\ntarget=8;state=1;int zero=0;\nreturn 1/zero;\n}\n"
            "int Later(){state=2;return 2;}int Take(int a,int b){state=3;return a+b;}\n"
            "export int Probe(){return Take(Fail(),Later());}\nexport int State(){return target*10+state;}", 81, "Fail"}
    };
    for (std::size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); ++index)
            for (bool image : {false, true})
            {
                const std::string label = "call failure " + std::to_string(index) + " IR";
                NeoCore::StaticCompileResult checked;
                Check(NeoCore::CompileStaticSource(cases[index].source, checked), label + " frontend");
                if (!checked.success) continue;
                ProgramHandle program = Compile(runtime, checked, debug, image, label);
                if (!program) continue;
                InstanceHandle instance = runtime.CreateInstance(program);
                Check(bool(instance), label + " instance");
                if (instance)
                {
                    const Value value = Invoke(runtime, instance, "Probe");
                    Check(value.status == RunStatus::Failed && value.error.message.find("integer division by zero") == 0,
                        label + " expected runtime error: " + value.error.message);
                    const Value state = Invoke(runtime, instance, "State");
                    Check(state.status == RunStatus::Completed && state.type == ValueType::Int && state.integer == cases[index].expected,
                        label + " retains completed argument effects and allows the next call");
                    if (debug)
                    {
                        Check(value.error.line == 4, label + " reports the failing callee source line: " + value.error.message);
                        Check(value.error.message.find(cases[index].frame) != std::string::npos &&
                            value.error.message.find("Probe") != std::string::npos, label + " retains callee and caller frames");
                        if (!image) Check(value.error.sourceName == "ir-regression.nc", label + " retains source filename");
                    }
                    runtime.DestroyInstance(instance);
                }
                runtime.DestroyProgram(program);
            }
}

// 본문이 빈 while 은 조건만 남는다. 잘라낸 조건의 길이만큼 의미 없는 명령이 본문에 채워지면 안 된다.
void EmptyLoopStructure(IRuntime& runtime, bool debug)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(
        "int calls=0;bool Step(int limit){calls+=1;return calls<limit;}"
        "export void Direct(){while(Step(3)){}}"
        "export void Negated(){while(!Step(3)){}}"
        "export void NonEmpty(bool done){while(!done){done=true;}}"
        "export void Value(){fn(int)->bool f=Step;while(f(4)){}}"
        "export void Method(list<int> xs){while(xs.contains(9)){}}",checked),
        "empty loop shape frontend: "+checked.errorMessage);
    if(!checked.success) return;
    std::vector<uint8_t> bytes;
    const Error compiled=runtime.CompileToBytecode(Description(checked,debug),bytes);
    Check(compiled.ok(),"empty loop shape image: "+compiled.message);
    if(!compiled.ok()) return;
    std::string message;
    CNeoVMProgram* program=CNeoVMProgram::Create(bytes.data(),static_cast<int>(bytes.size()),&message);
    Check(program!=nullptr,"empty loop shape load: "+message);
    if(!program) return;
    for(const char* name:{"Direct","Value","Method","Negated"})
    {
        const int function=program->FindFunction(name);
        Check(function>=0,"empty loop function exists");
        if(function<0) continue;
        const SFunctionTable& frame=program->functions[function];
        // 루프 입구의 JMP 는 본문을 건너 조건으로 간다. 본문이 비었으면 바로 다음 명령이 조건이다.
        int entry=frame._entryOp;
        while(entry<frame._endOp && program->code[entry].op!=NOP_JMP) ++entry;
        Check(entry<frame._endOp,std::string(name)+" enters its loop through a jump");
        if(entry<frame._endOp)
            Check(program->code[entry].n1==0,std::string(name)+" has no instructions in an empty loop body: "+std::to_string(program->code[entry].n1));
    }
    for(const char* name:{"Negated","NonEmpty"})
    {
        const int function=program->FindFunction(name);
        Check(function>=0,"negated loop function exists");
        if(function<0) continue;
        const SFunctionTable& frame=program->functions[function];
        int negations=0, falseJumps=0;
        for(int i=frame._entryOp;i<frame._endOp;++i)
        {
            if(program->code[i].op==NOP_LOG_NOT) ++negations;
            if(program->code[i].op==NOP_JMP_FALSE) ++falseJumps;
        }
        Check(negations==(debug?1:0) && falseJumps==(debug?0:1),
            std::string(name)+" folds negation into the loop jump only outside debug mode");
    }
    program->Release();
}
}

int main()
{
#if defined(_WIN32) && defined(_DEBUG)
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
    IRuntime* runtime = CreateRuntime();
    Check(runtime != nullptr, "runtime creation");
    if (!runtime) return 1;
    runtime->FreezeBindings();
    Structure();
    StorageStructure();
    FreshRecordCopies();
    StructArgumentCopies();
    DetachedRowResults();
    IndexedRowFields();
    BorrowedRows();
    CallStructure();
    ScriptHostSignatures();
    RejectReferences();
    DiscardStructure();
    for (bool debug : {false, true})
    {
        InternalNameBoundary(*runtime, debug);
        DirectCallsAndConcat(*runtime, debug);
        EqualityAndListLiterals(*runtime, debug);
        MutationAndLifetime(*runtime, debug);
        InvalidMetadata(*runtime, debug);
        ConditionalMetadata(*runtime, debug);
        MapMetadata(*runtime, debug);
        ScalarRowImage(*runtime, debug);
        WideRowUpdates(*runtime, debug);
        ScalarRowArguments(*runtime, debug);
        LeafMethodMetadata(*runtime, debug);
        IndexedFieldMetadata(*runtime, debug);
        InvalidStorageMetadata(*runtime, debug);
        InvalidCallMetadata(*runtime, debug);
        EvaluationOrder(*runtime, debug);
        ErrorOrder(*runtime, debug);
        ScalarWrites(*runtime, debug);
        ScalarWriteErrors(*runtime, debug);
        DiscardedWrites(*runtime, debug);
        DirectDestinationStructure(*runtime, debug);
        EmptyLoopStructure(*runtime, debug);
        FunctionKinds(*runtime, debug);
        FunctionRanges(*runtime, debug);
        CompactFrameStructure(*runtime, debug);
        CallStackReservations(*runtime, debug);
        CaptureWriteLayout(*runtime, debug);
        CallTransfers(*runtime, debug);
        CallReturnKinds(*runtime, debug);
        CallErrors(*runtime, debug);
    }
    DestroyRuntime(runtime);
    std::printf("NeoCore IR regression: %d/%d passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
