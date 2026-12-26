#include "NeoStringLimits.h"
#include "ConsoleTooling.h"
#include "ConsoleHost.h"
#include "HttpTransport.h"
#include "../../NeoSource/NeoCoreDebugger.h"
#include "../../NeoSource/NeoCoreCompiler.h"
#include "../../NeoSource/NeoCoreModules.h"
#include "../../NeoSource/NeoCoreApi.h"
#include "../../NeoSource/NeoJsonVendor.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <condition_variable>
#include <fcntl.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <poll.h>
#define _dup dup
#define _dup2 dup2
#define _close close
#define _read read
#define _fileno fileno
#define _fdopen fdopen
#define _O_BINARY 0
static int _pipe(int fd[2], unsigned, int) { return pipe(fd); }
#endif

// Windows에서는 선택한 드라이브와 짧은 경로 표기를 보존한다. 파일 핸들에서
// 최종 경로를 다시 구하면 편집기가 보낸 중단점 및 문서 경로와 달라질 수 있다.
std::string ConsoleFullPath(const std::string& path)
{
#ifdef _WIN32
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
    if (!count) return path;
    std::vector<wchar_t> wide(static_cast<std::size_t>(count));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, wide.data(), count);
    const DWORD size = GetFullPathNameW(wide.data(), 0, nullptr, nullptr);
    std::vector<wchar_t> full(static_cast<std::size_t>(size) + 1);
    const DWORD length = GetFullPathNameW(wide.data(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (!length || length >= full.size()) return path;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, full.data(), static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(bytes), '\0');
    if (bytes) WideCharToMultiByte(CP_UTF8, 0, full.data(), static_cast<int>(length), &result[0], bytes, nullptr, nullptr);
    std::replace(result.begin(), result.end(), '\\', '/');
    return result;
#else
    char* resolved = realpath(path.c_str(), nullptr);
    if (!resolved) return path;
    const std::string result(resolved);
    std::free(resolved);
    return result;
#endif
}

using NeoCore::IDebugListener;
using NeoCore::DebugStopReason;
using NeoCore::DebugLocation;
using NeoCore::DebugStackFrame;
using NeoCore::DebugVariable;
namespace
{
// 파일 부재만 빈 사유로 반환한다. 잠금이나 접근 거부를 모듈 부재로 오인하지 않는다.
static FILE* OpenSource(const std::string& path, std::string& reason)
{
#ifdef _WIN32
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
    if (!count) { reason = "invalid UTF-8 path"; return nullptr; }
    std::vector<wchar_t> wide(static_cast<std::size_t>(count));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, wide.data(), count);
    // 편집기가 같은 모듈을 저장하거나 임시 파일로 교체하는 동안에도 읽을 수 있게 한다.
    HANDLE handle = CreateFileW(wide.data(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        const DWORD code = GetLastError();
        if (code == ERROR_SHARING_VIOLATION) reason = "sharing violation";
        else if (code == ERROR_ACCESS_DENIED)
        {
            const DWORD attributes = GetFileAttributesW(wide.data());
            reason = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)
                ? "path is a directory" : "access denied";
        }
        else if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND)
            reason = "Windows error " + std::to_string(code);
        return nullptr;
    }
    const int fd = _open_osfhandle(reinterpret_cast<std::intptr_t>(handle), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd == -1) { CloseHandle(handle); reason = "cannot open file descriptor"; return nullptr; }
    FILE* file = _fdopen(fd, "rb");
    if (!file) { _close(fd); reason = "cannot open file stream"; }
#else
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file && errno != ENOENT) reason = std::strerror(errno);
#endif
    return file;
}

static bool ReadSource(const std::string& path, std::string& source, std::string& reason, bool module)
{
    const std::unique_ptr<FILE, decltype(&std::fclose)> reader(OpenSource(path, reason), &std::fclose);
    if (!reader) return false;
    FILE* file = reader.get();
    source.clear();
    if (module)
    {
        // 디렉터리는 일반 파일처럼 크기를 구하거나 읽지 않는다.
#ifndef _WIN32
        struct stat info;
        if (fstat(fileno(file), &info) != 0) { reason = std::strerror(errno); return false; }
        if (S_ISDIR(info.st_mode)) { reason = "path is a directory"; return false; }
#endif
        // 크기를 알면 한 번에 읽고, 크기가 바뀌거나 알려지지 않은 경우 끝까지 이어 읽는다.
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
    }
    char buffer[4096];
    std::size_t count;
    while ((count = std::fread(buffer, 1, sizeof(buffer), file)) != 0) source.append(buffer, count);
    if (std::ferror(file)) { reason = "file read failed"; return false; }
    return true;
}

static bool ReadSource(const std::string& path, std::string& source)
{
    std::string reason;
    return ReadSource(path, source, reason, false);
}

static std::string Directory(const std::string& path)
{
    const std::size_t end = path.find_last_of("/\\");
    if (end == std::string::npos) return ".";
    if (end == 0) return path.substr(0, 1);
    if (end == 2 && path[1] == ':') return path.substr(0, 3);
    return path.substr(0, end);
}

static bool LoadModule(const std::string& name, const std::string& importer, const std::string& library,
    NeoCore::ModuleSource& result, NeoCore::Error& error, bool lowercasePaths,
    const std::map<std::string, const std::string*>* overlays = nullptr, std::set<std::string>* dependencies = nullptr)
{
    // 고정 원칙: 모듈마다 경로를 하나만 결정한다. 실패해도 상위 폴더나 Lib 등으로 재검색하지 않는다.
    const std::string directory = library.empty() ? Directory(importer) : library;
    const std::string full = ConsoleFullPath(directory + "/" + name + ".nc");
    // 디스크와 편집 중인 문서 모두 같은 이름으로 등록한다. 파일은 원래 대소문자로 연다.
    std::string identity = NeoCore::NormalizeSourcePath(full, lowercasePaths);
    if (dependencies) dependencies->insert(identity);
    if (overlays)
    {
        const auto found = overlays->find(identity);
        if (found != overlays->end())
        {
            result.source = *found->second;
            result.sourceName = std::move(identity);
            return true;
        }
    }
    std::string reason;
    if (ReadSource(full, result.source, reason, true))
    {
        result.sourceName = std::move(identity);
        return true;
    }
    error.message = reason.empty() ? "module not found: " + name + " (" + full + ")"
        : "cannot read module file: " + full + " (" + reason + ")";
    return false;
}

// 구현을 먼저 초기화하고 앱을 실행하는 가상 진입점이다. 각 파일의 원래 경로를
// 보존해 중단점, 컴파일 진단, 편집 중인 모듈이 같은 소스를 가리키게 한다.
static void AddHostLauncher(NeoCore::ModuleLoader& loader, std::string& path, std::string& source,
    const std::string& implementation, const std::string& implementationSource)
{
    const std::string applicationPath = path, application = std::move(source);
    const NeoCore::ModuleLoader fallback = std::move(loader);
    path += "#console-host";
    const std::string launcher = path;
    loader = [fallback, implementation, implementationSource, applicationPath, application, launcher](
        const std::string& name, const std::string& importer, NeoCore::ModuleSource& output, NeoCore::Error& error) {
        if (importer == launcher && name == "__console_host_impl")
        { output.sourceName = implementation; output.source = implementationSource; return true; }
        if (importer == launcher && name == "__console_host_app")
        { output.sourceName = applicationPath; output.source = application; return true; }
        return fallback(name, importer, output, error);
    };
    source = "import __console_host_impl;\nimport __console_host_app;\n";
}

static std::string JsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        default:
            if (c < 0x20) { char buf[7]; snprintf(buf, sizeof(buf), "\\u%04x", c); out += buf; }
            else out += static_cast<char>(c);
            break;
        }
    }
    return out;
}

static int Utf16Column(const std::string& source, int line, int column);

static FILE* g_DapOutput = stdout;
static std::mutex g_DapOutputMutex;
static constexpr size_t ProtocolMaxBody = 8 * 1024 * 1024;
static constexpr size_t ProtocolMaxHeader = 8192;

static bool ProtocolContentLength(const std::string& header, size_t& length)
{
    bool found = false;
    std::istringstream input(header);
    std::string line;
    while (std::getline(input, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t colon = line.find(':');
        if (colon == std::string::npos) return false;
        std::string key = line.substr(0, colon);
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
        if (key != "content-length") continue;
        if (found) return false;
        found = true;
        size_t pos = colon + 1;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        length = 0;
        const size_t start = pos;
        while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9')
        {
            size_t digit = static_cast<size_t>(line[pos++] - '0');
            if (length > (ProtocolMaxBody - digit) / 10) return false;
            length = length * 10 + digit;
        }
        if (pos == start) return false;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        if (pos != line.size() || length == 0) return false;
    }
    return found;
}

using InputClock = std::chrono::steady_clock;
using InputDeadline = InputClock::time_point;
const InputDeadline CheckInput = InputDeadline::min();
const InputDeadline WaitForInput = InputDeadline::max();

#ifdef _WIN32
// Windows의 동기 표준 입력 파이프는 읽기 제한 시간을 지정할 수 없다. 예약된 진단이 있고
// 파이프가 비었을 때만 보조 스레드를 만든다. 요청받은 조각 하나만 읽고 다음 요청을 기다린다.
// 프레임 해석과 세션 처리는 모두 호출 스레드에 남겨 둔다.
class TimedPipeRead
{
    enum class State { Idle, Reading, Ready, Stop };
    State state = State::Idle;
    std::mutex mutex;
    std::condition_variable changed;
    char bytes[8192];
    int count = 0;
    std::thread worker;

    void Run()
    {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;)
        {
            changed.wait(lock, [&] { return state == State::Reading || state == State::Stop; });
            if (state == State::Stop) return;
            lock.unlock();
            const int received = _read(_fileno(stdin), bytes, sizeof(bytes));
            lock.lock();
            count = received;
            state = State::Ready;
            changed.notify_one();
        }
    }
public:
    TimedPipeRead() : worker(&TimedPipeRead::Run, this) {}
    ~TimedPipeRead()
    {
        // 프레임을 완성한 뒤에는 미리 읽지 않는다. exit, EOF, 프레임 오류 모두 읽기가 끝난 뒤 처리된다.
        {
            std::lock_guard<std::mutex> lock(mutex);
            state = State::Stop;
        }
        changed.notify_one();
        worker.join();
    }

    bool Pending()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return state != State::Idle;
    }

    int Read(std::string& buffer, InputDeadline deadline)
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (state == State::Idle)
        {
            state = State::Reading;
            changed.notify_one();
        }
        const auto ready = [&] { return state == State::Ready; };
        if (deadline == WaitForInput) changed.wait(lock, ready);
        else if (!changed.wait_until(lock, deadline, ready)) return 0;
        state = State::Idle;
        if (count <= 0) return -1;
        buffer.append(bytes, static_cast<size_t>(count));
        return count;
    }
};
#endif

