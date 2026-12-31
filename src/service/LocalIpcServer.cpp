#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <map>
#include <set>
#include <chrono>
#include <filesystem>
#include <limits>
#include <iiSDKCore/IO/LocalStream.h>
#include <thread>
#include "LocalIpcServer.h"
#include "Parameters.h"
#include <cmath>
#include <deque>
#include <mutex>
#include <vector>

namespace iiLocalLLM {
namespace {
ii::json::Object errorObject(ErrorCode code, const std::string& message)
{ return {{"code", enumName(code)}, {"message", message}}; }
ii::json::Object resultObject(const GenerationResult& r)
{
    ii::json::Object out{{"request_id", r.requestId}, {"session_id", r.sessionId},
        {"text", r.text}, {"finish_reason", enumName(r.finishReason)},
        {"usage", ii::json::Object{{"prompt_tokens", r.usage.promptTokens},
            {"generated_tokens", r.usage.generatedTokens}, {"cached_tokens", r.usage.cachedTokens},
            {"dropped_messages", r.usage.droppedMessages}}}};
    if (r.errorCode != ErrorCode::None) out.set("error", errorObject(r.errorCode, r.errorMessage));
    return out;
}
ii::json::Object modelObject(const ModelInfo& m)
{
    auto object = modelRecordObject(m.model);
    object.set("context_tokens", m.contextTokens);
    object.set("options", m.options);
    object.set("execution", executionObject(m.execution));
    object.set("memory", memoryEstimateObject(m.memory));
    object.set("keep_alive_ms", m.keepAliveMs);
    object.set("expires_in_ms", m.expiresInMs);
    object.set("active_requests", m.activeRequests);
    return object;
}
std::string string(const ii::json::Object& o, const std::string& key, bool required = true)
{
    const auto value = o.field(key);
    if ((!required && value.missing())) return {};
    if (!value.is_text() || (required && ii::core::trim_ascii(value.text()).empty()))
        throw Error(ErrorCode::InvalidArgument, key + std::string(" must be a nonempty string"));
    return value.text();
}
double number(const ii::json::Object& o, const std::string& key, double fallback, double min, double max, bool integral = false)
{
    const auto v = o.field(key);
    if (v.missing()) return fallback;
    const double n = v.number(std::numeric_limits<double>::quiet_NaN());
    if (!v.is_number() || !std::isfinite(n) || n < min || n > max || (integral && std::floor(n) != n))
        throw Error(ErrorCode::InvalidArgument, key + std::string(" has an invalid numeric value"));
    return n;
}
ii::json::Object object(const ii::json::Object& o, const std::string& key)
{
    const auto v = o.field(key);
    if (!v.missing() && !v.is_object()) throw Error(ErrorCode::InvalidArgument, key + std::string(" must be an object"));
    return v.object();
}
std::string line(const ii::json::Object& o) { return ii::json::serialize(o) + '\n'; }
struct Inbox {
    std::mutex mutex;
    std::deque<ii::json::Object> events;
    std::ptrdiff_t bytes = 0;
    bool closed = false;
    bool overflow = false;
};
}
class LocalIpcServer::Impl {
public:
    struct Client {
        ii::io::LocalStream socket;
        std::string output;
        std::string input;
        std::set<std::string> ids;
        std::map<std::string, CancellationToken> generations; // Owned generation and pull cancellation tokens.
        std::vector<std::function<bool()>> pending;
        std::shared_ptr<Inbox> inbox = std::make_shared<Inbox>();
    };

    Impl(Service& service,IpcOptions options):service(service),options(options){
        if(options.maxConnections<1 || options.maxInFlightPerConnection<1 ||
            options.maxFrameBytes<64 || options.maxBufferedOutputBytes<256)
            throw Error(ErrorCode::InvalidArgument,"Invalid IPC limits");
    }
    ~Impl(){close();}
    Service& service;
    IpcOptions options;
    ii::io::LocalListener server;
    std::string name,listenError;
    std::vector<std::shared_ptr<Client>> clients;
    std::shared_ptr<RpcHandler> rpcHandler;
    std::jthread thread;

