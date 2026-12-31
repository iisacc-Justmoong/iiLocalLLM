#include <iiJson/Document.h>
#include <string>
#include <string_view>
#include <chrono>
#include "IpcEndpoint.h"
#include <thread>
#include "IpcClient.h"
#include <stdexcept>

namespace iiLocalLLMClient {
namespace {
[[noreturn]] void fail(const std::string& message) { throw std::runtime_error(message); }
void checkError(const ii::json::Object& response)
{
    if (response.contains("error")) {
        const auto error = response.field("error").object();
        fail(error.field("code").text() + std::string(": ") + error.field("message").text());
    }
}
}
IpcClient::IpcClient(std::string endpoint, const volatile std::sig_atomic_t* interrupted)
    : endpoint_(std::move(endpoint)), interrupted_(interrupted) {}
ii::json::Item IpcClient::call(const std::string& method, const ii::json::Object& params,
                         std::function<void(const ii::json::Object&)> event, int timeoutMs, const std::string& credential)
{
    if (interrupted_ && *interrupted_) fail(std::string("Interrupted"));
    using namespace std::chrono;
    if(!socket_){
        std::error_code ec;
        input_.clear();
        socket_=ii::io::LocalStream::connect(socketPath(endpoint_),seconds(3),ec);
        if(!socket_)fail("Cannot connect to iiLocalLLMD at "+endpoint_+
            ". Start iiLocalLLMD with the same --socket (or IILLM_SOCKET). "+ec.message());
    }
    const auto id = std::to_string(++nextId_);
    ii::json::Object request{{"id", id}, {"method", method}, {"params", params}};
    if (!credential.empty()) request["auth"] = credential;
    const auto bytes = ii::json::serialize(request) + '\n';
    if (bytes.size() > 1024 * 1024) fail(std::string("Request exceeds the service frame limit"));
    const auto deadline=steady_clock::now()+milliseconds(timeoutMs);
    auto remaining=std::string_view(bytes);
    for(;;){
        if((interrupted_ && *interrupted_) || steady_clock::now()>=deadline){
            socket_.close();
            fail(interrupted_ && *interrupted_?"Interrupted":"Service request timed out");
        }
        if(!remaining.empty()){
            auto written=socket_.send(remaining);
            if(written<0)fail("Service write failed");
            remaining.remove_prefix(written);
        }
        const auto received=socket_.receive(input_,4*1024*1024+1-input_.size());
        if(received<0)fail("iiLocalLLMD disconnected before completing the request");
        for (;;) {
            const auto newline = input_.find('\n');
            if (newline == std::string::npos) break;
            if (newline > 4 * 1024 * 1024) { socket_.close(); fail(std::string("Service response exceeds frame limit")); }
            
            const auto document = ii::json::read_document(input_.substr(0,newline)).value_or(ii::json::Item{});
            input_.erase(0, newline + 1);
            if (!document.is_object()) fail(std::string("Invalid service JSON response"));
            const auto response = document.object();
            if (response.field("id").text() != id) fail(std::string("Unexpected service request id"));
            checkError(response);
            const auto kind = response.field("event").text();
            if (!kind.empty() && event) event(response);
            if (kind == "done" || (kind.empty() && response.contains("result"))) {
                const auto result = response.field("result");
                if (result.is_object()) checkError(result.object());
                return result;
            }
        }
        if (input_.size() > 4 * 1024 * 1024) { socket_.close(); fail(std::string("Service response exceeds frame limit")); }
        if(received==0)std::this_thread::sleep_for(milliseconds(2));
    }
}
}
