#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include "Hardware.h"
#include "Memory.h"

namespace iiLocalLLM {

// Called serially on the service worker, including construction and destruction.
// Returning false from TextCallback requests early termination (e.g. a stop string).
using TextCallback = std::function<bool(const std::string&)>;
struct RuntimeResult {
    FinishReason finishReason = FinishReason::Stop;
    int generatedTokens = 0;
    int cachedTokens = 0;
};
struct IILOCALLLM_EXPORT RuntimePromptState { virtual ~RuntimePromptState() = default; };
struct RuntimeConversationPrompt {
    TokenList tokens;
    std::vector<std::string> stop;
    std::shared_ptr<const RuntimePromptState> state;
    std::int64_t inputTokens = 0; // Includes native media embeddings; zero uses text tokens.
    std::int64_t tokenCount() const noexcept { return inputTokens ? inputTokens : tokens.size(); }
};
struct RuntimeConversationReply {
    std::string text;
    std::string reasoning;
    ii::json::Array toolCalls;
};
class IILOCALLLM_EXPORT RuntimeContext {
public:
    virtual ~RuntimeContext() = default;
    virtual RuntimeResult generate(const TokenList& prompt, const GenerationOptions& options,
        const CancellationToken& cancellation, const TextCallback& onText) = 0;
    virtual RuntimeResult generateConversation(const RuntimeConversationPrompt&, const GenerationOptions&,
        const CancellationToken&, const TextCallback&) {
        throw Error(ErrorCode::RuntimeUnavailable, "Runtime does not support structured conversations");
    }
};
class IILOCALLLM_EXPORT RuntimeModel {
public:
    virtual ~RuntimeModel() = default;
    virtual TokenList tokenize(const std::vector<ChatMessage>& messages, const CancellationToken& cancellation) = 0;
    virtual std::unique_ptr<RuntimeContext> createContext(const CancellationToken& cancellation) = 0;
    virtual RuntimeConversationPrompt prepareConversation(const ConversationRequest&, const CancellationToken&) {
        throw Error(ErrorCode::RuntimeUnavailable, "Runtime does not support structured conversations");
    }
    virtual RuntimeConversationReply parseConversation(const RuntimeConversationPrompt&, const std::string&) {
        throw Error(ErrorCode::RuntimeUnavailable, "Runtime does not support structured conversations");
    }
};
// Optional interface alongside RuntimeModel, so older runtime implementations
// need not change their virtual table. Calls are serialized by Service.
class IILOCALLLM_EXPORT EmbeddingRuntimeModel {
public:
    virtual ~EmbeddingRuntimeModel() = default;
    virtual std::vector<float> embedText(const std::string&, const CancellationToken&) = 0;
};
class IILOCALLLM_EXPORT Runtime {
public:
    virtual ~Runtime() = default;
    virtual std::string id() const = 0;
    virtual bool supportsModel(const ModelSpec& spec) const = 0;
    virtual std::vector<RuntimeDevice> devices(const HardwareInfo& hardware) const = 0;
    virtual MemoryEstimate estimateMemory(const ModelSpec& spec, int contextSlots) const;
    virtual std::shared_ptr<RuntimeModel> load(const ModelSpec& spec, const RuntimeDevice& device,
        const CancellationToken& cancellation) = 0;
};

IILOCALLLM_EXPORT bool llamaRuntimeAvailable() noexcept;
// Host-owned limits. Model manifests and generation requests cannot override them.
struct LlamaRuntimeOptions {
    bool memoryMapWeights = true; // Allow upstream automatic mapping; false copies weights into owned memory.
    int maxGpuLayers = -1;        // -1 retains the upstream default; otherwise caps native layer offload.
    bool validateTensorData = false; // Ask the native loader to reject invalid tensor data.
};
// Host policy; changing the KV format is lossy and must be selected explicitly.
enum class LlamaKvCache { F16, Q8_0, Q4_0 };
struct LlamaMemoryOptions {
    LlamaRuntimeOptions runtime;
    LlamaKvCache kvCache = LlamaKvCache::F16;
};
IILOCALLLM_EXPORT std::shared_ptr<Runtime> createLlamaRuntime();
IILOCALLLM_EXPORT std::shared_ptr<Runtime> createLlamaRuntime(LlamaRuntimeOptions options);
IILOCALLLM_EXPORT std::shared_ptr<Runtime> createLlamaRuntime(LlamaRuntimeOptions options, LlamaKvCache kvCache);
struct MlxRuntimeOptions {
    std::string pythonExecutable = std::string("python3");
    std::string workerScript; // Explicit installed/source mlx_worker.py path; no working-directory lookup.
    int timeoutMs = 120000;
};
IILOCALLLM_EXPORT std::shared_ptr<Runtime> createMlxRuntime(MlxRuntimeOptions options);

} // namespace iiLocalLLM
