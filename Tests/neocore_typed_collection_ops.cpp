#if defined(_WIN32) && defined(_DEBUG)
#include <crtdbg.h>
#endif
#include "NeoCoreApi.h"
#include "NeoCoreCompiler.h"
#include "NeoCoreHostBridge.h"
#include "NeoCore.h"
#include "NeoScript.h"
#include "NeoVMProgram.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace NeoScript;

namespace
{
int checks = 0;
int failures = 0;

void Check(bool condition, const std::string& label)
{
    ++checks;
    if (!condition && ++failures <= 80) std::fprintf(stderr, "FAIL: %s\n", label.c_str());
}

struct Outcome
{
    bool valid = false;
    RunStatus status = RunStatus::Failed;
    ValueType type = ValueType::None;
    std::int64_t integer = 0;
    double number = 0;
    bool boolean = false;
    Error error;
};

Outcome Int(std::int64_t value)
{
    Outcome result; result.valid = true; result.status = RunStatus::Completed;
    result.type = ValueType::Int; result.integer = value; return result;
}

Outcome Float(double value)
{
    Outcome result; result.valid = true; result.status = RunStatus::Completed;
    result.type = ValueType::Float; result.number = value; return result;
}

Outcome Bool(bool value)
{
    Outcome result; result.valid = true; result.status = RunStatus::Completed;
    result.type = ValueType::Bool; result.boolean = value; return result;
}

bool SameValue(const Outcome& a, const Outcome& b)
{
    if (!a.valid || !b.valid || a.status != RunStatus::Completed || b.status != RunStatus::Completed || a.type != b.type) return false;
    if (a.type == ValueType::Int) return a.integer == b.integer;
    if (a.type == ValueType::Bool) return a.boolean == b.boolean;
    if (a.type == ValueType::Float)
        return (std::isnan(a.number) && std::isnan(b.number)) || std::memcmp(&a.number, &b.number, sizeof(double)) == 0;
    return a.type == ValueType::None;
}

Outcome Invoke(IRuntime& runtime, InstanceHandle instance, const char* name)
{
    Outcome result;
    auto call = runtime.Call(instance, name);
    result.valid = true;
    result.status = call.invoke();
    if (result.status != RunStatus::Completed) { result.error = call.error(); return result; }
    result.type = call.retType();
    if (result.type == ValueType::Int) result.integer = call.retInt();
    else if (result.type == ValueType::Float) result.number = call.retFloat();
    else if (result.type == ValueType::Bool) result.boolean = call.retBool();
    return result;
}

std::vector<SVMOperation> Operations(const std::vector<uint8_t>& bytes)
{
    std::vector<SVMOperation> result;
    if (bytes.size() < sizeof(SNeoVMHeader)) return result;
    SNeoVMHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header._iCodeSize % sizeof(SVMOperation) != 0 ||
        static_cast<std::size_t>(header._iCodeSize) > bytes.size() - sizeof(header)) return result;
    result.resize(static_cast<std::size_t>(header._iCodeSize) / sizeof(SVMOperation));
    if (!result.empty()) std::memcpy(result.data(), bytes.data() + sizeof(header), header._iCodeSize);
    return result;
}

bool CompileImage(IRuntime& runtime, const char* source, bool debug,
    std::vector<uint8_t>& bytes, NeoCore::StaticCompileResult& checked)
{
    Check(NeoCore::CompileStaticSource(source, checked), "shape frontend: " + checked.errorMessage);
    if (!checked.success) return false;
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    desc.sourceName = "aggregate-shape.nc";
    desc.includeDebugInfo = debug;
    const Error error = runtime.CompileToBytecode(desc, bytes);
    Check(error.ok(), "shape bytecode: " + error.message);
    return error.ok();
}

// 프런트엔드가 소스 뒤에 붙인 생성 코드의 줄을 원본 줄로 돌리는 줄 표. 파일이 하나이므로 나머지 줄은 그대로다.
std::vector<DebugSourceLine> DebugLines(const NeoCore::StaticCompileResult& checked)
{
    std::vector<DebugSourceLine> lines(1 + static_cast<std::size_t>(
        std::count(checked.loweredSource.begin(), checked.loweredSource.end(), '\n')));
    for (std::size_t i = 0; i < lines.size(); ++i) lines[i].line = static_cast<uint16_t>(i + 1);
    for (const std::pair<int, int>& mapping : checked.hostWriteSourceLines)
    {
        if (mapping.first <= 0) continue;
        if (static_cast<std::size_t>(mapping.first) > lines.size()) lines.resize(static_cast<std::size_t>(mapping.first));
        lines[static_cast<std::size_t>(mapping.first) - 1].line = static_cast<uint16_t>(mapping.second);
    }
    return lines;
}

Outcome Run(IRuntime& runtime, const std::string& source, bool debug, bool image,
    const std::string& label)
{
    NeoCore::StaticCompileResult checked;
    Check(NeoCore::CompileStaticSource(source, checked), label + " frontend: " + checked.errorMessage);
    if (!checked.success) return Outcome();
    CompileDesc desc;
    desc.source = checked.loweredSource;
    desc.coreIntrinsicPrefix = checked.backendIntrinsicPrefix;
    desc.coreTypedIR = &checked.typedIR;
    desc.sourceName = "aggregate-ops.nc";
    desc.includeDebugInfo = debug;
    const std::vector<DebugSourceLine> debugLines = DebugLines(checked);
    if (debug) desc.debugSourceLines = debugLines;
    ProgramHandle program;
    Error error;
    if (image)
    {
        std::vector<uint8_t> bytes;
        error = runtime.CompileToBytecode(desc, bytes);
        if (error.ok()) program = runtime.LoadProgram(bytes, &error);
    }
    else
    {
        const CompileResult compiled = runtime.Compile(desc);
        program = compiled.program; error = compiled.error;
    }
    Check(bool(program) && error.ok(), label + " backend compile/load: " + error.message);
    if (!program) return Outcome();
    const InstanceHandle instance = runtime.CreateInstance(program);
    Check(bool(instance), label + " instance");
    Outcome result;
    if (instance)
    {
        result = Invoke(runtime, instance, "Probe");
        Check(SameValue(Invoke(runtime, instance, "Recovery"), Int(29)), label + " recovery and retained state");
        runtime.DestroyInstance(instance);
    }
    runtime.DestroyProgram(program);
    return result;
}

void Compare(IRuntime& runtime, const char* source, const Outcome& expected, bool debug,
    const char* label, int errorLine = 0, const char* recovery = "29")
{
    const std::string complete = std::string(source) + "\nexport int Recovery(){return " + recovery + ";}";
    for (bool image : {false, true})
    {

        const Outcome typed = Run(runtime, complete, debug, image, std::string(label) + " typed");
        if (errorLine == 0)
        {

            Check(SameValue(typed, expected), std::string(label) + " expected result");
        }
        else
        {
            // 직접 명령에는 생성 함수 프레임이 없다. 오류 종류와 원본 줄·호출 뒤 상태를 비교한다.
            Check(typed.valid && typed.status == RunStatus::Failed,
                std::string(label) + " fails at runtime");
            Check(!typed.error.ok() && !typed.error.message.empty(),
                std::string(label) + " runtime error category retained");
            if (debug)
            {
                Check(typed.error.line == static_cast<uint32_t>(errorLine), std::string(label) + " typed source line: " + typed.error.message);

                // 기존 원시 이미지 형식은 원본 파일명 목록을 저장하지 않는다. 줄과 호출 프레임은 보존한다.
                const bool sourceMatches = image || typed.error.sourceName == "aggregate-ops.nc";
                Check(sourceMatches && typed.error.message.find("Probe") != std::string::npos,
                    std::string(label) + " direct failure retains source and caller frame; image=" + std::to_string(image) +
                    " source='" + typed.error.sourceName + "' error=" + typed.error.message);
            }
        }
    }
}

bool IsRuntimeCall(OperationCode op)
{
    return op == NOP_CALL || op == NOP_CALL_L || op == NOP_PTRCALL ||
        op == NOP_NATIVECALL || op == OP_NATIVECALL_LINKED || op == NOP_APICALL;
}

bool IsGenericAggregate(OperationCode op)
{
    return op == NOP_CLT_READ || op == NOP_CLT_MOV;
}

// 원본 이미지의 다른 명령·슬롯 배치를 유지한 채 검증할 명령 하나만 바꾼다.
void RejectInstruction(IRuntime& runtime, const std::vector<uint8_t>& bytes, std::size_t index,
    const SVMOperation& changed, const std::string& label, const char* reason = nullptr)
{
    std::vector<uint8_t> malformed = bytes;
    std::memcpy(malformed.data() + sizeof(SNeoVMHeader) + index * sizeof(changed), &changed, sizeof(changed));
    Error error;
    ProgramHandle rejected = runtime.LoadProgram(malformed, &error);
    Check(!rejected && !error.ok() && (!reason || error.message.find(reason) != std::string::npos),
        label + ": " + error.message);
    if (rejected) runtime.DestroyProgram(rejected);
}

void CheckShape(IRuntime& runtime, const char* source, const std::vector<OperationCode>& required,
    bool debug, const char* label)
{
    {
        std::vector<uint8_t> bytes;
        NeoCore::StaticCompileResult checked;
        if (!CompileImage(runtime, source, debug, bytes, checked)) return;
        const auto operations = Operations(bytes);
        for (const auto& op : operations)
        {
            {
                Check(!IsRuntimeCall(op.Code()), std::string(label) + " has no runtime helper/library call");
                Check(!IsGenericAggregate(op.Code()), std::string(label) + " has no generic collection operation; opcode=" +
                    std::to_string(op.Code()) + " operands=" + std::to_string(op.n1) + "," + std::to_string(op.n2) + "," +
                    std::to_string(op.n3) + " flags=" + std::to_string(op.argFlag) + " source=" + checked.loweredSource);
            }
        }
        {
            for (OperationCode expected : required)
            {
                bool found = false;
                for (const auto& op : operations) found = found || op.Code() == expected;
                const AggregateOpInfo* info = GetAggregateOpInfo(expected);
                const TypedOpInfo* scalar = GetTypedOpInfo(expected);
                Check((info || scalar) && found, std::string(label) + " emits " + (info ? info->name : scalar ? scalar->name : "missing metadata"));
            }
        }

        Error error;
        ProgramHandle loaded = runtime.LoadProgram(bytes, &error);
        Check(bool(loaded) && error.ok(), std::string(label) + " dedicated image loads: " + error.message);
        if (loaded) runtime.DestroyProgram(loaded);
        for (std::size_t i = 0; i < operations.size(); ++i)
        {
            const SVMOperation& op = operations[i];
            const bool numberLoad = op.op == NOP_LIST_NUMBER_LOAD ||
                op.op == NOP_MAP_INT_NUMBER_LOAD || op.op == NOP_MAP_STR_NUMBER_LOAD;
            // 정수(0)와 실수(1)는 모두 유효하지만 목적지 슬롯의 선언과 다른 쪽을 쓰면 안 된다.
            if (op.op == NOP_MAP_INT_NUMBER_LOAD || op.op == NOP_MAP_STR_NUMBER_LOAD)
            {
                SVMOperation bad = op;
                bad.op = op.op == NOP_MAP_INT_NUMBER_LOAD ? NOP_MAP_STR_NUMBER_LOAD : NOP_MAP_INT_NUMBER_LOAD;
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " incompatible map key rejected");
            }
            if (numberLoad)
            {
                SVMOperation bad = op;
                bad.argFlag ^= 1;
                Check(GetAggregateOpInfo(bad.Code()) != nullptr, std::string(label) + " alternate numeric load exists");
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " numeric load destination type mismatch rejected");
            }
            if (op.op == NOP_LIST_NUMBER_STORE || op.op == NOP_MAP_INT_NUMBER_STORE || op.op == NOP_MAP_STR_NUMBER_STORE)
            {
                SVMOperation bad = op;
                bad.argFlag ^= 1;
                Check(GetAggregateOpInfo(bad.Code()) != nullptr, std::string(label) + " alternate numeric store exists");
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " numeric store source mismatch rejected");
                bad.SetCode(MakeOperation(op.op, 2u));
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " undefined numeric store rejected");
            }
            // 배열의 원소형만 바꾸고 초기값 또는 쓰기 창과 결과 슬롯은 그대로 둔다.
            if (op.op == NOP_ARRAY_I64_GET || op.op == NOP_ARRAY_I32_GET)
            {
                SVMOperation bad = op;
                bad.op = op.op == NOP_ARRAY_I64_GET ? NOP_ARRAY_I32_GET : NOP_ARRAY_I64_GET;
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " incompatible integer array width rejected");
            }
            if (op.op == NOP_ARRAY_V4_GET || op.op == NOP_ARRAY_QUAT_GET)
            {
                SVMOperation bad = op;
                bad.op = op.op == NOP_ARRAY_V4_GET ? NOP_ARRAY_QUAT_GET : NOP_ARRAY_V4_GET;
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " wrong four-component array read rejected",
                    "Invalid array storage layout");
            }
            const bool arrayOperation = op.op == NOP_ARRAY_NEW || op.op == NOP_ARRAY_SET;
            if (arrayOperation)
            {
                const auto element = static_cast<NeoArrayElementType>(OperationSubCode(op.Code()));
                const bool floating = element == NeoArrayElementType::Float || element == NeoArrayElementType::Float32;
                SVMOperation bad = op;
                if (element == NeoArrayElementType::Vector4 || element == NeoArrayElementType::Quaternion)
                {
                    const auto other = element == NeoArrayElementType::Vector4 ? NeoArrayElementType::Quaternion : NeoArrayElementType::Vector4;
                    bad.SetCode(MakeOperation(op.op, static_cast<unsigned>(other)));
                    RejectInstruction(runtime, bytes, i, bad, std::string(label) + " wrong four-component array type rejected",
                        "Invalid array storage layout");
                }
                if (op.op == NOP_ARRAY_NEW) bad.SetCode(floating ? OP_ARRAY_I64_NEW : OP_ARRAY_F64_NEW);
                else bad.SetCode(floating ? OP_ARRAY_I64_SET : OP_ARRAY_F64_SET);
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " mismatched array element type rejected");
            }
            // 같은 차원의 덧셈과 곱셈은 오른쪽 피연산자의 타입이 서로 다르다.
            if (op.Code() == OP_V2_ADD || op.Code() == OP_V3_ADD || op.Code() == OP_V4_ADD)
            {
                SVMOperation bad = op;
                bad.SetCode(MakeOperation(op.op, static_cast<unsigned>(VectorOp::Mul)));
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " vector instead of scalar multiplier rejected");
            }
            if (IsCellOperation(op.op))
            {
                // 생성·읽기·쓰기는 서로 다른 기본 명령이며, 이전의 세부 코드도 허용하지 않는다.
                Check(OperationSubCode(op.Code()) == 0, std::string(label) + " cell opcode has no sub-operation");
                for (unsigned sub = 1; sub <= NEOS_OP_SUB_MASK; ++sub)
                {
                    SVMOperation bad = op;
                    bad.SetCode(MakeOperation(op.op, sub));
                    RejectInstruction(runtime, bytes, i, bad, std::string(label) + " invalid cell sub-operation rejected");
                }
                // 셀 자리(생성 n1, 읽기 n2, 쓰기 n3)에 같은 명령의 벡터 슬롯을 넣는다.
                SVMOperation bad = op;
                const u8 cellFlag = op.op == NOP_CELL_NEW ? NEOS_ARG_N1_LOCAL :
                    op.op == NOP_CELL_GET ? NEOS_ARG_N2_LOCAL : NEOS_ARG_N3_LOCAL;
                const u8 valueFlag = op.op == NOP_CELL_GET ? NEOS_ARG_N1_LOCAL : NEOS_ARG_N2_LOCAL;
                if (op.op == NOP_CELL_NEW) bad.n1 = op.n2;
                else if (op.op == NOP_CELL_GET) bad.n2 = op.n1;
                else bad.n3 = op.n2;
                bad.argFlag = static_cast<u8>((bad.argFlag & ~cellFlag) | ((op.argFlag & valueFlag) ? cellFlag : 0));
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " vector used as a cell rejected");
            }
            // 기본 명령이 유효해도 등록되지 않은 세부 명령은 로드할 수 없다.
            if (arrayOperation || numberLoad || IsVectorOperation(op.op))
            {
                SVMOperation bad = op;
                bad.argFlag |= NEOS_OP_SUB_MASK;
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " unknown sub-operation rejected");
            }
            const AggregateOpInfo* info = GetAggregateOpInfo(op.Code());
            if (!info || info->shape != AggregateOpShape::Window) continue;
            for (int change = 0; change < 3; ++change)
            {
                SVMOperation bad = op;
                if (change == 0) bad.argFlag &= ~NEOS_ARG_N2_LOCAL;
                else if (change == 1) bad.n2 = 32767;
                else bad.n3 = static_cast<decltype(bad.n3)>(info->controlMax + 1);
                RejectInstruction(runtime, bytes, i, bad, std::string(label) + " invalid input window/control rejected");
            }
        }
    }
}

