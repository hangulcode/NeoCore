#include "NeoCore.h"
#include "NeoStringLimits.h"
#include <algorithm>
#include "NeoCoreCompiler.h"
#include "NeoCoreModules.h"
#include "NeoCoreConsoleAccess.h"
#include "SampleHost.h"
#include "ConsoleHost.h"
#include "CompilerErrors.h"
#include "Benchmarks.h"
#include "ConsoleDiagnostics.h"
#include "ConsoleExecution.h"
#include "ConsoleTooling.h"
#include <chrono>
#include <thread>
#include <cstdlib>
#include <iostream>
#ifdef NEOCORE_CONSOLE_HTTP
#include "HttpTransport.h"
#endif
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#ifdef _WIN32
static std::string Utf8(const wchar_t* input);
#endif

struct SampleEntry
{
    const char* name;
    const char* description;
    bool automatic;
};

// 기존 콘솔의 0~20번을 유지하고 새 예제는 뒤에 붙인다.
static const SampleEntry Samples[] = {
    {"hello", "Declarations, functions and loops", true},
    {"performance", "Full performance workload [manual benchmark]", false},
    {"callback", "C++ and script function calls", true},
    {"map_callback", "Host Vector3 property getter/setter", true},
    {"9_times", "Multiplication table", true},
    {"string", "UTF-8 and string operations", true},
    {"list", "Typed list operations", true},
    {"map", "Typed maps and sorting", true},
    {"contailer", "Nested collections and sets", true},
    {"slice_run", "Instruction-budget suspension", true},
    {"time_limit", "Bounded calls and sleep/resume", true},
    {"divide_by_zero", "Expected runtime error", true},
    {"delegate", "Function values and closures", true},
    {"coroutine", "Resume, yield and sleep", true},
    {"module", "Imports and separate compilation", true},
    {"http", "Offline HTTP transport checks", true},
    {"regression", "Language regression examples", true},
    {"literal_totype", "Literals and conversions", true},
    {"cycle", "Collection and closure lifetimes", true},
    {"regex", "Regular expressions", true},
    {"time", "UTC, TimeSpan and Stopwatch", true},
    {"fibonacci", "Recursive function calls", true},
    {"structs", "Struct values and copies", true},
    {"vectors", "Vector arithmetic and components", true},
    {"particles", "Particle correctness checks (untimed)", true},
    {"https", "HTTPS request [manual, live network]", false},
    {"math", "Scalar, color, random, vector and quaternion mathematics", true},
    {"json", "Typed JSON encoding and decoding", true},
    {"jobs", "Parallel work on isolated script instances", true},
    {"enums", "Enum types, explicit casts, switch and JSON", true}
};
static const std::size_t SampleCount = sizeof(Samples) / sizeof(Samples[0]);

static void PrintError(const NeoCore::Error& error)
{
    if (!error.diagnostics.empty())
    {
        for (const auto& diagnostic : error.diagnostics)
            std::fprintf(stderr, "%s:%d:%d: %s\n", diagnostic.sourceName.c_str(), diagnostic.line, diagnostic.column, diagnostic.message.c_str());
    }
    else std::fprintf(stderr, "%s:%d:%d: %s\n", error.sourceName.c_str(),
        error.line, error.column, error.message.c_str());
}

