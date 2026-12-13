#include "IpcServer.hpp"
#include "platform/win32/Security.hpp"

#include <windows.h>

#include <thread>
#include <utility>

namespace hw {

namespace {
constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\hyprwin";
}

struct IpcServer::Impl {
    HANDLE      stopEvent = nullptr;
    std::thread thread;
    Handler     handler;
};

IpcServer::IpcServer() : m_impl(std::make_unique<Impl>()) {
}

IpcServer::~IpcServer() {
    stop();
}

bool IpcServer::start(Handler handler) {
    if (m_impl->thread.joinable() || m_impl->stopEvent)
        return false;

    m_impl->handler   = std::move(handler);
    m_impl->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_impl->stopEvent)
        return false;

    m_impl->thread = std::thread([this] { run(); });
    return true;
}

void IpcServer::stop() {
    if (m_impl->stopEvent)
        SetEvent(m_impl->stopEvent);

    if (m_impl->thread.joinable())
        m_impl->thread.join();

    if (m_impl->stopEvent) {
        CloseHandle(m_impl->stopEvent);
        m_impl->stopEvent = nullptr;
    }
}

void IpcServer::run() {
    hw::security::OwnerSecurityAttributes ownerSa;
    while (WaitForSingleObject(m_impl->stopEvent, 0) == WAIT_TIMEOUT) {
        const HANDLE pipe = CreateNamedPipeW(kPipeName, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                             PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                             PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, ownerSa.get());
        if (pipe == INVALID_HANDLE_VALUE)
            return;

        OVERLAPPED overlapped{};
        overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!overlapped.hEvent) {
            CloseHandle(pipe);
            return;
        }

        bool connected = false;
        if (ConnectNamedPipe(pipe, &overlapped))
            connected = true;
        else if (GetLastError() == ERROR_PIPE_CONNECTED)
            connected = true;
        else if (GetLastError() == ERROR_IO_PENDING) {
            HANDLE      events[2]       = {m_impl->stopEvent, overlapped.hEvent};
            const DWORD wait            = WaitForMultipleObjects(2, events, FALSE, INFINITE);
            DWORD       transferred     = 0;
            if (wait == WAIT_OBJECT_0) {
                CancelIoEx(pipe, &overlapped);
                CloseHandle(overlapped.hEvent);
                CloseHandle(pipe);
                return;
            }
            connected = GetOverlappedResult(pipe, &overlapped, &transferred, FALSE) != FALSE;
        }

        if (connected) {
            ResetEvent(overlapped.hEvent);

            char  buffer[1024];
            DWORD read        = 0;
            bool  haveRequest = ReadFile(pipe, buffer, sizeof(buffer), &read, &overlapped) != FALSE;

            if (!haveRequest && GetLastError() == ERROR_IO_PENDING) {
                HANDLE      events[2]   = {m_impl->stopEvent, overlapped.hEvent};
                const DWORD wait        = WaitForMultipleObjects(2, events, FALSE, INFINITE);
                DWORD       transferred = 0;
                if (wait == WAIT_OBJECT_0) {
                    CancelIoEx(pipe, &overlapped);
                    CloseHandle(overlapped.hEvent);
                    CloseHandle(pipe);
                    return;
                }
                haveRequest = GetOverlappedResult(pipe, &overlapped, &transferred, FALSE) != FALSE;
                read        = transferred;
            }

            if (haveRequest && read > 0) {
                const std::string response = m_impl->handler ? m_impl->handler(std::string(buffer, read)) : std::string("no handler");

                // The pipe handle is overlapped, so writes must use OVERLAPPED too.
                DWORD written = 0;
                ResetEvent(overlapped.hEvent);
                bool haveWritten = WriteFile(pipe, response.data(), static_cast<DWORD>(response.size()), &written, &overlapped) != FALSE;
                if (!haveWritten && GetLastError() == ERROR_IO_PENDING) {
                    DWORD transferred = 0;
                    haveWritten       = GetOverlappedResult(pipe, &overlapped, &transferred, TRUE) != FALSE;
                }
                FlushFileBuffers(pipe);
            }
        }

        DisconnectNamedPipe(pipe);
        CloseHandle(overlapped.hEvent);
        CloseHandle(pipe);
    }
}

}