// IR이 가리키는 등록 항목과 이미지의 메서드 호출 명령을 모두 확인한다.
void CheckApiShape(IRuntime& runtime, const char* source, const std::vector<const char*>& keys, bool debug, const char* label)
{
    std::vector<uint8_t> bytes;
    NeoCore::StaticCompileResult checked;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    for (const char* key : keys)
    {
        const int index = NeoCore::FindCoreApiIndex(key);
        Check(index >= 0, std::string(label) + " uses a registered API: " + key);
        bool found = false;
        for (const auto& node : checked.typedIR.nodes)
            if (node.op == NeoCore::IROp::BuiltinCall && node.functionIndex == static_cast<std::size_t>(index)) found = true;
        Check(found,
            std::string(label) + " lowers " + key + " to an API call");
    }
    bool called = false;
    for (const auto& op : Operations(bytes))
    {
        called = called || op.Code() == NOP_PTRCALL;
        Check(!GetAggregateOpInfo(op.Code()) || GetAggregateOpInfo(op.Code())->shape != AggregateOpShape::Binary ||
            std::string(GetAggregateOpInfo(op.Code())->suffix).find("contains") == std::string::npos,
            std::string(label) + " has no dedicated membership instruction");
    }
    Check(called, std::string(label) + " emits linked API calls");
    Error error;
    ProgramHandle loaded = runtime.LoadProgram(bytes, &error);
    Check(bool(loaded) && error.ok(), std::string(label) + " image links its API names: " + error.message);
    if (loaded) runtime.DestroyProgram(loaded);
}

// 함수형 내장 호출은 이미지에서는 이름을 보관하고, 연결한 명령에서만 본체 번호를 쓴다.
void CheckNativeCallShape(IRuntime& runtime, bool debug)
{
    const char* source = "import math; export float Probe(){math.srand(42);return math.sqrt(81.0);}";
    Compare(runtime, source, Float(9), debug, "native call with and without a result");
    std::vector<uint8_t> bytes;
    NeoCore::StaticCompileResult checked;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    std::string error;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()), &error);
    Check(program != nullptr, "native call image loads: " + error);
    if (!program) return;
    const auto saved = Operations(bytes);
    int calls = 0;
    for (std::size_t i = 0; i < saved.size(); ++i)
    {
        const SVMOperation& op = saved[i];
        if (op.Code() != NOP_NATIVECALL) continue;
        ++calls;
        const SVMOperation& linked = program->code[i];
        Check(linked.Code() == OP_NATIVECALL_LINKED && op.n1 >= 0 &&
            static_cast<std::size_t>(op.n1) < program->staticValues.size() &&
            NeoCore::FindCoreApiIndex(program->staticValues[op.n1]._str) == linked.n1,
            "native image name resolves to a runtime API index");
        DebugInstructionFormatContext context;
        context.operand = [](int) { return std::string("slot"); };
        std::string text;
        context.operation = &op;
        Check(FormatDebugOperation(context, text) && text.find("PCA2 ") == 0, "native image listing");
        context.operation = &linked;
        Check(FormatDebugOperation(context, text) && text.find("NCAL ") == 0 &&
            text.find(program->staticValues[op.n1]._str) != std::string::npos, "linked native listing");
        RejectInstruction(runtime, bytes, i, linked, "image cannot supply linked native index");
        SVMOperation bad = op;
        bad.argFlag |= NEOS_ARG_N1_LOCAL;
        bad.n1 = 0;
        RejectInstruction(runtime, bytes, i, bad, "native name must be a constant");
        bad = op;
        bad.n2 = -1;
        RejectInstruction(runtime, bytes, i, bad, "negative native argument count rejected");
    }
    Check(calls == 2, "both native call forms emitted");
    program->Release();
}

// 네이티브 속성은 타입 검사한 호출로만 접근한다. 컬렉션의 소유자를 첫 인자로 바꿔 읽기와 쓰기를 확인한다.
void CheckNativeAccess(IRuntime& runtime, bool debug)
{
    const char* source =
        "import system;export string Probe(TimeSpan span,list<string> items){items[0]=\"ok\";return items[0];}";
    std::vector<uint8_t> bytes;
    NeoCore::StaticCompileResult checked;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    const auto ops = Operations(bytes);
    bool read = false, write = false;
    for (std::size_t i = 0; i < ops.size(); ++i)
    {
        SVMOperation op = ops[i];
        if (op.op != NOP_CLT_READ && op.op != NOP_CLT_MOV) continue;
        if (op.op == NOP_CLT_READ) read = true;
        else write = true;
        op.argFlag |= NEOS_ARG_N1_LOCAL;
        op.n1 = 1;
        RejectInstruction(runtime, bytes, i, op,
            op.op == NOP_CLT_READ ? "native owner rejected for read" : "native owner rejected for write",
            "Invalid native collection access");
    }
    Check(read && write, "native access fixture covers collection reads and writes");
}

// 할당 종류는 목적 슬롯과 일치해야 하고, 숫자 범위만 로드할 때 전용 명령으로 펼친다.
void CheckAllocationAndRangeShapes(IRuntime& runtime, bool debug)
{
    const char* source =
        "int I(int x,int lo,int hi){if(x<lo||x>hi)return -1;if(x>=lo&&x<=hi)return 1;return 0;}"
        "int F(float x,float lo,float hi){if(x<lo||x>hi)return -1;if(x>=lo&&x<=hi)return 1;return 0;}"
        "int S(string x,string lo,string hi){if(x<lo||x>hi)return -1;if(x>=lo&&x<=hi)return 1;return 0;}"
        "export int Probe(){list<int> xs=[7,8];map<int,int> ys={1:2};"
        "return xs[0]+ys[1]+I(2,1,3)+F(2.0,1.0,3.0)+S(\"b\",\"a\",\"c\")+S(\"x\",\"a\",\"c\");}";
    Compare(runtime, source, Int(11), debug, "list/map allocation and numeric/string ranges");
    std::vector<uint8_t> bytes;
    NeoCore::StaticCompileResult checked;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    std::string error;
    CNeoVMProgram* program = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()), &error);
    Check(program != nullptr, "allocation and range image loads: " + error);
    if (!program) return;

    for (const auto& plan : program->allocations)
        Check(plan.layout && (plan.layout->map.Fixed() || plan.layout->list.role != ListRole::Unbound),
            "standalone allocation has a fixed layout");
    Check(program->ValidateCollectionLayouts(checked.types), "linked collection layouts");
    const OperationCode expected[] = {OP_TABLE_ALLOC, OP_LIST_ALLOC, OP_JMP_RANGE_INSIDE, OP_JMP_RANGE_OUTSIDE,
        NOP_RT_JMP_I64_RANGE_INSIDE, NOP_RT_JMP_I64_RANGE_OUTSIDE,
        NOP_RT_JMP_F64_RANGE_INSIDE, NOP_RT_JMP_F64_RANGE_OUTSIDE};
    const auto saved = Operations(bytes);
    for (const auto code : expected)
    {
        bool found = false;
        for (std::size_t i = 0; i < saved.size(); ++i)
        {
            const SVMOperation& op = saved[i];
            const SVMOperation& live = program->code[i];
            if (live.Code() != code) continue;
            found = true;
            if (op.op == NOP_CLT_ALLOC)
            {
                Check(live.n23 < 0 && program->Allocation(live).count == op.n23, "allocation count bound at load");
                const auto& layout = *program->Allocation(live).layout;
                if (live.Code() == OP_TABLE_ALLOC)
                    Check(layout.map.key == VAR_INT && layout.map.value == VAR_INT, "map allocation resolves both types");
                else
                    Check(layout.list.element == VAR_INT, "list allocation resolves the element type");
                SVMOperation missing = live;
                Check(!NormalizeRuntimeOp(missing), "a linked allocation needs its program");
                SVMOperation bad = op;
                bad.SetCode(op.Code() == OP_TABLE_ALLOC ? OP_LIST_ALLOC : OP_TABLE_ALLOC);
                RejectInstruction(runtime, bytes, i, bad, "allocation must match destination type");
                bad = op;
                bad.n23 = -1;
                RejectInstruction(runtime, bytes, i, bad, "negative allocation count rejected");
            }
            SVMOperation normalized = live;
            NormalizeRuntimeOp(normalized, program);
            Check(std::memcmp(&normalized, &op, sizeof(op)) == 0, "allocation or range restores image encoding");
            DebugInstructionFormatContext context;
            context.program = program;
            context.operation = &live;
            context.operand = [](int) { return std::string("slot"); };
            context.jumpLabel = [](int) { return std::string(); };
            const char* name = op.Code() == OP_TABLE_ALLOC ? "Table Alloc " : op.Code() == OP_LIST_ALLOC ? "List Alloc " :
                op.Code() == OP_JMP_RANGE_INSIDE ? "JRIN " : "JROT ";
            std::string text;
            Check(FormatDebugOperation(context, text) && text.find(name) == 0, std::string("linked listing: ") + name);
            if (live.op == NOP_CLT_ALLOC)
                Check(text == std::string(name) + "slot, " + std::to_string(op.n23), "listing restores allocation size");
        }
        Check(found, "expected allocation or range instruction " + std::to_string(code));
    }
    program->Release();
}

