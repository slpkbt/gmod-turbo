#pragma once
#include <windows.h>
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace cpu {
struct Topology {
    DWORD_PTR pCoreMask = 0, eCoreMask = 0, allMask = 0;
    DWORD_PTR mainCoreMask = 0, renderCoreMask = 0, workerPCoreMask = 0, bgMask = 0;
    uint32_t pCorePhysicalCount = 0, pCoreLogicalCount = 0, eCoreCount = 0, totalLogical = 0;
    uint32_t hizWorkerCount = 0;
    uint8_t pCorePrimaryCpus[64]{};
    bool isHybrid = false, hasAVX2 = false;
};

// Supported target is win64. A DWORD_PTR doesn't identify a processor group.
// On multi-group hosts let Windows schedule all threads without truncation.
struct Core { DWORD_PTR mask; BYTE efficiency; };

inline Topology plan(const Core* cores, size_t n, DWORD_PTR allowed) {
    Topology t;
    BYTE fastest = 0;
    for (size_t i = 0; i < n; ++i) {
        const auto mask = cores[i].mask & allowed;
        if (!mask) continue;
        if (t.allMask & mask) return {};
        t.allMask |= mask;
        fastest = std::max(fastest, cores[i].efficiency);
    }
    if (!allowed || t.allMask != allowed) return {};
    DWORD_PTR first = 0, second = 0;
    for (size_t i = 0; i < n; ++i) {
        const auto mask = cores[i].mask & allowed;
        if (!mask || cores[i].efficiency != fastest) continue;
        if (!first) first = mask;
        else if (!second) second = mask;
        t.pCoreMask |= mask;
        t.pCorePrimaryCpus[t.pCorePhysicalCount++] = uint8_t(std::countr_zero(mask));
    }
    t.totalLogical = std::popcount(allowed);
    t.pCoreLogicalCount = std::popcount(t.pCoreMask);
    t.eCoreCount = t.totalLogical - t.pCoreLogicalCount;
    t.isHybrid = t.eCoreCount != 0;

    // Small or restricted machines get ideal-processor hints only.
    if (t.pCorePhysicalCount < 4) return t;
    t.eCoreMask = allowed & ~t.pCoreMask;
    const bool large = t.pCorePhysicalCount >= 6;
    if (large || t.pCoreLogicalCount >= 8)
        t.mainCoreMask = DWORD_PTR(1) << t.pCorePrimaryCpus[0];
    t.workerPCoreMask = t.pCoreMask & ~first;
    t.renderCoreMask = t.workerPCoreMask;
    if (large) {
        t.renderCoreMask = DWORD_PTR(1) << t.pCorePrimaryCpus[1];
        t.workerPCoreMask &= ~second;
    }
    t.bgMask = t.eCoreMask ? t.eCoreMask : t.workerPCoreMask;
    t.hizWorkerCount = large ? 4u : 2u;
    return t;
}

inline Topology decode(const uint8_t* bytes, size_t size, DWORD_PTR allowed) {
    Core cores[64]{};
    size_t n = 0;
    using Info = SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX;
    constexpr size_t minimum = offsetof(Info, Processor.GroupMask) + sizeof(GROUP_AFFINITY);
    while (size) {
        if (size < minimum || n == 64 || uintptr_t(bytes) % alignof(Info)) return {};
        const auto* info = reinterpret_cast<const Info*>(bytes);
        if (info->Size < minimum || info->Size > size ||
            info->Relationship != RelationProcessorCore || info->Processor.GroupCount != 1 ||
            info->Processor.GroupMask[0].Group != 0) return {};
        cores[n++] = {info->Processor.GroupMask[0].Mask, info->Processor.EfficiencyClass};
        size -= info->Size;
        bytes += info->Size;
    }
    return plan(cores, n, allowed);
}

inline Topology detect() {
    DWORD_PTR allowed = 0, system = 0;
    if (GetActiveProcessorGroupCount() != 1 ||
        !GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system) || !allowed) return {};
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (!len) return {};
    std::vector<uint8_t> bytes(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(bytes.data()), &len)) return {};
    return decode(bytes.data(), len, allowed);
}

// A zero cap means retain both stock limits. Don't remove the 3-worker
// fallback if the machine cannot provide at least 4 worker logical CPUs.
inline uint32_t poolCap(const Topology& t, int requested) {
    if (requested > 0) return uint32_t(std::clamp(requested, 4, 16));
    const auto capacity = uint32_t(std::popcount(t.workerPCoreMask));
    return capacity < 4 ? 0 : std::min({capacity, t.pCorePhysicalCount + 2, 12u});
}
} // namespace cpu
