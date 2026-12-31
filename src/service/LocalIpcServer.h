#pragma once
#include <string>
#include <memory>

#include "Service.h"
#include <iiLocalLLM/Rpc.h>

namespace iiLocalLLM {

struct IpcOptions {
    int maxConnections = 16;
    int maxInFlightPerConnection = 64;
    int maxFrameBytes = 1024 * 1024;
    int maxBufferedOutputBytes = 4 * 1024 * 1024;
};
/// Same-user newline JSON. The owning thread serializes listen, close and handler changes.
// Service must outlive this server. Uses current-user socket permissions.
class IILOCALLLM_EXPORT LocalIpcServer {
public:
    explicit LocalIpcServer(Service& service, IpcOptions options = {});
    ~LocalIpcServer();
    bool listen(const std::string& name);
    void setRpcHandler(std::shared_ptr<RpcHandler>); // Only while closed; handles extension methods.
    void close();
    std::string serverName() const;
    std::string errorString() const;
private:
    class Impl;
    std::unique_ptr<Impl> d;
};

} // namespace iiLocalLLM
