#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>

#include "Export.h"

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>

namespace iiLocalLLM {

enum class ErrorCode { None, InvalidArgument, NotFound, AlreadyExists, ModelInUse,
    QueueFull, Cancelled, ContextOverflow, ResourceLimit, RuntimeUnavailable,
    RuntimeFailure, Timeout, ConsumerFailure, ShuttingDown, ProtocolError,
    InvalidManifest, IntegrityFailure, StorageFailure, Unauthorized };
enum class Role { System, User, Assistant };
enum class FinishReason { Stop, Length, Cancelled, Error };
enum class StreamEventKind { Started, Delta, Finished };

IILOCALLLM_EXPORT std::string enumName(ErrorCode code);
IILOCALLLM_EXPORT std::string enumName(Role role);
IILOCALLLM_EXPORT std::string enumName(FinishReason reason);

class IILOCALLLM_EXPORT Error : public std::runtime_error {
public:
    Error(ErrorCode code, const std::string& message);
    ErrorCode code() const noexcept { return code_; }
private:
    ErrorCode code_;
};

class IILOCALLLM_EXPORT CancellationToken {
public:
    CancellationToken();
    // A child observes parent cancellation; cancelling the child leaves the parent usable.
    static CancellationToken linkedTo(const CancellationToken& parent);
    void cancel() const noexcept;
    bool isCancelled() const noexcept;
    void throwIfCancelled() const;
private:
    std::shared_ptr<std::atomic_bool> flag_;
    std::shared_ptr<const CancellationToken> parent_;
};

struct ChatMessage {
    Role role = Role::User;
    std::string content;
    bool operator==(const ChatMessage&) const = default;
};
using TokenList = std::vector<std::int32_t>;
// Exact prepared prompt size and the currently loaded model's context capacity.
struct ContextBudget {
    std::int64_t inputTokens = 0;
    int contextTokens = 0;
};
struct ModelSpec {
    std::string id;
    std::string path;
    int contextTokens = 2048;
    ii::json::Object options;
    std::string format; // Resolved by model management; consumed by runtime adapters.
    std::string projectorPath; // Verified package-owned GGUF, never a client load option.
};
struct ModelLoadRequest {
    std::string model; // Canonical model://id; applications never supply a filesystem path.
    int contextTokens = 0; // 0 uses the service default, bounded by the manifest and cache budget.
    ii::json::Object options;
    std::int64_t keepAliveMs = -1; // -1 adopts the service/current model policy; 0 expires when idle.
};
struct GenerationOptions {
    int maxTokens = 256;
    double temperature = 0.7;
    double topP = 0.9;
    int topK = 40;
    std::uint32_t seed = 0;
    std::vector<std::string> stop;
    double minP = 0;
    double typicalP = 1; // llama.cpp only when different from 1.
    int minKeep = 1;
    double repetitionPenalty = 1;
    int repetitionContextSize = 64; // -1 applies to the full prompt and generated history.
    double presencePenalty = 0;
    double frequencyPenalty = 0;
    double xtcProbability = 0;
    double xtcThreshold = 0.1;
    ii::json::Object logitBias; // Decimal token IDs -> finite additive logit biases.
};
struct ChatRequest {
    std::string sessionId;
    std::string prompt;
    GenerationOptions options;
    std::int64_t keepAliveMs = -1;
};
// Stateless conversation input; the service owns the temporary session and its cleanup.
struct CompletionRequest {
    std::string model;
    std::vector<ChatMessage> messages;
    GenerationOptions options;
    std::int64_t keepAliveMs = -1;
};
// Structured text/media/tool conversation. Content arrays use native MCP blocks.
// The caller owns history; contextId optionally reuses a bounded, model-scoped KV cache.
struct ConversationRequest {
    std::string model;
    ii::json::Array messages;
    ii::json::Array tools;
    std::string toolChoice = std::string("auto"); // auto, required, none
    std::string contextId;
    GenerationOptions options;
    std::int64_t keepAliveMs = -1;
    bool parallelToolCalls = true;
    ii::json::Object responseSchema; // Native structured text grammar; empty leaves ordinary text/tool generation unchanged.
    std::optional<bool> enableThinking; // Per-request override; absent uses the loaded model's setting.
};
struct Usage {
    int promptTokens = 0;
    int generatedTokens = 0;
    int cachedTokens = 0;
    int droppedMessages = 0;
};
struct GenerationResult {
    std::string requestId;
    std::string sessionId;
    std::string text;
    FinishReason finishReason = FinishReason::Error;
    Usage usage;
    ErrorCode errorCode = ErrorCode::None;
    std::string errorMessage;
    ii::json::Array toolCalls; // OpenAI function-call objects; empty for text-only APIs.
    std::string reasoning;
};
struct StreamEvent {
    StreamEventKind kind = StreamEventKind::Started;
    std::string requestId;
    std::string sessionId;
    std::string text;
    GenerationResult result;
};
using StreamCallback = std::function<void(const StreamEvent&)>;
struct GenerationHandle {
    std::string requestId;
    CancellationToken cancellation;
    std::shared_future<GenerationResult> result;
    void cancel() const noexcept { cancellation.cancel(); }
};
struct SessionSnapshot {
    std::string id;
    std::string modelId;
    std::vector<ChatMessage> messages;
};
struct ServiceOptions {
    int maxQueuedRequests = 64;
    int maxModels = 4;
    int maxSessions = 128;
    int maxCachedContexts = 4;
    int maxCachedContextTokens = 16384;
    int maxInputCharacters = 1024 * 1024;
    std::string modelsDirectory = std::string("Models"); // Service deployment setting.
    int defaultContextTokens = 2048;
    std::uint64_t memoryBudgetBytes = 0; // 0 reserves max(2 GiB, 25% of physical RAM) for the system.
    std::uint64_t memoryReserveBytes = 256 * 1024 * 1024; // Minimum live free/reclaimable RAM at admission.
    std::int64_t keepAliveMs = -1; // Auto: 5 minutes, or 0 on machines with <= 8 GiB RAM.
    std::string registryFile; // Deployment-owned download catalog. Empty uses the bundled registry.
};
struct ServiceStats {
    int loadedModels = 0;
    int sessions = 0;
    int cachedContexts = 0;
    int reservedContextTokens = 0;
    std::uint64_t cacheEvictions = 0;
    std::uint64_t residentBytes = 0; // Estimated reservation, not measured RSS.
    std::uint64_t memoryBudgetBytes = 0;
    std::uint64_t availableRamBytes = 0;
    bool availableRamKnown = false;
    std::int64_t defaultKeepAliveMs = 0;
    std::uint64_t modelLoads = 0;
    std::uint64_t modelEvictions = 0;
};

} // namespace iiLocalLLM
