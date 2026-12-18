#pragma once
// Minimal guest memory and event stand-ins for the synchronous XNet test.
#include <atomic>
#include <thread>
#include <unordered_map>
#define LOGI(...) std::printf(__VA_ARGS__), std::puts("")
#define LOGW LOGI
#define LOG_FIRST(count, ...) LOGI(__VA_ARGS__)
#define HLE_STDCALL(name, count) uint32_t test_##name(std::array<uint32_t, count> a)
namespace kernel {
alignas(16) unsigned char memory[4096];
void* HostPtr(uint32_t p) { return memory + p; }
template<class T> T& G(uint32_t p) { return *static_cast<T*>(HostPtr(p)); }
uint32_t R32(uint32_t p) { return G<uint32_t>(p); }
void W32(uint32_t p, uint32_t v) { G<uint32_t>(p) = v; }
std::string ReadCString(uint32_t p, size_t n) { return std::string(static_cast<char*>(HostPtr(p)), n); }
int* FromHandle(uint32_t) { return nullptr; }
void SetEvent(int) {}
void ResetEvent(int) {}
}
namespace mem {
uint32_t AllocSystem(uint32_t) { std::abort(); }
void FreeSystem(uint32_t) { std::abort(); }
}
#define LOGR LOGI