static void CheckFixedWrites()
{
    CNeoVM vm;
    BoundaryValue a(VAR_LIST), m(VAR_MAP), n(VAR_MAP), f(VAR_FLOAT);
    f._float = 1.5;
    a._lst = vm.ListAlloc(1, ListLayout(ListRole::Sequence, VAR_INT));
    m._tbl = vm.TableAlloc(0, MapLayout(VAR_STRING, VAR_INT));
    n._tbl = vm.TableAlloc(0, MapLayout(VAR_INT, VAR_FLOAT));
    BoundaryValue seven(static_cast<NS_INT>(7)), key;
    vm.Var_SetStringA(&key, "k");
    Check(a._lst->SetValue(0, &seven) && !a._lst->SetValue(0, &f) && !a._lst->InsertLast(&f) && a._lst->At(0)->_int == 7
        && a._lst->GetCount() == 1, "fixed list rejects incompatible writes");
    BoundaryValue v(static_cast<NS_INT>(8));
    Check(m._tbl->Insert(&key, &v) && !m._tbl->Insert(&key, &f) && m._tbl->Find(&key)->_int == 8,
        "wrong map value preserves the old entry");
    vm.Var_SetStringA(&key, "bad");
    Check(!n._tbl->Insert(&key, &f) && n._tbl->GetCount() == 0 && vm.StringFind("bad") == nullptr,
        "wrong key never reaches interning");
    vm.Var_Release(&key);
    vm.FreeList(a._lst);
    vm.FreeTable(m._tbl);
    vm.FreeTable(n._tbl);
}

static void CheckBulkResize()
{
    ListInfo a;
    a._mutationVersion = 0;
    a._layout = ListLayout(ListRole::Sequence, VAR_INT);
    a.InitInlineBucket();
    BoundaryValue seed(static_cast<NS_INT>(17));
    Check(a.ResizeFilled(4, &seed) && a.ResizeFilled(1000, a.At(0)) && a.At(999)->_int == 17
        && a._mutationVersion == 2, "one structural change per bulk resize, including aliased growth");
    a.Free();
}

static void CheckSparseHashes()
{
    CNeoVM vm;
    auto* map = vm.TableAlloc(0, MapLayout(VAR_INT, VAR_INT));
    auto* set = vm.SetAlloc(VAR_INT);
    const int n = 16384;
    for (int i = 0; i < n; ++i)
    {
        BoundaryValue key(static_cast<NS_INT>(i));
        Check(map->Insert(&key, &key) && set->Insert(&key), "grow both hash tables");
    }
    const int capacity = map->_BucketCapa;
    Check(capacity == 2 * n && set->_BucketCapa == capacity, "large initial capacity");
    const auto* survivor = map->FindInt(n - 1).Data();
    for (int i = 0; i < n - 1; ++i)
    {
        BoundaryValue key(static_cast<NS_INT>(i));
        const u32 mapVersion = map->_mutationVersion, setVersion = set->_mutationVersion;
        map->Remove(&key);
        set->Remove(&key);
        Check(map->_mutationVersion == mapVersion + 1 && set->_mutationVersion == setVersion + 1,
            "one mutation per removal including a shrink");
        const int left = n - i - 1;
        if (left == capacity / 8 + 1)
            Check(map->_BucketCapa == capacity && set->_BucketCapa == capacity, "retain capacity above shrink threshold");
        if (left == capacity / 8)
        {
            Check(map->_BucketCapa == left * 2 && set->_BucketCapa == left * 2, "shrink to half full");
            auto* mapBuckets = map->_Bucket;
            auto* setBuckets = set->_Bucket;
            for (int repeat = 0; repeat < 64; ++repeat)
            {
                Check(map->Insert(&key, &key) && set->Insert(&key), "reinsert at the old shrink threshold");
                map->Remove(&key);
                set->Remove(&key);
                Check(map->_Bucket == mapBuckets && set->_Bucket == setBuckets,
                    "small changes after a shrink reuse both bucket arrays");
            }
        }
    }
    BoundaryValue last(static_cast<NS_INT>(n - 1)), zero(static_cast<NS_INT>(0));
    Check(map->GetCount() == 1 && set->GetCount() == 1 && map->_BucketCapa <= 32 && set->_BucketCapa <= 32,
        "one survivor no longer retains peak capacity");
    Check(map->FindInt(n - 1).Data() == survivor && survivor->_int == n - 1 && set->Find(&last),
        "rehashing preserves entry storage and membership");
    auto mi = map->FirstNode();
    auto si = set->FirstNode();
    Check(mi._pTableNode && si._pSetNode && !map->NextNode(mi) && !set->NextNode(si), "one survivor in each traversal");
    Check(map->Insert(&zero, &zero) && set->Insert(&zero) && map->FirstNode()._pTableNode == map->_Bucket &&
        set->FirstNode()._pSetNode == set->_Bucket, "new earlier slot is visible after iteration");

    map->Reserve(n);
    set->Reserve(n);
    BoundaryValue absent(static_cast<NS_INT>(99));
    map->Remove(&absent);
    set->Remove(&absent);
    Check(map->_BucketCapa == capacity && set->_BucketCapa == capacity, "failed removal keeps reserved capacity");
    map->Clear();
    set->Clear();
    Check(!map->_Bucket && !set->_Bucket && !map->_BucketCapa && !set->_BucketCapa, "clear releases large storage");
    for (int i = 0; i < 3; ++i)
    {
        Check(map->Insert(&last, &last) && set->Insert(&last), "reuse after clear");
        map->Clear();
        set->Clear();
        Check(map->_BucketCapa == 2 && set->_BucketCapa == 2, "clear reuses small storage");
    }
    map->Reserve(n);
    set->Reserve(n);
    Check(map->Insert(&last, &last) && set->Insert(&last), "sparse reserved table");
    map->Remove(&last);
    set->Remove(&last);
    Check(!map->_Bucket && !set->_Bucket, "last removal releases oversized storage");
    vm.FreeTable(map);
    vm.FreeSet(set);
}

static void CheckHashOwnership()
{
    CNeoVM vm;
    BoundaryValue number(static_cast<NS_INT>(13));
    bool rejectedMap = false;
    try { vm.TableAlloc(0, MapLayout()); } catch (const std::logic_error&) { rejectedMap = true; }
    Check(rejectedMap, "unbound map allocation rejected");
    for (const auto type : {VAR_NONE, VAR_BOOL, VAR_FLOAT, VAR_VEC, VAR_VEC3, VAR_VEC4, VAR_LIST, VAR_MAP, VAR_SET})
    {
        bool rejectedSet = false;
        try { vm.SetAlloc(type); } catch (const std::logic_error&) { rejectedSet = true; }
        Check(rejectedSet, "set elements are int or string");
    }
    for (int policy = 0; policy < 4; ++policy)
    {
        const bool stringKey = (policy & 1);
        const bool stringValue = (policy & 2);
        const MapLayout layout = MapLayout(stringKey ? VAR_STRING : VAR_INT, stringValue ? VAR_STRING : VAR_INT);
        Check(layout.keyPolicy == (stringKey ? StoragePolicy::String : StoragePolicy::Payload) &&
            layout.valuePolicy == (stringValue ? StoragePolicy::String : StoragePolicy::Payload),
            "key and value policies are independent");
        auto* map = vm.TableAlloc(0, layout);
        for (int action = 0; action < 3; ++action)
        {
            BoundaryValue key(VAR_STRING), value(VAR_STRING);
            if (stringKey) key._str = vm.StringIntern("owned key");
            if (stringValue) value._str = vm.StringIntern("owned value");
            ValueRef k = stringKey ? &key : &number;
            ValueRef v = stringValue ? &value : &number;
            Check(map->Insert(k, v) && map->Find(k), "lookup before map cleanup");
            if (stringKey) Check(!map->FindInt(13), "integer lookup misses a string key");
            else if (stringValue) Check(!map->FindString(value._str), "string lookup misses an integer key");
            if (action == 0) map->Remove(k);
            else if (action == 1) map->Clear();
            else vm.FreeTable(map);
            Check(!vm.StringFind("owned key") && !vm.StringFind("owned value"), "release owned map slots");
            if (action < 2) Check(map->GetCount() == 0, "reusable map after cleanup");
        }
    }
    for (const auto type : {VAR_INT, VAR_STRING})
    {
        auto* set = vm.SetAlloc(type);
        for (int action = 0; action < 3; ++action)
        {
            BoundaryValue key(VAR_STRING);
            if (type != VAR_INT) key._str = vm.StringIntern("owned element");
            ValueRef k = type == VAR_INT ? &number : &key;
            Check(set->Insert(k) && set->Find(k), "lookup before set cleanup");
            if (action == 0) set->Remove(k);
            else if (action == 1) set->Clear();
            else vm.FreeSet(set);
            Check(!vm.StringFind("owned element"), "release owned set element");
            if (action < 2) Check(set->GetCount() == 0, "reusable set after cleanup");
        }
    }
    auto* map = vm.TableAlloc(256, MapLayout(VAR_INT, VAR_INT));
    auto* set = vm.SetAlloc(VAR_INT);
    set->Reserve(256);
    std::vector<NS_INT> keys;
    for (NS_INT i = 1; i <= 65535 && keys.size() < 24; ++i)
    {
        if ((HashIntegerKey(i) & (map->_HashBase | set->_HashBase)) != 0) continue;
        BoundaryValue field(i);
        Check(map->Insert(&field, &field) && set->Insert(&field), "insert colliding keys");
        keys.push_back(i);
    }
    Check(keys.size() == 24, "form a long chain of fixed keys");
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        BoundaryValue k(keys[i]);
        auto value = map->FindInt(keys[i]);
        Check(value && value->_int == keys[i] && set->Find(&k), "fixed key collision lookup");
        const bool remove = i % 2 == 0;
        if (remove) { map->Remove(&k); set->Remove(&k); }
        Check(bool(map->FindInt(keys[i])) == !remove && set->Find(&k) == !remove, "fixed key collision removal");
    }
    vm.FreeTable(map);
    vm.FreeSet(set);
}

static void CheckDeclarationLifetime(IRuntime& runtime, bool debug)
{
    const char* source = "string label=\"global\";export int Probe(fn(int)->int f,string s){return f(3);}";
    NeoCore::StaticCompileResult checked;
    std::vector<uint8_t> bytes;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    CNeoVMProgram* image = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(image != nullptr, "slot table image loads");
    if (!image) return;
    if (!debug)
    {
        for (const auto& f : image->functions)
            for (const auto& entry : f._storage)
                Check(entry.slot <= f._argsCount, "non-debug locals expire after linking");
    }
    const int index = image->FindFunction("Probe");
    Check(index >= 0, "export with typed arguments");
    if (index >= 0)
    {
        const auto& f = image->functions[index];
        Check(f.Declaration(0) == VAR_INT && f.Declaration(1) == ValueRef::CallableStorageType()
            && f.Declaration(2) == VAR_STRING, "result, callable and string declarations");
    }
    image->Release();
}

// 이미지의 논리 인자 수와 로더가 계산한 물리 슬롯 수를 따로 확인한다.
static void CheckArgumentRuns(IRuntime& runtime, bool debug)
{
    const char* source =
        "float Combine(Vector3 a,Vector4 b,float x){return a.z+b.w+x;}"
        "float Forward(Vector3 a,Vector4 b,float x){return Combine(a,b,x);}"
        "float Tail(float x,Vector3 a,Vector4 b){return Combine(a,b,x);}"
        "float Spread(Vector3 a,float x,Vector4 b){return Combine(a,b,x);}"
        "export float Block(){return Forward(Vector3(1,2,3),Vector4(4,5,6,7),8);}"
        "export float BlockTail(){return Tail(9,Vector3(1,2,4),Vector4(4,5,6,8));}"
        "export float Scattered(){return Spread(Vector3(1,2,5),10,Vector4(4,5,6,9));}";
    NeoCore::StaticCompileResult checked;
    std::vector<uint8_t> bytes;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    for (const auto& op : Operations(bytes))
        if (op.op == NOP_PREPARE_CALL)
            Check(!op.argFlag && !op.n23, "copy span is runtime-only");

    CNeoVMProgram* image = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(image != nullptr, "argument run image loads");
    if (!image) return;
    bool block = false, tail = false, scattered = false;
    for (const auto& op : image->code)
    {
        if (op.op != NOP_PREPARE_CALL) continue;
        if (debug) Check(!op.argFlag && !op.n23, "debug image steps through individual copies");
        if (op.n2 != 3) continue;
        if (op.argFlag == 3 && op.n3 == 5) block = true;
        if (op.argFlag == 2 && op.n3 == 4) tail = true;
        if (op.argFlag == 0 && op.n3 == 3) scattered = true;
    }
    if (!debug) Check(block && tail && scattered, "mixed-width runs and scattered vector fallback");
    image->Release();

    Error error;
    const auto program = runtime.LoadProgram(bytes, &error);
    Check(bool(program), "argument run program loads");
    if (!program) return;
    const auto instance = runtime.CreateInstance(program);
    Check(bool(instance), "argument run instance");
    if (instance)
    {
        Check(SameValue(Invoke(runtime, instance, "Block"), Float(18)), "contiguous vector and number arguments");
        Check(SameValue(Invoke(runtime, instance, "BlockTail"), Float(21)), "separate scalar after vector run");
        Check(SameValue(Invoke(runtime, instance, "Scattered"), Float(24)), "scattered vector arguments");
        auto call = runtime.Call(instance, "BlockTail");
        Check(call.timeout(1000).invoke() == RunStatus::Completed && call.retFloat() == 21,
            "controlled mode copies each argument");
    }
    if (instance) runtime.DestroyInstance(instance);
    runtime.DestroyProgram(program);
}

