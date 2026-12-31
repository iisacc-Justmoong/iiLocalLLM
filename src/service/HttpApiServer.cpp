#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include <chrono>
#include <format>
#include <limits>
#include <memory>
#include <iiSDKCore/Core/Time/Utc.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif
#include <httplib.h>
#include "HttpApiServer.h"
#include "Parameters.h"
#include <cmath>
#include <condition_variable>
#include <deque>
#include <optional>
#include <map>

namespace iiLocalLLM {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
int statusFor(ErrorCode code)
{
    switch (code) {
    case ErrorCode::Unauthorized: return 401;
    case ErrorCode::InvalidArgument: case ErrorCode::InvalidManifest: case ErrorCode::ContextOverflow: return 400;
    case ErrorCode::NotFound: return 404;
    case ErrorCode::AlreadyExists: case ErrorCode::ModelInUse: return 409;
    case ErrorCode::QueueFull: case ErrorCode::ResourceLimit: return 429;
    case ErrorCode::Timeout: return 504;
    case ErrorCode::RuntimeUnavailable: case ErrorCode::ShuttingDown: return 503;
    case ErrorCode::Cancelled: return 499;
    default: return 500;
    }
}
ii::json::Object errorObject(ErrorCode code, const std::string& message)
{
    return {{"error", ii::json::Object{{"message", message}, {"type", statusFor(code) < 500 ? "invalid_request_error" : "server_error"},
        {"param", nullptr}, {"code", enumName(code)}}}};
}
// RPC handlers may opt into a larger response than the generic JSON
// document limit. Keep the declared stream budget in force for both the
// complete envelope and each individual UTF-8 string.
std::string json(const ii::json::Object& object, std::size_t limit = ii::json::Limits{}.output_bytes) {
    try { return ii::json::serialize(object, {.output_bytes=limit, .string_bytes=limit}); }
    catch (const std::invalid_argument&) { throw Error(ErrorCode::ResourceLimit, "HTTP response exceeds its JSON budget"); }
}
void respond(httplib::Response& response, const ii::json::Object& value, int status = 200, std::size_t limit = ii::json::Limits{}.output_bytes)
{
    response.status = status;
    auto data = json(value, limit);
    if (data.size() <= 65536) {
        response.set_content(data, "application/json; charset=utf-8");
        return;
    }
    // Send headers before a large body and avoid copying it into httplib's
    // combined header buffer. Response still owns its admission lease.
    auto body = std::make_shared<std::string>(std::move(data));
    response.set_content_provider(size_t(body->size()), "application/json; charset=utf-8",
        [body](size_t offset, size_t length, httplib::DataSink& sink) {
            if (offset > size_t(body->size())) return false;
            const auto count = std::min({length, size_t(body->size()) - offset, size_t(65536)});
            return count && sink.write(body->data() + offset, count);
        });
}
void fail(httplib::Response& response, const Error& error)
{
    if (error.code() == ErrorCode::Unauthorized) response.set_header("WWW-Authenticate", "Bearer realm=\"iiLocalLLM\"");
    respond(response, errorObject(error.code(), std::string(error.what())), statusFor(error.code()));
}
void require(bool condition, const std::string& message)
{ if (!condition) throw Error(ErrorCode::InvalidArgument, message); }
void fields(const ii::json::Object& object, const std::set<std::string>& allowed)
{
    for (auto it = object.begin(); it != object.end(); ++it)
        require(allowed.contains(it->first), std::string("Unsupported field: ") + it->first);
}
double number(const ii::json::Object& object, const std::string& name, double fallback, double minimum, double maximum, bool integer = false)
{
    const auto value = object.field(name);
    if (value.missing()) return fallback;
    const double result = value.number(std::numeric_limits<double>::quiet_NaN());
    require(value.is_number() && std::isfinite(result) && result >= minimum && result <= maximum
        && (!integer || std::floor(result) == result), std::string("Invalid numeric field: ") + name);
    return result;
}
bool boolean(const ii::json::Object& object, const std::string& name, bool fallback = false)
{
    const auto value = object.field(name);
    require(value.missing() || value.is_boolean(), name + std::string(" must be a boolean"));
    return value.missing() ? fallback : value.flag();
}
struct ParsedCompletion { CompletionRequest request; std::optional<ConversationRequest> conversation; bool stream = false; bool includeUsage = false; };
ParsedCompletion parse(const std::string& body)
{
    
    const auto document = ii::json::read_document(std::string(body)).value_or(ii::json::Item{});
    require(document.is_object(), std::string("Expected a JSON object"));
    const auto object = document.object();
    fields(object, {"model", "messages", "stream", "stream_options", "max_tokens", "max_completion_tokens", "temperature", "top_p", "top_k", "seed", "stop", "n", "keep_alive", "min_p", "typical_p", "min_keep", "repetition_penalty", "repetition_context_size", "presence_penalty", "frequency_penalty", "xtc_probability", "xtc_threshold", "logit_bias", "tools", "tool_choice", "parallel_tool_calls"});
    ParsedCompletion parsed;
    require(object.field("model").is_text(), std::string("model must be a model:// URI"));
    parsed.request.model = object.field("model").text();
    require(!ii::core::trim_ascii(parsed.request.model).empty(), std::string("model must be a model:// URI or registered alias"));
    parsed.request.keepAliveMs = parseKeepAlive(object.field("keep_alive"));
    require(object.field("messages").is_array(), std::string("messages must be an array"));
    const auto messages = object.field("messages").array();
    require(!messages.empty() && messages.size() <= 4096, std::string("messages must contain 1 to 4096 text messages"));
    require(!object.contains("tools") || object["tools"].is_array(), "tools must be an array");
    const auto toolChoice = object.field("tool_choice").text("auto");
    require(!object.contains("tool_choice") || (object["tool_choice"].is_text()
        && (toolChoice == "auto" || toolChoice == "none" || toolChoice == "required")), "tool_choice supports auto, none, or required");
    const auto parallel = boolean(object, "parallel_tool_calls", true);
    bool structured = !object["tools"].array().empty() || toolChoice == "required";
    for (const auto& value : messages) {
        const auto m = value.object();
        structured |= m["role"] == "tool" || m.contains("tool_calls") || m.contains("tool_call_id") || m.contains("reasoning_content") || m["content"].is_array();
    }
    for (const auto& value : messages) {
        require(value.is_object(), std::string("Each message must be an object"));
        const auto message = value.object();
        if (structured) {
            fields(message, {"role", "content", "tool_calls", "tool_call_id", "reasoning_content", "name"});
            continue; // Structured protocol validation belongs to Service::converse.
        }
        fields(message, {"role", "content"});
        require(message.field("role").is_text() && message.field("content").is_text(), std::string("Only string role/content messages are supported"));
        const auto role = message.field("role").text();
        require(role == "system" || role == "user" || role == "assistant", std::string("Unsupported message role"));
        parsed.request.messages.push_back({role == "system" ? Role::System : role == "user" ? Role::User : Role::Assistant, message.field("content").text()});
    }
    parsed.stream = boolean(object, "stream");
    if (object.contains("stream_options")) {
        require(parsed.stream && object.field("stream_options").is_object(), std::string("stream_options requires stream=true and an object"));
        const auto options = object.field("stream_options").object();
        fields(options, {"include_usage"});
        parsed.includeUsage = boolean(options, "include_usage");
    }
    require(!object.contains("max_tokens") || !object.contains("max_completion_tokens"), std::string("Specify one token limit field"));
    ii::json::Object generation;
    for (const auto& field : ParameterCatalog::builtin().group("iiLocalLLM.GenerationOptions").parameters)
        if (object.contains(field.name)) generation.set(field.name, object.field(field.name));
    if (object.contains("max_completion_tokens")) generation.set("max_tokens", object.field("max_completion_tokens"));
    if (generation.field("stop").is_text()) generation.set("stop", ii::json::Array{generation.field("stop")});
    parsed.request.options = generationOptionsFromJson(generation);
    require(parsed.request.options.temperature <= 2, std::string("HTTP temperature must be in [0, 2]"));
    (void)number(object, "n", 1, 1, 1, true);
    if (structured) {
        ConversationRequest conversation;
        conversation.model = parsed.request.model; conversation.messages = messages; conversation.tools = object["tools"].array();
        conversation.toolChoice = toolChoice; conversation.parallelToolCalls = parallel;
        conversation.options = parsed.request.options; conversation.keepAliveMs = parsed.request.keepAliveMs;
        parsed.conversation = std::move(conversation);
    }
    return parsed;
}
std::string completionReason(const GenerationResult& result) {
    return result.toolCalls.empty() ? enumName(result.finishReason) : std::string("tool_calls");
}
ii::json::Object usage(const Usage& value)
{
    return {{"prompt_tokens", value.promptTokens}, {"completion_tokens", value.generatedTokens},
        {"total_tokens", value.promptTokens + value.generatedTokens},
        {"prompt_tokens_details", ii::json::Object{{"cached_tokens", value.cachedTokens}}}};
}
ii::json::Object envelope(const std::string& id, const std::string& model, std::int64_t created, bool streaming)
{ return {{"id", id}, {"object", streaming ? "chat.completion.chunk" : "chat.completion"}, {"created", created}, {"model", model}}; }
std::string frame(const ii::json::Object& object, std::size_t limit = ii::json::Limits{}.output_bytes) { return "data: " + json(object, limit) + std::string("\n\n"); }
ii::json::Object chunk(const std::string& id, const std::string& model, std::int64_t created, ii::json::Object delta, ii::json::Item reason = nullptr)
{
    auto value = envelope(id, model, created, true);
    value.set("choices", ii::json::Array{ii::json::Object{{"index", 0}, {"delta", delta}, {"finish_reason", reason}}});
    return value;
}
struct StreamState {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::string> frames;
    std::ptrdiff_t buffered = 0, output = 0;
    bool started = false, finished = false, overflow = false, abandoned = false;
    GenerationResult result;
    GenerationHandle generation; // Assigned/read only by the HTTP handler, never by the service callback.
};
struct RpcStreamState {
    std::mutex mutex;
    std::deque<std::string> frames;
    std::ptrdiff_t buffered = 0;
    bool overflow = false, abandoned = false;
    RpcHandle operation; // Only the HTTP handler/provider accesses this field.
};
}
class HttpApiServer::Impl {
public:
    Impl(Service& service, HttpOptions options) : service(service), options(options)
    {
        require(options.workerThreads >= 1 && options.workerThreads <= 64 && options.maxQueuedConnections >= 1
            && options.maxControlRequests >= 1 && options.maxControlRequests <= 16
            && options.maxRequestBytes > 0 && options.maxBufferedOutputBytes > 0
            && options.readTimeoutMs > 0 && options.writeTimeoutMs > 0 && options.requestTimeoutMs > 0,
            std::string("Invalid HTTP limits"));
        // Admitted work and controls have separate response-lifetime limits.
        // Four more workers can parse/reject excess work and serve /health.
        // Start the reserved capacity eagerly. The upstream growing pool only
        // spawns when idle_count is zero; simultaneous enqueues can observe an
        // idle worker before it takes a blocking job and strand its control.
        server.new_task_queue = [options] { return new httplib::ThreadPool(options.workerThreads+options.maxControlRequests+4,
            options.workerThreads+options.maxControlRequests+4, options.maxQueuedConnections); };
        // Never allow a second listener to share a local service endpoint.
        // The upstream default opts into port sharing on some Unix hosts.
        server.set_socket_options([](auto socket) {
#ifdef _WIN32
            const int enabled = 1;
            ::setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                         reinterpret_cast<const char*>(&enabled), sizeof(enabled));
#else
            const int enabled = 1;
            ::setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
#endif
        });
        server.set_payload_max_length(options.maxRequestBytes);
        server.set_read_timeout(std::chrono::milliseconds(options.readTimeoutMs));
        server.set_write_timeout(std::chrono::milliseconds(options.writeTimeoutMs));
        server.set_keep_alive_max_count(1);
        server.set_default_headers({{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}});
        server.set_pre_routing_handler([this](const httplib::Request& request, httplib::Response& response) {
            const auto port = std::to_string(request.local_port);
            const auto host = request.get_header_value("Host");
            const bool localHost = host == "127.0.0.1:" + port || host == "localhost:" + port;
            const auto origin = request.get_header_value("Origin");
            if (!localHost || (request.has_header("Origin") && origin != "http://127.0.0.1:" + port && origin != "http://localhost:" + port)) {
                respond(response, errorObject(ErrorCode::InvalidArgument, std::string("Only direct localhost clients or same-origin requests are accepted")), 403);
                return httplib::Server::HandlerResponse::Handled;
            }
            if (stopping.load()) {
                fail(response, Error(ErrorCode::ShuttingDown, std::string("HTTP server is stopping")));
                return httplib::Server::HandlerResponse::Handled;
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });
        server.set_error_handler([](const httplib::Request&, httplib::Response& response) {
            if (!response.body.empty()) return;
            const auto code = response.status == 413 ? ErrorCode::ResourceLimit : response.status == 404 ? ErrorCode::NotFound : ErrorCode::InvalidArgument;
            respond(response, errorObject(code, std::format("HTTP request rejected ({})",response.status)), response.status);
        });
        server.Get("/health", [](const auto&, auto& response) { respond(response, {{"status", "ok"}}); });
        server.Get("/v1/models", [this](const auto& request, auto& response) {
            guarded(response, [&] {
                admit(response,false);
                auto future = this->service.models();
                await(future, request, Clock::now() + std::chrono::milliseconds(this->options.requestTimeoutMs));
                ii::json::Array models;
                for (const auto& model : future.get())
                    models.push_back(ii::json::Object{{"id", model.model.uri}, {"object", "model"}, {"created", 0}, {"owned_by", "local"}});
                respond(response, {{"object", "list"}, {"data", models}});
            });
        });
        server.Post("/v1/chat/completions", [this](const auto& request, auto& response) {
            guarded(response, [&] { complete(request, response); });
        });
        server.Post("/v1/rpc", [this](const auto& request, auto& response) {
            guarded(response, [&] { rpc(request, response); });
        });
    }
    Service& service;
    HttpOptions options;
    httplib::Server server;
    std::thread thread;
    std::atomic_bool stopping = true;
    std::uint16_t boundPort = 0;
    std::string lastError;
    std::mutex activeMutex;
    std::vector<CancellationToken> active;
    std::map<std::string,CancellationToken> activeRpc;
    std::shared_ptr<RpcHandler> rpcHandler;
    std::shared_ptr<std::atomic_int> workResponses=std::make_shared<std::atomic_int>(0);
    std::shared_ptr<std::atomic_int> controlResponses=std::make_shared<std::atomic_int>(0);