// VM과 디버거는 같은 스레드에서 처리하고 짧은 실행 구간 사이에 요청을 읽는다.
class DapInput
{
    std::string buffered;
    size_t expected = 0;
#ifdef _WIN32
    std::unique_ptr<TimedPipeRead> timed;
#endif
public:
    int Poll(std::string& body, InputDeadline deadline)
    {
        // 입력을 읽었으면 바로 프레임을 확인한다. 이미 도착한 편집이나 조회보다
        // 예약된 진단을 먼저 처리하거나 파이프 조각마다 잠들지 않는다.
        for (;;)
        {
            const int state = Extract(body);
            if (state) return state;
            // 헤더나 본문 일부만 와도 처음 계산한 마감을 유지한다.
            const int count = ReadMore(deadline);
            if (count <= 0) return count;
        }
    }
private:
    int Extract(std::string& body)
    {
        if (!expected)
        {
            size_t end = buffered.find("\r\n\r\n");
            if (end != std::string::npos)
            {
                if (end > ProtocolMaxHeader || !ProtocolContentLength(buffered.substr(0, end), expected)) return -1;
                buffered.erase(0, end + 4);
            }
            else if (buffered.size() > ProtocolMaxHeader) return -1;
        }
        if (expected && buffered.size() >= expected)
        {
            body.assign(buffered.data(), expected);
            buffered.erase(0, expected);
            expected = 0;
            return 1;
        }
        return 0;
    }

    int ReadMore(InputDeadline deadline)
    {
        char bytes[8192];
#ifdef _WIN32
        // 시간 초과 뒤에도 진행 중인 읽기는 하나뿐이다. 그 결과를 받기 전에 stdin을 다시 읽지 않는다.
        if (timed && timed->Pending()) return timed->Read(buffered, deadline);
        HANDLE input = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdin)));
        DWORD available = sizeof(bytes);
        if (deadline != WaitForInput && GetFileType(input) == FILE_TYPE_PIPE)
        {
            if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr)) return -1;
            if (!available)
            {
                if (deadline == CheckInput || deadline <= InputClock::now()) return 0;
                if (!timed) timed.reset(new TimedPipeRead);
                return timed->Read(buffered, deadline);
            }
        }
        const int count = _read(_fileno(stdin), bytes, static_cast<unsigned>(std::min<DWORD>(available, sizeof(bytes))));
#else
        struct pollfd input = {fileno(stdin), POLLIN, 0};
        int count;
        for (;;)
        {
            int timeout = -1;
            if (deadline == CheckInput) timeout = 0;
            else if (deadline != WaitForInput)
            {
                const auto remaining = deadline - InputClock::now();
                // poll은 밀리초 단위다. 마지막 1ms 미만에서 반복 조회하지 않도록 올림한다.
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
                if (ms < remaining) ++ms;
                timeout = ms.count() > 0 ? static_cast<int>(ms.count()) : 0;
            }
            const int state = poll(&input, 1, timeout);
            if (state < 0 && errno == EINTR) continue;
            if (state <= 0) return state;
            count = static_cast<int>(read(fileno(stdin), bytes, sizeof(bytes)));
            if (count >= 0 || errno != EINTR) break;
        }
#endif
        if (count <= 0) return -1;
        buffered.append(bytes, static_cast<size_t>(count));
        return count;
    }
};

static void DapSendMessage(const std::string& body)
{
    std::lock_guard<std::mutex> lock(g_DapOutputMutex);
    FILE* out = g_DapOutput ? g_DapOutput : stdout;
    fprintf(out, "Content-Length: %zu\r\n\r\n", body.size());
    fwrite(body.data(), 1, body.size(), out);
    fflush(out);
}

class ProtocolJson
{
    yyjson_doc* doc = nullptr;
public:
    explicit ProtocolJson(const std::string& body) : doc(yyjson_read(body.data(), body.size(), 0)) {}
    ~ProtocolJson() { if (doc) yyjson_doc_free(doc); }
    yyjson_val* Root() const { return doc ? yyjson_doc_get_root(doc) : nullptr; }
};
static yyjson_val* JsonMember(yyjson_val* object, const char* key) { return yyjson_obj_get(object, key); }
static int JsonInteger(yyjson_val* v, int fallback)
{
    if (!yyjson_is_int(v)) return fallback;
    if (yyjson_is_uint(v) && yyjson_get_uint(v) > INT_MAX) return fallback;
    int64_t n = yyjson_get_sint(v);
    return n < INT_MIN || n > INT_MAX ? fallback : static_cast<int>(n);
}
static int JsonInt(yyjson_val* object, const char* key, int fallback = 0)
{
    return JsonInteger(JsonMember(object, key), fallback);
}
static bool JsonBool(yyjson_val* object, const char* key, bool fallback = false)
{
    yyjson_val* v = JsonMember(object, key);
    return yyjson_is_bool(v) ? yyjson_get_bool(v) : fallback;
}
static std::string JsonString(yyjson_val* object, const char* key)
{
    yyjson_val* v = JsonMember(object, key);
    return yyjson_is_str(v) ? std::string(yyjson_get_str(v), yyjson_get_len(v)) : std::string();
}
static std::string JsonValueText(yyjson_val* value)
{
    if (!value) return "null";
    size_t length = 0;
    char* text = yyjson_val_write(value, 0, &length);
    std::string result = text ? std::string(text, length) : "null";
    free(text);
    return result;
}

struct ProtocolBreakpoint { int line; bool supported; };
static std::vector<ProtocolBreakpoint> JsonBreakpoints(yyjson_val* arguments)
{
    std::vector<ProtocolBreakpoint> result;
    yyjson_val* list = JsonMember(arguments, "breakpoints");
    if (!list)
    {
        yyjson_val* lines = JsonMember(arguments, "lines");
        for (size_t i = 0; i < yyjson_arr_size(lines); ++i)
            result.push_back({JsonInteger(yyjson_arr_get(lines, i), -1), true});
        return result;
    }
    for (size_t i = 0; i < yyjson_arr_size(list); ++i)
    {
        yyjson_val* bp = yyjson_arr_get(list, i);
        bool supported = !JsonMember(bp, "condition") && !JsonMember(bp, "hitCondition") && !JsonMember(bp, "logMessage");
        result.push_back({JsonInt(bp, "line", -1), supported});
    }
    return result;
}

// 파이프 읽기 경계에서 잘린 UTF-8 바이트를 보관하고 EOF의 미완성 문자만 대체한다.
static size_t Utf8CompletePrefix(const std::string& text)
{
    if (text.empty()) return 0;
    size_t start = text.size() - 1;
    while (start && (static_cast<unsigned char>(text[start]) & 0xc0) == 0x80) --start;
    unsigned char lead = static_cast<unsigned char>(text[start]);
    size_t width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    return text.size() - start < width ? start : text.size();
}


static std::string ConsoleModuleCacheKey(const std::string& name, const std::string& importer,
    bool lowercasePaths, bool fixedDirectory)
{
    // 가상 진입점은 같은 폴더의 실제 파일과 다른 모듈을 제공할 수 있다.
    static const char launcherSuffix[] = "#console-host";
    const std::size_t length = sizeof(launcherSuffix) - 1;
    if (importer.size() >= length && importer.compare(importer.size() - length, length, launcherSuffix) == 0) return {};
    // 고정 폴더를 지정하면 진입점과 중첩 모듈에서 같은 이름을 가져와도 파일을 한 번만 읽는다.
    std::string request = fixedDirectory ? name : Directory(importer) + "/" + name;
#ifdef _WIN32
    return NeoCore::NormalizeSourcePath(std::move(request), lowercasePaths);
#else
    if (!lowercasePaths) return request;
    // 조회 키만 소문자로 만든다. 대문자 앞에는 '~'를 두어 Wallet.nc와 wallet.nc를 구별한다.
    // 파일명에 들어 있는 '~'도 이스케이프하므로 서로 다른 경로가 같은 키가 되지 않는다.
    std::string key;
    key.reserve(request.size());
    for (char ch : request)
    {
        if (ch >= 'A' && ch <= 'Z')
        {
            key += '~';
            ch = static_cast<char>(ch - 'A' + 'a');
        }
        else if (ch == '~') key += '~';
        key += ch;
    }
    return key;
#endif
}

static NeoCore::ModuleCacheKey MakeModuleCacheKey(bool lowercasePaths, const std::string& library)
{
    const bool fixedDirectory = !library.empty();
    return [lowercasePaths, fixedDirectory](const std::string& name, const std::string& importer) {
        return ConsoleModuleCacheKey(name, importer, lowercasePaths, fixedDirectory);
    };
}

static bool HasScriptExtension(const std::string& path)
{
    // Windows에서 .NC 확장자를 인식하는 규칙은 파일 이름 비교 설정과 별개다.
    return path.size() >= 3 && NeoCore::NormalizeSourcePath(path.substr(path.size() - 3), true) == ".nc";
}

static std::string UriPath(const std::string& uri);
static std::string PathUri(std::string path);

class NeoDapSession : public IDebugListener
{
    const bool lowercasePaths;
    const ConsoleHostSettings& hostSettings;
    std::unique_ptr<ConsoleHost> host;
public:
    NeoDapSession(const ConsoleHostSettings& settings, bool lowercase) : lowercasePaths(lowercase), hostSettings(settings) {}
	std::string libraryPath;
    std::unique_ptr<NeoCore::Program> owner;

