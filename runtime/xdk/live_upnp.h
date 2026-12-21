#pragma once

#include <upnp.h>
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

struct Value : VARIANT {
    Value() { VariantInit(this); }
    ~Value() { VariantClear(this); }
    Value(const Value&) = delete;
    std::wstring Field(LONG index) {
        Value item, text;
        if (vt != (VT_ARRAY | VT_VARIANT) || !parray ||
            FAILED(SafeArrayGetElement(parray, &index, &item)) ||
            FAILED(VariantChangeType(&text, &item, 0, VT_BSTR)) || !text.bstrVal) return {};
        return text.bstrVal;
    }
};

template<class Collection, class Item, class Visit>
bool Each(Collection* collection, Visit visit) {
    ComPtr<IUnknown> unknown;
    ComPtr<IEnumVARIANT> items;
    if (!collection || FAILED(collection->get__NewEnum(&unknown)) || !unknown ||
        FAILED(unknown.As(&items))) return false;
    for (int i = 0; i < 64; ++i) {
        Value v;
        if (items->Next(1, &v, nullptr) != S_OK) break;
        ComPtr<Item> item;
        if (v.vt == VT_DISPATCH && v.pdispVal &&
            SUCCEEDED(v.pdispVal->QueryInterface(IID_PPV_ARGS(&item))) && visit(item.Get())) return true;
    }
    return false;
}

// Use the gateway service directly. Windows NATUPnP's static collection
// cannot request a finite lifetime.
inline ComPtr<IUPnPService> Discover() {
    ComPtr<IUPnPDeviceFinder> finder;
    ComPtr<IUPnPDevices> devices;
    ComPtr<IUPnPService> service;
    Text type(L"urn:schemas-upnp-org:device:WANConnectionDevice:1");
    if (FAILED(CoCreateInstance(__uuidof(UPnPDeviceFinder), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&finder))) ||
        FAILED(finder->FindByType(type.value, 0, &devices))) return {};
    Each<IUPnPDevices, IUPnPDevice>(devices.Get(), [&](IUPnPDevice* device) {
        ComPtr<IUPnPServices> services;
        if (FAILED(device->get_Services(&services))) return false;
        return Each<IUPnPServices, IUPnPService>(services.Get(), [&](IUPnPService* candidate) {
            BSTR id = nullptr;
            if (FAILED(candidate->get_ServiceTypeIdentifier(&id)) || !id) return false;
            bool match = !wcscmp(id, L"urn:schemas-upnp-org:service:WANIPConnection:1") ||
                         !wcscmp(id, L"urn:schemas-upnp-org:service:WANIPConnection:2") ||
                         !wcscmp(id, L"urn:schemas-upnp-org:service:WANPPPConnection:1");
            SysFreeString(id);
            if (match) service = candidate;
            return match;
        });
    });
    return service;
}

constexpr unsigned leaseSeconds = 120;
constexpr auto renewal = std::chrono::seconds(45);

struct Mapping {
    std::wstring port, ip, name;

    template<class Service>
    HRESULT Call(Service* service, const wchar_t* action, Value& output, bool add = false) const {
        Text method(action);
        Value input, result;
        input.vt = VT_ARRAY | VT_VARIANT;
        input.parray = SafeArrayCreateVector(VT_VARIANT, 0, add ? 8 : 3);
        if (!method.value || !input.parray) return E_OUTOFMEMORY;
        auto duration = std::to_wstring(leaseSeconds);
        const wchar_t* args[] = {L"", port.c_str(), L"UDP", port.c_str(), ip.c_str(),
                                 L"1", name.c_str(), duration.c_str()};
        for (LONG i = 0; i < (add ? 8 : 3); ++i) {
            Value field;
            field.vt = VT_BSTR;
            field.bstrVal = SysAllocString(args[i]);
            if (!field.bstrVal) return E_OUTOFMEMORY;
            VARTYPE type = i == 1 || i == 3 ? VT_UI2 : i == 5 ? VT_BOOL : i == 7 ? VT_UI4 : VT_BSTR;
            if (FAILED(VariantChangeType(&field, &field, 0, type)) ||
                FAILED(SafeArrayPutElement(input.parray, &i, &field))) return E_INVALIDARG;
        }
        output.vt = VT_ARRAY | VT_VARIANT;
        output.parray = SafeArrayCreateVector(VT_VARIANT, 0, 0);
        if (!output.parray) return E_OUTOFMEMORY;
        return service->InvokeAction(method.value, input, &output, &result);
    }