static void CheckVectorStorage(IRuntime& runtime, bool debug)
{
    const char* source =
        "Vector2 uv=Vector2(4,5);Vector3 dir=Vector3(0,0,6);int id=3;"
        "struct Row{Vector3 p;int n;Vector2 v;Quaternion q;string name;};"
        "export Quaternion Mix(Vector2 v,Vector3 p,int n,Vector4 c){"
        "Row r=Row(p,n,v,Quaternion(c.w,c.x,c.y,c.z),\"x\");return r.q;}"
        "export Quaternion Probe(){return Mix(uv,dir,id,Vector4(1,2,3,4));}";
    NeoCore::StaticCompileResult checked;
    std::vector<uint8_t> bytes;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    CNeoVMProgram* image = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(image != nullptr, "mixed-width slot image loads");
    if (!image) return;
    Check(image->ValidateCollectionLayouts(checked.types), "collection bindings match declarations");
    const int index = image->FindFunction("Mix");
    Check(index >= 0, "mixed-width function layout");
    if (index >= 0)
    {
        const auto& f = image->functions[index];
        Check(f.cells[0] == 0 && f.cells[1] == 2 && f.cells[2] == 3 && f.cells[3] == 5 &&
            f.cells[4] == 6 && f.cells[5] == 8, "return value and parameters use declared widths");
        Check(f.Declaration(1) == VAR_VEC && f.Declaration(2) == VAR_VEC3 && f.Declaration(3) == VAR_INT
            && f.Declaration(4) == VAR_VEC4, "signature uses logical parameter indices");
    }
    bool record = false;
    for (const auto& item : image->collectionLayouts)
    {
        const auto& layout = item.second.list;
        const auto& fields = layout.record;
        if (!fields || fields->fields != std::vector<VAR_TYPE>{VAR_VEC3, VAR_INT, VAR_VEC, VAR_VEC4, VAR_STRING}) continue;
        record = true;
        Check(!layout.direct && layout.rowSlots == 3 && fields->cells == 7,
            "mixed-width record has three single-slot fields and two wide vectors");
        Check(fields->offsets == std::vector<int>{3, 0, 1, 5, 2},
            "single-slot fields precede wide vectors in physical storage");
        Check(fields->owned == std::vector<int>{4},
            "only reference fields own storage in a mixed-width record");
    }
    Check(record, "mixed-width record retains field types in declaration order");
    Check(image->globalCells.Size() == image->ConstantBase() + 1, "only Vector3 widens these globals");
    image->Release();

    CNeoVM vm;
    BoundaryValue text(VAR_STRING);
    Check(text.IsAllocType() && !text.IsVector() && text.VectorComponentCount() == 0
        && ValueRef::AcceptsStorage(VAR_STRING, VAR_NONE), "strings start the nullable owned range");
    for (VAR_TYPE type : {VAR_VEC, VAR_VEC3, VAR_VEC4})
    {
        BoundaryValue vector(type);
        Check(vector.IsVector() && !vector.IsAllocType() && !ValueRef::AcceptsStorage(type, VAR_NONE),
            "inline vectors are non-nullable values");
        VarInfo cells[2];
        cells[1]._vecXY[0] = 7;
        cells[1]._vecXY[1] = 9;
        ValueRef v(cells, type);
        auto* list = vm.ListAlloc(2, ListLayout(ListRole::Sequence, type));
        Check(list->At(1).Data() - list->At(0).Data() == (type == VAR_VEC ? 1 : 2),
            "typed list stride matches dimension");
        if (type == VAR_VEC) cells[0]._vecXY[0] = 4;
        if (type == VAR_VEC3) cells[1]._vecXY[1] = 0;
        Check(list->PlainElements() && list->SetValue(1, v), "fixed vectors need no per-element release");
        Check(list->ResizeFilled(17, list->At(1)) && list->InsertLast(list->At(1)),
            "copy a vector fill and append across list growth");
        for (int i = 1; i < 18; ++i)
            Check(list->At(i).GetType() == type && std::memcmp(list->DataAt(i), cells,
                SlotWidth(type) * sizeof(VarInfo)) == 0, "copy both slots of each vector");
        Check(list->Remove(3), "remove a vector from the middle");
        list->Resize(2);
        list->Resize(17);
        Check(std::memcmp(list->DataAt(1), cells, SlotWidth(type) * sizeof(VarInfo)) == 0,
            "shrink preserves the preceding vector");
        for (int i = 2; i < 17; ++i)
            for (int lane = 0; lane < SlotWidth(type); ++lane)
                Check(list->DataAt(i)[lane]._int == 0, "regrown vector slots start clear");
        vm.FreeList(list);
        cells[0]._int = 0;
        auto* map = vm.TableAlloc(0, MapLayout(VAR_INT, type));
        Check(map->_layout.valuePolicy == (type == VAR_VEC ? StoragePolicy::Payload : StoragePolicy::Vec) &&
            ListLayout(ListRole::Sequence, type).elementPolicy == map->_layout.valuePolicy,
            "list and map layouts bind the same vector copy width");
        BoundaryValue key(static_cast<NS_INT>(7));
        Check(map->Insert(&key, v), "typed vector map insertion");
        ValueRef stored = map->FindInt(7);
        v.ClearType();
        Check(stored && stored.GetType() == type && !stored.IsAllocType() && !stored.IsBoundary(),
            "map keeps an inline value even with a zero first slot");
        if (stored && type != VAR_VEC)
            Check(stored.VectorComponent(2) == 7 && (type == VAR_VEC3 || stored.VectorComponent(3) == 9),
                "map owns an independent second slot");
        Check(cells[1]._vecXY[0] == (type == VAR_VEC ? 7 : 0), "clear respects the value width");
        vm.FreeTable(map);
    }
}

static void ForEachLayouts(IRuntime& runtime, bool debug)
{
    const char* source =
        "export int Probe(array<int> a,array32<int> b,array32<float> c,array<bool> d,array<Vector3> e,"
        "list<Vector4> f,map<int,Vector3> g,set<int> h,set<string> j,string l,map<int,string> m,"
        "map<int,float> n,list<string> o,list<int> p){int s=0;"
        "foreach(int v in a)s+=v;foreach(int v in b)s+=v;foreach(float v in c)s+=int(v);"
        "foreach(bool v in d)if(v)s++;foreach(Vector3 v in e)s+=int(v.z);"
        "foreach(Vector4 v in f)s+=int(v.w);foreach(int k,Vector3 v in g)s+=k+int(v.z);"
        "foreach(int v in h)s+=v;foreach(string v in j)if(v==\"x\")s++;"
        "foreach(string v in l)if(v==\"x\")s++;foreach(int k,string v in m)if(v==\"x\")s+=k;"
        "foreach(int k,float v in n)s+=k+int(v);foreach(string v in o)if(v==\"x\")s++;foreach(int v in p)s+=v;return s;}";
    std::vector<uint8_t> bytes;
    NeoCore::StaticCompileResult checked;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    const auto saved = Operations(bytes);
    CNeoVMProgram* image = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(image != nullptr, "load foreach layout fixture");
    if (!image) return;
    std::vector<ForEachPath> paths;
    for (std::size_t i = 0; i < saved.size(); ++i)
    {
        if (saved[i].op != NOP_JMP_FOREACH) continue;
        SVMOperation op = image->code[i];
        paths.push_back(static_cast<ForEachPath>(op.argFlag & NEOS_OP_SUB_MASK));
        // Text는 번호가 0이라 저장 이미지의 명령과 같고 되돌릴 비트가 없다.
        const bool restored = NormalizeRuntimeOp(op, image);
        Check(saved[i].Code() == NOP_JMP_FOREACH && restored == (paths.back() != ForEachPath::Text) &&
            op.argFlag == saved[i].argFlag && op.op == saved[i].op, "restore foreach flags for listings");
    }
    Check(paths == std::vector<ForEachPath>{ForEachPath::ArraySlot, ForEachPath::ArrayInt32,
        ForEachPath::ArrayFloat32, ForEachPath::ArrayBit, ForEachPath::ArrayWide, ForEachPath::ListWide,
        ForEachPath::MapWide, ForEachPath::SetScalar, ForEachPath::Set, ForEachPath::Text, ForEachPath::Map,
        ForEachPath::MapScalar, ForEachPath::List, ForEachPath::ListScalar}, "foreach binds declared layouts");
    const std::set<ForEachPath> covered(paths.begin(), paths.end());
    for (unsigned i = 0; i < static_cast<unsigned>(ForEachPath::Count); ++i)
        Check(covered.count(static_cast<ForEachPath>(i)) == 1, "every foreach path is bound");
    image->Release();
}

// contains의 결과·키 타입은 로더가 확인한다. 실행 중에는 수신자가 null인지만 본다.
static void SetContainsLayouts(IRuntime& runtime, bool debug)
{
    const char* source = "import system;enum Kind{A,B};set<int> g=set<int>([1]);"
        "export int Probe(set<int> a,set<string> b,set<Kind> c,map<int,set<string>> d,int n,string s){int r=0;"
        "if(a.contains(n))r++;if(b.contains(s..\"x\"))r++;if(c.contains(Kind.B))r++;if(d[n].contains(s))r++;"
        "if(g.contains(a.contains(n)?1:2))r++;b.contains(s);a.add(n);b.remove(s);return r+a.len();}";
    std::vector<uint8_t> bytes;
    NeoCore::StaticCompileResult checked;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    CNeoVMProgram* image = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(image != nullptr, "load set lookup fixture");
    if (!image) return;
    int bound = 0, common = 0;
    for (const auto& op : image->code)
    {
        if (op.op != NOP_APICALL) continue;
        const auto path = static_cast<ReceiverPath>(op.argFlag & NEOS_OP_SUB_MASK);
        const bool contains = !std::strcmp(CNeoVM::ApiName(op.n2), "set.contains");
        Check(contains == (path == ReceiverPath::SetContains), "only set lookups take the direct path");
        ++(contains ? bound : common);
    }
    Check(bound == 7 && common == 3, "bind int, enum, string, nested, global and discarded set lookups");
    image->Release();
}

static void ArrayAndSetLayouts(IRuntime& runtime, bool debug)
{
    const char* source = "export int Probe(array<int> a,array32<int> b,set<int> c,set<string> d){"
        "return a[0]+b[0]+c.len()+d.len();}";
    NeoCore::StaticCompileResult checked;
    std::vector<uint8_t> bytes;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    CNeoVMProgram* image = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(image && image->ValidateCollectionLayouts(checked.types), "standalone array and set bindings");
    if (!image) return;
    bool full = false, narrow = false, integers = false, strings = false;
    for (auto& entry : image->collectionLayouts)
    {
        auto& layout = entry.second;
        if (layout.isArray && layout.arrayElement == NeoArrayElementType::Int) full = true;
        if (layout.isArray && layout.arrayElement == NeoArrayElementType::Int32)
        {
            narrow = true;
            layout.arrayElement = NeoArrayElementType::Int;
            Check(!image->ValidateCollectionLayouts(checked.types), "array storage width must match registry");
            layout.arrayElement = NeoArrayElementType::Int32;
        }
        if (layout.setElement == VAR_INT) integers = true;
        if (layout.setElement == VAR_STRING)
        {
            strings = true;
            layout.setElement = VAR_INT;
            Check(!image->ValidateCollectionLayouts(checked.types), "set key must match registry");
            layout.setElement = VAR_STRING;
        }
    }
    Check(full && narrow && integers && strings, "standalone image preserves both widths and both key kinds");
    image->Release();
}

static void ListLayouts(IRuntime& runtime, bool debug)
{
    const char* source = "struct R{int n;string s;};export int Probe(){list<int> a=[3];R r=R(a[0],\"x\");return r.n;}";
    NeoCore::StaticCompileResult checked;
    std::vector<uint8_t> bytes;
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    CNeoVMProgram* image = CNeoVMProgram::Create(bytes.data(), static_cast<int>(bytes.size()));
    Check(image && !image->collectionLayouts.empty(), "standalone storage contracts");
    if (!image) return;
    Check(image->ValidateCollectionLayouts(checked.types), "collection bindings match declarations");
    ListInfo list;
    list._mutationVersion = 0;
    list._layout = ListLayout(ListRole::Sequence, VAR_INT);
    list.InitInlineBucket();
    Check(list._layout.direct && list._layout.element == VAR_INT && sizeof(list._Bucket[0]) == 8, "inline numeric storage");
    Check(ListLayout(ListRole::Sequence, VAR_LIST).direct && ListLayout(ListRole::Sequence, VAR_VEC).direct &&
        !ListLayout(ListRole::Sequence, VAR_VEC3).direct && !ListLayout().direct, "direct indexing follows storage width");
    for (int i = 0; i < 4; ++i) { BoundaryValue v(static_cast<NS_INT>(i)); list.InsertLast(&v); }
    list.InsertLast(list.At(2));
    Check(list._layout.element == VAR_INT && !list.IsInlineBucket() && list.At(4)->_int == 2, "dense growth from an alias");
    list.Free();
    bool sequence = false, record = false;
    for (const auto& layout : image->collectionLayouts)
    {
        if (layout.second.list.role == ListRole::Sequence && layout.second.list.element == VAR_INT) sequence = true;
        if (layout.second.list.role == ListRole::Record)
        {
            record = true;
            Check(layout.second.list.direct && layout.second.list.record && layout.second.list.record->offsets.empty()
                && layout.second.list.record->fields == std::vector<VAR_TYPE>{VAR_INT, VAR_STRING}
                && layout.second.list.record->owned == std::vector<int>{1}, "shared field layout and owned offsets");
        }
    }
    Check(sequence && record, "typed list and struct layouts");
    image->Release();
}

