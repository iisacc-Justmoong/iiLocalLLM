#pragma once
#include "EventWait.h"
#include "RequestId.h"
#include "IpcEndpoint.h"
#include <iiSDKCore/IO/LocalStream.h>
#include <iiJson/Document.h>
#include <deque>

/// Test peer exercises the real framed transport, including arbitrary
/// fragmentation and invalid JSON. No background thread edits assertions.
struct TestPeer final {
    std::string buffer;
    ii::io::LocalStream connection;
    std::deque<ii::json::Object> messages;
    explicit TestPeer(const std::string& name){
        std::error_code ec;
        connection=ii::io::LocalStream::connect(iiLocalLLMClient::socketPath(name),std::chrono::seconds(3),ec);
        if(!connection)throw std::runtime_error(ec.message());
    }
    std::size_t write(std::string_view frame){
        auto pending=frame;
        if(!iillm_ctest::waitFor([&]{
            const auto count=connection.send(pending);
            if(count<0)throw std::runtime_error("IPC write failed");
            pending.remove_prefix(count);return pending.empty();
        },5000))throw std::runtime_error("IPC write timed out");
        return frame.size();
    }
    bool poll(){
        if(connection) (void)connection.receive(buffer,16384);
        while(buffer.contains('\n')){
            auto at=buffer.find('\n');
            auto document=ii::json::read_document(buffer.substr(0,at));
            if(!document || !document->is_object())throw std::runtime_error("Invalid peer response");
            messages.push_back(document->object());
            buffer.erase(0,at+1);
        }
        return !messages.empty();
    }
    ii::json::Object take(){
        auto message=std::move(messages.front());messages.pop_front();return message;
    }
};
