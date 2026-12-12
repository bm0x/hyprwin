#pragma once

#include <functional>
#include <memory>
#include <string>

namespace hw {

// Minimal named-pipe IPC server, the Hyprwin equivalent of Hyprland's unix
// socket. Requests are handled on a dedicated thread; the handler returns the
// response text for each request.
class IpcServer {
  public:
    using Handler = std::function<std::string(const std::string&)>;

    IpcServer();
    ~IpcServer();

    IpcServer(const IpcServer&)            = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    bool start(Handler handler);
    void stop();

  private:
    void run();

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}