	int seq = 1;
    std::unique_ptr<NeoCore::Runtime> runtime;
    NeoCore::Debugger* dbg = nullptr;
    std::unique_ptr<NeoCore::Instance> instance;
	std::string sourcePath;
	NeoCore::Error compileError;
	std::vector<std::string> sourceFiles;
	std::map<std::string, std::string> clientSourcePaths;
	std::map<int, std::vector<int>> breakpointsByFile;
	std::set<int> executableLines;
	std::map<int, std::set<int>> executableLinesByFile;
	DebugStopReason lastStopReason = DebugStopReason::Pause;
	DebugLocation lastStopLocation;
	bool terminated = false;
	bool initialRunStarted = false;
	bool noDebugMode = false;
	int nextVariableReference = 1000000;
    std::map<int, const std::vector<DebugVariable>*> variableReferences;
    std::map<const std::vector<DebugVariable>*, int> childReferences;
    std::map<int, std::vector<DebugVariable>> frameVariables;
    // 자식 참조가 가리키는 값은 다음 재개까지 주소가 바뀌지 않아야 한다.
    std::map<std::pair<int, std::string>, DebugVariable> evaluated;
    std::vector<DebugStackFrame> stoppedFrames;
    std::mutex sendMutex;
    bool uriPaths = false;
    bool supportsVariableType = false;
    int lineOffset = 0, columnOffset = 0;
    bool running = false;
    bool pendingStop = false;
    bool faultStopped = false;
    std::string lastStopError;
    int savedStdout = -1;
    int captureWrite = -1;
    std::thread outputThread;
    std::ios::fmtflags oldCoutFlags{};

    ~NeoDapSession() { ReleaseProgram(); }

    void ReleaseProgram()
    {
        StopCapture();
        if (dbg) dbg->SetListener(nullptr);
        dbg = nullptr;
        // 바인딩과 객체 조회 콜백이 호스트를 참조하므로 런타임을 먼저 해제한다.
        instance.reset();
        owner.reset();
        runtime.reset();
        host.reset();
    }

	void ClearVariableReferences()
	{
		variableReferences.clear();
        childReferences.clear();
        frameVariables.clear();
        evaluated.clear();
        stoppedFrames.clear();
		nextVariableReference = 1000000;
	}

    const std::vector<DebugVariable>& GetFrameVariables(int frame)
    {
        static const std::vector<DebugVariable> empty;
        if (frame < 0 || frame >= 64) return empty;
        auto found = frameVariables.find(frame);
        if (found != frameVariables.end()) return found->second;
        if (faultStopped || !dbg) return empty;
        auto& vars = frameVariables[frame];
        dbg->GetFrameVariables(*instance, frame, vars);
        return vars;
    }
    const DebugVariable* Evaluate(int frame, const std::string& name, const std::string& context)
    {
        if (!dbg || !instance || name.empty()) return nullptr;
        // 일부 클라이언트는 Watch와 hover에서 context를 생략한다. 다른 문맥에는 지역 목록만 제공한다.
        if (!context.empty() && context != "watch" && context != "hover")
        {
            for (const auto& local : GetFrameVariables(frame))
                if (local.name == name && local.type != "omitted") return &local;
            return nullptr;
        }
        const auto key = std::make_pair(frame, name);
        const auto cached = evaluated.find(key);
        if (cached != evaluated.end()) return &cached->second;
        DebugVariable value;
        if (!dbg->GetVariable(*instance, frame, name, value)) return nullptr;
        return &evaluated.emplace(key, std::move(value)).first->second;
    }
    int StoreVariableChildren(const std::vector<DebugVariable>& children)
    {
        if (children.empty()) return 0;
        auto found = childReferences.find(&children);
        if (found != childReferences.end()) return found->second;
        const int reference = nextVariableReference++;
        childReferences[&children] = reference;
        variableReferences[reference] = &children;
        return reference;
    }

    void WriteVariableType(std::ostringstream& os, const DebugVariable& var) const
    {
        if (supportsVariableType) os << ",\"type\":\"" << JsonEscape(var.type) << "\"";
    }

	void WriteVariables(std::ostringstream& os, const std::vector<DebugVariable>& vars)
	{
		os << "{\"variables\":[";
		for (size_t i = 0; i < vars.size(); ++i)
		{
			if (i) os << ",";
			const int reference = StoreVariableChildren(vars[i].children);
			os << "{\"name\":\"" << JsonEscape(vars[i].name) << "\"";
            WriteVariableType(os, vars[i]);
            os << ",\"value\":\"" << JsonEscape(vars[i].value) << "\",\"variablesReference\":" << reference << "}";
		}
		os << "]}";
	}

    virtual void OnStopped(NeoCore::Instance&, const DebugLocation& location, DebugStopReason reason) override
    {
        ClearVariableReferences();
        faultStopped = false;
        lastStopReason = reason;
        lastStopLocation = location;
        pendingStop = true;
        lastStopError.clear();
        if (dbg)
        {
            dbg->GetStackTrace(*instance, stoppedFrames);
            if (stoppedFrames.size() > 64) stoppedFrames.resize(64);
            if (reason == DebugStopReason::Exception)
                for (const auto& frame : stoppedFrames) GetFrameVariables(frame.frameId);
        }
        faultStopped = reason == DebugStopReason::Exception;
    }
    void PublishStopped()
    {
        const char* reason = lastStopReason == DebugStopReason::Breakpoint ? "breakpoint" :
            lastStopReason == DebugStopReason::Step ? "step" :
            lastStopReason == DebugStopReason::Exception ? "exception" : "pause";
        std::string body = "{\"reason\":\"" + std::string(reason) + "\",\"threadId\":1,\"allThreadsStopped\":true";
        if (!lastStopError.empty()) body += ",\"description\":\"" + JsonEscape(lastStopError) + "\"";
        SendEvent("stopped", body + "}");
        pendingStop = false;
    }

	void SendResponse(int requestSeq, const std::string& command, const std::string& body = "{}", bool success = true, const std::string& message = "")
	{
        std::lock_guard<std::mutex> lock(sendMutex);
		std::ostringstream os;
		os << "{\"seq\":" << seq++ << ",\"type\":\"response\",\"request_seq\":" << requestSeq
			<< ",\"success\":" << (success ? "true" : "false") << ",\"command\":\"" << JsonEscape(command) << "\"";
		if (!message.empty())
			os << ",\"message\":\"" << JsonEscape(message) << "\"";
		os << ",\"body\":" << body << "}";
		DapSendMessage(os.str());
	}

	void SendEvent(const std::string& event, const std::string& body = "{}")
	{
        std::lock_guard<std::mutex> lock(sendMutex);
		std::ostringstream os;
		os << "{\"seq\":" << seq++ << ",\"type\":\"event\",\"event\":\"" << JsonEscape(event) << "\",\"body\":" << body << "}";
		DapSendMessage(os.str());
	}

	void SendOutput(const std::string& output)
	{
		if (output.empty())
			return;
		SendEvent("output", "{\"category\":\"stdout\",\"output\":\"" + JsonEscape(output) + "\"}");
	}

	void SendErrorOutput(const std::string& output)
	{
		if (output.empty())
			return;
		SendEvent("output", "{\"category\":\"stderr\",\"output\":\"" + JsonEscape(output) + "\"}");
	}

	std::string NormalizePathForCompare(std::string path) const
	{
		std::replace(path.begin(), path.end(), '\\', '/');
		return NeoCore::NormalizeSourcePath(std::move(path), lowercasePaths);
	}

	int FileIdFromSourcePath(const std::string& path) const
	{
		if (path.empty())
			return 0;
		std::string needle = NormalizePathForCompare(path);
		for (int i = 0; i < (int)sourceFiles.size(); ++i)
		{
			if (NormalizePathForCompare(sourceFiles[i]) == needle)
				return i;
		}
		if (NormalizePathForCompare(sourcePath) == needle)
			return 0;
		return -1;
	}

	bool IsExecutableLine(int file, int line) const
	{
		std::map<int, std::set<int>>::const_iterator itFile = executableLinesByFile.find(file);
		if (itFile != executableLinesByFile.end())
			return itFile->second.find(line) != itFile->second.end();
		return instance && file == 0 && executableLines.find(line) != executableLines.end();
	}

	std::string SourcePathFromFileId(int fileId) const
	{
		if (fileId >= 0 && fileId < (int)sourceFiles.size() && sourceFiles[fileId].empty() == false)
			return sourceFiles[fileId];
		return sourcePath;
	}

	static std::string SourceNameFromPath(const std::string& path)
	{
		std::string name = path;
		size_t slash = name.find_last_of("\\/");
		if (slash != std::string::npos)
			name = name.substr(slash + 1);
		return name;
	}

    void ApplyBreakpoints()
    {
        if (!instance || !dbg) return;
        std::vector<DebugLocation> points;
        for (const auto& file : breakpointsByFile)
            for (int line : file.second)
                if (IsExecutableLine(file.first, line))
                { DebugLocation point; point.sourceName = SourcePathFromFileId(file.first); point.line = line; points.push_back(point); }
        NeoCore::Error error;
        dbg->SetBreakpoints(*instance, points, error);
    }