static void PrintRuntimeError(const NeoCore::Error& error)
{
    char buffer[NeoScript::DiagnosticCapacity];
    char location[40];
    // 줄을 적지 못한 구간의 오류는 파일 이름 뒤에 '?' 를 적는다.
    const int locationBytes = error.line == NeoCore::DebugLineUnknown
        ? std::snprintf(location, sizeof(location), ":?:%d: ", error.column)
        : std::snprintf(location, sizeof(location), ":%d:%d: ", error.line, error.column);
    // 라이브러리가 마지막에 붙인 표제를 찾는다. 사용자 오류 글에 같은 문구가 있어도 원인으로 남는다.
    const size_t header = error.message.rfind(NeoCore::CallStackHeading);
    const size_t reasonBytes = (std::min)(header, error.message.size());
    // 원인과 행 번호를 먼저 보존하고 긴 파일 이름은 끝부분을 표시한다.
    const size_t available = sizeof(buffer) - 8 - static_cast<size_t>(locationBytes);
    const size_t pathBudget = available - (std::min)(available - 3, reasonBytes);
    size_t start = 0;
    if (error.sourceName.size() > pathBudget) {
        start = error.sourceName.size() - (pathBudget - 3);
        while (start < error.sourceName.size() && (static_cast<unsigned char>(error.sourceName[start]) & 0xc0) == 0x80)
            ++start;
    }
    // 파일 이름과 위치가 앞에 붙고 텍스트 모드가 LF마다 CR을 더하므로, 라이브러리가 1 KiB에 맞춘 스택 글을
    // 그대로 이으면 끝의 진입 프레임이 다시 잘린다. 원인과 표제까지만 쓰고 스택은 남은 자리에 맞춰 다시 붙인다.
    const bool hasStack = header != std::string::npos && !error.stackTrace.empty();
    const size_t headBytes = hasStack ? header + sizeof(NeoCore::CallStackHeading) - 1 : error.message.size();
    size_t used = NeoScript::AppendDiagnostic(buffer, sizeof(buffer) - 1, 0, "%s%s%s%.*s",
        start ? "..." : "", error.sourceName.c_str() + start, location, static_cast<int>(headBytes), error.message.c_str());
    if (hasStack && used < sizeof(buffer) - 1)
    {
        size_t capacity = sizeof(buffer) - 1;
        size_t lineCost = 0;
#ifdef _WIN32
        // 이미 쓴 줄바꿈과 마지막 줄바꿈이 더할 CR을 상한에서 뺀다. 스택 줄의 CR은 줄마다 센다.
        size_t carriageReturns = 1;
        for (size_t i = 0; i < used; ++i) carriageReturns += buffer[i] == '\n' ? 1 : 0;
        capacity = capacity > carriageReturns ? capacity - carriageReturns : 0;
        lineCost = 1;
#endif
        if (used < capacity) NeoCore::AppendCallStack(buffer, capacity, used, error, lineCost);
    }
#ifdef _WIN32
    // 텍스트 모드 stderr는 각 LF를 CRLF로 출력한다. 마지막 줄바꿈까지 상한에 포함한다.
    size_t wireBytes = 2;
    size_t i = 0;
    for (; buffer[i]; ++i) {
        wireBytes += buffer[i] == '\n' ? 2 : 1;
        if (wireBytes > sizeof(buffer) - 1) break;
    }
    if (buffer[i]) {
        const size_t cut = NeoScript::DiagnosticPrefix(buffer, i - 3);
        std::memcpy(buffer + cut, "...", sizeof("..."));
    }
#endif
    std::fprintf(stderr, "%s\n", buffer);
}

static FILE* Open(const std::string& path)
{
#ifdef _WIN32
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()), nullptr, 0);
    if (count <= 0) return nullptr;
    std::wstring wide(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()), &wide[0], count);
    FILE* file = nullptr;
    _wfopen_s(&file, wide.c_str(), L"rb");
    return file;
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

static std::string Directory(const std::string& path)
{
    std::size_t root = !path.empty() && path[0] == '/' ? 1 : 0;
    if (path.size() >= 3 && path[1] == ':' && path[2] == '/') root = 3;
    if (path.compare(0, 2, "//") == 0)
    {
        const std::size_t server = path.find('/', 2);
        const std::size_t share = server == std::string::npos ? server : path.find('/', server + 1);
        root = share == std::string::npos ? path.size() : share;
    }
    const std::size_t end = path.find_last_of("/\\");
    if (end == std::string::npos) return ".";
    return path.substr(0, end < root ? root : end);
}

static bool Read(const std::string& path, std::string& source)
{
    FILE* file = Open(path);
    if (!file) return false;
    source.clear();
    char buffer[4096];
    std::size_t count;
    while ((count = std::fread(buffer, 1, sizeof(buffer), file)) != 0) source.append(buffer, count);
    const bool ok = std::ferror(file) == 0;
    std::fclose(file);
    return ok;
}

#ifdef _WIN32
static std::string CanonicalFromFile(FILE* file, const std::string& path);
#endif

static std::string Canonical(const std::string& path)
{
#ifdef _WIN32
    FILE* file = Open(path);
    if (!file) return path;
    const std::string result = CanonicalFromFile(file, path);
    std::fclose(file);
    return result;
#else
    char* resolved = realpath(path.c_str(), nullptr);
    if (!resolved) return path;
    const std::string result(resolved);
    std::free(resolved);
    return result;
#endif
}

#ifdef _WIN32
// 열린 파일의 정규 경로. 같은 파일을 대소문자만 달리 import해도 초기화는 한 번만 수행하도록 소문자로 맞춘다.
static std::string CanonicalFromFile(FILE* file, const std::string& path)
{
    const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    const DWORD size = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
    std::vector<wchar_t> wide(static_cast<std::size_t>(size) + 1);
    const DWORD count = size ? GetFinalPathNameByHandleW(handle, wide.data(), size + 1, FILE_NAME_NORMALIZED) : 0;
    if (!count || count > size) return ConsoleModuleSourceName(path);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(count), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return ConsoleModuleSourceName(path);
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(count), &result[0], bytes, nullptr, nullptr);
    for (char& ch : result) if (ch == '\\') ch = '/';
    if (result.compare(0, 8, "//?/UNC/") == 0) result = "//" + result.substr(8);
    else if (result.compare(0, 4, "//?/") == 0) result.erase(0, 4);
    return ConsoleModuleSourceName(std::move(result));
}
#endif

