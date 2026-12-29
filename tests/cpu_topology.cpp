#define WIN32_LEAN_AND_MEAN
#include "../src/cpu_topology.h"
#include "../src/cpu_watcher.h"
#include "../src/material_commands.h"
#include <cassert>
#include <cstdio>

using namespace cpu;

static Topology machine(unsigned p, unsigned e, bool smt, DWORD_PTR allow = ~DWORD_PTR(0)) {
    Core core[64]{};
    DWORD_PTR mask = 0;
    for (unsigned i = 0; i < p; ++i) {
        core[i] = {smt ? DWORD_PTR(3) << (2*i) : DWORD_PTR(1) << i, 1};
        mask |= core[i].mask;
    }
    for (unsigned i = 0; i < e; ++i) {
        core[p+i] = {DWORD_PTR(1) << (p * (1+smt) + i), 0};
        mask |= core[p+i].mask;
    }
    return plan(core, p+e, mask & allow);
}

static void topology() {
    auto t = machine(6, 8, true);
    assert(t.isHybrid && t.totalLogical == 20 && t.eCoreCount == 8);
    assert(t.mainCoreMask == 1 && t.renderCoreMask == 4);
    assert(t.workerPCoreMask == 0xff0 && t.bgMask == 0xff000 && t.hizWorkerCount == 4);
    assert(poolCap(t,0) == 8 && poolCap(t,1) == 4 && poolCap(t,99) == 16);
    assert(poolCap(machine(2,0,true),0) == 0 && poolCap(machine(3,0,true),0) == 0);
    assert(poolCap(machine(4,0,false),0) == 0 && poolCap(machine(4,0,true),0) == 6);
    assert(poolCap(machine(6,0,false),0) == 4 && poolCap(machine(8,0,false),0) == 6);
    assert(poolCap(machine(8,0,true),0) == 10 && poolCap(machine(16,0,true),0) == 12);
    auto eOnly = machine(6,8,true,0xff000);
    assert(!eOnly.isHybrid && eOnly.pCorePhysicalCount == 8 && eOnly.mainCoreMask == 0x1000);
    auto subset = machine(6,8,true,0x10ffa);
    assert(subset.mainCoreMask == 2 && subset.renderCoreMask == 8 && subset.bgMask == 0x10000);
    auto small = machine(6,8,true,0x100fa);
    assert(small.pCorePhysicalCount == 4 && !small.mainCoreMask);
    auto last = machine(64,0,false);
    assert(last.pCorePrimaryCpus[63] == 63 && last.workerPCoreMask == ~DWORD_PTR(3));
    for (unsigned mask = 0; mask < 65536; ++mask) {
        auto x = machine(6,4,true,mask);
        assert(x.allMask == mask && x.totalLogical == unsigned(std::popcount(mask)));
        const auto allPins = x.mainCoreMask | x.renderCoreMask | x.workerPCoreMask | x.bgMask | x.eCoreMask;
        assert(!(allPins & ~x.allMask));
        assert(!(x.mainCoreMask & x.workerPCoreMask));
        assert(x.pCorePhysicalCount >= 4 || (!allPins && !x.hizWorkerCount && poolCap(x,0)==0));
        assert(poolCap(x,0) <= unsigned(std::popcount(x.workerPCoreMask)));
        if (x.pCorePhysicalCount >= 6) assert(!(x.renderCoreMask & x.workerPCoreMask));
        for (unsigned i=0;i<x.pCorePhysicalCount;++i) {
            assert((DWORD_PTR(1)<<x.pCorePrimaryCpus[i]) & mask);
            if (x.workerPCoreMask) {
                for (bool submit : {false,true}) {
                    unsigned slot = material::workerSlot(x.pCorePhysicalCount, i, submit);
                    assert(slot < x.pCorePhysicalCount && ((DWORD_PTR(1)<<x.pCorePrimaryCpus[slot]) & x.workerPCoreMask));
                }
            }
        }
    }
    Core duplicate[] = {{1,0},{1,0}};
    assert(!plan(duplicate,2,1).allMask && !plan(duplicate,1,3).allMask);
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX rec{};
    rec.Relationship = RelationProcessorCore;
    rec.Processor.GroupCount = 1;
    rec.Processor.GroupMask[0].Mask = 3;
    auto read = [&] {return decode(reinterpret_cast<uint8_t*>(&rec), sizeof(rec), 3);};
    assert(!read().allMask);
    rec.Size = sizeof(rec)+1;
    assert(!read().allMask);
    rec.Size = sizeof(rec);
    assert(read().allMask == 3);
    rec.Processor.GroupMask[0].Group = 1;
    assert(!read().allMask);
    auto host = detect();
    DWORD_PTR allowed, system;
    assert(GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system));
    if (GetActiveProcessorGroupCount() == 1) assert(host.allMask == allowed);
    else assert(!host.allMask);
    std::printf("Host P=%u E=%u logical=%u masks=%llx/%llx/%llx/%llx auto=%u\n",
        host.pCorePhysicalCount,host.eCoreCount,host.totalLogical,host.mainCoreMask,host.renderCoreMask,
        host.workerPCoreMask,host.bgMask,poolCap(host,0));
}