	bool LoadProgram(const std::string& path, std::string& err, bool enableDebug)
    {
        ReleaseProgram();
        running = pendingStop = faultStopped = initialRunStarted = false;
        sourceFiles.clear(); sourcePath.clear(); clientSourcePaths.clear();
        executableLines.clear(); executableLinesByFile.clear(); breakpointsByFile.clear();
        ClearVariableReferences();
        compileError = NeoCore::Error();
        const std::string fullPath = ConsoleFullPath(path);
        if (!HasScriptExtension(fullPath))
        { err = "NeoCore debugging requires a .nc source file"; return false; }
        std::string source;
        if (!ReadSource(fullPath, source)) { err = "cannot open program: " + fullPath; return false; }
        NeoCore::CompileOptions options;
        options.lowercasePaths = lowercasePaths;
        ConfigureConsoleModules(options, libraryPath);
#ifdef NEOCORE_CONSOLE_HTTP
        options.httpTransport = CreateConsoleHttpTransport();
#endif
        const std::string entryName = NeoCore::NormalizeSourcePath(fullPath, lowercasePaths);
        std::string programName = entryName;
        if (!PrepareConsoleHost(hostSettings, "", options, host, programName, source, err)) return false;
        runtime = host ? NeoCore::Runtime::Create(host->Bindings(), compileError, options)
                       : NeoCore::Runtime::Create(compileError, options);
        if (!runtime) { err = compileError.message; return false; }
        owner = runtime->Compile(source, compileError, programName, enableDebug, options);
        if (!owner) { err = compileError.message; return false; }
        instance = owner->CreateInstance(compileError);
        if (!instance) { err = compileError.message; return false; }
        sourcePath = fullPath;
        dbg = runtime->GetDebugger();
        if (!dbg || !dbg->Attach(*instance, compileError))
        { err = compileError.message.empty() ? "debugger is not available in this build" : compileError.message; return false; }
        dbg->GetSourceFiles(*owner, sourceFiles);
        if (NormalizePathForCompare(path) != NormalizePathForCompare(fullPath))
            clientSourcePaths[entryName] = path;
        dbg->SetSliceBudget(*instance, 4096);
        if (enableDebug)
        {
            dbg->SetListener(this);
            std::vector<DebugLocation> locations;
            dbg->GetExecutableLocations(*owner, locations);
            for (const DebugLocation& location : locations)
                executableLinesByFile[FileIdFromSourcePath(location.sourceName)].insert(location.line);
        }
        lastStopReason = DebugStopReason::Pause;
        lastStopLocation = DebugLocation();
        return true;
    }

    void StartCapture()
    {
        if (savedStdout >= 0) return;
        fflush(stdout);
        savedStdout = _dup(_fileno(stdout));
        int pipeFd[2] = {-1, -1};
        if (savedStdout < 0 || _pipe(pipeFd, 4096, _O_BINARY) != 0)
        {
            if (savedStdout >= 0) _close(savedStdout);
            savedStdout = -1;
            return;
        }
        captureWrite = pipeFd[1];
        _dup2(captureWrite, _fileno(stdout));
        oldCoutFlags = std::cout.flags();
        std::cout.setf(std::ios::unitbuf);
        const int readFd = pipeFd[0];
        outputThread = std::thread([this, readFd]()
        {
            std::string pending;
            char buffer[512];
            for (;;)
            {
                int count = _read(readFd, buffer, sizeof(buffer));
                if (count <= 0) break;
                pending.append(buffer, static_cast<size_t>(count));
                size_t complete = Utf8CompletePrefix(pending);
                SendOutput(pending.substr(0, complete));
                pending.erase(0, complete);
            }
            if (!pending.empty()) SendOutput("\xef\xbf\xbd");
            _close(readFd);
        });
    }
    void StopCapture()
    {
        if (savedStdout < 0) return;
        fflush(stdout);
        _dup2(savedStdout, _fileno(stdout));
        _close(captureWrite);
        captureWrite = -1;
        if (outputThread.joinable()) outputThread.join();
        std::cout.flags(oldCoutFlags);
        _close(savedStdout);
        savedStdout = -1;
    }
    void RunCurrent(bool initial)
    {
        if (!instance || terminated || faultStopped) { running = false; return; }
        if (initial) SendOutput(noDebugMode ? "[NeoCore] Run started.\n" : "[NeoCore] Debug started.\n");
        StartCapture();
        const NeoCore::Result result = initial ? instance->Run() : instance->Resume();
        const bool paused = dbg && dbg->IsPaused(*instance);
        running = result.suspended() && !paused && !pendingStop;
        if (running) { fflush(stdout); return; }
        StopCapture(); // 정지 이벤트보다 앞선 출력을 모두 전송한다.
        if (!result.ok())
        {
            lastStopError = result.error.message;
            if (!lastStopError.empty()) {
                if (lastStopError.size() + 1 < NeoScript::DiagnosticCapacity) SendErrorOutput(lastStopError + "\n");
                else SendErrorOutput(lastStopError);
            }
        }
        if (pendingStop) { PublishStopped(); return; }
        if (!paused && !terminated)
        {
            SendOutput(noDebugMode ? "[NeoCore] Run finished.\n" : "[NeoCore] Debug finished.\n");
            terminated = true;
            SendEvent("terminated");
        }
    }

