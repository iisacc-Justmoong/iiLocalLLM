#pragma once
#include <iiJson/Document.h>
#include <string>
#include <cstdint>

#include <iiSDKCore/IO/LocalStream.h>
#include "Export.h"
#include <csignal>
#include <functional>

namespace iiLocalLLMClient {
/// Client and daemon share the same bounded wire protocol. The signal flag
/// is borrowed until destruction. One caller serializes all calls.
class IILOCALLLM_EXPORT IpcClient {
public:
    IpcClient(std::string endpoint, const volatile std::sig_atomic_t* interrupted = nullptr);
    ii::json::Item call(const std::string& method, const ii::json::Object& params = {},
                   std::function<void(const ii::json::Object&)> event = {}, int timeoutMs = 300000, const std::string& credential = {});
private:
    std::string endpoint_;
    const volatile std::sig_atomic_t* interrupted_;
    ii::io::LocalStream socket_;
    std::string input_;
    std::uint64_t nextId_ = 0;
};
} // namespace iiLocalLLMClient