    /// One worker owns all sockets and request IDs. Completion callbacks
    /// enqueue immutable results through a weak inbox and never access a socket.
    /// Stop joins this owner before the public API releases any connection.
    void close(){
        if(thread.joinable()){thread.request_stop();thread.join();}
        for(auto& client:clients)disconnect(client);
        clients.clear();
        server.close();
        name.clear();
    }
    bool listen(const std::string& requested){
        listenError.clear();
        if(server || ii::core::trim_ascii(requested).empty()){
            listenError="Server is already listening or socket name is empty";return false;
        }
        try {
            auto endpoint=iiFileProvider::fsio::path(requested);
#ifndef _WIN32
            if(endpoint.is_relative())endpoint=std::filesystem::temp_directory_path()/endpoint;
            endpoint=endpoint.lexically_normal();
#endif
            std::error_code ec;
            if(!server.open(endpoint,ec)){listenError=ec.message();return false;}
#ifdef _WIN32
            name=requested;
#else
            name=iiFileProvider::fsio::text(endpoint);
#endif
            thread=std::jthread([this](std::stop_token stop){
                while(!stop.stop_requested()){
                    try {accept();poll();}
                    catch(const std::exception&){
                        for(auto& client:clients)disconnect(client);
                        clients.clear();
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(3));
                }
            });
            return true;
        }catch(const std::exception& e){close();listenError=e.what();return false;}
    }
    void disconnect(const std::shared_ptr<Client>& c){
        {
            std::lock_guard lock(c->inbox->mutex);
            c->inbox->closed=true;
            c->inbox->events.clear();
        }
        for(const auto& [_,token]:c->generations)token.cancel();
        c->generations.clear();c->socket.close();
    }
    /// Keep incomplete writes for a later pump without blocking other peers.
    void send(const std::shared_ptr<Client>& c,const ii::json::Object& value){
        if(!c->socket)return;
        auto bytes=line(value);
        if(bytes.size()>static_cast<std::size_t>(options.maxBufferedOutputBytes)-c->output.size()){
            disconnect(c);return;
        }
        c->output+=bytes;
    }
    void reply(const std::shared_ptr<Client>& c, const std::string& id, ii::json::Item result)
    {
        send(c, {{"id", id}, {"result", std::move(result)}});
        c->ids.erase(id);
    }
    void error(const std::shared_ptr<Client>& c, const std::string& id, const Error& e, bool release = true)
    {
        send(c, {{"id", id}, {"error", errorObject(e.code(), std::string(e.what()))}});
        if (release) c->ids.erase(id);
    }
    template<class Future, class Convert> void watch(const std::shared_ptr<Client>& c, const std::string& id,
                                               Future future, Convert convert, std::string operationId = {})
    {
        auto f = std::make_shared<Future>(std::move(future));
        c->pending.push_back([this, weak = std::weak_ptr<Client>(c), id, f, convert, operationId]() {
            auto client = weak.lock();
            if (!client) return true;
            if (f->wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
            // A ready extension future fences all callbacks. Drain any events
            // arriving since poll() so the final reply cannot overtake them.
            if (!drain(client)) return true;
            if (!operationId.empty()) client->generations.erase(operationId);
            try {
                if constexpr (std::is_void_v<decltype(f->get())>) { f->get(); reply(client, id, ii::json::Object{}); }
                else reply(client, id, convert(f->get()));
            } catch (const Error& e) { error(client, id, e); }
            catch (const std::exception& e) { error(client, id, Error(ErrorCode::RuntimeFailure, std::string(e.what()))); }
            catch (...) { error(client, id, Error(ErrorCode::RuntimeFailure, std::string("Unknown IPC result failure"))); }
            return true;
        });
    }

    void accept(){
        for(int n=0;n<options.maxConnections;++n){
            std::error_code ec;
            auto stream=server.accept(ec);
            if(!stream)break;
            if(clients.size()>=static_cast<std::size_t>(options.maxConnections))continue;
            auto client=std::make_shared<Client>();
            client->socket=std::move(stream);
            clients.push_back(std::move(client));
        }
    }
    bool drain(const std::shared_ptr<Client>& c)
    {
        std::deque<ii::json::Object> events;
        bool failed;
        {
            std::lock_guard lock(c->inbox->mutex);
            failed = c->inbox->overflow || c->inbox->closed;
            events.swap(c->inbox->events); c->inbox->bytes = 0;
        }
        if (failed) {
            c->socket.close();
            for (const auto& [_,token] : c->generations) token.cancel();
            return false;
        }
        for (const auto& e : events) {
            send(c, e);
            if (e.field("event") == "done") {
                c->ids.erase(e.field("id").text());
                c->generations.erase(e.field("request_id").text());
            }
        }
        return bool(c->socket);
    }

    void poll(){
        for(auto it=clients.begin();it!=clients.end();){
            auto c=*it;
            try{
                if(c->socket)read(c);
                if(c->socket && drain(c)){
                    std::erase_if(c->pending,[](auto& ready){return ready();});
                    if(!c->output.empty()){
                        auto sent=c->socket.send(c->output);
                        if(sent>0)c->output.erase(0,sent);
                    }
                }
            }catch(const std::exception&){c->socket.close();}
            if(!c->socket){disconnect(c);it=clients.erase(it);}
            else ++it;
        }
    }
    void read(const std::shared_ptr<Client>& c){
        if(c->socket.receive(c->input,static_cast<std::size_t>(options.maxFrameBytes)+1-c->input.size())<=0)return;
        for (;;) {
            const auto newline = c->input.find('\n');
            if (newline == std::string::npos) break;
            if (newline > options.maxFrameBytes) { c->socket.close(); return; }
            const auto frame = c->input.substr(0,newline);
            c->input.erase(0, newline + 1);
            
            const auto doc = ii::json::read_document(frame).value_or(ii::json::Item{});
            if (!doc.is_object()) {
                error(c, {}, Error(ErrorCode::ProtocolError, std::string("Expected one JSON object per line")), false);
                continue;
            }
            const auto request = doc.object();
            std::string id;
            bool reserved = false;
            try {
                id = string(request, std::string("id"));
                if (id.size() > 128) throw Error(ErrorCode::InvalidArgument, std::string("Request id too long"));
                if (c->ids.contains(id)) throw Error(ErrorCode::AlreadyExists, std::string("Request id already in flight"));
                const auto method = string(request, std::string("method"));
                if (c->ids.size() >= options.maxInFlightPerConnection && method != std::string("cancel"))
                    throw Error(ErrorCode::QueueFull, std::string("Connection request limit reached"));
                c->ids.insert(id);
                reserved = true;
                dispatch(c, id, method, object(request, std::string("params")), string(request, "auth", false));
            } catch (const Error& e) { error(c, id, e, reserved); }
            catch (const std::exception& e) { error(c, id, Error(ErrorCode::RuntimeFailure, std::string(e.what())), reserved); }
            catch (...) { error(c, id, Error(ErrorCode::RuntimeFailure, std::string("Unknown IPC handler failure")), reserved); }
        }
        if (c->input.size() > options.maxFrameBytes) c->socket.close();
    }
    void dispatch(const std::shared_ptr<Client>& c, const std::string& id, const std::string& method, const ii::json::Object& p, const std::string& auth)
    {
        const auto noValue = [] { return ii::json::Object{}; };
        if (method == std::string("hardware.get")) {
            reply(c, id, hardwareObject(service.hardware()));
        } else if (method == "parameters.list") {
            ii::json::Array groups;
            const auto catalog = ParameterCatalog::builtin();
            for (const auto& name : catalog.groups()) {
                const auto group = catalog.group(name);
                groups.push_back(ii::json::Object{{"id",name},{"description",group.description},
                    {"phase",enumName(group.phase)},{"fields",int(group.parameters.size())}});
            }
            reply(c, id, groups);
        } else if (method == "parameters.get") {
            const auto name = string(p, "group");
            const auto catalog = ParameterCatalog::builtin();
            (void)catalog.group(name);
            for (const auto& group : catalog.toJson().field("groups").array())
                if (group.object().field("id") == name) { reply(c,id,group); break; }
        } else if (method == "parameters.validate") {
            for (const auto* flag : {"defaults", "redact"})
                if (p.contains(flag) && !p.field(flag).is_boolean()) throw Error(ErrorCode::InvalidArgument, "Parameter export flags must be boolean");
            auto parameters = ParameterObject::fromNativeJson(string(p, "group"), object(p, "values"));
            const auto issues = parameters.validate(true);
            if (!issues.empty()) throw Error(ErrorCode::InvalidArgument, issues.front().path + ": " + issues.front().message);
            reply(c,id,parameters.toNativeJson(p.field("defaults").flag(),p.field("redact").flag()));
        } else if (method == std::string("models.list")) {
            watch(c, id, service.installedModels(), modelListingObject);
        } else if (method == std::string("models.install")) {
            watch(c, id, service.installModel(string(p, std::string("package_directory"))), modelRecordObject);
        } else if (method == std::string("models.pull")) {
            if (p.size() != 1) throw Error(ErrorCode::InvalidArgument, std::string("models.pull accepts only a model reference"));
            auto handle = service.pullModel(string(p, std::string("model")),
                [weak = std::weak_ptr<Inbox>(c->inbox), id, limit = options.maxBufferedOutputBytes](const PullProgress& progress) {
                    const auto inbox = weak.lock();
                    if (!inbox) throw Error(ErrorCode::Cancelled, std::string("Pull client disconnected"));
                    ii::json::Object event{{"id", id}, {"event", "progress"}, {"model", progress.model}, {"file", progress.file},
                        {"received_bytes", double(progress.receivedBytes)}, {"total_bytes", double(progress.totalBytes)}};
                    const auto size = line(event).size();
                    std::lock_guard lock(inbox->mutex);
                    if (inbox->closed || inbox->overflow || inbox->bytes + size > limit) {
                        inbox->overflow = true;
                        throw Error(ErrorCode::Cancelled, std::string("Pull client output limit or disconnect"));
                    }
                    inbox->bytes += size; inbox->events.push_back(std::move(event));
                });
            c->generations.insert_or_assign(handle.requestId, handle.cancellation);
            send(c, {{"id", id}, {"event", "accepted"}, {"request_id", handle.requestId}});
            watch(c, id, handle.result, modelRecordObject, handle.requestId);
        } else if (method == std::string("models.remove")) {
            watch(c, id, service.removeModel(string(p, std::string("model"))), noValue);
        } else if (method == std::string("models.resolve")) {
            watch(c, id, service.resolveModel(string(p, std::string("model"))), modelRecordObject);
        } else if (method == std::string("models.verify")) {
            watch(c, id, service.verifyModel(string(p, std::string("model"))), verificationObject);
        } else if (method == std::string("models.loaded")) {
            watch(c, id, service.models(), [](const std::vector<ModelInfo>& models) {
                ii::json::Array array; for (const auto& model : models) array.push_back(modelObject(model)); return array;
            });
        } else if (method == std::string("models.load")) {
            for (auto it = p.begin(); it != p.end(); ++it) {
                if (it->first != std::string("model")
                    && it->first != std::string("context_tokens") && it->first != std::string("options") && it->first != std::string("keep_alive"))
                    throw Error(ErrorCode::InvalidArgument, std::string("Unknown models.load field; execution is selected by the service: ") + it->first);
            }
            ModelLoadRequest m{string(p, std::string("model")),
                int(number(p, "context_tokens", 0, 0, 1024 * 1024, true)), object(p, std::string("options")),
                parseKeepAlive(p.field("keep_alive"))};
            watch(c, id, service.loadModel(m), modelObject);
        } else if (method == std::string("models.unload")) {
            watch(c, id, service.unloadModel(string(p, std::string("model"))), noValue);
        } else if (method == std::string("sessions.create")) {
            watch(c, id, service.createSession(string(p, std::string("model")), string(p, "system", false)),
                  [](const std::string& session) { return ii::json::Object{{"session_id", session}}; });
        } else if (method == std::string("sessions.get")) {
            watch(c, id, service.session(string(p, std::string("session_id"))), [](const SessionSnapshot& session) {
                ii::json::Array messages;
                for (const auto& message : session.messages)
                    messages.push_back(ii::json::Object{{"role", enumName(message.role)}, {"content", message.content}});
                return ii::json::Object{{"session_id", session.id}, {"model", modelUri(session.modelId)},
                                   {"messages", messages}};
            });
        } else if (method == std::string("sessions.reset")) {
            watch(c, id, service.resetSession(string(p, std::string("session_id"))), noValue);
        } else if (method == std::string("sessions.close")) {
            watch(c, id, service.closeSession(string(p, std::string("session_id"))), noValue);
        } else if (method == std::string("stats")) {
            watch(c, id, service.stats(), [](const ServiceStats& s) {
                return ii::json::Object{{"loaded_models", s.loadedModels}, {"sessions", s.sessions},
                    {"cached_contexts", s.cachedContexts}, {"reserved_context_tokens", s.reservedContextTokens},
                    {"cache_evictions", double(s.cacheEvictions)}, {"resident_estimated_bytes", double(s.residentBytes)},
                    {"memory_budget_bytes", double(s.memoryBudgetBytes)}, {"available_ram_bytes", s.availableRamKnown ? ii::json::Item(double(s.availableRamBytes)) : ii::json::Item(nullptr)},
                    {"default_keep_alive_ms", s.defaultKeepAliveMs}, {"model_loads", double(s.modelLoads)}, {"model_evictions", double(s.modelEvictions)}};
            });
        } else if (method == std::string("chat")) {
            ChatRequest r;
            r.sessionId = string(p, std::string("session_id"));
            r.prompt = string(p, std::string("prompt"));
            r.keepAliveMs = parseKeepAlive(p.field("keep_alive"));
            const auto o = object(p, std::string("options"));
            r.options = generationOptionsFromJson(o);
            auto handle = service.chat(r, [weak = std::weak_ptr<Inbox>(c->inbox), id, limit = options.maxBufferedOutputBytes](const StreamEvent& e) {
                const auto inbox = weak.lock();
                if (!inbox) throw Error(ErrorCode::ConsumerFailure, std::string("IPC client disconnected"));
                ii::json::Object event{{"id", id}, {"request_id", e.requestId}};
                if (e.kind == StreamEventKind::Started) event.set("event", std::string("started"));
                else if (e.kind == StreamEventKind::Delta) {
                    event.set("event", std::string("delta"));
                    event.set("text", e.text);
                } else {
                    event.set("event", std::string("done"));
                    event.set("result", resultObject(e.result));
                }
                const auto size = line(event).size();
                std::lock_guard lock(inbox->mutex);
                if (inbox->closed || inbox->overflow || inbox->bytes + size > limit) {
                    inbox->overflow = true;
                    throw Error(ErrorCode::ConsumerFailure, std::string("IPC output buffer limit reached"));
                }
                inbox->bytes += size;
                inbox->events.push_back(std::move(event));
            });
            c->generations.insert_or_assign(handle.requestId, handle.cancellation);
            send(c, {{"id", id}, {"event", "accepted"},
                     {"request_id", handle.requestId}});
        } else if (method == std::string("cancel")) {
            const auto requestId = string(p, std::string("request_id"));
            const auto found = c->generations.find(requestId);
            if (found == c->generations.cend()) throw Error(ErrorCode::NotFound, std::string("Request not owned by this connection"));
            found->second.cancel();
            reply(c, id, ii::json::Object{{"cancel_requested", true}});
        } else if (rpcHandler) {
            const auto handle = rpcHandler->dispatch(method, p, auth,
                [weak = std::weak_ptr<Inbox>(c->inbox), id, limit = options.maxBufferedOutputBytes](const ii::json::Object& value) {
                    auto inbox = weak.lock();
                    if (!inbox) throw Error(ErrorCode::Cancelled, "IPC connection closed");
                    ii::json::Object event{{"id", id}, {"event", "rpc"}, {"data", value}};
                    const auto size = line(event).size(); std::lock_guard lock(inbox->mutex);
                    if (inbox->closed || inbox->overflow || size > limit - inbox->bytes) {
                        inbox->overflow = true; throw Error(ErrorCode::ConsumerFailure, "IPC output buffer limit reached");
                    }
                    inbox->bytes += size; inbox->events.push_back(std::move(event));
                });
            if (!handle.result.valid() || handle.requestId.empty() || handle.requestId.size() > 128) {
                handle.cancel(); throw Error(ErrorCode::ProtocolError, "Invalid RPC handler response");
            }
            c->generations.insert_or_assign(handle.requestId, handle.cancellation);
            send(c, {{"id", id}, {"event", "accepted"}, {"request_id", handle.requestId}});
            watch(c, id, handle.result, [](const ii::json::Item& result) { return result; }, handle.requestId);
        } else throw Error(ErrorCode::NotFound, std::string("Unknown method"));
    }
};

LocalIpcServer::LocalIpcServer(Service& service,IpcOptions options):d(std::make_unique<Impl>(service,options)){}
LocalIpcServer::~LocalIpcServer()=default;
bool LocalIpcServer::listen(const std::string& name){return d->listen(name);}
void LocalIpcServer::setRpcHandler(std::shared_ptr<RpcHandler> handler){
    if(d->server)throw Error(ErrorCode::ModelInUse,"Close IPC before replacing its RPC handler");
    d->rpcHandler=std::move(handler);
}
void LocalIpcServer::close(){d->close();}
std::string LocalIpcServer::serverName() const{return d->name;}
std::string LocalIpcServer::errorString() const{return d->listenError;}
} // namespace iiLocalLLM
