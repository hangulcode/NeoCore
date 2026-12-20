#include <chrono>
#include <thread>
#include "NeoVMProgram.h"
#include "NeoVMWorker.h"
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <limits>

using namespace NeoScript;
namespace {
typedef std::chrono::steady_clock Clock;
void Check(bool ok) { if (!ok) std::abort(); }

BoundaryValue List(CNeoVM& vm, const ListLayout& layout = ListLayout(ListRole::Sequence, VAR_LIST), int count = 0)
{
    BoundaryValue item(VAR_LIST);
    item._lst = vm.ListAlloc(count, layout);
    ++item._lst->_refCount;
    return item;
}

void Ticket(CNeoVM& vm, BoundaryValue v)
{
    if (v.GetType() == VAR_MAP) ++v._tbl->_refCount;
    else ++v._lst->_refCount;
    vm.Var_Release(&v);
}

struct Times {
    long long total = 0, peak = 0;
    void Add(Clock::time_point start) {
        const long long ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        total += ns;
        peak = std::max(peak, ns);
    }
};

void Drain(CNeoVM& vm, Times& t)
{
    for (;;) {
        auto start = Clock::now();
        const int processed = vm.CollectCycles(false);
        t.Add(start);
        if (!processed && !vm.GetCollectionStats().HasPendingWork()) return;
    }
}

Times Ring(bool dead, bool record)
{
    CNeoVM vm;
    vm.SetCollectionBudget(1024);
    const int count = dead ? 8192 : 1024;
    ListLayout layout(ListRole::Sequence, VAR_LIST);
    if (record) {
        auto fields = std::make_shared<RecordLayout>();
        fields->fields.resize(64, VAR_INT);
        fields->fields[63] = VAR_LIST;
        fields->owned.push_back(63);
        fields->cycleFields.push_back(63);
        fields->cells = 64;
        layout = ListLayout(std::move(fields));
    }
    std::vector<BoundaryValue> nodes;
    for (int i = 0; i < count; ++i) nodes.push_back(List(vm, layout, record ? 64 : 0));
    for (int i = 0; i < count; ++i) {
        auto& next = nodes[(i+1)%count];
        if (record) {
            nodes[i]._lst->MarkContainerChild();
            vm.Move(nodes[i]._lst->At(63), &next);
        } else Check(nodes[i]._lst->InsertLast(&next));
    }
    Times t;
    if (!dead) {
        for (int j = 0; j < (record ? 2 : 4); ++j) {
            for (auto v : nodes) Ticket(vm, v);
            Drain(vm, t);
            for (int i = 0; i < count; ++i)
                Check(nodes[i]._lst->At(record ? 63 : 0)->_lst == nodes[(i+1)%count]._lst);
        }
    }
    for (auto& v : nodes) vm.Var_Release(&v);
    if (dead) Drain(vm, t);
    else vm.CollectCycles(true);
    vm.CollectEmptyPages(true);
    SNeoVMAllocStats stats;
    GetNeoVMAllocStats(stats);
    Check(!stats.lists);
    return t;
}

Times Cleared()
{
    CNeoVM vm;
    vm.SetCollectionBudget(1024);
    BoundaryValue map(VAR_MAP);
    map._tbl = vm.TableAlloc(100000, MapLayout(VAR_INT, VAR_LIST));
    ++map._tbl->_refCount;
    BoundaryValue key(NS_INT(1)), leaf = List(vm);
    Check(map._tbl->Insert(&key, &leaf));
    vm.Var_Release(&leaf);
    map._tbl->Clear();
    Times t;
    for (int i = 0; i < 12; ++i) {
        Ticket(vm, map);
        Drain(vm, t);
    }
    Check(!map._tbl->GetCount());
    vm.Var_Release(&map);
    return t;
}

Times Wide()
{
    CNeoVM vm;
    vm.SetCollectionBudget(1024);
    vm.SetDeferredDestruction(true);
    BoundaryValue parent = List(vm);
    for (int i = 0; i < 32768; ++i) {
        auto child = List(vm);
        Check(parent._lst->InsertLast(&child));
        vm.Var_Release(&child);
    }
    Times t;
    auto start = Clock::now();
    vm.Var_Release(&parent);
    t.Add(start);
    Drain(vm, t);
    vm.CollectEmptyPages(true);
    SNeoVMAllocStats stats;
    GetNeoVMAllocStats(stats);
    Check(!stats.lists);
    return t;
}

template<class F>
void Measure(const char* name, int checksum, F sample)
{
    Times best = sample();
    best.total = std::numeric_limits<long long>::max();
    for (int i = 0; i < 5; ++i) {
        Times t = sample();
        if (t.total < best.total) best = t;
    }
    std::printf("%s|%lld|%d\n%s_peak|%lld|%d\n", name, best.total, checksum, name, best.peak, checksum);
}
}

int main()
{
    Measure("live", 4096, [] { return Ring(false, false); });
    Measure("dead", 8192, [] { return Ring(true, false); });
    Measure("record", 2048, [] { return Ring(false, true); });
    Measure("empty", 0, Cleared);
    Measure("wide", 32768, Wide);
}