// 모듈 소스를 읽고 정규 이름을 정한다. 파일을 한 번만 열고, 크기를 알면 한 번에 읽는다.
static bool ReadModuleFile(const std::string& path, std::string& source, std::string& canonical)
{
    FILE* file = Open(path);
    if (!file) return false;
    source.clear();
    bool ok = true;
    if (std::fseek(file, 0, SEEK_END) == 0)
    {
        const long size = std::ftell(file);
        if (size > 0 && std::fseek(file, 0, SEEK_SET) == 0)
        {
            source.resize(static_cast<std::size_t>(size));
            source.resize(std::fread(&source[0], 1, source.size(), file));
        }
        else std::rewind(file);
    }
    else std::rewind(file);
    // 크기를 모르거나 읽는 동안 늘어난 파일은 끝까지 이어 읽는다.
    char buffer[4096];
    std::size_t count;
    while ((count = std::fread(buffer, 1, sizeof(buffer), file)) != 0) source.append(buffer, count);
    ok = std::ferror(file) == 0;
#ifdef _WIN32
    if (ok) canonical = CanonicalFromFile(file, path);
    std::fclose(file);
#else
    std::fclose(file);
    if (ok) canonical = Canonical(path);
#endif
    return ok;
}

static bool LoadModuleSource(const std::string& name, const std::string& importer,
    NeoCore::ModuleSource& result, NeoCore::Error& error)
{
    std::string directory = Directory(importer);
    for (unsigned level = 0; level < 12; ++level)
    {
        const std::string candidates[] = {directory + "/" + name + ".nc", directory + "/Lib/" + name + ".nc"};
        for (const std::string& path : candidates)
            if (ReadModuleFile(path, result.source, result.sourceName)) return true;
        const std::string parent = Directory(directory);
        if (parent == directory) break;
        directory = parent;
    }
    error.message = "module not found: " + name;
    return false;
}

static std::string WorkingDirectory()
{
#ifdef _WIN32
    const DWORD size = GetCurrentDirectoryW(0, nullptr);
    std::vector<wchar_t> path(size ? size : 1);
    const DWORD count = GetCurrentDirectoryW(static_cast<DWORD>(path.size()), path.data());
    return count && count < path.size() ? Utf8(path.data()) : ".";
#else
    char* path = getcwd(nullptr, 0);
    if (!path) return ".";
    const std::string result(path);
    std::free(path);
    return result;
#endif
}

static std::string ExecutableName(const std::string& argument)
{
#ifdef _WIN32
    std::vector<wchar_t> path(32768);
    const DWORD count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (count && count < path.size()) return Utf8(path.data());
#endif
    return argument;
}

static std::string FindSamples(const std::string& executable)
{
    const std::string bases[] = {WorkingDirectory(), Directory(Canonical(ExecutableName(executable)))};
    for (std::string directory : bases)
    {
        for (char& ch : directory) if (ch == '\\') ch = '/';
        for (;;)
        {
            const std::string candidates[] = {directory + "/Samples/neocore/scripts", directory + "/scripts", directory};
            for (const std::string& candidate : candidates)
            {
                FILE* file = Open(candidate + "/hello.nc");
                if (file)
                {
                    std::fclose(file);
                    return Directory(Canonical(candidate + "/hello.nc"));
                }
            }
            const std::string parent = Directory(directory);
            if (parent == directory) break;
            directory = parent;
        }
    }
    return std::string();
}

static const SampleEntry* FindSample(const std::string& choice)
{
    if (choice == "performace") return &Samples[1];
    for (const SampleEntry& sample : Samples)
        if (choice == sample.name) return &sample;
    if (choice.empty()) return nullptr;
    std::size_t number = 0;
    for (char ch : choice)
    {
        if (ch < '0' || ch > '9') return nullptr;
        number = number * 10 + static_cast<unsigned>(ch - '0');
        if (number >= SampleCount) return nullptr;
    }
    return &Samples[number];
}

struct ConsoleSettings
{
    bool debug;
    bool emitAsm;
    bool stats;
    bool flush = false;
    bool profile = false;
    bool entryPrivateAccess = false;
    bool warnUnused = false;
    std::string hostSchema, hostImplementation, resourceRoot, outputRoot;
    std::size_t diagnosticLimit = 100;
    ConsoleSettings() : debug(false), emitAsm(false), stats(false) {}
};