void Shapes(IRuntime& runtime, bool debug)
{
    CheckNativeCallShape(runtime, debug);
    CheckNativeAccess(runtime, debug);
    CheckAllocationAndRangeShapes(runtime, debug);
    CheckApiShape(runtime, "export bool Probe(set<int> s,int key){bool a=s.add(key);bool b=s.contains(key);bool c=s.remove(key);return a&&b&&c;}",
        {"set.add","set.contains","set.remove"}, debug, "integer set operations are API calls");
    CheckApiShape(runtime, "export bool Probe(set<string> s,string key){bool a=s.add(key);bool b=s.contains(key);bool c=s.remove(key);return a&&b&&c;}",
        {"set.add","set.contains","set.remove"}, debug, "string set operations are API calls");
    CheckApiShape(runtime, "export bool Probe(map<string,int> m,string key){return m.contains(key)&&m.len()>0;}",
        {"map.contains","map.len"}, debug, "map membership and length are API calls");
    CheckApiShape(runtime, "export int Probe(int n){array<int> a=array<int>(n,7);a.append(5);a.resize(4);a.reserve(8);return a.len();}",
        {"array.append","array.resize","array.reserve","array.len"}, debug, "array methods are API calls");
    {
        const char* source = "struct S{Vector3 pos;};export void Write(Vector3 v,S s,list<Vector3> l,"
            "array<Vector3> a,map<int,Vector3> m){v.z=1;s.pos.z=2;l[0].z=3;a[0].z=4;m[0].z=5;}";
        std::vector<uint8_t> bytes;
        NeoCore::StaticCompileResult checked;
        if (CompileImage(runtime, source, debug, bytes, checked))
        {
            int reads = 0, writes = 0, lookups = 0;
            for (const auto& op : Operations(bytes))
            {
                if (op.Code() == OP_V3_GET) ++reads;
                if (op.Code() == OP_V3_SET) ++writes;
                if (op.Code() == NOP_MAP_I64_READ) ++lookups;
            }
            Check(reads == 0 && writes == 5 && lookups == 1, "discarded writes set each component without extracting a result");
        }
    }
    // 목록 읽기와 덧셈 결과를 타입이 다른 두 번째 인자나 bool 반환 슬롯(0)에 쓸 수 없다.
    {
        const char* source = "export bool AddInt(list<int> a,float b){return a[0]+1>0;}"
            "export bool AddFloat(list<float> a,int b){return a[0]+1.0>0.0;}";
        std::vector<uint8_t> bytes;
        NeoCore::StaticCompileResult checked;
        if (CompileImage(runtime, source, debug, bytes, checked))
        {
            Error error;
            ProgramHandle loaded = runtime.LoadProgram(bytes, &error);
            Check(bool(loaded) && error.ok(), "numeric destination image loads: " + error.message);
            if (loaded) runtime.DestroyProgram(loaded);
            const auto operations = Operations(bytes);
            int additions = 0, loads = 0;
            for (std::size_t i = 0; i < operations.size(); ++i)
            {
                SVMOperation bad = operations[i];
                if (bad.Code() == OP_I64_ADD || bad.Code() == OP_F64_ADD) ++additions;
                else if (bad.op == NOP_LIST_NUMBER_LOAD) ++loads;
                else continue;
                bad.argFlag |= NEOS_ARG_N1_LOCAL;
                bad.n1 = 2;
                RejectInstruction(runtime, bytes, i, bad, "destination of wrong numeric type rejected");
                bad.n1 = 0;
                RejectInstruction(runtime, bytes, i, bad, "numeric write to boolean return slot rejected");
            }
            Check(additions == 2 && loads == 2, "integer and floating-point load and addition destinations checked");
        }
    }
    struct NumericShape { const char* operation; OperationCode op; };
    const NumericShape numeric[] = {
        {"%",OP_I64_MOD},{"&",OP_I64_AND},{"|",OP_I64_OR},
        {"^",OP_I64_XOR},{"<<",OP_I64_SHL},{">>",OP_I64_SHR}
    };
    for (const auto& shape : numeric)
    {
        const std::string source = "export int Probe(int a,int b){return a" + std::string(shape.operation) + "b;}";
            {
            std::vector<uint8_t> bytes;
            NeoCore::StaticCompileResult checked;
            if (!CompileImage(runtime, source.c_str(), debug, bytes, checked)) continue;
            int count = 0;
            for (const auto& op : Operations(bytes)) if (op.Code() == shape.op) ++count;
            Check(count == 1, std::string("dedicated scalar integer operation ") + shape.operation);
        }
    }
    CheckShape(runtime, "export float Probe(float a,float b){Vector2 v=Vector2(a,b);Vector2 w=Vector2(b,a);v+=w;v-=w;v*=a;v/=b;v.x=a;return v.y;}",
        {OP_V2_MAKE,OP_V2_ADD,OP_V2_SUB,OP_V2_MUL,OP_V2_DIV,OP_V2_GET,OP_V2_SET}, debug, "Vector2 primitive shape");
    CheckShape(runtime, "export float Probe(float a,float b){Vector3 v=Vector3(a,b,a);Vector3 w=Vector3(b,a,b);v+=w;v-=w;v*=a;v/=b;v.z=a;return v.y;}",
        {OP_V3_MAKE,OP_V3_ADD,OP_V3_SUB,OP_V3_MUL,OP_V3_DIV,OP_V3_GET,OP_V3_SET}, debug, "Vector3 primitive shape");
    CheckShape(runtime, "export float Probe(float a,float b){Vector4 v=Vector4(a,b,a,b);Vector4 w=Vector4(b,a,b,a);v+=w;v-=w;v*=a;v/=b;v.w=a;return v.y;}",
        {OP_V4_MAKE,OP_V4_ADD,OP_V4_SUB,OP_V4_MUL,OP_V4_DIV,OP_V4_GET,OP_V4_SET}, debug, "Vector4 primitive shape");
    CheckShape(runtime, "export float Probe(float a){Quaternion q=Quaternion(1,a,2,3);q.w=a;return q.x;}",
        {NOP_QUAT_MAKE,OP_V4_GET,OP_V4_SET}, debug, "Quaternion constructor and component operations");
    static_assert(NOP_CELL_NEW != NOP_CELL_GET && NOP_CELL_NEW != NOP_CELL_SET && NOP_CELL_GET != NOP_CELL_SET,
        "cell operations must have distinct primary opcodes");
    CheckShape(runtime, "export float Probe(float a){Vector2 v=Vector2(a,2);v.x=a;v=Vector2(4,5);return v.y;}",
        {NOP_CELL_NEW,NOP_CELL_GET,NOP_CELL_SET}, debug, "Vector2 retains its existing cell operations");
    {
        std::vector<uint8_t> bytes;
        NeoCore::StaticCompileResult checked;
        const char* source = "export float Probe(float a){Vector3 v=Vector3(a,2,3);v.x=a;v=Vector3(4,5,6);"
            "Quaternion q=Quaternion();q.z+=v.x;return q.z;}";
        if (CompileImage(runtime, source, debug, bytes, checked))
            for (const SVMOperation& op : Operations(bytes))
                Check(!IsCellOperation(op.op), "uncaptured wide vector writes require no heap cell");
    }
    {
        std::vector<uint8_t> bytes;
        NeoCore::StaticCompileResult checked;
        const char* source = "struct P{float x;};struct S{P p;Vector3 v;};"
            "S Next(S s){s.p.x+=1;return s;}export float Probe(){S s=S(P(2),Vector3(1,2,3));"
            "s=Next(s);s.v.x+=4;return s.p.x+s.v.x;}";
        if (CompileImage(runtime, source, debug, bytes, checked))
        {
            for (const SVMOperation& op : Operations(bytes))
                Check(!IsCellOperation(op.op),
                    "struct roots and fields require no alias cells");
            Check(checked.loweredSource.find("__neocore_assign_") == std::string::npos,
                "struct replacement requires no in-place assignment helper");
        }
    }
    CheckShape(runtime, "export int Probe(list<int> l,int i,int v){l[i]=v;return l[i];}",
        {OP_LIST_I64_LOAD,OP_LIST_I64_STORE}, debug, "integer list load and store");
    CheckShape(runtime, "export float Probe(list<float> l,int i,float v){l[i]=v;return l[i];}",
        {OP_LIST_F64_LOAD,OP_LIST_F64_STORE}, debug, "float list load and store");
    CheckShape(runtime, "export int Probe(array<int> a){return ++a[0];}",
        {OP_ARRAY_I64_SET}, debug, "integer array increment returns stored value");
    CheckShape(runtime, "export float Probe(array<float> a){return ++a[0];}",
        {OP_ARRAY_F64_SET}, debug, "float array increment returns stored value");
    CheckShape(runtime, "export int Probe(int n){array32<int> a=array32<int>(n,7);a[0]=9;return a[0];}",
        {OP_ARRAY_I32_NEW,NOP_ARRAY_I32_GET,NOP_ARRAY_I32_STORE}, debug, "int32 array primitive shape");
    CheckShape(runtime, "export float Probe(int n){array32<float> a=array32<float>(n,1.5);a[0]=2.5;return a[0];}",
        {OP_ARRAY_F32_NEW,NOP_ARRAY_F32_GET,NOP_ARRAY_F32_STORE}, debug, "float32 array primitive shape");
    CheckShape(runtime, "export int Probe(int n){array<int> a=array<int>(n,7);a[0]=9;return a[0];}",
        {OP_ARRAY_I64_NEW,NOP_ARRAY_I64_GET,NOP_ARRAY_I64_STORE}, debug, "int array primitive shape");
    CheckShape(runtime, "export float Probe(int n){array<float> a=array<float>(n,1.5);a[0]=2.5;return a[0];}",
        {OP_ARRAY_F64_NEW,NOP_ARRAY_F64_GET,NOP_ARRAY_F64_STORE}, debug, "float array primitive shape");
    CheckShape(runtime, "export bool Probe(int n){array<bool> a=array<bool>(n,true);a[0]=false;return a[0];}",
        {OP_ARRAY_BOOL_NEW,NOP_ARRAY_BOOL_GET,NOP_ARRAY_BOOL_STORE}, debug, "bool array primitive shape");
    CheckShape(runtime, "export float Probe(int n){array<Vector2> a=array<Vector2>(n,Vector2(1,2));a[0]=Vector2(3,4);a[0].x+=2;return a[0].y;}",
        {OP_ARRAY_V2_NEW,NOP_ARRAY_V2_GET,OP_ARRAY_V2_SET,OP_V2_GET,OP_V2_SET}, debug, "vector2 array primitive shape");
    CheckShape(runtime, "export float Probe(int n){array<Vector3> a=array<Vector3>(n,Vector3(1,2,3));a[0]=Vector3(3,4,5);return a[0].z;}",
        {OP_ARRAY_V3_NEW,NOP_ARRAY_V3_GET,OP_ARRAY_V3_SET}, debug, "vector3 array primitive shape");
    CheckShape(runtime, "export float Probe(int n){array<Vector4> a=array<Vector4>(n,Vector4(1,2,3,4));a[0]=Vector4(3,4,5,6);return a[0].w;}",
        {OP_ARRAY_V4_NEW,NOP_ARRAY_V4_GET,OP_ARRAY_V4_SET}, debug, "vector4 array primitive shape");
    CheckShape(runtime, "export float Probe(int n){array<Quaternion> a=array<Quaternion>(n,Quaternion(1,2,3,4));"
        "a[0]=Quaternion(3,4,5,6);a[0].x+=2;return a[0].w;}",
        {NOP_QUAT_MAKE,OP_ARRAY_QUAT_NEW,NOP_ARRAY_QUAT_GET,OP_ARRAY_QUAT_SET,OP_V4_GET,OP_V4_SET}, debug,
        "Quaternion array primitive shape");
}

