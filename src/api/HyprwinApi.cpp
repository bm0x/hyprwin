#define HYPRWIN_API_BUILD
#include "HyprwinApi.h"
#include "platform/win32/Security.hpp"

#include <windows.h>

#include <cstring>

// Two processes never share a DLL instance, so the shared state must live in
// kernel objects: one file mapping for the data, one mutex to serialize
// readers/writers and one event to wake frontends up when it changed.

namespace {

constexpr wchar_t kMappingName[] = L"Local\\hyprwin-state";
constexpr wchar_t kEventName[]   = L"Local\\hyprwin-state-changed";
constexpr wchar_t kMutexName[]   = L"Local\\hyprwin-state-mutex";
constexpr wchar_t kPipeName[]    = L"\\\\.\\pipe\\hyprwin";
constexpr uint32_t kMagic        = 0x54535748; // "HWST"

struct SharedBlock {
    uint32_t     magic;
    uint32_t     hostPid;
    uint64_t     sequence;
    HyprwinState state;
};

HANDLE      g_mapping = nullptr;
HANDLE      g_event   = nullptr;
HANDLE      g_mutex   = nullptr;
SharedBlock* g_view   = nullptr;
bool        g_host    = false;

void closeHandles() {
    if (g_view) {
        UnmapViewOfFile(g_view);
        g_view = nullptr;
    }
    if (g_mapping) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
    }
    if (g_event) {
        CloseHandle(g_event);
        g_event = nullptr;
    }
    if (g_mutex) {
        CloseHandle(g_mutex);
        g_mutex = nullptr;
    }
}

bool hostAlive(uint32_t pid) {
    const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return false;

    const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return alive;
}

} // namespace

extern "C" {

int hyprwin_host_start(void) {
    if (g_host)
        return 1;

    hw::security::OwnerSecurityAttributes ownerSa;
    g_mutex = CreateMutexW(ownerSa.get(), FALSE, kMutexName);
    if (!g_mutex)
        return 0;

    g_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, ownerSa.get(), PAGE_READWRITE, 0, sizeof(SharedBlock), kMappingName);
    if (!g_mapping) {
        closeHandles();
        return 0;
    }

    g_view = static_cast<SharedBlock*>(MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedBlock)));
    if (!g_view) {
        closeHandles();
        return 0;
    }

    g_event = CreateEventW(ownerSa.get(), FALSE, FALSE, kEventName);
    if (!g_event) {
        closeHandles();
        return 0;
    }

    std::memset(g_view, 0, sizeof(SharedBlock));
    g_view->magic   = kMagic;
    g_view->hostPid = GetCurrentProcessId();
    g_host          = true;
    return 1;
}

void hyprwin_host_publish(const HyprwinState* state) {
    if (!g_host || !g_view || !state || !g_mutex)
        return;

    if (WaitForSingleObject(g_mutex, 1000) != WAIT_OBJECT_0)
        return;

    g_view->state = *state;
    g_view->state.version  = HYPRWIN_API_VERSION;
    g_view->state.sequence = ++g_view->sequence;
    ReleaseMutex(g_mutex);

    if (g_event)
        SetEvent(g_event);
}

void hyprwin_host_stop(void) {
    if (!g_host)
        return;
    g_host = false;
    closeHandles();
}

int hyprwin_client_connect(void) {
    if (g_view)
        return 1;

    g_mutex = OpenMutexW(SYNCHRONIZE, FALSE, kMutexName);
    if (!g_mutex)
        return 0;

    g_mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, kMappingName);
    if (!g_mapping) {
        closeHandles();
        return 0;
    }

    g_view = static_cast<SharedBlock*>(MapViewOfFile(g_mapping, FILE_MAP_READ, 0, 0, sizeof(SharedBlock)));
    if (!g_view || g_view->magic != kMagic) {
        closeHandles();
        return 0;
    }

    g_event = OpenEventW(SYNCHRONIZE, FALSE, kEventName);
    if (!g_event) {
        closeHandles();
        return 0;
    }

    return 1;
}

void hyprwin_client_disconnect(void) {
    if (g_host)
        return;

    closeHandles();
}

int hyprwin_client_read(HyprwinState* out) {
    if (!out || !g_view)
        return 0;

    // A restarted core creates fresh kernel objects; holding handles to the
    // old ones keeps stale data alive forever, so drop them when it is gone.
    if (!hostAlive(g_view->hostPid)) {
        hyprwin_client_disconnect();
        return 0;
    }

    if (!g_mutex || WaitForSingleObject(g_mutex, 1000) != WAIT_OBJECT_0)
        return 0;

    *out = g_view->state;
    ReleaseMutex(g_mutex);
    return 1;
}

void* hyprwin_client_event(void) {
    return g_event;
}

int hyprwin_client_send(const char* request, char* out, int outSize) {
    if (!request)
        return 0;

    const HANDLE pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE)
        return 0;

    int   result  = 0;
    DWORD written = 0;
    if (WriteFile(pipe, request, static_cast<DWORD>(std::strlen(request)), &written, nullptr)) {
        char  buffer[4096];
        DWORD read = 0;
        if (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
            if (out && outSize > 0) {
                const int copy = read < static_cast<DWORD>(outSize - 1) ? static_cast<int>(read) : outSize - 1;
                std::memcpy(out, buffer, static_cast<size_t>(copy));
                out[copy] = '\0';
                result    = copy;
            } else {
                result = static_cast<int>(read);
            }
        }
    }

    CloseHandle(pipe);
    return result;
}

} // extern "C"
