#include <windows.h>

#include <cstdio>
#include <string>

namespace {

constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\hyprwin";

}

int main(int argc, char** argv) {
    std::string command;
    for (int i = 1; i < argc; ++i) {
        if (!command.empty())
            command += ' ';
        command += argv[i];
    }
    if (command.empty())
        command = "ping";

    const HANDLE pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        std::printf("hyprwinctl: cannot connect to the Hyprwin IPC pipe (is Hyprwin running?)\n");
        return 1;
    }

    DWORD written = 0;
    if (!WriteFile(pipe, command.data(), static_cast<DWORD>(command.size()), &written, nullptr)) {
        std::printf("hyprwinctl: failed to send the request (error %lu)\n", GetLastError());
        CloseHandle(pipe);
        return 1;
    }

    char  buffer[1024];
    DWORD read = 0;
    if (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0)
        std::printf("%.*s\n", static_cast<int>(read), buffer);

    CloseHandle(pipe);
    return 0;
}