void Values(IRuntime& runtime, bool debug)
{
    // 직접 실행은 고정 폭 목록, 독립 바이트코드는 태그와 두 슬롯을 사용한다. 0번 이외의 주소도 대조한다.
    Compare(runtime, "export int Probe(){list<int> a=[11,22,33];int s=a[1];s+=a[2];a[1]=77;"
        "foreach(int v in a)s+=v;return s+a[1];}", Int(253), debug, "integer list indexing and iteration preserve stride");
    Compare(runtime, "export float Probe(){list<float> a=[1.5,2.5,3.5];float s=a[1];s+=a[2];a[1]=4.5;"
        "foreach(float v in a)s+=v;return s+a[1];}", Float(20.0), debug, "float list indexing and iteration preserve stride");
    Compare(runtime, "export bool Probe(){list<bool> a=[false,true,false];bool b=a[1];a[2]=true;int n=0;"
        "foreach(bool v in a){if(v)n+=1;}return b&&a[2]&&n==2;}", Bool(true), debug, "bool list indexing and iteration preserve stride");
    Compare(runtime, "Vector3 initial=Vector3(1,2,3);map<string,Vector3> m={\"a\":initial,\"b\":initial};"
        "export bool Probe(){Vector3 copy=m[\"a\"];m[\"a\"].z=9.0;float n=(m[\"a\"].x=16777217);"
        "return n==16777216&&m[\"a\"].x==n&&m[\"a\"].y==2&&m[\"a\"].z==9"
        "&&copy.z==3&&initial.x==1&&m[\"b\"].z==3;}", Bool(true), debug, "map component copy and narrowed result");
    Compare(runtime, "map<int,Quaternion> m={1:Quaternion(1,2,3,4)};export bool Probe(){float old=m[1].y++;"
        "float now=--m[1].x;return old==3&&now==1&&m[1].w==1&&m[1].y==4&&m[1].z==4;}",
        Bool(true), debug, "integer map quaternion component prefix and postfix");
    Compare(runtime,
        "int Named(){return 42;}"
        "struct Record{fn()->int f;Vector3 v;};"
        "export bool Probe(){list<Record> a=[Record(null,Vector3(1,2,3))];"
        "a[0].f=Named;float result=(a[0].v.y=7.0);"
        "return a[0].f()==42&&result==7.0&&a[0].v.y==7.0&&a[0].v.z==3.0;}",
        Bool(true), debug, "function and vector writes preserve sibling fields of an indexed record");
    const char* copies =
        "Vector3 copy=positions[0];float stored=(positions[0].z=9.0);"
        "return stored==9&&alias[0].x==1&&alias[0].y==2&&alias[0].z==9"
        "&&positions[1].z==3&&source.z==3&&copy.z==3;}";
    const std::string start = "export bool Probe(){Vector3 source=Vector3(1,2,3);";
    Compare(runtime, (start + "list<Vector3> positions=[source,source];list<Vector3> alias=positions;" + copies).c_str(),
        Bool(true), debug, "list component write changes only the selected vector");
    Compare(runtime, (start + "array<Vector3> positions=array<Vector3>(2,source);array<Vector3> alias=positions;" + copies).c_str(),
        Bool(true), debug, "array component write changes only the selected vector");
    Compare(runtime, "export bool Probe(){list<Vector2> v=[Vector2(2,3)];float stored=(v[0].x=16777217);"
        "float old=v[0].y++;float now=--v[0].y;return stored==16777216&&v[0].x==stored&&old==3&&now==3;}",
        Bool(true), debug, "list component write returns float32 values and preserves postfix results");
    Compare(runtime, "struct Pose{list<Quaternion> rotations;};export bool Probe(){Quaternion q=Quaternion(1,2,3,4);"
        "Pose pose=Pose([q]);pose.rotations[0].x+=8;Quaternion r=pose.rotations[0];"
        "return r.w==1&&r.x==10&&r.y==3&&r.z==4&&q.x==2;}",
        Bool(true), debug, "quaternion component in a list field retains component order");
    Compare(runtime, "export int Probe(){array<int> a=array<int>(1,31);a[0]-=1;a[0]*=3;a[0]/=4;a[0]%=5;a[0]&=7;a[0]|=8;a[0]^=3;a[0]<<=2;a[0]>>=1;int pre=++a[0];int post=a[0]++;int dec=--a[0];int old=a[0]--;return pre*10000+post*1000+dec*100+old*10+a[0];}",
        Int(211108), debug, "all integer array compound and increment modes");
    Compare(runtime, "export float Probe(){array<float> a=array<float>(1,2.5);a[0]+=2;a[0]-=1;a[0]*=4;a[0]/=2;float pre=++a[0];float post=a[0]++;float dec=--a[0];float old=a[0]--;return pre+post+dec+old+a[0];}",
        Float(39), debug, "all floating array compound and increment modes");
    Compare(runtime, "export int Probe(){array<int> a=array<int>(1,9223372036854775807);a[0]+=1;return a[0];}",
        Int((std::numeric_limits<std::int64_t>::min)()), debug, "array compound integer addition wraps");
    Compare(runtime, "export int Probe(){array<int> a=array<int>(1,-7);a[0]%=3;return a[0];}",
        Int(-1), debug, "array remainder keeps dividend sign");
    Compare(runtime, "export int Probe(){array<int> a=array<int>(1,-8);a[0]>>=2;return a[0];}",
        Int(-2), debug, "array signed right shift");
    Compare(runtime, "export int Probe(){array<int> a=array<int>(1,1);a[0]<<=63;return a[0];}",
        Int((std::numeric_limits<std::int64_t>::min)()), debug, "array left shift boundary uses 64 bits");
    Compare(runtime, "export float Probe(){array<float> a=array<float>(1,1.0);a[0]/=0.0;return a[0];}",
        Float((std::numeric_limits<double>::infinity)()), debug, "floating array compound zero division");
    Compare(runtime, "export int Probe(){int a=-7;int b=3;return (a%b)+((a&b)|(a^b));}",
        Int(-6), debug, "typed scalar remainder and bitwise operations");
    Compare(runtime, "export int Probe(){int a=1;int n=63;return (a<<n)>>n;}",
        Int(-1), debug, "typed scalar shifts preserve signed 64 bit semantics");
    Compare(runtime, "export float Probe(){Vector3 v=Vector3(1,2,3);v+=Vector3(3,4,5);v-=Vector3(1,2,3);v*=4;v/=2;return v.x*100+v.y*10+v.z;}", Float(690), debug, "vector compound operations");
    Compare(runtime, "export float Probe(){Vector2 v=-Vector2(0.0,1);return v.x;}", Float(-0.0), debug, "vector negative zero");
    Compare(runtime, "export float Probe(){Vector3 v=Vector3(3,0,0)*1.00000004470348358154296875;return v.x;}", Float(3), debug, "scalar narrows before vector arithmetic");
    Compare(runtime, "export float Probe(){Vector3 v=Vector3(1,0,-1)/0.0;return v.x;}", Float((std::numeric_limits<double>::infinity)()), debug, "vector infinity");
    Compare(runtime, "export float Probe(){Vector3 v=Vector3(1,0,-1)/0.0;return v.y;}", Float((std::numeric_limits<double>::quiet_NaN)()), debug, "vector NaN");
    Compare(runtime, "export float Probe(){Quaternion q;q.x=2;q.w+=3;return q.w*10+q.x;}", Float(42), debug, "quaternion wxyz");
    Compare(runtime, "export float Probe(){Vector4 a=Vector4(1,2,3,4);Vector4 b=(a+=Vector4(1,1,1,1));b.w=9;return a.w*10+b.w;}", Float(59), debug, "vector compound result owns value");
    Compare(runtime, "export float Probe(){array<float> a=array<float>(1,-0.0);return a[0];}", Float(-0.0), debug, "array signed zero");
    Compare(runtime, "export int Probe(){array<int> a=array<int>(2,4294967297);a[1]=9223372036854775807;return a[0];}", Int(4294967297LL), debug, "integer array width");
    Compare(runtime, "export float Probe(){array<float> a=array<float>(1);a[0]=9007199254740993;return a[0];}", Float(9007199254740992.0), debug, "float array promotion");
    Compare(runtime, "export bool Probe(){array<bool> a=array<bool>(66,true);a[0]=false;a[64]=false;a.append(true);return !a[0]&&a[63]&&!a[64]&&a[65]&&a[66];}", Bool(true), debug, "packed bool word boundary");
    Compare(runtime, "export int Probe(){array<int> a=array<int>(3,7);a[0]=9;a.resize(1);a.reserve(12);a.resize(3);a.append(11);return a.len()*1000+a[0]*100+a[1]*10+a[2]+a[3];}", Int(4988), debug, "growth retains original fill");
    Compare(runtime, "export float Probe(){array<Vector4> a=array<Vector4>(2,Vector4(1,2,3,4));array<Vector4> b=a;b[0].w=9;Vector4 copy=a[1];copy.w=8;a.resize(1);a.resize(2);return a[0].w*100+a[1].w*10+copy.w;}", Float(948), debug, "array aliases and Vec4 COW fill");
    Compare(runtime, "export float Probe(){array<Vector3> a=array<Vector3>(1,Vector3(16777216,0,0));float pre=++a[0].x;float post=a[0].x++;return pre+post-a[0].x;}", Float(16777216), debug, "component increment stored precision");
    Compare(runtime, "export float Probe(){array<Vector4> a=array<Vector4>(1);return (a[0].w=16777217)-a[0].w;}", Float(0), debug, "component assignment returns narrowed value");
    Compare(runtime, "export float Probe(){array<Quaternion> a=array<Quaternion>();a.append(Quaternion(1,2,3,4));a.resize(2);return a[0].x*10+a[1].w;}", Float(21), debug, "quaternion array default identity");
    Compare(runtime, "array<int> Replace(array<int> a){a=array<int>(2,7);return a;}export int Probe(){array<int> a=array<int>(1,3);array<int> old=a;a=Replace(a);return a.len()*100+a[1]*10+old[0];}", Int(273), debug, "explicit array replacement return");
}

void Sets(IRuntime& runtime, bool debug)
{
    Compare(runtime, "import system;export int Probe(){set<int> s=set<int>();if(!s.add(7)||s.add(7)||!s.contains(7)||s.contains(8))return 0;if(!s.remove(7)||s.remove(7)||s.contains(7))return 0;return s.len()+1;}",
        Int(1), debug, "integer set add contains remove return exact booleans");
    Compare(runtime, "import system;export int Probe(){set<string> s=set<string>();string key=\"a\"..string(7);if(!s.add(key)||s.add(\"a7\")||!s.contains(\"a7\"))return 0;if(!s.remove(key)||s.remove(key))return 0;return s.len()+1;}",
        Int(1), debug, "string set dynamic keys use canonical equality");
    Compare(runtime, "import system;export int Probe(){set<int> s=set<int>();int lo=-9223372036854775808;int hi=9223372036854775807;if(!s.add(lo)||!s.add(hi)||!s.contains(lo)||!s.remove(hi))return 0;return s.len();}",
        Int(1), debug, "integer set full width keys");
    Compare(runtime, "import system;set<int> g=set<int>([2]);export int Probe(){set<int> a=set<int>([1]);set<string> b=set<string>([\"k1\"]);int r=0;"
        "for(int i in 0,4){if(g.contains(a.contains(i)?2:3))r+=10;if(b.contains(\"k\"..string(i)))r++;b.contains(\"k1\");a.contains(i);}return r;}",
        Int(11), debug, "nested, computed and discarded set lookups");
    Compare(runtime, "import system;export int Probe(){set<string> s=set<string>();s.add(\"\");string key=null;if(s.contains(key)||s.remove(key)||!s.contains(\"\"))return 0;return s.len();}",
        Int(1), debug, "null set query differs from an empty string");
    Compare(runtime, "import system;export int Probe(){set<int> s=set<int>();set<int> alias=s;s.add(2);if(!alias.contains(2))return 0;alias.remove(2);return s.len()+1;}",
        Int(1), debug, "set mutation remains shared through aliases");
    Compare(runtime, "import system;set<int> s=set<int>();int Replace(){s=set<int>();return 7;}export int Probe(){set<int> old=s;bool added=s.add(Replace());if(added&&old.contains(7)&&!s.contains(7))return 1;return 0;}",
        Int(1), debug, "set add snapshots receiver before argument rebinding");
    Compare(runtime, "import system;set<int> s=set<int>([7]);int Replace(){s=set<int>();return 7;}export int Probe(){if(s.contains(Replace())&&!s.contains(7))return 1;return 0;}",
        Int(1), debug, "set contains snapshots receiver before argument rebinding");
    Compare(runtime, "import system;set<int> s=set<int>([7]);int Replace(){s=set<int>([7]);return 7;}export int Probe(){set<int> old=s;if(s.remove(Replace())&&old.len()==0&&s.contains(7))return 1;return 0;}",
        Int(1), debug, "set remove snapshots receiver before argument rebinding");
    Compare(runtime, "import system;int order=0;set<int> s=set<int>();set<int> Owner(){order=order*10+1;return s;}int Key(){order=order*10+2;return 3;}export int Probe(){Owner().add(Key());Owner().contains(Key());Owner().remove(Key());return order;}",
        Int(121212), debug, "each set receiver and argument evaluates once in order");
    Compare(runtime, "import system;set<string> Make(){return set<string>([\"x\"]);}export int Probe(){if(Make().contains(\"x\")&&Make().remove(\"x\")&&Make().add(\"y\"))return 1;return 0;}",
        Int(1), debug, "temporary set receivers survive until the result is stored");
    Compare(runtime, "import system;export int Probe(){map<int,set<string>> m={1:set<string>()};m[1].add(\"x\");if(m[1].contains(\"x\")&&m[1].remove(\"x\"))return 1;return 0;}",
        Int(1), debug, "set operations on stored receivers preserve ownership");
    Compare(runtime, "import system;export int Probe(){set<string> s=set<string>();for(int i in 0,128){string key=\"item\"..string(i);s.add(key);}for(int i in 0,128){string key=\"item\"..string(i);if(!s.contains(key)||!s.remove(key))return -1;}return s.len();}",
        Int(0), debug, "set growth and deletion preserve dynamic string keys");
    for (const char* statement : {
        "set<int> s=null;s.contains(1);", "set<int> s=null;s.add(1);", "set<int> s=null;s.remove(1);",
        "set<string> s=null;s.contains(\"x\");", "set<string> s=null;s.add(\"x\");", "set<string> s=null;s.remove(\"x\");",
        "set<string> s=set<string>();s.add(null);"
    })
    {
        const std::string source=std::string("import system;export int Probe(){\n")+statement+"\nreturn 0;}";
        Compare(runtime,source.c_str(),Outcome(),debug,statement,2);
    }
}

