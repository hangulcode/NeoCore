#define NOMINMAX
#include <windows.h>
#include "NeoCore.h"
#include <cstdio>
#include <cstring>
#include <string>

namespace
{
// 테스트 프로세스만 제한한다. 제한을 설정할 수 없으면 할당 루프를 실행하지 않는다.
bool LimitProcess(bool perProcess)
{
#ifdef __SANITIZE_ADDRESS__
    (void)perProcess;
    return false; // 해제한 메모리를 검사기가 붙들고 있어 상한 안에서 회복을 확인할 수 없다.
#else
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags =
        perProcess ? JOB_OBJECT_LIMIT_PROCESS_MEMORY : JOB_OBJECT_LIMIT_JOB_MEMORY;
    limits.ProcessMemoryLimit = limits.JobMemoryLimit = 100 * 1024 * 1024;
    const bool assigned = SetInformationJobObject(job, JobObjectExtendedLimitInformation,
        &limits, sizeof(limits)) && AssignProcessToJobObject(job, GetCurrentProcess());
    CloseHandle(job);
    return assigned;
#endif
}

const char* owner = R"(
import jobs;
JobPool pool = jobs.open("worker", 1);
array<float> a = array<float>(1);
array<float> f = array<float>(1);
array<int> i = array<int>(1);
array<int> info = array<int>(3);
export string Batch() {
    list<array<float>> inputs = [a];
    JobResult r = pool.run("Big", inputs)[0];
    if (r.ok || r.floats.len() != 0 || r.ints.len() != 0) return "unexpected result";
    return r.error;
}
export string Posted() {
    int id = pool.post("Big", a);
    int done = 0;
    while (done == 0) done = pool.take(f, i, info);
    if (done != id || info[0] != 0) return "unexpected result";
    return pool.error();
}
export string Workers() {
    // 여러 워커가 남은 메모리를 동시에 나누어 써도 모든 항목이 오류로 끝나야 한다.
    JobPool team = jobs.open("worker", 8);
    list<array<float>> inputs = [];
    for (int n in 0,8) inputs.append(a);
    foreach (JobResult r in team.run("Big", inputs))
        if (r.ok || r.error.find("out of memory") < 0) return "unexpected result";
    team.close();
    return "out of memory";
}
void Fill(int count) {
    array<float> input = array<float>(count);
    for (int n in 0,10000000) pool.post("Quick", input);
}
export void Flood() { Fill(1000); }
export void FloodOne() { Fill(1); }
export void FloodEmpty() { Fill(0); }
export void FloodBatch() {
    list<array<float>> inputs = [];
    for (int n in 0,1000000) inputs.append(a);
    pool.run("Quick", inputs);
}
export bool Recover() {
    pool.clear();
    list<array<float>> inputs = [a];
    JobResult r = pool.run("Quick", inputs)[0];
    bool ok = r.ok && r.ints[0] == 42 && pool.pending() == 0;
    pool.close();
    return ok;
}
)";

// 실제 스크립트가 작은 버퍼를 계속 보유한다. 단일 대형 할당 실패와 구분한다.
const struct { const char* name; const char* body; } kinds[] =
{
    { "list", "list<list<float>> rows=[]; for(int n in 0,200000){"
              "list<float> row=[]; row.resize(200); rows.append(row); }" },
    { "array", "list<array<float>> rows=[]; for(int n in 0,200000) rows.append(array<float>(100));" },
    { "string", "list<string> rows=[]; for(int n in 0,10000000)"
                "rows.append(\"abcdefghijklmnopqrstuvwxyz0123456789-\" .. n);" },
    { "append", "list<string> rows=[]; for(int n in 0,10000000){"
                "string s=\"x\"; for(int i in 0,30) s = s .. \"abcdefgh\"; rows.append(s); }" },
    { "map", "list<map<int,int>> rows=[]; for(int n in 0,10000000){"
             "map<int,int> row={}; row[n]=1; rows.append(row); }" },
    // 워커의 배열은 들어가지만 결과로 복사할 자리는 없다.
    { "result", "f.resize(8000000);" },
};

// 비트 배열은 25MB만 쓴다. 필요한 양을 크게 잡아 성공할 할당까지 거부하면 안 된다.
bool CheckFits()
{
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile("array<bool> bits = array<bool>(200000000);", error);
    return program && program->Run().ok();
}

bool Check(const char* kind, const char* entry)
{
    std::string body;
    for (const auto& item : kinds) if (!std::strcmp(kind, item.name)) body = item.body;
    if (body.empty()) return false;
    const std::string source = "int state=42; export int Read(){return state;}"
        "export void Big(array<float> a,array<float> f,array<int> i){ state=99;" + body + "}"
        "export void Quick(array<float> a,array<float> f,array<int> i){ i.resize(1); i[0]=state; }";
    const bool top = !std::strcmp(entry, "main");
    NeoCore::CompileOptions options;
    options.moduleLoader = [&](const std::string& name, const std::string&, NeoCore::ModuleSource& out, NeoCore::Error&) {
        if (name != "worker") return false;
        out.source = source;
        out.sourceName = "allocation_failure_worker.nc";
        return true;
    };
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile(top ? body : owner, error, "allocation_failure.nc", false, options);
    if (!program) { std::fprintf(stderr, "%s\n", error.message.c_str()); return false; }
    auto result = program->Run();
    if (top) return !result.ok() && result.status == NeoCore::ExecutionStatus::Failed &&
                    result.error.message == "out of memory";
    if (!result.ok()) { std::fprintf(stderr, "%s\n", result.error.message.c_str()); return false; }
    result = program->Call(entry);
    // 받지 않은 작업이 쌓이면 게시하던 스크립트가, 나머지는 작업 결과가 오류를 받는다.
    if (!std::strncmp(entry, "Flood", 5))
    {
        if (result.ok() || result.error.message.find("out of memory") != 0) return false;
    }
    else if (!result.ok() || result.value.asString().find("out of memory") == std::string::npos) return false;
    result = program->Call("Recover");
    return result.ok() && result.value.asBool();
}
}

int main(int argc, char** argv)
{
    if (argc != 3) return 1;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    // 상한의 두 종류를 진입 경로에 나누어 확인한다.
    if (!LimitProcess(!std::strcmp(argv[2], "Posted"))) { std::fprintf(stderr, "Cannot apply process memory limit\n"); return 77; }
    if (!(std::strcmp(argv[1], "fits") ? Check(argv[1], argv[2]) : CheckFits())) { std::fprintf(stderr, "OOM check failed for %s %s\n", argv[1], argv[2]); return 1; }
    return 0;
}
