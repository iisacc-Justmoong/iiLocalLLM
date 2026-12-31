#pragma once
#include <string>
#include <vector>
#include <memory>

#include "Runtime.h"
#include "ModelInfo.h"
#include "ModelPull.h"
#define IILOCALLLM_HAS_HOST_MODEL_PINNING 1

namespace iiLocalLLM {

// Thread-safe asynchronous API. Futures must not be waited on inside stream callbacks.
// Callbacks run on the worker (or the submitting thread for queue rejection).
// Destroy the service from outside its callbacks; destruction cancels and joins the worker.
class IILOCALLLM_EXPORT Service {
public:
    explicit Service(ServiceOptions options = {}, MlxRuntimeOptions mlx = {});
    // Host-only native memory policy; does not expose device selection to clients.
    Service(ServiceOptions options, MlxRuntimeOptions mlx, LlamaMemoryOptions llama);
    ~Service();
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    std::future<void> registerRuntime(std::shared_ptr<Runtime> runtime);
    std::future<ModelRecord> installModel(std::string packageDirectory);
    ModelPullHandle pullModel(std::string reference, PullCallback progress = {});
    std::future<void> removeModel(std::string model);
    std::future<ModelListing> installedModels();
    std::future<ModelRecord> resolveModel(std::string model);
    std::future<ModelVerification> verifyModel(std::string model);
    std::future<ModelInfo> loadModel(ModelLoadRequest request);
    // Host-owned, idempotent residency: load and pin atomically on the worker.
    std::future<ModelInfo> pinModel(ModelLoadRequest request, CancellationToken cancellation = {});
    std::future<void> unpinModel(std::string model);
    std::future<bool> isModelPinned(std::string model);
    std::future<void> unloadModel(std::string model);
    std::future<std::vector<ModelInfo>> models();
    HardwareInfo hardware() const;
    std::future<std::string> createSession(std::string model, std::string systemPrompt = {});
    std::future<SessionSnapshot> session(std::string sessionId);
    std::future<void> resetSession(std::string sessionId);
    std::future<void> closeSession(std::string sessionId);
    std::future<ServiceStats> stats();
    GenerationHandle chat(ChatRequest request, StreamCallback onEvent = {});
    GenerationHandle complete(CompletionRequest request, StreamCallback onEvent = {});
    // Native tool template/grammar/parser lane. Never coerces tool results into user text.
    GenerationHandle converse(ConversationRequest request, StreamCallback onEvent = {});
    // Uses the same native template/tokenizer as converse, without allocating a KV context or generating.
    // Reports over-budget prompts too; request syntax and host input limits still apply.
    std::future<ContextBudget> measureConversation(ConversationRequest request, CancellationToken cancellation = {});
    // The model manifest must explicitly declare "embedding". No model is downloaded.
    std::future<std::vector<float>> embedText(std::string model, std::string text, CancellationToken cancellation = {});
private:
    class Impl;
    std::unique_ptr<Impl> d;
};

} // namespace iiLocalLLM
