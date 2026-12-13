#include "IpcClient.hpp"

#include <windows.h>

namespace hw::ipc {

namespace {

constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\hyprwin";

}

std::string send(const std::string& request) {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    // Multiple frontends (bar, shell, settings) wake up on the same core event;
    // wait briefly when the single-instance pipe server is busy with another client.
    for (int attempt = 0; attempt < 4; ++attempt) {
        pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE)
            break;
        if (GetLastError() != ERROR_PIPE_BUSY)
            return {};
        if (!WaitNamedPipeW(kPipeName, 150))
            return {};
    }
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