	void Handle(const std::string& body)
	{
        ProtocolJson json(body);
        yyjson_val* root = json.Root();
        const int requestSeq = JsonInt(root, "seq", 0);
        const std::string command = JsonString(root, "command");
        yyjson_val* arguments = JsonMember(root, "arguments");
        if (!yyjson_is_obj(root) || JsonString(root, "type") != "request" || command.empty())
        { SendResponse(requestSeq, command, "{}", false, "Invalid DAP request"); return; }
        // 요청은 VM 실행 구간 사이에 처리하므로 정지 없이 다음 구간의 중단점을 바꿀 수 있다.
        if (running && command != "pause" && command != "disconnect" && command != "threads" &&
            (command != "setBreakpoints" || noDebugMode))
        { SendResponse(requestSeq, command, "{}", false, "Script is running"); return; }
        if (command == "continue" || command == "stepIn" || command == "next" || command == "stepOut")
        {
            if (!initialRunStarted || !instance || !dbg || !dbg->IsPaused(*instance) || faultStopped)
            { SendResponse(requestSeq, command, "{}", false, "No resumable paused script"); return; }
            ClearVariableReferences();
        }
		if (command == "initialize")
		{
            supportsVariableType = JsonBool(arguments, "supportsVariableType");
            uriPaths = JsonString(arguments, "pathFormat") == "uri";
            lineOffset = JsonBool(arguments, "linesStartAt1", true) ? 0 : 1;
            columnOffset = JsonBool(arguments, "columnsStartAt1", true) ? 0 : 1;
			SendResponse(requestSeq, command, "{\"supportsConfigurationDoneRequest\":true,\"supportsStepInTargetsRequest\":false,\"supportsExceptionInfoRequest\":true,\"supportsEvaluateForHovers\":true,\"supportsDelayedStackTraceLoading\":true}");
		}
		else if (command == "launch")
		{
			std::string path = JsonString(arguments, "program");
			if (path.empty())
				path = JsonString(arguments, "path");
			bool noDebug = JsonBool(arguments, "noDebug", false);
			noDebugMode = noDebug;
			std::string libPath = JsonString(arguments, "libPath");
            libraryPath = libPath;
            if (uriPaths)
            {
                const std::string uriProgram = UriPath(path), uriLibrary = UriPath(libPath);
                if (!uriProgram.empty()) path = uriProgram;
                if (!uriLibrary.empty()) libraryPath = uriLibrary;
            }
			std::string err;
			bool ok = LoadProgram(path, err, !noDebug);
			if (!ok)
			{
				std::string out = err;
				if (!out.empty() && out.back() != '\n')
					out += "\n";
				SendErrorOutput(out);

				int line = 0;
				int column = 0;
				std::string message;
				if (compileError.line > 0 && compileError.column > 0)
				{
					// 가져온 모듈의 진단은 실제 원본 파일 위치를 사용한다.
                    message = compileError.message;
					std::string fullPath = ConsoleFullPath(compileError.sourceName.empty() ? path : compileError.sourceName);
					if (compileError.line) line = (int)compileError.line;
					if (compileError.column) column = (int)compileError.column;
                    std::string original;
                    if (ReadSource(fullPath, original)) column = Utf16Column(original, line, column) + 1;
					std::ostringstream eventBody;
					eventBody << "{\"source\":{\"path\":\"" << JsonEscape(uriPaths ? PathUri(fullPath) : fullPath) << "\"},\"line\":" << line - lineOffset
						<< ",\"column\":" << column - columnOffset << ",\"message\":\"" << JsonEscape(message)
						<< "\",\"raw\":\"" << JsonEscape(err) << "\"}";
					SendEvent("neoCoreCompileError", eventBody.str());
				}
			}
			SendResponse(requestSeq, command, "{}", ok, ok ? "" : "NeoCore compile failed. See Debug Console.");
			// 디버그 정보에 줄을 적지 못한 파일은 디버그 콘솔에 알린다.
			if (ok && owner)
				for (const auto& warning : owner->CompileWarnings())
					SendErrorOutput(warning.sourceName + ":" + std::to_string(warning.line) + ":" + std::to_string(warning.column)
						+ ": warning: " + warning.message + "\n");
			if (ok && noDebug)
			{
				initialRunStarted = true;
				RunCurrent(true);
			}
			else if (ok)
				SendEvent("initialized");
		}
		else if (command == "setBreakpoints")
		{
			std::string bpSourcePath = JsonString(JsonMember(arguments, "source"), "path");
			const std::string nativePath = uriPaths ? UriPath(bpSourcePath) : bpSourcePath;
            // 컴파일과 같은 규칙으로 절대 경로를 구한다. 편집기에 돌려줄 경로와
            // VM에 전달할 소스 이름은 구분해 같은 파일이 두 탭으로 열리지 않게 한다.
            const std::string resolved = nativePath.empty() ? nativePath : ConsoleFullPath(nativePath);
            const int bpFile = !bpSourcePath.empty() && nativePath.empty() ? -1 : FileIdFromSourcePath(resolved);
            if (bpFile >= 0 && !nativePath.empty())
            {
                const auto name = SourcePathFromFileId(bpFile);
                if (NormalizePathForCompare(nativePath) != NormalizePathForCompare(resolved))
                    clientSourcePaths[name] = nativePath;
                else clientSourcePaths.erase(name);
            }
            const auto requested = JsonBreakpoints(arguments);
            const auto vmLine = [&](int line) { return line >= 0 && line <= INT_MAX - lineOffset ? line + lineOffset : 0; };
            std::vector<int> breakpoints;
            for (const auto& bp : requested) if (bp.supported && vmLine(bp.line) > 0) breakpoints.push_back(vmLine(bp.line));
			if (bpFile >= 0)
				breakpointsByFile[bpFile] = breakpoints;
			ApplyBreakpoints();
			std::ostringstream os;
			os << "{\"breakpoints\":[";
			for (size_t i = 0; i < requested.size(); ++i)
			{
				if (i) os << ",";
				bool verified = requested[i].supported && (bpFile >= 0) && IsExecutableLine(bpFile, vmLine(requested[i].line));
				os << "{\"verified\":" << (verified ? "true" : "false") << ",\"line\":" << requested[i].line;
				if (!verified)
					os << ",\"message\":\"No executable instruction or unsupported breakpoint condition/log message\"";
				os << "}";
			}
			os << "]}";
			SendResponse(requestSeq, command, os.str());
		}
		else if (command == "configurationDone")
		{
            if (!instance) { SendResponse(requestSeq, command, "{}", false, "No loaded script"); return; }
			SendResponse(requestSeq, command);
			if (!initialRunStarted)
			{
				initialRunStarted = true;
				RunCurrent(true);
			}
		}
		else if (command == "threads")
		{
			SendResponse(requestSeq, command, "{\"threads\":[{\"id\":1,\"name\":\"Neo VM\"}]}");
		}
		else if (command == "continue")
		{
			if (dbg) dbg->Continue(*instance);
			SendResponse(requestSeq, command, "{\"allThreadsContinued\":true}");
			RunCurrent(false);
		}
		else if (command == "stepIn")
		{
			if (dbg) dbg->StepInto(*instance);
			SendResponse(requestSeq, command);
			RunCurrent(false);
		}
		else if (command == "next")
		{
			if (dbg) dbg->StepOver(*instance);
			SendResponse(requestSeq, command);
			RunCurrent(false);
		}
		else if (command == "stepOut")
		{
			if (dbg) dbg->StepOut(*instance);
			SendResponse(requestSeq, command);
			RunCurrent(false);
		}
		else if (command == "stackTrace")
		{
            const auto& frames = stoppedFrames;
            const auto rangeArgument = [arguments](const char* key) {
                yyjson_val* value = JsonMember(arguments, key);
                return value ? JsonInteger(value, -1) : 0;
            };
            const int start = rangeArgument("startFrame"), levels = rangeArgument("levels");
            if (start < 0 || levels < 0)
            { SendResponse(requestSeq, command, "{}", false, "Invalid stack frame range"); return; }
            // 전체 스냅샷의 프레임 ID를 유지한다. levels가 0이면 남은 프레임을 모두 보낸다.
            const size_t first = std::min(frames.size(), static_cast<size_t>(start));
            const size_t end = levels == 0 ? frames.size() : first + std::min(frames.size() - first, static_cast<size_t>(levels));
			std::ostringstream os;
			os << "{\"stackFrames\":[";
			for (size_t i = first; i < end; ++i)
			{
				if (i != first) os << ",";
				std::string name = frames[i].functionName.empty() ? "<function>" : frames[i].functionName;
				const DebugLocation& location = frames[i].location;
				const auto display = clientSourcePaths.find(location.sourceName);
				const std::string& frameSourcePath = display == clientSourcePaths.end() ? location.sourceName : display->second;
				// 줄을 모르면 파일을 프레임 이름에 남기고 편집기가 잘못된 줄로 이동하지 않도록 위치를 생략한다.
				if (location.line == NeoCore::DebugLineUnknown || location.line <= 0)
				{
					if (!frameSourcePath.empty()) name += " (" + frameSourcePath + ":?)";
					os << "{\"id\":" << frames[i].frameId << ",\"name\":\"" << JsonEscape(name)
						<< "\",\"line\":0,\"column\":0}";
					continue;
				}
				os << "{\"id\":" << frames[i].frameId << ",\"name\":\"" << JsonEscape(name)
					<< "\",\"line\":" << location.line - lineOffset << ",\"column\":" << 1 - columnOffset << ",\"source\":{\"path\":\""
					<< JsonEscape(uriPaths ? PathUri(frameSourcePath) : frameSourcePath) << "\",\"name\":\"" << JsonEscape(SourceNameFromPath(frameSourcePath)) << "\"}}";
			}
			os << "],\"totalFrames\":" << frames.size() << "}";
			SendResponse(requestSeq, command, os.str());
		}
		else if (command == "scopes")
		{
			int frameId = JsonInt(arguments, "frameId", 0);
            if (std::none_of(stoppedFrames.begin(), stoppedFrames.end(),
                [frameId](const DebugStackFrame& frame) { return frame.frameId == frameId; }))
            { SendResponse(requestSeq, command, "{}", false, "Invalid stack frame"); return; }
			std::ostringstream os;
			os << "{\"scopes\":[{\"name\":\"Locals\",\"variablesReference\":" << (1000 + frameId) << ",\"expensive\":false}]}";
			SendResponse(requestSeq, command, os.str());
		}
		else if (command == "variables")
		{
			int ref = JsonInt(arguments, "variablesReference", 1000);
            static const std::vector<DebugVariable> empty;
            const std::vector<DebugVariable>* vars = &empty;
            auto childIt = variableReferences.find(ref);
            if (childIt != variableReferences.end()) vars = childIt->second;
            else if (ref >= 1000 && ref < 1064) vars = &GetFrameVariables(ref - 1000);
            std::ostringstream os;
            WriteVariables(os, *vars);
			SendResponse(requestSeq, command, os.str());
		}
		else if (command == "evaluate")
		{
			std::string expression = JsonString(arguments, "expression");
			int frameId = JsonInt(arguments, "frameId", 0);
			while (!expression.empty() && isspace((unsigned char)expression.front()))
				expression.erase(expression.begin());
			while (!expression.empty() && isspace((unsigned char)expression.back()))
				expression.pop_back();

            const DebugVariable* found = Evaluate(frameId, expression, JsonString(arguments, "context"));

			std::ostringstream os;
			if (found)
			{
				const int reference = StoreVariableChildren(found->children);
				os << "{\"result\":\"" << JsonEscape(found->value) << "\"";
                WriteVariableType(os, *found);
                os << ",\"variablesReference\":" << reference << "}";
			}
			else
			{
				os << "{\"result\":\"not available\",\"variablesReference\":0}";
			}
			SendResponse(requestSeq, command, os.str());
		}
		else if (command == "exceptionInfo")
		{
            const std::string& description = lastStopError;
			std::ostringstream os;
			os << "{\"exceptionId\":\"NeoCore.RuntimeError\",\"description\":\"" << JsonEscape(description)
				<< "\",\"breakMode\":\"always\"}";
			SendResponse(requestSeq, command, os.str());
		}
        else if (command == "pause")
        {
            if (!running || !dbg || noDebugMode) SendResponse(requestSeq, command, "{}", false, "No running debug script");
            else { dbg->Pause(*instance); SendResponse(requestSeq, command); }
        }
        else if (command == "setExceptionBreakpoints") SendResponse(requestSeq, command);
        else if (command == "disconnect")
		{
			SendResponse(requestSeq, command);
            running = false;
            StopCapture();
			terminated = true;
		}
		else
		{
			SendResponse(requestSeq, command, "{}", false, "Unsupported DAP request");
		}
	}
};

int RunDebugAdapterImpl(const ConsoleHostSettings& host, bool lowercasePaths)
{
#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	int dapOutFd = _dup(_fileno(stdout));
	if (dapOutFd >= 0)
	{
#ifdef _WIN32
		_setmode(dapOutFd, _O_BINARY);
#endif
		g_DapOutput = _fdopen(dapOutFd, "wb");
	}
	else
	{
		g_DapOutput = stdout;
	}
	NeoDapSession session(host, lowercasePaths);

    DapInput input;
    std::string body;
    while (!session.terminated)
    {
        // 정지 중에는 요청을 기다리고, 실행 중에는 입력이 없어도 다음 슬라이스를 진행한다.
        const int state = input.Poll(body, session.running ? CheckInput : WaitForInput);
        if (state < 0) break;
        if (state > 0) session.Handle(body);
        if (!session.terminated && session.running) session.RunCurrent(false);
    }
    session.ReleaseProgram();
	if (g_DapOutput && g_DapOutput != stdout)
		fclose(g_DapOutput);
	g_DapOutput = stdout;
	return 0;
}

static std::size_t LspLineStart(const std::string& source, int line)
{
    std::size_t begin = 0;
    for (int current = 0; current < line; ++current)
    {
        const std::size_t end = source.find_first_of("\r\n", begin);
        if (end == std::string::npos) return end;
        begin = end + 1;
        if (source[end] == '\r' && begin < source.size() && source[begin] == '\n') ++begin;
    }
    return begin;
}

static std::size_t LspCursor(const std::string& source, int line, int character)
{
    if (line < 0 || character < 0) return std::string::npos;
    const std::size_t begin = LspLineStart(source, line);
    if (begin == std::string::npos) return std::string::npos;
    size_t cursor = begin;
    int units = 0;
    while (cursor < source.size() && source[cursor] != '\n' && source[cursor] != '\r' && units < character)
    {
        unsigned char lead = static_cast<unsigned char>(source[cursor]);
        size_t width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
        int cost = width == 4 ? 2 : 1;
        if (cost > character - units || width > source.size() - cursor) return std::string::npos;
        cursor += width;
        units += cost;
    }
    return cursor;
}

static int HexDigit(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static std::string UriPath(const std::string& uri)
{
    const auto asciiLower = [](std::string s) {
        for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        return s;
    };
    if (asciiLower(uri.substr(0, 5)) != "file:" || uri.size() < 6 || uri[5] != '/') return {};
    std::size_t start = 5;
    std::string result;
    if (uri.compare(start, 2, "//") == 0)
    {
        start = uri.find('/', 7);
        if (start == std::string::npos) return {};
        const std::string authority = uri.substr(7, start - 7);
        if (!authority.empty() && asciiLower(authority) != "localhost")
        {
#ifdef _WIN32
            result = "//" + authority;
#else
            return {};
#endif
        }
    }
    for (std::size_t i = start; i < uri.size(); ++i)
    {
        if (uri[i] == '%')
        {
            if (i + 2 >= uri.size() || HexDigit(uri[i + 1]) < 0 || HexDigit(uri[i + 2]) < 0) return {};
            char decoded = static_cast<char>(HexDigit(uri[i + 1]) * 16 + HexDigit(uri[i + 2]));
            if (!decoded) return {};
            result += decoded;
            i += 2;
        }
        else result += uri[i];
    }
#ifdef _WIN32
    if (result.size() > 2 && result[0] == '/' && result[2] == ':') result.erase(0, 1);
#endif
    return ConsoleFullPath(result);
}

static std::string PathUri(std::string path)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    std::string result = "file://";
    if (path.empty() || path[0] != '/') result += '/';
#ifdef _WIN32
    if (path.compare(0, 2, "//") == 0) path.erase(0, 2);
#endif
    const char* hex = "0123456789ABCDEF";
    for (unsigned char c : path)
    {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '/' || c == ':' || c == '-' || c == '_' || c == '.' || c == '~') result += static_cast<char>(c);
        else { result += '%'; result += hex[c >> 4]; result += hex[c & 15]; }
    }
    return result;
}

