#include <thread>
#include <chrono>
#include <new>
#include <cstdlib>
#include <cstdio>
#include "NeoVMProgram.h"
#include "NeoVMWorker.h"
#include "NeoCore.h"

using namespace NeoScript;

// 이 실행 파일에서 지정한 한 번의 할당만 실패시킨다.
static thread_local int failAfter = -1;
void* operator new(std::size_t bytes)
{
    if (failAfter == 0) { failAfter = -1; throw std::bad_alloc(); }
    if (failAfter > 0) --failAfter;
    if (void* p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
#if defined(__cpp_sized_deallocation)
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#endif

namespace {
void Check(bool value, const char* message)
{
    if (!value) { std::fprintf(stderr, "%s\n", message); std::abort(); }
}
BoundaryValue List(CNeoVM& vm)
{
    BoundaryValue v(VAR_LIST);
    v._lst = vm.ListAlloc(0, ListLayout(ListRole::Sequence, VAR_LIST));
    ++v._lst->_refCount;
    return v;
}
long long Lists(CNeoVM& vm)
{
    vm.CollectEmptyPages(true);
    return NeoCore::GetAllocationStats().lists;
}

void Failure()
{
    int failures = 0;
    for (int fail = 0; fail < 24; ++fail) {
        CNeoVM vm;
        std::vector<BoundaryValue> a;
        for (int i = 0; i < 37; ++i) a.push_back(List(vm));
        for (size_t i = 0; i < a.size(); ++i)
            Check(a[i]._lst->InsertLast(&a[(i+1)%a.size()]), "link");
        for (auto& item : a) vm.Var_Release(&item);
        failAfter = fail;
        bool failed = false;
        try { vm.CollectCycles(false); }
        catch (const std::bad_alloc&) { failed = true; ++failures; }
        failAfter = -1;
        vm.CollectCycles(true);
        Check(Lists(vm) == 0, "retry must recover every popped and discovered node");
        if (!failed) break;
    }
    Check(failures >= 2, "work list allocation failures");
}

void Destroy()
{
    CNeoVM vm;
    auto parent = List(vm);
    for (int i = 0; i < 4096; ++i) {
        auto child = List(vm);
        Check(parent._lst->InsertLast(&child), "append child");
        vm.Var_Release(&child);
    }
    failAfter = 0;
    vm.Var_Release(&parent);
    Check(failAfter == 0, "no allocation while draining children");
    failAfter = -1;
    Check(Lists(vm) == 0, "all children released");
}
}
int main()
{
    Failure();
    Destroy();
    std::puts("GC checks passed");
}