void ListWrites(IRuntime& runtime, bool debug)
{
    Compare(runtime, "export int Probe(){list<int> a=[9];int p=a[0]++;int q=++a[0];a[0]+=3;a[0]-=2;a[0]*=4;a[0]/=3;a[0]%=7;a[0]|=8;a[0]&=14;a[0]^=3;a[0]<<=2;a[0]>>=1;return p*1000+q*100+a[0];}",
        Int(10118), debug, "list integer compound and increment use typed arithmetic");
    Compare(runtime, "export float Probe(){list<float> a=[2.0];float p=a[0]++;float q=--a[0];a[0]+=3;a[0]-=1;a[0]*=2;a[0]/=4;return p*100+q*10+a[0];}",
        Float(222), debug, "list float compound widens integer operands");
    Compare(runtime, "int order=0;list<int> a=[2];int Rhs(){order=order*10+1;return 3;}list<int> Owner(){order=order*10+2;return a;}int Key(){order=order*10+3;return 0;}export int Probe(){Owner()[Key()]+=Rhs();return order*10+a[0];}",
        Int(1235), debug, "list compound evaluates RHS then owner and key once");
    Compare(runtime, "list<int> a=[2];int Rhs(){a=[9];return 3;}export int Probe(){list<int> old=a;a[0]+=Rhs();return old[0]*100+a[0];}",
        Int(212), debug, "list compound resolves rebound target after RHS");
    Compare(runtime, "list<int> a=[2];int Key(){a=[9];return 0;}export int Probe(){list<int> old=a;a[Key()]+=3;return old[0]*10+a[0];}",
        Int(59), debug, "list owner is snapshotted before key side effects");
    Compare(runtime, "list<int> a=[29];\nexport int Probe(){\na[0]/=0;\nreturn 0;}",
        Outcome(), debug, "list division failure retains element", 3, "a[0]");
    Compare(runtime, "list<int> a=[29];\nexport int Probe(){\na[0]<<=64;\nreturn 0;}",
        Outcome(), debug, "list shift failure retains element", 3, "a[0]");
    Compare(runtime, "list<int> a=[29];\nexport int Probe(){\na[1]+=1;\nreturn 0;}",
        Outcome(), debug, "list compound missing index reports original source", 3, "a[0]");
    for (const char* source : {
        "export void Probe(){map<string,int> a={};a[\"missing\"]+=1;}",
        "export void Probe(){map<string,int> a={};a[\"x\"]=2;a[\"x\"]++;}",
        "export void Probe(){map<string,float> a={};--a[\"missing\"]; }"})
    {
        NeoCore::StaticCompileResult checked;
        Check(!NeoCore::CompileStaticSource(source, checked) && !checked.errorMessage.empty(),
            "map element compound arithmetic is rejected explicitly");
    }
}

// 독립 바이트코드의 필드 번호가 다른 목록으로 바뀌어도 참조를 숫자로 덮어쓰면 안 된다.
void RowListElementMismatch(IRuntime& runtime, bool debug)
{
    std::vector<uint8_t> bytes;
    NeoCore::StaticCompileResult checked;
    const char* source = "struct R{list<int> a;list<string> b;};export int Probe(){"
        "list<R> rows=[R([1],[\"text\"])];rows[0].a[0]=7;return 0;}";
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    for (std::size_t i = 0; i + 16 <= bytes.size(); ++i)
    {
        u32 magic;
        std::memcpy(&magic, bytes.data() + i, sizeof(magic));
        if (magic != RowListMagic) continue;
        bytes[i + 14] = 1;
        Error error;
        const auto program = runtime.LoadProgram(bytes, &error);
        Check(!program && error.message.find("row list element type") != std::string::npos,
            "loader rejects a numeric row list store into reference elements");
        return;
    }
    Check(false, "inner field store emits row list metadata");
}

void RowLists(IRuntime& runtime, bool debug)
{
    RowListElementMismatch(runtime, debug);
    Compare(runtime, "struct R{Vector2 v;int n;bool active;};export bool Probe(){"
        "list<R> a=[R(Vector2(1,2),4,true),R(Vector2(3,4),7,false)];int i=1;"
        "a[i].n+=3;a[i].active=true;return a[i].active&&a[i].n==10&&a[i].v.y==4&&a[0].n==4;}",
        Bool(true), debug, "direct row indexing preserves one-slot fields");
    Compare(runtime, "struct R{Vector3 v;int n;Quaternion q;bool active;float x;};export bool Probe(){"
        "R r=R(Vector3(0,0,7),4,Quaternion(1,2,3,4),false,3.0);list<R> a=[r,r];int i=1;"
        "a[i].n+=3;a[i].active=true;a[i].x=6.5;return a[i].active&&a[i].n==7&&a[i].x==6.5"
        "&&a[i].v.z==7&&a[i].q.z==4&&!a[0].active&&a[0].n==4&&a[0].x==3.0;}",
        Bool(true), debug, "row offsets preserve neighboring wide fields and independent copies");
    // 같은 목록을 공유하는 행, 슬롯 재배치, 동적 첨자와 상수 첨자, 정수 넘침을 함께 검사한다.
    Compare(runtime, "struct R{string label;list<int> q;list<float> f;};"
        "export float Probe(){list<int> q=[2,5];list<R> rows=[R(\"a\",q,[1.0]),R(\"b\",q,[2.0])];"
        "int i=1;string label=\"a\";int j=0;rows[i].q[j]=4;rows[0].q[j]+=3;rows[i].q[0]-=2;"
        "rows[i].f[j]=5.5;rows[i].f[j]+=3;rows[i].f[j]-=1.25;"
        "if(rows[0].label!=label||q[1]!=5||rows[0].f[j]!=1.0)return -1;"
        "return rows[i].f[j]+rows[0].q[0]+q[0];}", Float(17.25), debug, "row lists preserve aliases and adjacent fields");
    Compare(runtime, "struct R{list<int> q;};export int Probe(){list<R> rows=[R([9223372036854775807])];"
        "rows[0].q[0]+=1;return rows[0].q[0];}", Int((std::numeric_limits<std::int64_t>::min)()), debug, "row list integer wrap");
    Compare(runtime, "struct R{list<int> q;};list<R> rows=[R([1])];int j=0;"
        "int Swap(){rows[0]=R([30]);return 4;}export int Probe(){rows[0].q[j]+=Swap();return rows[0].q[j];}",
        Int(34), debug, "row list RHS replaces row before lookup");
    Compare(runtime, "struct R{list<int> q;};list<int> q=[2];list<R> rows=[R(q)];"
        "int Key(){rows[0].q=[7];return 0;}export int Probe(){rows[0].q[Key()]+=1;return q[0]*10+rows[0].q[0];}",
        Int(37), debug, "row list receiver retained across inner index call");
    Compare(runtime, "struct R{list<int> q;};export int Probe(){list<R> rows=[R([2])];int j=0;"
        "int n=(rows[0].q[j]+=5);rows[0].q[j]=4;return n*10+rows[0].q[j];}",
        Int(74), debug, "consumed row list assignment result preserved");
    // 외부 조회 오류가 우선이며 내부 복합 대입은 읽기에 먼저 실패한다.
    struct Failure { const char* rows; const char* statement; const char* message; };
    const Failure cases[] = {
        {"null", "rows[0].q[0]=7;", "cannot read by index"},
        {"[]", "rows[0].q[0]=7;", "list index out of range on read"},
        {"[R(null)]", "rows[0].q[0]+=7;", "cannot access a null list"},
        {"[R([1])]", "rows[0].q[4294967296]-=7;", "list index out of range on read"},
        {"[R([1])]", "rows[0].q[1]=7;", "list index out of range on assign"},
        {"[R([1])]", "int i=-1;int n=rows[0].q[i];", "list index out of range on read"}
    };
    for (const auto& failure : cases)
    {
        const std::string source = std::string("struct R{list<int> q;};\nexport int Probe(){list<R> rows=") +
            failure.rows + ";\n" + failure.statement + "\nreturn 0;}\nexport int Recovery(){return 29;}";
        const Outcome result = Run(runtime, source, debug, true, "row list error");
        Check(result.valid && result.status == RunStatus::Failed && result.error.message.find(failure.message) != std::string::npos &&
            (!debug || result.error.line == 3), std::string(failure.statement) + ": " + result.error.message);
    }

    std::vector<uint8_t> bytes;
    NeoCore::StaticCompileResult checked;
    const char* source = "struct R{list<float> q;};export float Probe(list<R> rows,int i,int j,float v,list<int> other){"
        "rows[i].q[j]=v;rows[i].q[j]+=v;rows[i].q[j]-=v;return rows[i].q[j];}";
    if (!CompileImage(runtime, source, debug, bytes, checked)) return;
    const auto ops = Operations(bytes);
    int count = 0;
    for (std::size_t i = 0; i < ops.size(); ++i)
    {
        const auto& op = ops[i];
        if (op.op != NOP_ROW_LIST) continue;
        ++count;
        SVMOperation bad = op;
        bad.n3 = -1; RejectInstruction(runtime, bytes, i, bad, "row list invalid access id");
        bad = op; bad.n2 = 5; RejectInstruction(runtime, bytes, i, bad, "row list wrong list type");
        bad = op; bad.n1 = 3; RejectInstruction(runtime, bytes, i, bad, "row list wrong payload type");
        bad = op; bad.argFlag |= NEOS_OP_MODIFIER; RejectInstruction(runtime, bytes, i, bad, "row list unexpected modifier");
    }
    Check(count == 4, "one row list instruction per numeric access");
    // 표가 가리키는 슬롯은 번호뿐 아니라 소유 함수의 타입까지 검증해야 한다.
    for (std::size_t i = 0; i + 16 <= bytes.size(); ++i)
    {
        u32 magic;
        std::memcpy(&magic, bytes.data() + i, sizeof(magic));
        if (magic != RowListMagic) continue;
        // 첫 슬롯은 매직 4바이트, 개수 2바이트, 목록 타입 4바이트 뒤에 온다.
        for (const int offset : {10, 12})
        {
            std::vector<uint8_t> invalid = bytes;
            const short bad = offset == 10 ? 4 : 0;
            std::memcpy(invalid.data() + i + offset, &bad, sizeof(bad));
            Error error;
            ProgramHandle loaded = runtime.LoadProgram(invalid, &error);
            Check(!loaded && error.message.find("Invalid row list operands") != std::string::npos,
                "row list rejects float index and return slot");
            if (loaded) runtime.DestroyProgram(loaded);
        }
        return;
    }
    Check(false, "row list image table emitted");
}