static void restoration() {
    DWORD pid = GetCurrentProcessId(), tid = GetCurrentThreadId();
    assert(sameImage(GetCurrentProcess()) && !hasCef(pid));
    Chromium saved;
    std::atomic<bool> active{false};
    auto thread = [&] {return OpenThread(SYNCHRONIZE|THREAD_QUERY_INFORMATION|THREAD_SET_INFORMATION,FALSE,tid);};
    DWORD handles = 0;
    assert(GetProcessHandleCount(GetCurrentProcess(), &handles));
    auto h = thread();
    assert(h && !saved.demote(h,tid,false,0,active));
    assert(!saved.contains(tid,false));
    active = true;
    const int prior = GetThreadPriority(h);
    assert(SetThreadPriority(h,THREAD_PRIORITY_ABOVE_NORMAL));
    Saved self{GetCurrentThread(),tid,false};
    const auto original = self.mask(), subset = original & -original;
    assert(saved.demote(h,tid,false,subset,active));
    saved.prune();
    assert(saved.contains(tid,false) && GetThreadPriority(h)==THREAD_PRIORITY_BELOW_NORMAL && self.mask()==subset);
    saved.restore();
    assert(!saved.contains(tid,false) && GetThreadPriority(GetCurrentThread())==THREAD_PRIORITY_ABOVE_NORMAL);
    assert(self.mask()==original);
    h = thread();
    assert(saved.demote(h,tid,false,subset,active));
    assert(SetThreadPriority(h,THREAD_PRIORITY_LOWEST));
    saved.restore();
    assert(GetThreadPriority(GetCurrentThread())==THREAD_PRIORITY_LOWEST);
    h = thread();
    assert(!saved.demote(h,tid,false,0,active)); // Do not raise an already-lower priority.
    CloseHandle(h);
    assert(SetThreadPriority(GetCurrentThread(), prior));

    // Exercise process-level rollback on this test executable only.
    DWORD pc = GetPriorityClass(GetCurrentProcess());
    assert(SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS));
    HANDLE p = OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_SET_INFORMATION,FALSE,pid);
    Saved proc{GetCurrentProcess(),pid,true};
    auto before = proc.mask();
    assert(p && saved.demote(p,pid,true,before & -before,active));
    assert(saved.contains(pid,true) && GetPriorityClass(p)==BELOW_NORMAL_PRIORITY_CLASS);
    assert(proc.mask()==(before & -before));
    saved.restore();
    assert(GetPriorityClass(GetCurrentProcess())==NORMAL_PRIORITY_CLASS && proc.mask()==before);
    assert(SetPriorityClass(GetCurrentProcess(),pc));
    saved.restore();
    DWORD after = 0;
    assert(GetProcessHandleCount(GetCurrentProcess(), &after) && after == handles);
}

int main() {
    topology();
    restoration();
    std::puts("PASS: topology, worker slots, masks, fallback, process/thread restore");
}
