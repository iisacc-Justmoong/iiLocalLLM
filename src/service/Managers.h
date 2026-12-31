#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

#include "Runtime.h"
#include <map>

namespace iiLocalLLM::detail {

struct LoadedModel { ModelSpec spec; ExecutionSelection execution; std::shared_ptr<RuntimeModel> runtime; };
struct RuntimeModelInfo { ModelSpec spec; ExecutionSelection execution; };
class RuntimeManager {
public:
    RuntimeManager(int limit, HardwareInfo hardware) : limit_(limit), hardware_(std::move(hardware)) {}
    void addRuntime(std::shared_ptr<Runtime> runtime);
    MemoryEstimate estimateMemory(const ModelSpec& model, int contextSlots) const;
    RuntimeModelInfo load(ModelSpec model, const CancellationToken& token);
    LoadedModel& get(const std::string& id);
    void unload(const std::string& id);
    std::vector<RuntimeModelInfo> list() const;
private:
    int limit_;
    HardwareInfo hardware_;
    std::map<std::string, std::shared_ptr<Runtime>> runtimes_;
    std::map<std::string, LoadedModel> models_;
};
class SessionManager {
public:
    explicit SessionManager(int limit) : limit_(limit) {}
    std::string create(std::string modelId, std::string systemPrompt);
    SessionSnapshot& get(const std::string& id);
    void reset(const std::string& id);
    void close(const std::string& id);
    bool usesModel(const std::string& id) const;
    int size() const { return static_cast<int>(sessions_.size()); }
private:
    int limit_;
    std::map<std::string, SessionSnapshot> sessions_;
};
class ContextCacheManager {
public:
    ContextCacheManager(int count, int tokens) : maxCount_(count), maxTokens_(tokens) {}
    RuntimeContext& acquire(const std::string& sessionId, LoadedModel& model, const CancellationToken& token);
    void erase(const std::string& id);
    void eraseModel(const std::string& modelId);
    void describe(ServiceStats& stats) const;
private:
    struct Entry { std::string modelId; int reservedTokens; std::uint64_t access; std::unique_ptr<RuntimeContext> context; };
    int maxCount_, maxTokens_, reserved_ = 0;
    std::uint64_t clock_ = 0, evictions_ = 0;
    std::map<std::string, Entry> entries_;
};
struct PreparedChat { std::vector<ChatMessage> messages; TokenList tokens; int droppedMessages = 0; };
class PromptEngine {
public:
    static PreparedChat prepare(const SessionSnapshot& session, const ChatRequest& request,
                                LoadedModel& model, const CancellationToken& token, int inputLimit);
};
// Holds only a possible stop-string suffix, including matches split across chunks.
class StopFilter {
public:
    explicit StopFilter(std::vector<std::string> stops) : stops_(std::move(stops)) {}
    std::string push(const std::string& text);
    std::string finish();
    bool stopped() const { return stopped_; }
private:
    std::vector<std::string> stops_;
    std::string pending_;
    bool stopped_ = false;
};

} // namespace iiLocalLLM::detail