static int Utf16Column(const std::string& source, int line, int column)
{
    std::size_t begin = LspLineStart(source, line - 1);
    if (begin == std::string::npos) return 0;
    if (begin == 0 && source.compare(0, 3, "\xef\xbb\xbf") == 0) begin = 3;
    const std::size_t end = begin + static_cast<std::size_t>(std::max(0, column - 1));
    int units = 0;
    for (std::size_t i = begin; i < source.size() && i < end && source[i] != '\r' && source[i] != '\n';)
    {
        const unsigned char lead = static_cast<unsigned char>(source[i]);
        const std::size_t width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
        if (i + width > end) break;
        units += width == 4 ? 2 : 1;
        i += width;
    }
    return units;
}

// 선언과 자식을 원문 순서로 방문한다. 심볼마다 첫 줄부터 다시 세지 않고 UTF-16 위치를 한 번에 구한다.
class LspPositions
{
    const std::string& text;
    std::size_t offset = 0, line = 0, character = 0;
public:
    explicit LspPositions(const std::string& source, bool disk = false) : text(source)
    {
        if (disk && text.compare(0, 3, "\xef\xbb\xbf") == 0) offset = 3;
    }

    std::string At(std::size_t end)
    {
        while (offset < end && offset < text.size())
        {
            const unsigned char c = static_cast<unsigned char>(text[offset++]);
            if (c == '\r' || c == '\n')
            {
                if (c == '\r' && offset < text.size() && text[offset] == '\n') ++offset;
                ++line;
                character = 0;
            }
            else if ((c & 0xc0) != 0x80) character += c >= 0xf0 ? 2 : 1;
        }
        return "{\"line\":" + std::to_string(line) + ",\"character\":" + std::to_string(character) + "}";
    }
};

static std::string LspRange(const std::string& start, const std::string& end)
{
    return "{\"start\":" + start + ",\"end\":" + end + "}";
}

static void AppendSymbols(std::string& output, LspPositions& positions,
    const std::vector<NeoCore::StaticEditorSymbol>& symbols, const std::string& uri,
    bool hierarchical, const std::string& parent = "")
{
    for (const auto& symbol : symbols)
    {
        const auto begin = positions.At(symbol.begin);
        const auto name = positions.At(symbol.nameBegin);
        const auto selection = LspRange(name, positions.At(symbol.nameBegin + symbol.name.size()));
        if (output.back() != '[') output += ',';
        output += "{\"name\":\"" + JsonEscape(symbol.name) + "\",\"kind\":" + std::to_string(symbol.kind);
        if (!hierarchical)
        {
            if (!parent.empty()) output += ",\"containerName\":\"" + JsonEscape(parent) + "\"";
            output += ",\"location\":{\"uri\":\"" + JsonEscape(uri) + "\",\"range\":" + selection + "}}";
            AppendSymbols(output, positions, symbol.children, uri, false, symbol.name);
            continue;
        }
        output += ",\"selectionRange\":" + selection;
        if (!symbol.children.empty())
        {
            output += ",\"children\":[";
            AppendSymbols(output, positions, symbol.children, uri, true);
            output += ']';
        }
        output += ",\"range\":" + LspRange(begin, positions.At(symbol.end)) + "}";
    }
}

class NeoLspSession
{
    const bool lowercasePaths;
    const std::string libraryPath;
    std::string SourcePath(std::string path) const
    {
        return NeoCore::NormalizeSourcePath(std::move(path), lowercasePaths);
    }
public:
    std::map<std::string, NeoCore::StaticEditorDocument> documents;
    std::map<std::string, std::set<std::string>> dependencies;
    struct PreparedModules
    {
        NeoCore::ModuleBundle bundle;
        NeoCore::Error error;
    };
    struct PendingCheck
    {
        std::string uri;
        InputDeadline due;
        bool refreshHints = false;
        std::unique_ptr<PreparedModules> prepared;
    };
    std::list<PendingCheck> checks;
    std::map<std::string, std::list<PendingCheck>::iterator> deferred;
	bool terminated = false;
    bool markdownHover = true;
    bool hierarchicalSymbols = false;
    enum class Phase { BeforeInitialize, Running, Shutdown };
    Phase phase = Phase::BeforeInitialize;
    int exitCode = 0;
    std::map<std::string, std::map<std::string, std::vector<std::string>>> diagnosticsByRoot;
    std::map<std::string, NeoCore::ModuleEnumHints> enumHintsByRoot;
    std::unique_ptr<ConsoleHost> host;
    NeoCore::PredefinedSymbols symbols;
    NeoCore::ModuleEnumHints hostEnums;
    std::size_t diagnosticLimit;
    std::string implementationPath;

    NeoLspSession(const std::string& schemaPath, const std::string& implementation, const std::string& resourceRoot,
        std::size_t limit, bool lowercase, const std::string& library)
        : lowercasePaths(lowercase), libraryPath(library.empty() ? "" : ConsoleFullPath(library)),
          diagnosticLimit(limit), implementationPath(implementation.empty() ? "" : SourcePath(ConsoleFullPath(implementation)))
    {
        if (!schemaPath.empty())
        {
            NeoCore::HostSchemaDocument document; std::string error;
            if (!NeoCore::HostSchemaDocument::LoadFile(ConsoleFullPath(schemaPath),document,error,&symbols)) throw std::runtime_error(error);
            // 문서마다 사전 열거형을 복사하지 않고 세션에서 한 번만 자동 완성 후보를 준비한다.
            for (auto& type : document.enums)
            {
                auto& names = hostEnums.members[type.name];
                for (auto& member : type.members) names.push_back(std::move(member.name));
            }
            host.reset(new ConsoleHost(document,implementationPath,resourceRoot,lowercasePaths));
        }
    }


    const NeoCore::ModuleEnumHints& EnumHints(const std::string& uri)
    {
        // 조회에는 함수 본문 검사가 필요 없다. 새 별칭·타입만 먼저 준비하고 같은
        // 버전의 진단이 이어지면 합친 소스와 위치 정보를 다시 사용한다.
        const auto pending = deferred.find(uri);
        if (pending != deferred.end() && pending->second->refreshHints)
        {
            pending->second->prepared = PrepareModules(uri);
            pending->second->refreshHints = false;
        }
        return enumHintsByRoot.at(uri);
    }

    void PublishDiagnosticTarget(const std::string& target)
    {
        // 여러 열린 파일이 같은 모듈을 가져와도 한 파일의 성공이 다른 진단을 지우지 않는다.
        // 같은 모듈을 검사하던 다른 문서의 예전 오류에 새 버전 번호를 붙이지 않는다.
        // 해당 문서의 검사가 끝나면 이전 대상도 다시 게시한다.
        if (deferred.count(target)) return;
        std::set<std::string> diagnostics;
        for (const auto& root : diagnosticsByRoot)
        {
            const auto found = root.second.find(target);
            if (found == root.second.end()) continue;
            if (deferred.count(root.first)) return;
            diagnostics.insert(found->second.begin(),found->second.end());
        }
        std::string values;
        for (const std::string& diagnostic : diagnostics)
        {
            if (!values.empty()) values += ",";
            values += diagnostic;
        }
        const auto current = documents.find(target);
        const auto version = current == documents.end() ? "" : ",\"version\":" + std::to_string(current->second.Version());
        DapSendMessage("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"" +
            JsonEscape(target) + "\"" + version + ",\"diagnostics\":[" + values + "]}}");
    }

    // 편집은 순서대로 즉시 반영한다. 진단은 영향을 받는 문서마다 마지막 버전만 검사한다.
    // 가져오기에 실패해도 LoadModule이 지정된 경로를 dependencies에 기록한다.
    void Schedule(const std::set<std::string>& paths, const std::string& edited = {}, bool memberEdit = false)
    {
        const auto due = InputClock::now() + std::chrono::milliseconds(120);
        for (const auto& open : documents)
        {
            const bool own = open.first == edited;
            if (!own)
            {
                const auto& imports = dependencies.at(open.first);
                if (std::none_of(paths.begin(), paths.end(), [&](const std::string& path) { return imports.count(path); }))
                    continue;
            }
            // 지연 시간이 모두 같고 시계가 역행하지 않으므로 다시 예약한 문서는 항상 맨 뒤다.
            // 각 문서의 대기 항목은 하나뿐이고 다음 마감은 전체 문서를 훑지 않고 알 수 있다.
            const auto pending = deferred.find(open.first);
            if (pending == deferred.end())
            {
                auto item = checks.emplace(checks.end());
                item->uri = open.first;
                deferred.emplace(open.first, item);
            }
            else checks.splice(checks.end(), checks, pending->second);
            auto& check = checks.back();
            check.due = due;
            check.prepared.reset();
            // 멤버 이름만 고칠 때는 기존 후보를 걸러 쓴다. 앞서 받은 모듈 변경은 취소하지 않는다.
            if (!own || !memberEdit) check.refreshHints = true;
        }
    }

    void WatchedFiles(yyjson_val* changes)
    {
        std::set<std::string> paths;
        for (std::size_t i = 0; i < yyjson_arr_size(changes); ++i)
        {
            auto* change = yyjson_arr_get(changes, i);
            const auto kind = JsonInt(change, "type");
            if (kind < 1 || kind > 3) continue;
            const auto path = UriPath(JsonString(change, "uri"));
            if (HasScriptExtension(path)) paths.insert(SourcePath(path));
        }
        // 열린 파일은 저장 여부와 관계없이 편집본이 기준이다. 닫을 때 디스크를 다시 읽는다.
        for (const auto& open : documents) paths.erase(SourcePath(UriPath(open.first)));
        if (!paths.empty()) Schedule(paths);
    }

