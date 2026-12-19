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

void Scratch()
{
    CNeoVM vm;
    auto v = List(vm);
    for (int i = 0; i < 5000; ++i) {
        auto child = List(vm);
        Check(child._lst->InsertLast(&v) && v._lst->InsertLast(&child), "wide cycle");
        vm.Var_Release(&child);
    }
    vm.Var_Release(&v);
    Check(vm.GetCollectionStats().pendingCandidates == 5001, "pending");
    vm.CollectCycles(true);
    auto stats = vm.GetCollectionStats();
    Check(stats.candidates == 5001 && stats.objects == 5001 && stats.slots == 10000 &&
        stats.unreachable == 5001 && !stats.pendingCandidates && stats.scratchBytes > 65536, "counts");
    vm.CollectEmptyPages(false);
    Check(vm.GetCollectionStats().scratchBytes == stats.scratchBytes, "keep for reuse");
    vm.CollectEmptyPages(true);
    Check(!vm.GetCollectionStats().scratchBytes && Lists(vm) == 0, "return scratch");
}

void TypedRecords()
{
    Check(ValueRef::MayStoreContainer(ValueRef::CallableStorageType()) &&
        !ValueRef::MayStoreContainer(ValueRef::ObjectIdStorageType()), "callable and object ID");
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    Check(!!runtime, "runtime");
    auto program = runtime->Compile(R"nc(
struct Node { int id; string name; list<Node> links; fn()->int read; };
export int Make() {
    list<Node> edges = [];
    Node n = Node(17, "label", edges, fn()->int { return edges.len(); });
    edges.append(n);
    return edges[0].read();
}
)nc", error, "cycle.nc");
    Check(!!program, error.message.c_str());
    std::vector<std::uint8_t> image;
    Check(program->SaveImage(image,error), "save");
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) program = runtime->LoadImage(image,error);
        Check(!!program, "image");
        auto instance = program->CreateInstance(error);
        Check(instance && instance->Run().ok(), "init");
        runtime->TrimMemory(true);
        const auto before = NeoCore::GetAllocationStats();
        auto result = instance->Call("Make");
        Check(result.ok() && result.value.asInt() == 1, "captured list");
        runtime->CollectCycles(true);
        runtime->TrimMemory(true);
        const auto after = NeoCore::GetAllocationStats();
        Check(program->GetCollectionStats().unreachable == runtime->GetCollectionStats().unreachable &&
            runtime->GetCollectionStats().unreachable > 0, "shared stats");
        Check(before.lists == after.lists && before.closures == after.closures, "typed cycle released");
    }
}

void Cleared()
{
    CNeoVM vm;
    auto v = List(vm);
    Check(v._lst->InsertLast(&v), "list self");
    v._lst->Resize(0);
    Check(!v._lst->_cycleState._mayContainContainerChild && !vm.CollectCycles(false), "resized list");
    Check(v._lst->InsertLast(&v) && v._lst->Remove(0), "remove last");
    Check(!v._lst->_cycleState._mayContainContainerChild && !vm.CollectCycles(false), "empty list");

    BoundaryValue m(VAR_MAP), key(NS_INT(1));
    m._tbl = vm.TableAlloc(100000, MapLayout(VAR_INT, VAR_MAP));
    ++m._tbl->_refCount;
    Check(m._tbl->Insert(&key, &m), "map self");
    vm.QueueContainerForCycleCheck(m);
    m._tbl->Clear();
    Check(!m._tbl->_cycleState._mayContainContainerChild && !vm.CollectCycles(false), "cleared map");
    Check(m._tbl->Insert(&key, &m) && v._lst->InsertLast(&v), "reuse cleared containers");
    vm.Var_Release(&m);
    vm.Var_Release(&v);
    Check(vm.CollectCycles(true) == 2 && Lists(vm) == 0 && !NeoCore::GetAllocationStats().maps, "rearmed");
}

void RetainedRing()
{
    CNeoVM vm;
    std::vector<BoundaryValue> a;
    for (int i = 0; i < 1024; ++i) a.push_back(List(vm));
    for (size_t i = 0; i < a.size(); ++i) {
        Check(a[i]._lst->InsertLast(&a[(i+1)%a.size()]), "link ring");
        auto copy = a[i];
        ++copy._lst->_refCount;
        vm.Var_Release(&copy);
    }
    Check(vm.CollectCycles(false) == 21, "root budget");
    Check(vm.CollectCycles(false) == 0 && Lists(vm) == 1024, "one graph walk");
    for (auto& item : a) vm.Var_Release(&item);
    Check(vm.CollectCycles(true) != 0 && Lists(vm) == 0, "requeue after last release");

    auto x = List(vm), y = List(vm);
    Check(x._lst->InsertLast(&x) && x._lst->InsertLast(&y) && y._lst->InsertLast(&y), "mixed");
    vm.Var_Release(&x);
    vm.CollectCycles(false);
    Check(Lists(vm) == 1 && y._lst->_refCount == 2 && y._lst->_cycleState.IsQueued(y._lst),
        "white-to-black releases create fresh tickets");
    vm.Var_Release(&y);
    vm.CollectCycles(true);
    Check(Lists(vm) == 0, "last survivor");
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
    Scratch();
    TypedRecords();
    Cleared();
    RetainedRing();
    Failure();
    Destroy();
    std::puts("GC checks passed");
}
