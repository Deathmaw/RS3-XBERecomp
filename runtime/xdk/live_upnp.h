#pragma once

#include <natupnp.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

namespace live_upnp {
using Microsoft::WRL::ComPtr;

// Router discovery and COM calls may stall. Serialize changes across
// rehosts without holding the socket lock or waiting on the game thread.
struct Worker {
    std::mutex lock, router;
    std::condition_variable changed;
    unsigned generation = 0, active = 0;
    std::atomic<unsigned> mapped{0};
};
inline Worker worker;

struct Text {
    BSTR value;
    explicit Text(const wchar_t* text) : value(SysAllocString(text)) {}
    ~Text() { SysFreeString(value); }
    Text(const Text&) = delete;
    Text& operator=(const Text&) = delete;
};

inline void Run(unsigned generation, std::string local, unsigned ports) {
    std::lock_guard serial(worker.router);
    auto current = [=] { return worker.generation == generation; };
    {
        std::lock_guard guard(worker.lock);
        if (!current()) return;
    }
    ComPtr<IUPnPNAT> nat;
    ComPtr<IStaticPortMappingCollection> mappings;
    if (FAILED(CoCreateInstance(__uuidof(UPnPNAT), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&nat))) ||
        FAILED(nat->get_StaticPortMappingCollection(&mappings)) || !mappings) {
        LOGR("Live UPnP: router unavailable");
        return;
    }

    Text udp(L"UDP"), ip(std::wstring(local.begin(), local.end()).c_str());
    Text name((L"RS3-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(generation)).c_str());
    if (!udp.value || !ip.value || !name.value) return;
    unsigned added = 0;
    for (int port : {1000, 1010}) {
        unsigned bit = port == 1000 ? 1 : 2;
        if (!(ports & bit)) continue;
        ComPtr<IStaticPortMapping> entry;
        if (SUCCEEDED(mappings->get_Item(port, udp.value, &entry)) && entry) {
            LOGR("Live UPnP: leaving existing UDP %d mapping unchanged", port);
            continue;
        }
        {
            std::lock_guard guard(worker.lock);
            if (!current()) break;
        }
        if (SUCCEEDED(mappings->Add(port, udp.value, port, ip.value, VARIANT_TRUE, name.value, &entry))) {
            added |= bit;
            LOGR("Live UPnP: mapped UDP %d", port);
        } else {
            LOGR("Live UPnP: mapping failed for UDP %d", port);
        }
    }
    if (!added) return;
    {
        std::unique_lock guard(worker.lock);
        if (current()) worker.mapped = added;
        worker.changed.wait(guard, [&] { return !current(); });
    }
    for (int port : {1000, 1010}) {
        if (!(added & (port == 1000 ? 1 : 2))) continue;
        ComPtr<IStaticPortMapping> entry;
        BSTR owner = nullptr, client = nullptr;
        long internal = 0;
        if (SUCCEEDED(mappings->get_Item(port, udp.value, &entry)) && entry &&
            SUCCEEDED(entry->get_Description(&owner)) && owner && !wcscmp(name.value, owner) &&
            SUCCEEDED(entry->get_InternalClient(&client)) && client && !wcscmp(ip.value, client) &&
            SUCCEEDED(entry->get_InternalPort(&internal)) && internal == port &&
            SUCCEEDED(mappings->Remove(port, udp.value))) {
            LOGR("Live UPnP: removed UDP %d", port);
        } else {
            LOGR("Live UPnP: check router for UDP %d mapping", port);
        }
        SysFreeString(owner);
        SysFreeString(client);
    }
}

inline void Stop(bool wait = false) {
    std::unique_lock guard(worker.lock);
    ++worker.generation;
    worker.mapped = 0;
    worker.changed.notify_all();
    if (wait) worker.changed.wait_for(guard, std::chrono::seconds(3), [] { return !worker.active; });
}

inline void Start(std::string local, unsigned ports) {
    std::lock_guard guard(worker.lock);
    unsigned generation = worker.generation;
    ++worker.active;
    try {
        std::thread([=] {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
                Run(generation, local, ports);
                CoUninitialize();
            }
            std::lock_guard done(worker.lock);
            --worker.active;
            worker.changed.notify_all();
        }).detach();
    } catch (...) {
        --worker.active;
        LOGR("Live UPnP: could not start worker");
    }
}
} // namespace live_upnp