    std::unique_ptr<PreparedModules> RemoveCheck(const std::string& uri)
    {
        const auto pending = deferred.find(uri);
        if (pending == deferred.end()) return nullptr;
        const auto item = pending->second;
        auto prepared = std::move(item->prepared);
        deferred.erase(pending);
        checks.erase(item);
        return prepared;
    }

    bool ChangeDocument(const std::string& uri, yyjson_val* document, yyjson_val* changes, bool& memberEdit)
    {
        const auto found = documents.find(uri);
        if (found == documents.end() || !yyjson_arr_size(changes)) return false;
        auto& doc = found->second;
        const std::int64_t version = JsonMember(document, "version") ? JsonInt(document, "version") : doc.Version() + 1;
        if (version <= doc.Version()) return false;
        const auto count = yyjson_arr_size(changes);
        std::string edited;
        if (count > 1) edited = doc.Text();
        // 변경 여러 개는 앞선 변경을 반영한 좌표다. 하나라도 잘못되면 부분 적용하지 않는다.
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& source = count == 1 ? doc.Text() : edited;
            auto* change = yyjson_arr_get(changes, i);
            if (!yyjson_is_str(JsonMember(change, "text"))) return false;
            const auto text = JsonString(change, "text");
            std::size_t begin = 0, end = source.size();
            if (auto* range = JsonMember(change, "range"))
            {
                const auto pos = [&](const char* key) {
                    auto* p = JsonMember(range, key);
                    return LspCursor(source, JsonInt(p, "line", -1), JsonInt(p, "character", -1));
                };
                begin = pos("start"); end = pos("end");
                if (begin > end || end > source.size()) return false;
            }
            if (count == 1) return doc.Change(begin, end, text, version, &memberEdit);
            edited.replace(begin, end - begin, text);
        }
        return doc.Change(0, doc.Text().size(), edited, version);
    }

    std::unique_ptr<PreparedModules> PrepareModules(const std::string& uri)
    {
        const auto current = documents.find(uri);
        std::unique_ptr<PreparedModules> prepared(new PreparedModules);
        auto& bundle = prepared->bundle;
        auto& error = prepared->error;
        std::map<std::string, const std::string*> overlays;
        for (const auto& document : documents) overlays[SourcePath(UriPath(document.first))] = &document.second.Text();
        const std::string path = SourcePath(UriPath(uri));
        auto& imports = dependencies[uri];
        imports.clear();
        if (!implementationPath.empty()) imports.insert(implementationPath);
        NeoCore::ModuleLoader loader = [&](const std::string& name, const std::string& importer, NeoCore::ModuleSource& result, NeoCore::Error& failure)
        { return LoadModule(name, importer, libraryPath, result, failure, lowercasePaths, &overlays, &imports); };
        std::vector<std::string> external;
        if (host)
        {
            for (const auto& global:host->Schema().Globals()) external.push_back(global.name);
            for (const auto& type:host->Schema().Types().NamedTypes())
                if (host->Schema().Types().Get(type.second).kind != NeoCore::TypeKind::Enum) external.push_back(type.first);
        }
        std::string bundleSource=current->second.Text(), bundlePath=path;
        if (!implementationPath.empty())
        {
            const auto overlay=overlays.find(implementationPath);
            std::string implementationSource;
            if (overlay!=overlays.end()) implementationSource=*overlay->second;
            else if (!ReadSource(implementationPath,implementationSource))
            {
                error.message="cannot read host implementation: "+implementationPath;
                error.sourceName=implementationPath;
            }
            AddHostLauncher(loader, bundlePath, bundleSource, implementationPath, implementationSource);
        }
        // 호스트 구현을 합친 임시 진입점 대신 실제로 편집 중인 파일의 공개 범위와 별칭을 사용한다.
        NeoCore::ModuleEnumHints enums;
        enums.sourceName = path;
        enums.collectDefinitions = true;
        if (error.ok())
            NeoCore::BundleModules(bundleSource, bundlePath, loader, bundle, error,
                external, nullptr, diagnosticLimit, nullptr, MakeModuleCacheKey(lowercasePaths, libraryPath), &enums, symbols.get());
        auto& previousHints = enumHintsByRoot[uri];
        if (previousHints.members != enums.members || previousHints.functionResults != enums.functionResults ||
            previousHints.functionParameters != enums.functionParameters || previousHints.structures != enums.structures ||
            previousHints.globals != enums.globals || previousHints.typeAliases != enums.typeAliases ||
            previousHints.indirectNames != enums.indirectNames || previousHints.indirectStructures != enums.indirectStructures)
            current->second.Invalidate();
        previousHints = std::move(enums);
        return prepared;
    }

    std::string DefinitionResult(const std::string& uri, const NeoCore::StaticEditorLocation& location) const
    {
        std::string target = uri, disk;
        const std::string* source = &documents.at(uri).Text();
        if (!location.sourceName.empty())
        {
            source = nullptr;
            for (const auto& document : documents)
                if (SourcePath(UriPath(document.first)) == location.sourceName)
                {
                    target = document.first;
                    source = &document.second.Text();
                    break;
                }
            if (!source)
            {
                if (!ReadSource(location.sourceName, disk)) return "null";
                target = PathUri(location.sourceName);
                source = &disk;
            }
        }
        if (location.end > source->size()) return "null";
        LspPositions positions(*source, source == &disk);
        const auto begin = positions.At(location.begin);
        return "{\"uri\":\"" + JsonEscape(target) + "\",\"range\":" + LspRange(begin, positions.At(location.end)) + "}";
    }

    // 큐의 맨 앞에서 온 요청도 RemoveCheck 뒤까지 URI가 유효하도록 값으로 받는다.
    void PublishDiagnostics(std::string uri)
    {
        auto prepared = RemoveCheck(uri);
        if (!prepared) prepared = PrepareModules(uri);
        auto& bundle = prepared->bundle;
        auto& error = prepared->error;
        const std::string path = SourcePath(UriPath(uri));
        if (error.ok())
        {
            NeoCore::StaticCompileResult checked;
            const auto config=host?host->Config():std::shared_ptr<const NeoCore::ScriptHostCompileConfig>();
            const auto allowed=[&](int line){return config && line>0 && static_cast<std::size_t>(line)<=bundle.lines.size() && config->allowsSource(bundle.lines[static_cast<std::size_t>(line-1)].sourceName);};
            if (!NeoCore::CompileBundledSource(bundle, checked, host ? &host->Schema() : nullptr, diagnosticLimit, config.get(), allowed))
            {
                error.sourceName = path; error.message = checked.errorMessage; error.line = checked.errorLine; error.column = checked.errorColumn;
                bundle.Translate(error);
                for (const auto& diagnostic:checked.diagnostics)
                {
                    NeoCore::Error mapped; mapped.message=diagnostic.message; mapped.sourceName=path; mapped.line=diagnostic.line; mapped.column=diagnostic.column;
                    bundle.Translate(mapped);
                    NeoCore::CompileDiagnostic value; value.message=mapped.message; value.sourceName=mapped.sourceName; value.line=mapped.line; value.column=mapped.column;
                    error.diagnostics.push_back(value);
                }
            }
        }
        std::set<std::string> affected{uri};
        for (const auto& previous : diagnosticsByRoot[uri]) affected.insert(previous.first);
        diagnosticsByRoot[uri].clear();
        if (!error.ok())
        {
            if (error.diagnostics.empty())
            {
                NeoCore::CompileDiagnostic first; first.message=error.message; first.sourceName=error.sourceName; first.line=error.line; first.column=error.column;
                error.diagnostics.push_back(first);
            }
            for (const auto& diagnostic:error.diagnostics)
            {
            std::string target = PathUri(diagnostic.sourceName.empty() ? path : diagnostic.sourceName);
            std::string source;
            for (const auto& document : documents)
                if (SourcePath(UriPath(document.first)) == diagnostic.sourceName) { target = document.first; source = document.second.Text(); break; }
            if (source.empty()) ReadSource(diagnostic.sourceName, source);
            if (diagnostic.sourceName == path) target = uri;
            affected.insert(target);
            const int line = std::max(0, diagnostic.line - 1);
            const int character = Utf16Column(source, diagnostic.line, diagnostic.column);
            std::ostringstream message;
            message << "{\"severity\":1,\"source\":\"NeoCore\",\"message\":\"" << JsonEscape(diagnostic.message)
                << "\",\"range\":{\"start\":{\"line\":" << line << ",\"character\":" << character
                << "},\"end\":{\"line\":" << line << ",\"character\":" << character << "}}}";
            diagnosticsByRoot[uri][target].push_back(message.str());
            }
        }
        for (const std::string& target : affected) PublishDiagnosticTarget(target);
    }

	void SendResponse(const std::string& id, const std::string& result)
	{
		std::ostringstream os;
		os << "{\"jsonrpc\":\"2.0\",\"id\":" << id << ",\"result\":" << result << "}";
		DapSendMessage(os.str());
	}

    std::string BuildCompletionResult(const NeoCore::StaticEditorContext& context)
    {
        std::ostringstream os;
        os << "{\"isIncomplete\":false,\"items\":[";
        for (std::size_t i = 0; i < context.candidates.size(); ++i)
        {
            const auto& item = context.candidates[i];
            if (i) os << ",";
            const auto label = JsonEscape(item.name);
            os << "{\"label\":\"" << label << "\",\"kind\":" << item.kind
               << ",\"detail\":\"" << JsonEscape(item.detail) << "\",\"insertText\":\"" << label << "\"}";
        }
        os << "]}";
        return os.str();
    }

    std::string BuildSignatureHelpResult(const NeoCore::StaticEditorContext& context)
    {
        const auto& info = context.signature;
        if (info.name.empty()) return "null";
        std::ostringstream os;
        os << "{\"signatures\":[{\"label\":\"" << JsonEscape(info.detail) << "\",\"parameters\":[";
        for (size_t i = 0; i < info.parameters.size(); ++i)
        {
            if (i > 0) os << ",";
            os << "{\"label\":\"" << JsonEscape(info.parameters[i]) << "\"}";
        }
        os << "]}],\"activeSignature\":0,\"activeParameter\":" << context.activeParameter << "}";
        return os.str();
    }

    std::string BuildHoverResult(const NeoCore::StaticEditorContext& context)
    {
        if (context.hover.empty()) return "null";
        if (!markdownHover)
            return "{\"contents\":{\"kind\":\"plaintext\",\"value\":\"" + JsonEscape(context.hover) + "\"}}";
        return "{\"contents\":{\"kind\":\"markdown\",\"value\":\"```neocore\\n" + JsonEscape(context.hover) + "\\n```\"}}";
    }

    void SendError(const std::string& id, int code, const std::string& message)
    {
        DapSendMessage("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"error\":{\"code\":" +
            std::to_string(code) + ",\"message\":\"" + JsonEscape(message) + "\"}}");
    }
    void Handle(const std::string& body)
    {
        ProtocolJson json(body);
        yyjson_val* root = json.Root();
        if (!root) { SendError("null", -32700, "Invalid JSON"); return; }
        yyjson_val* idValue = JsonMember(root, "id");
        const bool request = idValue != nullptr;
        const std::string id = JsonValueText(idValue);
        const std::string method = JsonString(root, "method");
        if (!yyjson_is_obj(root) || JsonString(root, "jsonrpc") != "2.0" || method.empty() ||
            (request && !yyjson_is_str(idValue) && !yyjson_is_int(idValue) && !yyjson_is_null(idValue)))
        { SendError("null", -32600, "Invalid request"); return; }
        if (method == "exit" && !request)
        {
            exitCode = phase == Phase::Shutdown ? 0 : 1;
            terminated = true;
            return;
        }
        if (phase == Phase::BeforeInitialize && method != "initialize")
        {
            if (request) SendError(id, -32002, "Server not initialized");
            return;
        }
        if (phase == Phase::Shutdown || (method == "initialize" && phase == Phase::Running))
        {
            if (request) SendError(id, -32600, "Invalid request for the current server state");
            return;
        }
        yyjson_val* params = JsonMember(root, "params");
        yyjson_val* document = JsonMember(params, "textDocument");
        const std::string uri = JsonString(document, "uri");
        yyjson_val* position = JsonMember(params, "position");
        if (method == "initialize")
        {
            if (!request) return;
            phase = Phase::Running;
            yyjson_val* textDocument = JsonMember(JsonMember(params, "capabilities"), "textDocument");
            hierarchicalSymbols = JsonBool(JsonMember(textDocument, "documentSymbol"), "hierarchicalDocumentSymbolSupport");
            yyjson_val* formats = JsonMember(JsonMember(textDocument, "hover"), "contentFormat");
            if (yyjson_is_arr(formats))
            {
                // 클라이언트가 선호하는 순서로, 서버가 제공할 수 있는 첫 형식을 선택한다.
                markdownHover = false;
                for (std::size_t i = 0; i < yyjson_arr_size(formats); ++i)
                {
                    const char* format = yyjson_get_str(yyjson_arr_get(formats, i));
                    if (!format) continue;
                    if (std::string(format) == "markdown") { markdownHover = true; break; }
                    if (std::string(format) == "plaintext") break;
                }
            }
            SendResponse(id, "{\"capabilities\":{\"positionEncoding\":\"utf-16\",\"textDocumentSync\":2,\"hoverProvider\":true,\"definitionProvider\":true,\"documentSymbolProvider\":true,\"completionProvider\":{\"triggerCharacters\":[\".\"]},\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"]}}}");
        }
        else if (method == "textDocument/didOpen")
        {
            if (HasScriptExtension(UriPath(uri)))
            {
                documents[uri].Open(JsonString(document, "text"), JsonInt(document, "version"));
                Schedule({SourcePath(UriPath(uri))}, uri);
                PublishDiagnostics(uri);
            }
        }
        else if (method == "textDocument/didChange")
        {
            bool memberEdit = false;
            if (!ChangeDocument(uri, document, JsonMember(params, "contentChanges"), memberEdit)) return;
            Schedule({SourcePath(UriPath(uri))}, uri, memberEdit);
        }
        else if (method == "workspace/didChangeWatchedFiles" && !request)
        {
            WatchedFiles(JsonMember(params, "changes"));
        }
        else if (method == "textDocument/didClose")
        {
            if (!documents.erase(uri)) return;
            RemoveCheck(uri);
            dependencies.erase(uri);
            enumHintsByRoot.erase(uri);
            auto previous = std::move(diagnosticsByRoot[uri]);
            diagnosticsByRoot.erase(uri);
            Schedule({SourcePath(UriPath(uri))});
            for (const auto& target : previous) PublishDiagnosticTarget(target.first);
        }
        else if (method == "textDocument/completion" || method == "textDocument/signatureHelp" || method == "textDocument/hover" ||
            method == "textDocument/definition" || method == "textDocument/documentSymbol")
        {
            if (!request) return;
            const bool completion = method == "textDocument/completion";
            const bool signature = method == "textDocument/signatureHelp";
            const auto current = documents.find(uri);
            const bool symbolsRequest = method == "textDocument/documentSymbol";
            const std::size_t cursor = current == documents.end() ? std::string::npos : symbolsRequest ? 0 :
                LspCursor(current->second.Text(), JsonInt(position, "line", -1), JsonInt(position, "character", -1));
            NeoCore::StaticEditorContext context;
            NeoCore::StaticEditorInputs inputs;
            const bool valid = cursor != std::string::npos &&
                (!JsonMember(document, "version") || JsonInt(document, "version") == current->second.Version());
            if (valid) inputs.modules = &EnumHints(uri);
            inputs.predefinedEnums = &hostEnums.members;
            inputs.host = host ? &host->Schema() : nullptr;
            inputs.scriptHost = host ? host->Config().get() : nullptr;
            if (symbolsRequest)
            {
                std::string result = "[";
                if (valid)
                {
                    LspPositions positions(current->second.Text());
                    AppendSymbols(result, positions, current->second.DocumentSymbols(inputs), uri, hierarchicalSymbols);
                }
                SendResponse(id, result + "]");
            }
            else if (method == "textDocument/definition")
            {
                NeoCore::StaticEditorLocation location;
                SendResponse(id, valid && current->second.Definition(cursor, location, inputs) ? DefinitionResult(uri, location) : "null");
            }
            else if (!valid || !current->second.Analyze(cursor, signature, context, inputs))
                SendResponse(id, completion ? "{\"isIncomplete\":false,\"items\":[]}" : "null");
            else if (completion) SendResponse(id, BuildCompletionResult(context));
            else if (signature) SendResponse(id, BuildSignatureHelpResult(context));
            else SendResponse(id, BuildHoverResult(context));
        }
        else if (method == "shutdown" && request)
        {
            deferred.clear();
            checks.clear();
            phase = Phase::Shutdown;
            SendResponse(id, "null");
        }
        else if (request) SendError(id, -32601, "Method not found");
    }

};