void MapCompounds(IRuntime& runtime, bool debug)
{
    const char* operators[] = {"+=", "-=", "*=", "/="};
    const int answers[] = {16, 8, 48, 3};
    for (int kind = 0; kind < 4; ++kind)
    {
        const bool stringKey = kind >= 2, floating = (kind & 1) != 0;
        const std::string type = floating ? "float" : "int";
        const std::string key = stringKey ? "\"value\"" : "7";
        const std::string mapType = "map<" + std::string(stringKey ? "string" : "int") + "," + type + ">";
        const OperationCode store = stringKey ? (floating ? OP_MAP_STR_F64_STORE : OP_MAP_STR_I64_STORE)
            : (floating ? OP_MAP_INT_F64_STORE : OP_MAP_INT_I64_STORE);
        const std::string assign = "export void Set(" + mapType + " m," + type + " v){m[" + key + "]=v;}";
        CheckShape(runtime, assign.c_str(), {store}, debug, "numeric map store");
        const std::string item = "m[" + key + "]";
        const std::string insert = mapType + " m={};export " + type + " Probe(){" + item +
            (floating ? "=1.25;" : "=2;") + item + "=" + item + "+3;return " + item + ";}";
        Compare(runtime, insert.c_str(), floating ? Float(4.25) : Int(5), debug, "insert then update numeric map entry");
        for (int operation = 0; operation < 4; ++operation)
        {
            const std::string update = "x" + std::string(operators[operation]) + "m[" + key + "];";
            const std::string shape = "export " + type + " Probe(" + mapType + " m){" + type + " x=12;" + update + "return x;}";
            const OperationCode read = stringKey ? (floating ? OP_MAP_STR_F64_LOAD : OP_MAP_STR_I64_LOAD)
                : (floating ? OP_MAP_INT_F64_LOAD : OP_MAP_INT_I64_LOAD);
            const OperationCode arithmetic = static_cast<OperationCode>((floating ? OP_F64_ADD : OP_I64_ADD) + (operation << 8));
            // `x += m[k];` 문장은 읽기와 제자리 덧셈이 누적 읽기 한 명령으로 합쳐진다. 다른 연산자는 두 명령 그대로다.
            const OperationCode fused = stringKey ? (floating ? NOP_MAP_STR_F64_LOAD_ADD : NOP_MAP_STR_I64_LOAD_ADD)
                : (floating ? NOP_MAP_INT_F64_LOAD_ADD : NOP_MAP_INT_I64_LOAD_ADD);
            if (operation == 0) CheckShape(runtime, shape.c_str(), {fused}, debug, "map compound add shape");
            else CheckShape(runtime, shape.c_str(), {read, arithmetic}, debug, "map compound primitive shape");
            const std::string source = "export " + type + " Probe(){" + mapType + " m={" + key + ":4};" + type + " x=12;" + update + "return x;}";
            Compare(runtime, source.c_str(), floating ? Float(answers[operation]) : Int(answers[operation]), debug, "typed map compound result");
        }
    }

    Compare(runtime, "int x=1;map<string,int> m={\"a\":2};string Key(){x=10;return \"a\";}export int Probe(){x+=m[Key()];return x;}", Int(12), debug, "target read follows key effects");
    Compare(runtime, "const string key=\"\\u0061\\n\";map<string,int> m={\"a\\n\":2};export int Probe(){int x=1;x+=m[key];x+=m[\"\\u0061\\n\"];return x;}", Int(5), debug, "decoded literal and constant keys agree");
    Compare(runtime, "int x=7;map<int,int> m={7:4};export int Probe(){x+=m[x];int y=x;return x*100+y;}", Int(1111), debug, "key aliases destination and later copy keeps destination");
    Compare(runtime, "int order=0;map<int,int> m={0:4};map<int,int> Owner(){order=order*10+1;return m;}int Key(){order=order*10+2;m={0:9};return 0;}export int Probe(){int x=3;x+=Owner()[Key()];return order*100+x;}", Int(1207), debug, "receiver captured before key replaces map");
    Compare(runtime, "map<string,int> m={\"a\":4};export int Probe(){int x=12;return (x+=m[\"a\"])+(x=1);}", Int(17), debug, "consumed compound result survives later write");
    Compare(runtime, "map<int,int> m={0:1};export int Probe(){int x=9223372036854775807;x+=m[0];return x;}", Int((std::numeric_limits<std::int64_t>::min)()), debug, "fused addition wraps int64");
    Compare(runtime, "map<string,float> m={\"a\":0.0};export float Probe(){float x=-0.0;x*=m[\"a\"];return x;}", Float(-0.0), debug, "fused float preserves signed zero");
    Compare(runtime, "map<int,float> m={0:0.0};export float Probe(){float x=1.0;x/=m[0];return x;}", Float((std::numeric_limits<double>::infinity)()), debug, "fused float division preserves infinity");

    Compare(runtime, "int x=29;map<string,int> m;\nexport int Probe(){\nx+=m[\"a\"];return x;}", Outcome(), debug, "null map preserves destination", 3, "x");
    Compare(runtime, "int x=29;map<string,int> m={};\nexport int Probe(){\nx+=m[\"missing\"];return x;}", Outcome(), debug, "missing map key preserves destination", 3, "x");
    Compare(runtime, "int x=29;map<string,int> m={};\nexport int Probe(){string key;\nx-=m[key];return x;}", Outcome(), debug, "null string key fails before write", 3, "x");
    Compare(runtime, "int x=29;map<int,int> m={0:0};\nexport int Probe(){\nx/=m[0];return x;}", Outcome(), debug, "map division by zero preserves destination", 3, "x");
    Compare(runtime, "int x=-9223372036854775808;map<int,int> m={0:-1};\nexport int Probe(){\nx/=m[0];return x;}", Outcome(), debug, "map integer division overflow preserves destination", 3, "(x+9223372036854775807)+30");

    // 숫자 경로 이외에도 원본 맵의 마지막 소유권·벡터 COW·임시 슬롯 재사용을 검사한다.
    Compare(runtime, "map<string,map<string,int>> m={\"a\":{\"v\":7}};export int Probe(){map<string,int> child=m[\"a\"];m=null;return child[\"v\"];}", Int(7), debug, "map read keeps nested ownership");
    Compare(runtime, "map<int,Vector4> m={0:Vector4(1,2,3,4)};export float Probe(){Vector4 v=m[0];v.w=9;return v.w*10+m[0].w;}", Float(94), debug, "reference map read preserves vector value semantics");
}

void Order(IRuntime& runtime, bool debug)
{
    Compare(runtime, "int trace=0;map<int,Vector2> m={};float Rhs(){trace=trace*10+1;m[1]=Vector2(2,3);return 7;}"
        "map<int,Vector2> Owner(){trace=trace*10+2;return m;}int Key(){trace=trace*10+3;m={};return 1;}"
        "export bool Probe(){map<int,Vector2> saved=m;Owner()[Key()].y+=Rhs();"
        "return trace==123&&saved[1].x==2&&saved[1].y==10&&!m.contains(1);}",
        Bool(true), debug, "map vector write snapshots receiver and key after RHS");
    Compare(runtime, "int order=0;list<Vector4> data=[Vector4(1,2,3,4)];"
        "float Rhs(){order=order*10+1;data[0]=Vector4(5,6,7,8);return 2;}"
        "list<Vector4> Target(){order=order*10+2;return data;}"
        "int Index(){order=order*10+3;data=[Vector4(0,0,0,0)];return 0;}"
        "export bool Probe(){list<Vector4> original=data;Target()[Index()].w+=Rhs();"
        "return order==123&&original[0].x==5&&original[0].w==10&&data[0].w==0;}",
        Bool(true), debug, "list component write captures RHS, receiver and index once in order");
    Compare(runtime, "int order=0;int Size(){order=order*10+1;return 2;}int Fill(){order=order*10+2;return 7;}export int Probe(){array<int> a=array<int>(Size(),Fill());return order*10+a.len();}", Int(122), debug, "constructor argument order");
    Compare(runtime, "int order=0;array<Vector3> data=array<Vector3>(1);Vector3 Rhs(){order=order*10+1;return Vector3(1,2,3);}array<Vector3> Target(){order=order*10+2;return data;}int Index(){order=order*10+3;return 0;}export int Probe(){Target()[Index()]+=Rhs();return order;}", Int(123), debug, "whole vector RHS target index once");
    Compare(runtime, "int order=0;array<Vector3> data=array<Vector3>(1);float Rhs(){order=order*10+1;return 3;}array<Vector3> Target(){order=order*10+2;return data;}int Index(){order=order*10+3;return 0;}export int Probe(){Target()[Index()].x+=Rhs();return order;}", Int(123), debug, "component RHS target index once");
    Compare(runtime, "array<Vector3> data=array<Vector3>(1,Vector3(1,2,3));int Index(){data=array<Vector3>(1,Vector3(9,8,7));return 0;}export float Probe(){array<Vector3> old=data;data[Index()].x=5;return old[0].x*10+data[0].x;}", Float(59), debug, "index call does not replace captured owner");
    Compare(runtime, "array<int> data=array<int>(1,2);int Change(){data=array<int>(1,9);return 7;}export int Probe(){array<int> old=data;data.append(Change());return old.len()*100+old[1]*10+data[0];}", Int(279), debug, "append captures receiver before argument");
    Compare(runtime, "array<Vector4> data=array<Vector4>(1,Vector4(1,2,3,4));Vector4 Change(){data[0].w=9;return Vector4(0,0,0,2);}export float Probe(){Vector4 v=data[0]+Change();return v.w*10+data[0].w;}", Float(69), debug, "array read snapshot before RHS mutation");
    Compare(runtime, "array<Vector4> data=array<Vector4>(1,Vector4(1,2,3,4));float Rhs(){data.resize(0);data.resize(1);data[0].w=7;return 2;}export float Probe(){data[0].w+=Rhs();return data[0].w;}", Float(9), debug, "component target after RHS resize");
    Compare(runtime, "Vector3 g=Vector3(1,2,3);int Scalar(){g.x=9;return 2;}export float Probe(){Vector3 value=g*Scalar();return value.x;}", Float(2), debug, "vector first snapshot");
    Compare(runtime, "Vector3 g=Vector3(1,2,3);int Scalar(){g.x=9;return 2;}export float Probe(){Vector3 value=Scalar()*g;return value.x;}", Float(18), debug, "scalar first evaluation");
}

void Errors(IRuntime& runtime, bool debug)
{
    const char* failureStatements[] = {
        "array<int> a=array<int>(-1);", "array<float> a=array<float>(4294967296);",
        "array<int> a=array<int>(2147483648);", "array<int> a=array<int>();a.reserve(-1);",
        "array<int> a=array<int>();a.reserve(4294967296);", "array<bool> a=array<bool>();a.resize(4294967296);",
        "array<int> a=array<int>(1);int n=a[-1];", "array<float> a=array<float>(1);a[1]=3;",
        "array<Vector3> a=array<Vector3>(1);float n=a[4294967296].x;",
        "array<Vector4> a=array<Vector4>(1);a[2147483648].w+=1;",
        "list<Vector3> a=[Vector3()];a[1].z=9.0;", "list<Vector3> a=null;a[0].z=9.0;",
        "array<int> a=array<int>(1,7);a[0]/=0;", "array<int> a=array<int>(1,7);a[0]%=0;",
        "array<int> a=array<int>(1,-9223372036854775808);a[0]/=-1;",
        "array<int> a=array<int>(1,-9223372036854775808);a[0]%=-1;",
        "array<int> a=array<int>(1,1);a[0]<<=-1;", "array<int> a=array<int>(1,1);a[0]<<=64;",
        "array<int> a=array<int>(1,-1);a[0]>>=-1;", "array<int> a=array<int>(1,-1);a[0]>>=64;",
        "int value=1;int count=-1;int result=value<<count;", "int value=1;int count=64;int result=value>>count;",
        "int value=7;int zero=0;int result=value%zero;",
        "int value=-9223372036854775808;int minus=-1;int result=value%minus;"
    };
    for (const char* statement : failureStatements)
    {
        const std::string source = std::string("export int Probe(){\n") + statement + "\nreturn 0;}";
        Compare(runtime, source.c_str(), Outcome(), debug, statement, 2);
    }
    Compare(runtime, "map<int,Vector3> m={1:Vector3(1,2,3)};int Drop(){m.clear();return 9;}\n"
        "export int Probe(){\nm[1].z=Drop();return 0;}", Outcome(), debug,
        "missing map entry after RHS is not reinserted", 3, "29+m.len()");
    Compare(runtime, "array<int> data=array<int>(1,29);\nexport int Probe(){\ndata[1]=7;\nreturn 0;}",
        Outcome(), debug, "failed write retains existing array", 3, "data[0]");
    Compare(runtime, "array<int> data=array<int>(1,29);\nexport int Probe(){\ndata.resize(4294967296);\nreturn 0;}",
        Outcome(), debug, "failed resize retains existing array", 3, "data[0]");
    Compare(runtime, "array<int> data=array<int>(1,29);\nexport int Probe(){\ndata[0]/=0;\nreturn 0;}",
        Outcome(), debug, "failed divide compound retains element", 3, "data[0]");
    Compare(runtime, "array<int> data=array<int>(1,29);\nexport int Probe(){\ndata[0]<<=64;\nreturn 0;}",
        Outcome(), debug, "failed shift compound retains element", 3, "data[0]");
}

void Cleanup(IRuntime& runtime, bool debug)
{
    // 슬롯 재사용·원소 교체·COW 복사 뒤 프로그램을 해제하면 살아 있는 저장소 수가 원래대로 돌아와야 한다.
    const char* source =
        "export float Probe(){array<Vector4> a=array<Vector4>(2,Vector4(1,2,3,4));"
        "array<Vector4> witness=a;Vector4 v=Vector4(5,6,7,8);"
        "for(int i in 0,64){Vector4 copy=a[0];a[0]=v;v=copy+Vector4(1,1,1,1);"
        "a.append(v);a.resize(2);a[1].w+=1;v.w=5;}"
        "return witness[1].w;}\nexport int Recovery(){return 29;}";
    {
        const auto before = NeoCore::GetAllocationStats();
        const Outcome result = Run(runtime, source, debug, true, "aggregate reference cleanup");
        const auto after = NeoCore::GetAllocationStats();
        Check(SameValue(result, Float(68)), "repeated vector array updates preserve witness");
        Check(before.lists == after.lists && before.arrays == after.arrays &&
            before.bufferBytes == after.bufferBytes, "vector and array storage released after repeated overwrites");
    }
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
    CheckSparseHashes();
    for (bool debug : {false, true})
    {
        CheckFixedWrites();
        CheckBulkResize();
        CheckHashOwnership();
        CheckDeclarationLifetime(*runtime, debug);
        CheckVectorStorage(*runtime, debug);
        CheckArgumentRuns(*runtime, debug);
        ForEachLayouts(*runtime, debug);
        SetContainsLayouts(*runtime, debug);
        ArrayAndSetLayouts(*runtime, debug);
        ListLayouts(*runtime, debug);
        Shapes(*runtime, debug);
        Values(*runtime, debug);
        Order(*runtime, debug);
        ListWrites(*runtime, debug);
        RowLists(*runtime, debug);
        Sets(*runtime, debug);
        MapCompounds(*runtime, debug);
        Errors(*runtime, debug);
        Cleanup(*runtime, debug);
    }
    DestroyRuntime(runtime);
    std::printf("NeoCore typed collection ops: %d/%d passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
