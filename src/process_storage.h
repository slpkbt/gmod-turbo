#pragma once
#include <new>
#include <type_traits>

// A pinned DLL can miss a normal shutdown callback on a different host build.
// Join workers explicitly outside DllMain. Never join or run std::thread's
// terminating destructor in the CRT's process-detach path under loader lock.
template<class T>
struct ProcessStorage {
    alignas(T) unsigned char bytes[sizeof(T)];
    ProcessStorage() { ::new(static_cast<void*>(bytes)) T{}; }
    ProcessStorage(const ProcessStorage&) = delete;
    ProcessStorage& operator=(const ProcessStorage&) = delete;
    T& get() noexcept { return *std::launder(reinterpret_cast<T*>(bytes)); }
};
static_assert(std::is_trivially_destructible_v<ProcessStorage<int>>);