int RunLanguageServerImpl(const std::string& hostSchema, const std::string& hostImplementation,
    const std::string& resourceRoot, std::size_t diagnosticLimit, bool lowercasePaths, const std::string& libraryPath)
{
#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	NeoLspSession session(hostSchema, hostImplementation, resourceRoot, diagnosticLimit, lowercasePaths, libraryPath);
    DapInput input;
    std::string body;
    while (!session.terminated)
    {
        // 입력을 우선 처리하고 진단 한 건을 게시할 때마다 예약 표와 입력을 다시 확인한다.
        const int state = input.Poll(body, session.checks.empty() ? WaitForInput : session.checks.front().due);
        if (state < 0) break;
        if (state > 0) session.Handle(body);
        else if (!session.checks.empty()) session.PublishDiagnostics(session.checks.front().uri);
    }
	return session.exitCode;
}

}

void ConfigureConsoleModules(NeoCore::CompileOptions& options, const std::string& library)
{
    // 작업 스레드가 로더를 다시 호출할 수 있으므로 세션 대신 설정값을 복사한다.
    const bool lowercasePaths = options.lowercasePaths;
    options.moduleCacheKey = MakeModuleCacheKey(lowercasePaths, library);
    options.moduleLoader = [lowercasePaths, library](const std::string& name, const std::string& importer,
        NeoCore::ModuleSource& result, NeoCore::Error& error) {
        return LoadModule(name, importer, library, result, error, lowercasePaths);
    };
}

// 콘솔 실행과 디버그 실행은 동일한 스키마, 호스트 바인딩 및 모듈 순서를 사용한다.
bool PrepareConsoleHost(const ConsoleHostSettings& settings, const std::string& outputRoot,
    NeoCore::CompileOptions& options, std::unique_ptr<ConsoleHost>& host,
    std::string& path, std::string& source, std::string& error)
{
    if (settings.schema.empty()) return true;
    NeoCore::HostSchemaDocument document;
    if (!NeoCore::HostSchemaDocument::LoadFile(ConsoleFullPath(settings.schema), document, error, &options.symbols))
        return false;
    const std::string file = settings.implementation.empty() ? "" : ConsoleFullPath(settings.implementation);
    const std::string implementation = NeoCore::NormalizeSourcePath(file, options.lowercasePaths);
    try
    {
        host.reset(new ConsoleHost(document, implementation,
            settings.resourceRoot.empty() ? Directory(path) : ConsoleFullPath(settings.resourceRoot),
            options.lowercasePaths, outputRoot));
    }
    catch (const std::exception& failure) { error = failure.what(); return false; }
    options.scriptHost = host->Config();
    if (!file.empty())
    {
        std::string text;
        if (!ReadSource(file, text)) { error = "cannot read host implementation: " + file; return false; }
        AddHostLauncher(options.moduleLoader, path, source, implementation, text);
    }
    return true;
}

int RunNeoCoreDebugAdapter(const ConsoleHostSettings& host, bool lowercasePaths)
{
    return RunDebugAdapterImpl(host, lowercasePaths);
}
int RunNeoCoreLanguageServer(const std::string& hostSchema, const std::string& hostImplementation,
    const std::string& resourceRoot, std::size_t diagnosticLimit, bool lowercasePaths, const std::string& libraryPath)
{
    try { return RunLanguageServerImpl(hostSchema, hostImplementation, resourceRoot, diagnosticLimit, lowercasePaths, libraryPath); }
    catch(const std::exception& error) { std::fprintf(stderr,"%s\n",error.what()); return 2; }
}