struct StatsOnExit
{
    bool enabled;
    explicit StatsOnExit(bool value) : enabled(value) {}
    ~StatsOnExit() { if (enabled) PrintAllocationStats(); }
};

static int Execute(const std::string& mode, const std::string& argument,
    const ConsoleSettings& settings, const std::string& sampleDirectory)
{
    // 프로그램과 호스트를 먼저 정리한 뒤 프로세스 전체 할당 상태를 출력한다.
    StatsOnExit stats(settings.stats);
    const bool sample = mode == "--run";
    std::string path = argument;
    if (sample)
    {
        if (argument.find_first_of("/\\.") != std::string::npos)
        { std::fprintf(stderr, "sample name must be a simple name\n"); return 1; }
        if (sampleDirectory.empty())
        { std::fprintf(stderr, "cannot locate sample scripts; pass --sample-dir <directory> or run from the repository\n"); return 1; }
        path = sampleDirectory + "/" + argument + ".nc";
    }
    path = Canonical(path);
    const std::string entrySource = path;
    std::string source;
    if (!Read(path, source)) { std::fprintf(stderr, "cannot read file: %s\n", path.c_str()); return 1; }
    NeoCore::Error error;
    NeoCore::CompileOptions options;
    options.moduleLoader = LoadModuleSource;
    options.moduleCacheKey = ConsoleModuleCacheKey;
    options.emitAsm = settings.emitAsm;
#ifdef NEOCORE_CONSOLE_HTTP
    options.httpTransport = CreateConsoleHttpTransport();
#endif
    SampleHost host(sample ? argument : std::string());
    std::unique_ptr<ConsoleHost> consoleHost;
    options.diagnosticLimit = settings.diagnosticLimit;
    if (!settings.hostSchema.empty())
    {
        NeoCore::HostSchemaDocument document;
        if (!NeoCore::HostSchemaDocument::LoadFile(Canonical(settings.hostSchema), document, error.message, &options.symbols))
        { std::fprintf(stderr, "%s\n", error.message.c_str()); return 1; }
        const std::string implementation = settings.hostImplementation.empty() ? "" : Canonical(settings.hostImplementation);
        try { consoleHost.reset(new ConsoleHost(document, implementation,
            settings.resourceRoot.empty() ? Directory(path) : Canonical(settings.resourceRoot),
            (mode == "--file" || mode == "--run") ? settings.outputRoot : "")); }
        catch (const std::exception& failure) { std::fprintf(stderr, "%s\n", failure.what()); return 1; }
        options.scriptHost = consoleHost->Config();
        if (!implementation.empty())
        {
            std::string implementationSource;
            if (!Read(implementation, implementationSource)) { std::fprintf(stderr, "cannot read host implementation: %s\n", implementation.c_str()); return 1; }
            const std::string applicationPath = path, applicationSource = source;
            const NeoCore::ModuleLoader fallback = options.moduleLoader;
            path += "#console-host";
            const std::string launcher = path;
            options.moduleLoader = [fallback, implementation, implementationSource, applicationPath, applicationSource, launcher](
                const std::string& name, const std::string& importer, NeoCore::ModuleSource& output, NeoCore::Error& failure) {
                if (importer == launcher && name == "__console_host_impl") { output.sourceName = implementation; output.source = implementationSource; return true; }
                if (importer == launcher && name == "__console_host_app") { output.sourceName = applicationPath; output.source = applicationSource; return true; }
                return fallback(name, importer, output, failure);
            };
            source = "import __console_host_impl;\nimport __console_host_app;\n";
        }
    }
    if (sample && argument == "http") options.httpTransport = CreateSampleHttpTransport();
    if (mode == "--emit-backend")
    {
        NeoCore::ModuleBundle bundle;
        std::vector<std::string> external;
        if (consoleHost)
        {
            for (const auto& global : consoleHost->Schema().Globals()) external.push_back(global.name);
            for (const auto& type : consoleHost->Schema().Types().NamedTypes())
                if (consoleHost->Schema().Types().Get(type.second).kind != NeoCore::TypeKind::Enum) external.push_back(type.first);
        }
        if (!NeoCore::BundleModules(source, path, options.moduleLoader, bundle, error, external, &options.defines, options.diagnosticLimit, nullptr, options.moduleCacheKey, nullptr, options.symbols.get())) { PrintError(error); return 1; }
        NeoCore::StaticCompileResult result;
        const auto implementationSource = [&](int line) {
            return options.scriptHost && line > 0 && static_cast<std::size_t>(line) <= bundle.lines.size() &&
                options.scriptHost->allowsSource(bundle.lines[static_cast<std::size_t>(line - 1)].sourceName);
        };
        if (!NeoCore::CompileBundledSource(bundle, result, consoleHost ? &consoleHost->Schema() : nullptr,
            options.diagnosticLimit, options.scriptHost.get(), implementationSource))
        {
            error.sourceName = path; error.message = result.errorMessage;
            error.line = result.errorLine; error.column = result.errorColumn;
            bundle.Translate(error);
            for (const auto& diagnostic : result.diagnostics)
            {
                NeoCore::Error translated; translated.sourceName=path; translated.message=diagnostic.message;
                translated.line=diagnostic.line; translated.column=diagnostic.column;
                bundle.Translate(translated);
                NeoCore::CompileDiagnostic item; item.sourceName=translated.sourceName; item.message=translated.message;
                item.line=translated.line; item.column=translated.column; error.diagnostics.push_back(item);
            }
            PrintError(error); return 1;
        }
        if (std::fwrite(result.loweredSource.data(), 1, result.loweredSource.size(), stdout) != result.loweredSource.size() || std::fflush(stdout) != 0)
        { std::fprintf(stderr, "cannot write backend output\n"); return 1; }
        return 0;
    }
    const NeoCore::HostBindings* bindings = consoleHost ? &consoleHost->Bindings() : host.Bindings();
    std::unique_ptr<NeoCore::Program> program;
    if (settings.warnUnused)
    {
        std::vector<NeoCore::CompileDiagnostic> warnings;
        program = NeoCore::ConsoleCompileAccess::Check(source, bindings, error, path, settings.debug, options,
            settings.entryPrivateAccess ? &entrySource : nullptr, warnings);
        for (const auto& warning : warnings)
            std::fprintf(stderr, "%s:%d:%d: warning: %s\n", warning.sourceName.c_str(), warning.line, warning.column, warning.message.c_str());
    }
    else if (settings.entryPrivateAccess)
        program = NeoCore::ConsoleCompileAccess::Compile(source, bindings, error, path, settings.debug, options, entrySource);
    else if (bindings)
        program = NeoCore::Program::Compile(source, *bindings, error, path, settings.debug, options);
    else program = NeoCore::Program::Compile(source, error, path, settings.debug, options);
    if (!program) { PrintError(error); return 1; }
    for (const auto& warning : program->CompileWarnings())
        std::fprintf(stderr, "%s:%d:%d: warning: %s\n", warning.sourceName.c_str(), warning.line, warning.column, warning.message.c_str());
    if (mode == "--check") { std::puts("Type check and backend compilation passed."); return 0; }
    if (settings.flush) std::cout.setf(std::ios::unitbuf);
    if (settings.profile && !program->SetProfiling(true, error)) { PrintError(error); return 1; }
    // VM별 누적 수치는 프로그램을 놓기 전에 읽고, 프로세스 전체 수치는 StatsOnExit에서 읽는다.
    struct DiagnosticsOnExit {
        NeoCore::Program& program;
        const ConsoleSettings& settings;
        ~DiagnosticsOnExit() {
            if (settings.profile) PrintExecutionProfile(program.ReadProfile());
            if (settings.stats) PrintObjectStats(program.GetObjectStats());
        }
    } diagnostics{*program, settings};
    NeoCore::Result result = RunConsoleProgram(*program, sample, [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    if (sample && argument == "divide_by_zero")
    {
        if (!result.ok() && result.error.message.find("division by zero") != std::string::npos)
        { std::puts("Expected division-by-zero error handled."); return 0; }
        std::fprintf(stderr, "expected division-by-zero error was not observed\n"); return 1;
    }
    if (!result.ok()) { PrintRuntimeError(result.error); return 1; }
    if (result.suspended()) { std::fprintf(stderr, "sample is still suspended after 30000 resume attempts\n"); return 1; }
    if (sample)
    {
        if (!host.Verify(argument, *program, error)) { PrintError(error); return 1; }
        if (argument == "cycle")
        {
            int steps = 0;
            while (program->GetCollectionStats().HasPendingWork() && steps < 1000)
            {
                program->CollectGarbage();
                ++steps;
            }
            const auto gc = program->GetCollectionStats();
            std::printf("[cycle] steps=%d unreachable=%llu\n", steps, static_cast<unsigned long long>(gc.unreachable));
            if (steps < 2 || gc.HasPendingWork() || !gc.unreachable) return 1;
        }
        if (argument == "https") std::puts("\nsample https completed; see the request status above.");
        else std::printf("\nsample %s passed\n", argument.c_str());
    }
    return 0;
}

static bool ValidMode(const std::string& mode)
{
    return mode == "--file" || mode == "--check" || mode == "--emit-backend" || mode == "--run";
}

static void PrintSamples()
{
    std::puts("\nNeoCore sample console");
    for (std::size_t i = 0; i < SampleCount; ++i)
        std::printf("%2u. %-16s %s\n", static_cast<unsigned>(i), Samples[i].name, Samples[i].description);
    std::puts("\nEnter a sample number or name. Commands:");
    std::puts("  all / smoke       Run all offline functional samples");
    std::puts("  debug-smoke       Run functional and source-location checks with debug info");
    std::puts("  compiler-errors   Check typed compiler diagnostics");
    std::puts("  bench-check       Check benchmark results with small untimed inputs");
    std::puts("  pooltrim-check    Check memory-pool reclamation without timing");
    std::puts("  bench / pooltrim  Run manual benchmark / memory-pool diagnostics");
    std::puts("  list              Show this menu again");
    std::puts("  r                 Repeat the last sample");
    std::puts("  q / quit / exit   Exit");
}

static int RunSmoke(const ConsoleSettings& settings, const std::string& sampleDirectory)
{
    unsigned passed = 0, failed = 0;
    for (const SampleEntry& sample : Samples)
    {
        if (!sample.automatic) continue;
        std::printf("\n--- %s ---\n", sample.name);
        std::fflush(stdout);
        if (Execute("--run", sample.name, settings, sampleDirectory) == 0) ++passed;
        else { ++failed; std::printf("sample %s FAILED\n", sample.name); }
    }
    std::printf("\nFunctional samples: %u passed, %u failed.\n", passed, failed);
    std::puts("Skipped: performance (benchmark), https (live network).");
    return failed ? 1 : 0;
}

static int RunDebugSmoke(ConsoleSettings settings, const std::string& sampleDirectory)
{
    settings.debug = true;
    const int samples = RunSmoke(settings, sampleDirectory);
    NeoCore::Error error;
    auto program = NeoCore::Program::Compile("int zero = 0;\nprint(1 / zero);\n",
        error, "debug-smoke.nc", true);
    if (!program) { PrintError(error); return 1; }
    const NeoCore::Result result = program->Run();
    if (result.ok() || result.error.line != 2 || result.error.sourceName != "debug-smoke.nc")
    { std::fprintf(stderr, "Debug source-location check FAILED\n"); PrintError(result.error); return 1; }
    std::puts("Debug source-location check passed.");
    std::puts("DAP breakpoint and stepping checks run in the protocol regression suite.");
    return samples;
}

static int Usage(int status = 2)
{
    std::puts("Usage: neocore [--debug]                         Interactive sample menu");
    std::puts("       neocore --list                          List samples");
    std::puts("       neocore --run <name-or-number>           Run one sample");
    std::puts("       neocore --smoke | --run-all              Offline functional samples");
    std::puts("       neocore --debug-smoke                    Debug-info functional checks");
    std::puts("       neocore --compiler-error-regression     Typed compiler diagnostics");
    std::puts("       neocore --bench | --bench-check          Timed / untimed benchmarks");
    std::puts("       neocore --pooltrim                      Memory-pool diagnostics");
    std::puts("       neocore --pooltrim-check                Untimed memory-pool checks");
    std::puts("       neocore --file|--check|--emit-backend <file.nc>");
    std::puts("  --file resumes until completion or failure. Samples allow up to 30000 resumes per run.");
    std::puts("Options: --debug, --asm, --stats, --profile, --flush (before or after the command)");
    std::puts("  --flush: flush script print output immediately, including when redirected to a file or pipe");
    std::puts("  --stats: VM object counts by kind before shutdown and process allocations after shutdown");
    std::puts("  --profile: function/host calls, self/inclusive time and self %, sorted by self time");
    std::puts("  Add --debug for private function names and source locations; profiling adds overhead.");
    std::puts("         --sample-dir <directory> (named samples and menu; relative to working directory)");
    std::puts("         --entry-private-access (only --file/--check; private module access for the entry source)");
    std::puts("         --warn-unused (only --check; unused file constants, globals and functions)");
    std::puts("         --host <schema.json> --host-impl <implementation.nc> --resource-root <directory>");
    std::puts("         --output-root <existing directory> (enable Headless.WriteText for the host implementation)");
    std::puts("         --max-errors <count> (default 100); host implementations are console-only");
    std::puts("       neocore --dap | --lsp                    Typed editor protocols (stdio)");
    std::puts("Not yet ported: --v2smoke, untyped --globals.");
    return status;
}

static int RunMenu(const ConsoleSettings& settings, const std::string& sampleDirectory)
{
    PrintSamples();
    std::string choice;
    const SampleEntry* previous = nullptr;
    for (;;)
    {
        std::printf("\nNeoCore> ");
        std::fflush(stdout);
        if (!std::getline(std::cin, choice)) { std::puts(""); return std::cin.bad() ? 1 : 0; }
        const std::size_t first = choice.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) continue;
        choice = choice.substr(first, choice.find_last_not_of(" \t\r\n") - first + 1);
        if (choice == "q" || choice == "quit" || choice == "exit" || choice == "\x1b") return 0;
        if (choice == "list" || choice == "help" || choice == "?") { PrintSamples(); continue; }
        if (choice == "all" || choice == "smoke") { RunSmoke(settings, sampleDirectory); continue; }
        if (choice == "debug-smoke") { RunDebugSmoke(settings, sampleDirectory); continue; }
        if (choice == "compiler-errors") { RunCompilerErrorRegression(settings.debug); continue; }
        if (choice == "bench-check") { RunBenchmarkChecks(settings.debug); continue; }
        if (choice == "pooltrim-check") { RunPoolTrimChecks(settings.debug); continue; }
        if (choice == "bench") { RunBenchmarks(settings.debug); continue; }
        if (choice == "pooltrim") { RunPoolTrim(settings.debug); continue; }
        const SampleEntry* sample = choice == "r" ? previous : FindSample(choice);
        if (!sample)
        { std::fprintf(stderr, "Unknown selection: %s. Enter a sample number/name, list, all or q.\n", choice.c_str()); continue; }
        previous = sample;
        std::printf("\n--- %s ---\n", sample->name);
        if (Execute("--run", sample->name, settings, sampleDirectory) != 0)
            std::printf("sample %s FAILED\n", sample->name);
    }
}

static int RunConsoleCommand(const std::vector<std::string>& positional,
    const ConsoleSettings& settings, const std::string& sampleDirectory)
{
    if (positional.empty()) return RunMenu(settings, sampleDirectory);
    const std::string& mode = positional[0];
    if (positional.size() == 1)
    {
        if (mode == "--help" || mode == "-h") return Usage(0);
        if (mode == "--list") { PrintSamples(); return 0; }
        if (mode == "--smoke" || mode == "--run-all") return RunSmoke(settings, sampleDirectory);
        if (mode == "--debug-smoke") return RunDebugSmoke(settings, sampleDirectory);
        if (mode == "--compiler-error-regression") return RunCompilerErrorRegression(settings.debug);
        if (mode == "--bench") return RunBenchmarks(settings.debug);
        if (mode == "--bench-check") return RunBenchmarkChecks(settings.debug);
        if (mode == "--pooltrim") return RunPoolTrim(settings.debug);
        if (mode == "--pooltrim-check") return RunPoolTrimChecks(settings.debug);
        if (mode == "--v2smoke")
        {
            std::fprintf(stderr, "%s is not yet ported to NeoCore; the legacy NeoScript VM/debugger/language-service checks do not validate .nc.\n", mode.c_str());
            return 2;
        }
    }
    if (positional.size() != 2 || !ValidMode(mode)) return Usage();
    std::string argument = positional[1];
    if (mode == "--run")
    {
        const SampleEntry* sample = FindSample(argument);
        if (sample) argument = sample->name;
    }
    return Execute(mode, argument, settings, sampleDirectory);
}

static int ConsoleMain(const std::vector<std::string>& arguments)
{
    ConsoleSettings settings;
    std::string sampleDirectory;
    std::vector<std::string> positional;
    for (std::size_t i = 1; i < arguments.size(); ++i)
    {
        const std::string& argument = arguments[i];
        if (argument == "--debug") settings.debug = true;
        else if (argument == "--profile") settings.profile = true;
        else if (argument == "--asm") settings.emitAsm = true;
        else if (argument == "--stats") settings.stats = true;
        else if (argument == "--flush") settings.flush = true;
        else if (argument == "--entry-private-access") settings.entryPrivateAccess = true;
        else if (argument == "--warn-unused") settings.warnUnused = true;
        else if (argument == "--sample-dir")
        {
            if (i + 1 == arguments.size() || arguments[i + 1].empty() || arguments[i + 1].compare(0, 2, "--") == 0)
            { std::fprintf(stderr, "--sample-dir needs a directory\n"); return 2; }
            sampleDirectory = arguments[++i];
        }
        else if (argument == "--host" || argument == "--host-impl" || argument == "--resource-root" || argument == "--output-root" || argument == "--max-errors")
        {
            if (i + 1 == arguments.size()) { std::fprintf(stderr, "%s needs a value\n", argument.c_str()); return 2; }
            const std::string value = arguments[++i];
            if (argument == "--host") settings.hostSchema = value;
            else if (argument == "--host-impl") settings.hostImplementation = value;
            else if (argument == "--resource-root") settings.resourceRoot = value;
            else if (argument == "--output-root")
            {
                if (value.empty() || value.compare(0, 2, "--") == 0)
                { std::fprintf(stderr, "--output-root needs a directory\n"); return 2; }
                settings.outputRoot = value;
            }
            else
            {
                char* end = nullptr; const unsigned long long count = std::strtoull(value.c_str(), &end, 10);
                if (value.empty() || value[0] == '-' || *end || count == 0 || count > 10000)
                { std::fprintf(stderr, "--max-errors must be in [1, 10000]\n"); return 2; }
                settings.diagnosticLimit = static_cast<std::size_t>(count);
            }
        }
        else if (argument == "--globals")
        { std::fprintf(stderr, "NeoCore requires HostSchema/HostBindings for typed globals; --globals name-only declarations are unsupported.\n"); return 2; }
        else positional.push_back(argument);
    }
    if (!settings.hostImplementation.empty() && settings.hostSchema.empty())
    { std::fprintf(stderr, "--host-impl requires --host\n"); return 2; }
    if (!settings.outputRoot.empty() && settings.hostImplementation.empty())
    { std::fprintf(stderr, "--output-root requires --host-impl\n"); return 2; }
    if (settings.profile && (positional.size() != 2 || (positional[0] != "--file" && positional[0] != "--run")))
    { std::fprintf(stderr, "--profile requires --file <file.nc> or --run <sample>\n"); return 2; }
    if (settings.entryPrivateAccess && (positional.size() != 2 ||
        (positional[0] != "--file" && positional[0] != "--check")))
    { std::fprintf(stderr, "--entry-private-access requires --file <file.nc> or --check <file.nc>\n"); return 2; }
    if (settings.warnUnused && (positional.size() != 2 || positional[0] != "--check"))
    { std::fprintf(stderr, "--warn-unused requires --check <file.nc>\n"); return 2; }
    // 명시한 경로가 잘못되어도 자동 탐색으로 다른 샘플을 실행하지 않는다.
    if (sampleDirectory.empty()) sampleDirectory = FindSamples(arguments[0]);
    // 표준 출력을 통신에 쓰는 어댑터와 언어 서버는 각 프로토콜에서 출력을 관리한다.
    if (positional.size() == 1)
    {
        const std::string& mode = positional[0];
        if (mode == "--dap")
        {
            if (!settings.hostSchema.empty()) { std::fprintf(stderr, "--host is supported by --check, --file, --emit-backend and --lsp; DAP host loading is not implemented\n"); return 2; }
            return RunNeoCoreDebugAdapter();
        }
        if (mode == "--lsp") return RunNeoCoreLanguageServer(settings.hostSchema, settings.hostImplementation, settings.resourceRoot, settings.diagnosticLimit);
    }

    const int status = RunConsoleCommand(positional, settings, sampleDirectory);
    if (status != 0) return status;

    // print는 cout, 검사 결과와 통계는 stdout에 쓴다. 마지막 버퍼를 비울 때 생기는 오류와
    // 실행 중 이미 실패한 쓰기를 모두 확인하되 기존 명령의 오류는 덮어쓰지 않는다.
    std::cout.flush();
    if (std::fflush(stdout) != 0 || std::ferror(stdout) || !std::cout)
    {
        std::fprintf(stderr, "cannot write standard output\n");
        return 1;
    }
    return 0;
}

#ifdef _WIN32
static std::string Utf8(const wchar_t* input)
{
    int size = WideCharToMultiByte(CP_UTF8, 0, input, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 0) return std::string();
    std::vector<char> buffer(static_cast<std::size_t>(size));
    WideCharToMultiByte(CP_UTF8, 0, input, -1, buffer.data(), size, nullptr, nullptr);
    return std::string(buffer.data());
}

// Windows는 유니코드 인자와 파일 경로를 그대로 사용한다.
int wmain(int argc, wchar_t** argv)
{
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> arguments;
    for (int i = 0; i < argc; ++i) arguments.push_back(Utf8(argv[i]));
    return ConsoleMain(arguments);
}
#else
int main(int argc, char** argv)
{
    std::vector<std::string> arguments;
    for (int i = 0; i < argc; ++i) arguments.push_back(argv[i]);
    return ConsoleMain(arguments);
}
#endif