    void admit(httplib::Response& response,bool control) {
        struct Lease {
            std::shared_ptr<std::atomic_int> count;bool charged=false;
            ~Lease(){if(charged)--*count;}
        };
        auto lease=std::make_shared<Lease>();lease->count=control?controlResponses:workResponses;
        const auto limit=control?options.maxControlRequests:options.workerThreads;
        auto count=lease->count->load();
        do {if(count>=limit)throw Error(ErrorCode::QueueFull,control?"HTTP control capacity reached":"HTTP work capacity reached");}
        while(!lease->count->compare_exchange_weak(count,count+1));
        lease->charged=true;
        // cpp-httplib destroys Response after writing JSON or finishing SSE,
        // including failed writes. Copies share this lease and cannot double-release.
        response.user_data.set("iisacc/admission",std::move(lease));
    }

    template<class F> void guarded(httplib::Response& response, F function)
    {
        try { function(); }
        catch (const Error& error) { fail(response, error); }
        catch (const std::exception& error) { fail(response, Error(ErrorCode::RuntimeFailure, std::string(error.what()))); }
        catch (...) { fail(response, Error(ErrorCode::RuntimeFailure, std::string("Unhandled HTTP failure"))); }
    }
    void check(const std::function<bool()>& disconnected, Clock::time_point deadline)
    {
        if (stopping.load()) throw Error(ErrorCode::ShuttingDown, std::string("HTTP server is stopping"));
        if (disconnected()) throw Error(ErrorCode::Cancelled, std::string("HTTP client disconnected"));
        if (Clock::now() >= deadline) throw Error(ErrorCode::Timeout, std::string("HTTP request deadline exceeded"));
    }
    template<class Future> void await(Future& future, const httplib::Request& request, Clock::time_point deadline)
    {
        while (future.wait_for(50ms) != std::future_status::ready) check(request.is_connection_closed, deadline);
        check(request.is_connection_closed, deadline);
    }
    void rpc(const httplib::Request& request, httplib::Response& response)
    {
        if (!rpcHandler) throw Error(ErrorCode::NotFound, "RPC API is not configured");
        const auto type = ii::core::trim_ascii(ii::core::split_fields(request.get_header_value("Content-Type"),';').front());
        if (ii::core::ascii_lower(type).compare("application/json") != 0) {
            respond(response, errorObject(ErrorCode::InvalidArgument, "Content-Type must be application/json"), 415); return;
        }
        
        const auto document = ii::json::read_document(std::string(request.body)).value_or(ii::json::Item{});
        require(document.is_object(), "Expected a JSON object");
        const auto body = document.object(); fields(body, {"id", "method", "params", "stream"});
        require(body["id"].is_text() && !ii::core::trim_ascii(body["id"].text()).empty() && body["id"].text().size() <= 128, "Invalid RPC id");
        require(body["method"].is_text() && !ii::core::trim_ascii(body["method"].text()).empty() && body["method"].text().size() <= 128, "Invalid RPC method");
        require(!body.contains("params") || body["params"].is_object(), "RPC params must be an object");
        const auto auth = request.get_header_value("Authorization");
        if (request.get_header_value_count("Authorization") != 1 || !auth.starts_with("Bearer ") || auth.size() > 263)
            throw Error(ErrorCode::Unauthorized, "Expected one Bearer credential");
        const bool streaming = boolean(body, "stream"); const auto id = body["id"].text();
        admit(response,rpcHandler->isControlMethod(body["method"].text()));
        const auto deadline = Clock::now() + std::chrono::milliseconds(options.requestTimeoutMs);
        check(request.is_connection_closed, deadline);
        auto state = std::make_shared<RpcStreamState>(); const auto limit = options.maxBufferedOutputBytes;
        RpcEventCallback callback;
        if (streaming) callback = [state, id, limit](const ii::json::Object& event) {
            auto data = frame({{"id", id}, {"event", "rpc"}, {"data", event}}, limit);
            std::lock_guard lock(state->mutex);
            if (state->abandoned) throw Error(ErrorCode::Cancelled, "RPC connection closed");
            if (state->overflow || data.size() > limit - state->buffered) {
                state->overflow = true; throw Error(ErrorCode::ResourceLimit, "HTTP RPC output limit exceeded");
            }
            state->buffered += data.size(); state->frames.push_back(std::move(data));
        };
        state->operation = rpcHandler->dispatch(body["method"].text(), body["params"].object(), std::string(auth.substr(7)), std::move(callback));
        auto guard = std::shared_ptr<void>(nullptr, [this, state](void*) {
            // Successful RPC completion may have transferred background work
            // to its session. Only unfinished/abandoned calls are cancelled.
            if(!state->operation.result.valid()||state->operation.result.wait_for(0ms)!=std::future_status::ready)
                state->operation.cancel();
            { std::lock_guard lock(state->mutex); state->abandoned = true; state->frames.clear(); state->buffered = 0; }
            std::lock_guard lock(activeMutex);activeRpc.erase(state->operation.requestId);
        });
        require(state->operation.result.valid() && !state->operation.requestId.empty() && state->operation.requestId.size() <= 128, "Invalid RPC handler response");
        { std::lock_guard lock(activeMutex);activeRpc.emplace(state->operation.requestId,state->operation.cancellation); }
        const ii::json::Object envelope{{"id", id}, {"request_id", state->operation.requestId}};
        auto finish = [envelope, limit](const std::shared_future<ii::json::Item>& future) {
            auto result = envelope; result["result"] = future.get();
            if (json(result, limit).size() > limit) throw Error(ErrorCode::ResourceLimit, "HTTP RPC result limit exceeded");
            return result;
        };
        if (!streaming) {
            try { await(state->operation.result, request, deadline); respond(response, finish(state->operation.result), 200, limit); }
            catch (const Error& error) { auto result = errorObject(error.code(), std::string(error.what()));
                for (auto it = envelope.begin(); it != envelope.end(); ++it) result[it->first] = it->second;
                respond(response, result, statusFor(error.code())); }
            return;
        }
        auto accepted = envelope; accepted["event"] = "accepted";
        { std::lock_guard lock(state->mutex); auto data = frame(accepted);
            state->buffered += data.size(); state->frames.push_front(std::move(data));
            state->overflow |= state->buffered > limit; }
        response.set_header("X-Accel-Buffering", "no");
        response.set_chunked_content_provider("text/event-stream; charset=utf-8",
            [this, state, guard, finish, envelope, limit, deadline, disconnected = request.is_connection_closed](size_t, httplib::DataSink& sink) {
                auto failed = [&](ErrorCode code, const std::string& message) {
                    state->operation.cancel();
                    // A hook/backend can cancel an operation while its client
                    // remains connected. Finish that error as a valid SSE stream.
                    if (disconnected() || stopping.load()) return false;
                    auto result = envelope; result["event"] = "done"; result["error"] = errorObject(code, message)["error"];
                    const auto data = frame(result) + std::string("data: [DONE]\n\n");
                    if (!sink.write(data.data(), size_t(data.size()))) return false; sink.done(); return true;
                };
                try {
                    check(disconnected, deadline);
                    // Read readiness before draining: the future fences callbacks.
                    const bool ready = state->operation.result.wait_for(10ms) == std::future_status::ready;
                    std::deque<std::string> pending;
                    { std::lock_guard lock(state->mutex);
                        if (state->overflow) throw Error(ErrorCode::ResourceLimit, "HTTP RPC output limit exceeded");
                        pending.swap(state->frames); state->buffered = 0; }
                    for (const auto& data : pending) if (!sink.write(data.data(), size_t(data.size()))) return false;
                    if (ready) {
                        auto result = finish(state->operation.result); result["event"] = "done";
                        const auto data = frame(result, limit) + std::string("data: [DONE]\n\n");
                        if (!sink.write(data.data(), size_t(data.size()))) return false; sink.done();
                    }
                    return true;
                } catch (const Error& error) { return failed(error.code(), std::string(error.what())); }
                catch (const std::exception&) { return failed(ErrorCode::RuntimeFailure, "RPC handler failed"); }
                catch (...) { return failed(ErrorCode::RuntimeFailure, "Unknown RPC handler failure"); }
            }, [guard](bool) {});
    }
    void complete(const httplib::Request& request, httplib::Response& response)
    {
        const auto type = ii::core::trim_ascii(ii::core::split_fields(request.get_header_value("Content-Type"),';').front());
        if (ii::core::ascii_lower(type).compare("application/json") != 0) {
            respond(response, errorObject(ErrorCode::InvalidArgument, std::string("Content-Type must be application/json")), 415);
            return;
        }
        const auto parsed = parse(request.body);
        admit(response,false);
        const auto deadline = Clock::now() + std::chrono::milliseconds(options.requestTimeoutMs);
        const auto created = (ii::core::unix_millis(std::chrono::system_clock::now())/1000);
        auto state = std::make_shared<StreamState>();
        const auto limit = options.maxBufferedOutputBytes;
        const auto onEvent = [state, parsed, created, limit](const StreamEvent& event) {
            std::lock_guard lock(state->mutex);
            if (state->abandoned) return;
            const auto id = std::string("chatcmpl-") + event.requestId;
            const auto makeChunk = [&](ii::json::Object delta, ii::json::Item reason = nullptr) {
                auto value = chunk(id, parsed.request.model, created, std::move(delta), std::move(reason));
                if (parsed.includeUsage) value.set("usage", nullptr);
                return frame(value);
            };
            std::string bytes;
            if (event.kind == StreamEventKind::Started) {
                state->started = true;
                if (parsed.stream) bytes = makeChunk({{"role", "assistant"}, {"content", ""}});
            } else if (event.kind == StreamEventKind::Delta) {
                state->output += event.text.size();
                if (parsed.stream) bytes = makeChunk({{"content", event.text}});
            } else {
                state->finished = true;
                state->result = event.result;
                if (!event.result.toolCalls.empty()) state->output += ii::json::serialize(event.result.toolCalls).size();
                state->output += event.result.reasoning.size();
                if (parsed.stream) {
                    if (event.result.errorCode == ErrorCode::None) {
                        if (!event.result.reasoning.empty()) bytes += makeChunk({{"reasoning_content", event.result.reasoning}});
                        if (!event.result.toolCalls.empty()) {
                            ii::json::Array calls;
                            for (std::ptrdiff_t i = 0; i < event.result.toolCalls.size(); ++i) {
                                auto call = event.result.toolCalls[i].object(); call["index"] = i; calls.push_back(call);
                            }
                            bytes += makeChunk({{"tool_calls", calls}});
                        }
                        bytes += makeChunk({}, completionReason(event.result));
                        if (parsed.includeUsage) {
                            auto value = envelope(id, parsed.request.model, created, true);
                            value.set("choices", ii::json::Array{}); value.set("usage", usage(event.result.usage));
                            bytes += frame(value);
                        }
                    } else bytes = frame(errorObject(event.result.errorCode, event.result.errorMessage));
                    bytes += std::string("data: [DONE]\n\n");
                }
            }
            if (state->output > limit || state->buffered + bytes.size() > limit) {
                state->overflow = true;
                state->changed.notify_all();
                if (event.kind != StreamEventKind::Finished) throw Error(ErrorCode::ResourceLimit, std::string("HTTP output limit exceeded"));
                return;
            }
            if (!bytes.empty()) { state->buffered += bytes.size(); state->frames.push_back(std::move(bytes)); }
            state->changed.notify_all();
        };
        state->generation = parsed.conversation ? service.converse(*parsed.conversation, onEvent) : service.complete(parsed.request, onEvent);
        {
            std::lock_guard lock(activeMutex);
            active.push_back(state->generation.cancellation);
        }
        // The guard cancels abandoned responses, including exceptions before a content provider is installed.
        auto guard = std::shared_ptr<void>(nullptr, [this, state](void*) {
            state->generation.cancel();
            { std::lock_guard lock(state->mutex); state->abandoned = true; }
            // Remove expired work without comparing CancellationToken internals.
            std::lock_guard lock(activeMutex);
            std::erase_if(active, [](const auto& token) { return token.isCancelled(); });
        });
        {
            std::unique_lock lock(state->mutex);
            while (!(parsed.stream && state->started) && !state->finished && !state->overflow) {
                state->changed.wait_for(lock, 50ms);
                check(request.is_connection_closed, deadline);
            }
            if (state->overflow) throw Error(ErrorCode::ResourceLimit, std::string("HTTP output limit exceeded"));
            if (state->finished && (!parsed.stream || !state->started)) {
                if (state->result.errorCode != ErrorCode::None) throw Error(state->result.errorCode, state->result.errorMessage);
                auto value = envelope(std::string("chatcmpl-") + state->result.requestId, parsed.request.model, created, false);
                ii::json::Object message{{"role", "assistant"}, {"content", state->result.text}};
                if (!state->result.toolCalls.empty()) {
                    message["tool_calls"] = state->result.toolCalls;
                    if (state->result.text.empty()) message["content"] = nullptr;
                }
                if (!state->result.reasoning.empty()) message["reasoning_content"] = state->result.reasoning;
                value.set("choices", ii::json::Array{ii::json::Object{{"index", 0}, {"message", message},
                    {"finish_reason", completionReason(state->result)}}});
                value.set("usage", usage(state->result.usage));
                respond(response, value);
                return;
            }
        }
        response.set_header("X-Accel-Buffering", "no");
        response.set_chunked_content_provider("text/event-stream; charset=utf-8",
            [this, state, guard, disconnected = request.is_connection_closed, deadline](size_t, httplib::DataSink& sink) {
                try {
                    std::unique_lock lock(state->mutex);
                    while (state->frames.empty() && !state->finished && !state->overflow) {
                        state->changed.wait_for(lock, 50ms);
                        check(disconnected, deadline);
                    }
                    check(disconnected, deadline);
                    if (state->overflow) throw Error(ErrorCode::ResourceLimit, std::string("HTTP output limit exceeded"));
                    std::deque<std::string> frames;
                    frames.swap(state->frames); state->buffered = 0;
                    const bool finished = state->finished;
                    lock.unlock();
                    for (const auto& bytes : frames) if (!sink.write(bytes.data(), size_t(bytes.size()))) { state->generation.cancel(); return false; }
                    if (finished) sink.done();
                    return true;
                } catch (const Error& error) {
                    state->generation.cancel();
                    if (error.code() == ErrorCode::Cancelled || error.code() == ErrorCode::ShuttingDown) return false;
                    const auto bytes = frame(errorObject(error.code(), std::string(error.what()))) + std::string("data: [DONE]\n\n");
                    if (!sink.write(bytes.data(), size_t(bytes.size()))) return false;
                    sink.done(); return true;
                } catch (...) {
                    // A failed chunk cannot be replayed or attributed to another request.
                    state->generation.cancel();
                    return false;
                }
            }, [guard](bool) {});
    }
    bool listen(std::uint16_t requested)
    {
        if (thread.joinable()) { lastError = std::string("HTTP server is already listening"); return false; }
        lastError.clear();
        const int bound = requested ? (server.bind_to_port("127.0.0.1", requested) ? int(requested) : -1) : server.bind_to_any_port("127.0.0.1");
        if (bound < 0) { lastError = std::string("Cannot bind localhost HTTP port"); return false; }
        boundPort = std::uint16_t(bound);
        stopping = false;
        // wait_until_ready also observes decommission(). A startup exception
        // must wake the caller even when no connection was ever accepted.
        try {
            thread = std::thread([this] {
                try { server.listen_after_bind(); }
                catch (...) {
                    stopping = true;
                    server.decommission();
                }
            });
        } catch (...) {
            close();
            lastError = std::string("Cannot start HTTP listener thread");
            return false;
        }
        server.wait_until_ready();
        if (!server.is_running()) { close(); lastError = std::string("HTTP listener failed to start"); return false; }
        return true;
    }
    void close()
    {
        stopping = true;
        server.stop();
        { std::lock_guard lock(activeMutex); for (const auto& token : active) token.cancel();
            for(const auto& [_,token]:activeRpc)token.cancel(); }
        if (thread.joinable()) thread.join();
        boundPort = 0;
    }
};
HttpApiServer::HttpApiServer(Service& service, HttpOptions options) : d(std::make_unique<Impl>(service, options)) {}
HttpApiServer::~HttpApiServer() { d->close(); }
bool HttpApiServer::listen(std::uint16_t port) { return d->listen(port); }
void HttpApiServer::setRpcHandler(std::shared_ptr<RpcHandler> handler) {
    if (d->thread.joinable()) throw Error(ErrorCode::ModelInUse, "Close HTTP before replacing its RPC handler");
    d->rpcHandler = std::move(handler);
}
void HttpApiServer::close() { d->close(); }
std::uint16_t HttpApiServer::port() const { return d->boundPort; }
std::string HttpApiServer::errorString() const { return d->lastError; }
} // namespace iiLocalLLM
