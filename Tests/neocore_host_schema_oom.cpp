#include "NeoCoreHostSchemaIO.h"
#include "NeoJsonVendor.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <new>

namespace
{
enum class Heap { None, Json, Cpp };
Heap observed = Heap::None;
std::size_t calls = 0, failAt = 0;
bool Reject(Heap source)
{
    return observed == source && ++calls == failAt;
}
void* Allocate(void*, std::size_t size) { return Reject(Heap::Json) ? nullptr : std::malloc(size); }
void* Resize(void*, void* ptr, std::size_t, std::size_t size)
{ return Reject(Heap::Json) ? nullptr : std::realloc(ptr, size); }
void Free(void*, void* ptr) { std::free(ptr); }
const yyjson_alc allocator = {Allocate, Resize, Free, nullptr};
}

// 테스트 실행 파일의 문서 생성과 최종 인코딩에만 할당기를 전달한다.
#undef neocore_yyjson_mut_doc_new
#undef neocore_yyjson_mut_write_opts
extern "C" yyjson_mut_doc* yyjson_mut_doc_new(const yyjson_alc* alc)
{ return SchemaTestNewDocument(alc ? alc : &allocator); }
extern "C" char* yyjson_mut_write_opts(const yyjson_mut_doc* doc, yyjson_write_flag flags,
    const yyjson_alc* alc, std::size_t* len, yyjson_write_err* err)
{ return SchemaTestWriteDocument(doc, flags, alc ? alc : &allocator, len, err); }

void* operator new(std::size_t bytes)
{
    if (Reject(Heap::Cpp)) throw std::bad_alloc();
    if (void* ptr = std::malloc(bytes ? bytes : 1)) return ptr;
    throw std::bad_alloc();
}
void operator delete(void* ptr) noexcept { std::free(ptr); }
#if defined(__cpp_sized_deallocation)
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
#endif

namespace
{
void Check(bool ok, const char* message)
{
    if (!ok) { std::fprintf(stderr, "%s (allocation %zu)\n", message, failAt); std::exit(1); }
}
std::string Bytes(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    Check(file.good(), "open saved file");
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}
}

int main()
{
    using namespace NeoCore;
    const std::string path = "neocore_host_schema_oom_test.json";
    std::string error;
    HostSchemaDocument previous, changed;
    Check(previous.SaveFile(path, error), "write original schema");
    const std::string original = Bytes(path);
    auto& schema = changed.schema;
    const auto owner = schema.AddObject("Screen");
    const auto& types = schema.Types();
    const std::vector<TypeId> parameters = {types.Int(), types.Float()};
    const std::vector<std::string> names = {"column", "scale"};
    for (int i = 0; i < 8; ++i)
        Check(schema.AddMethod(owner, "Draw" + std::to_string(i), types.Void(), parameters, names)
            != InvalidHostBinding, "register named parameters");

    for (Heap heap : {Heap::Json, Heap::Cpp}) {
        for (std::size_t index = 1; ; ++index) {
            calls = 0;
            failAt = index;
            // 매 호출은 비어 있는 오류 문자열에서 출발한다.
            std::string diagnostic;
            observed = heap;
            const bool saved = changed.SaveFile(path, diagnostic);
            observed = Heap::None;
            if (calls < index) {
                Check(calls != 0, "exercise the selected allocator");
                Check(saved, "export succeeds after the last allocation");
                std::printf("%s allocation failures checked: %zu\n", heap == Heap::Cpp ? "C++" : "JSON", index - 1);
                break;
            }
            Check(!saved && !diagnostic.empty(), "allocation failure must reject the export");
            Check(Bytes(path) == original, "allocation failure must preserve every original byte");
        }
        HostSchemaDocument restored;
        Check(HostSchemaDocument::LoadFile(path, restored, error), "read successful export");
        const auto& methods = restored.schema.Bindings();
        Check(methods.size() == 8, "restore all methods");
        for (std::size_t i = 0; i < methods.size(); ++i)
            Check(methods[i].name == "Draw" + std::to_string(i) && methods[i].parameters == parameters &&
                methods[i].parameterNames == names, "restore parameter types and names in order");
        Check(previous.SaveFile(path, error) && Bytes(path) == original, "restore original schema for next test");
    }
    Check(std::remove(path.c_str()) == 0, "remove test output");
}