    enum State { Missing, Other, Temporary, InvalidLease };
    template<class Service>
    State Check(Service* service) const {
        Value out;
        auto hr = Call(service, L"GetSpecificPortMappingEntry", out);
        // Only fault 714 (NoSuchEntryInArray) confirms a free port.
        if (hr == UPNP_E_ACTION_SPECIFIC_BASE + (714 - FAULT_ACTION_SPECIFIC_BASE)) return Missing;
        if (FAILED(hr) || out.Field(0) != port || out.Field(1) != ip || out.Field(3) != name) return Other;
        auto seconds = out.Field(4);
        if (seconds.empty() || seconds.size() > 3 || seconds.find_first_not_of(L"0123456789") != std::wstring::npos)
            return InvalidLease;
        auto remaining = std::wcstoul(seconds.c_str(), nullptr, 10);
        return remaining > renewal.count() && remaining <= leaseSeconds ? Temporary : InvalidLease;
    }

    template<class Service>
    void Remove(Service* service) const {
        auto state = Check(service);
        if (state != Temporary && state != InvalidLease) return;
        Value out;
        auto hr = Call(service, L"DeletePortMapping", out);
        LOGR("Live UPnP: UDP %ls removal status %08X", port.c_str(), unsigned(hr));
    }

    template<class Service>
    bool Refresh(Service* service, bool renewing) const {
        auto state = Check(service);
        if (state != Missing && !(renewing && (state == Temporary || state == InvalidLease))) return false;
        Value out;
        if (SUCCEEDED(Call(service, L"AddPortMapping", out, true)) && Check(service) == Temporary) return true;
        Remove(service);
        return false;
    }
};

inline void Run(unsigned generation, std::string local, unsigned ports) {
    std::lock_guard serial(worker.router);
    auto current = [=] { return worker.generation == generation; };
    std::unique_lock guard(worker.lock);
    if (!current()) return;
    guard.unlock();
    auto service = Discover();
    if (!service) {
        LOGR("Live UPnP: router unavailable");
        return;
    }
    std::wstring ip(local.begin(), local.end());
    auto name = L"RS3-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    unsigned added = 0;
    guard.lock();
    while (current()) {
        for (unsigned bit : {1u, 2u}) {
            if (!(ports & bit) || !current()) continue;
            Mapping mapping{bit == 1 ? L"1000" : L"1010", ip, name};
            guard.unlock();
            bool ok = mapping.Refresh(service.Get(), added & bit);
            guard.lock();
            if (ok) {
                if (!(added & bit)) LOGR("Live UPnP: leased UDP %ls for %u seconds", mapping.port.c_str(), leaseSeconds);
                added |= bit;
            } else {
                LOGR("Live UPnP: UDP %ls lease unavailable", mapping.port.c_str());
                added &= ~bit;
                ports &= ~bit;
            }
            if (current()) worker.mapped = added;
        }
        if (!added) return;
        worker.changed.wait_for(guard, renewal, [&] { return !current(); });
    }
    guard.unlock();
    for (unsigned bit : {1u, 2u})
        if (added & bit) Mapping{bit == 1 ? L"1000" : L"1010", ip, name}.Remove(service.Get());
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
                try {
                    Run(generation, local, ports);
                } catch (...) {
                    worker.mapped = 0;
                    LOGR("Live UPnP: lease worker failed");
                }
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
