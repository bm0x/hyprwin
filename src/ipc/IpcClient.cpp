#include "IpcClient.hpp"

#include <windows.h>

namespace hw::ipc {

namespace {

constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\hyprwin";

}

std::string send(const std::string& request) {
    const HANDLE pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE)
        return {};

    std::string response;

    DWORD written = 0;
    if (WriteFile(pipe, request.data(), static_cast<DWORD>(request.size()), &written, nullptr)) {
        char  buffer[4096];
        DWORD read = 0;
        if (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0)
            response.assign(buffer, read);
    }

    CloseHandle(pipe);
    return response;
}

bool available() {
    return !send("ping").empty();
}

}
