// Win32 security helpers: Owner-only protected DACL for kernel objects
// (named pipes, shared memory, mutexes, events) so only the current user
// account can access Hyprwin IPC/state.
#pragma once

#include <windows.h>
#include <sddl.h>

namespace hw::security {

struct OwnerSecurityAttributes {
    SECURITY_ATTRIBUTES sa{};

    OwnerSecurityAttributes() {
        sa.nLength        = sizeof(sa);
        sa.bInheritHandle = FALSE;
        // Protected DACL: grant Generic All only to the Owner SID (OW).
        ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr);
    }

    ~OwnerSecurityAttributes() {
        if (sa.lpSecurityDescriptor) {
            LocalFree(sa.lpSecurityDescriptor);
            sa.lpSecurityDescriptor = nullptr;
        }
    }

    OwnerSecurityAttributes(const OwnerSecurityAttributes&)            = delete;
    OwnerSecurityAttributes& operator=(const OwnerSecurityAttributes&) = delete;

    LPSECURITY_ATTRIBUTES get() { return sa.lpSecurityDescriptor ? &sa : nullptr; }
};

inline void hardenDllSearchOrder() {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

} // namespace hw::security
