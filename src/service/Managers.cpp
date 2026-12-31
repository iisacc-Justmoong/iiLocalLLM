#include <iiSDKCore/Core/Text/Encoding.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <map>
#include <filesystem>
#include <memory>
#include "RequestId.h"
#include "Managers.h"
#include "Parameters.h"
#include <algorithm>
#include <cmath>

namespace iiLocalLLM::detail {
namespace {
void require(bool condition, ErrorCode code, const char* message)
{ if (!condition) throw Error(code, std::string(message)); }
}
void RuntimeManager::addRuntime(std::shared_ptr<Runtime> runtime)
{
    require(runtime && !ii::core::trim_ascii(runtime->id()).empty(), ErrorCode::InvalidArgument, "Runtime id is required");
    const auto id = runtime->id();
    require(!runtimes_.contains(id), ErrorCode::AlreadyExists, "Runtime already registered");
    runtimes_.emplace(id, std::move(runtime));
}
MemoryEstimate RuntimeManager::estimateMemory(const ModelSpec& model, int contextSlots) const
{
    MemoryEstimate result;
    bool found = false;
    for (const auto& [id, runtime] : runtimes_) {
        if (!runtime->supportsModel(model)) continue;
        const auto estimate = runtime->estimateMemory(model, contextSlots);
        if (!found || estimate.totalBytes() > result.totalBytes()) result = estimate;
        found = true;
    }
    require(found, ErrorCode::RuntimeUnavailable, "No installed runtime supports this model format");
    require(result.totalBytes() > 0, ErrorCode::RuntimeFailure, "Runtime returned an empty memory estimate");
    return result;
}
RuntimeModelInfo RuntimeManager::load(ModelSpec model, const CancellationToken& token)
{
    require(!ii::core::trim_ascii(model.id).empty() && !ii::core::trim_ascii(model.path).empty() && model.contextTokens > 1,
            ErrorCode::InvalidArgument, "Model id, path and contextTokens > 1 are required");
    require(!models_.contains(model.id), ErrorCode::AlreadyExists, "Model already loaded");
    require(models_.size() < static_cast<size_t>(limit_), ErrorCode::ResourceLimit, "Loaded model limit reached");
    for (const auto& key : {"runtime", "backend", "device", "device_id", "gpu_layers", "n_gpu_layers"})
        require(!model.options.contains(std::string(key)), ErrorCode::InvalidArgument,
                "Execution backend and device are selected by the service; remove model options overrides");
    std::map<std::string, std::vector<RuntimeDevice>> candidates;
    std::vector<RuntimeDevice> allDevices;
    for (const auto& [id, runtime] : runtimes_) {
        token.throwIfCancelled();
        if (!runtime->supportsModel(model)) continue;
        auto devices = runtime->devices(hardware_);
        allDevices.insert(allDevices.end(),devices.begin(),devices.end());
        candidates.emplace(id, std::move(devices));
    }
    if (candidates.empty() && !std::filesystem::exists(iiFileProvider::fsio::path(model.path)))
        throw Error(ErrorCode::NotFound, std::string("Local model path not found"));
    require(!candidates.empty(), ErrorCode::RuntimeUnavailable, "No installed runtime supports this local model format");
    const auto ordered = orderExecutionDevices(hardware_, allDevices);
    require(!ordered.empty(), ErrorCode::RuntimeUnavailable, "No policy-compatible execution device is available for this model");
    std::vector<std::string> failures;
    for (const auto& device : ordered) {
        for (const auto& [id, devices] : candidates) {
            if (!std::ranges::contains(devices,device)) continue;
            token.throwIfCancelled();
            try {
                auto loaded = runtimes_.at(id)->load(model, device, token);
                token.throwIfCancelled();
                require(bool(loaded), ErrorCode::RuntimeFailure, "Runtime returned a null model");
                std::string reason;
                switch (device.backend) {
                case ComputeBackend::Metal: reason = std::string("Apple Silicon with usable Metal"); break;
                case ComputeBackend::Cuda: reason = std::string("NVIDIA GPU with usable CUDA"); break;
                case ComputeBackend::Vulkan: reason = std::string("AMD/Intel GPU with usable Vulkan"); break;
                case ComputeBackend::Cpu: reason = failures.empty()
                    ? std::string("No policy-compatible GPU acceleration supported by this model runtime")
                    : std::string("GPU model initialization failed; using CPU"); break;
                }
                ExecutionSelection selection{id, device, reason, failures};
                models_.emplace(model.id, LoadedModel{model, selection, std::move(loaded)});
                return {model, selection};
            } catch (const Error& error) {
                token.throwIfCancelled();
                if (device.backend == ComputeBackend::Cpu
                    || (error.code() != ErrorCode::RuntimeUnavailable && error.code() != ErrorCode::RuntimeFailure
                        && error.code() != ErrorCode::ResourceLimit)) throw;
                failures.push_back(id + char('/') + enumName(device.backend) + std::string(": ") + std::string(error.what()));
            }
        }
    }
    throw Error(ErrorCode::RuntimeUnavailable, std::string("No execution device could load the model: ") + ii::core::join_fields(failures, std::string("; ")));
}
LoadedModel& RuntimeManager::get(const std::string& id)
{
    const auto found = models_.find(id);
    require(found != models_.end(), ErrorCode::NotFound, "Model not found");
    return found->second;
}
void RuntimeManager::unload(const std::string& id) { get(id); models_.erase(id); }
std::vector<RuntimeModelInfo> RuntimeManager::list() const
{
    std::vector<RuntimeModelInfo> result;
    for (const auto& [id, model] : models_) result.push_back({model.spec, model.execution});
    return result;
}
std::string SessionManager::create(std::string modelId, std::string systemPrompt)
{
    require(sessions_.size() < static_cast<size_t>(limit_), ErrorCode::ResourceLimit, "Session limit reached");
    SessionSnapshot s{iiLocalLLM::detail::requestId(), std::move(modelId), {}};
    if (!systemPrompt.empty()) s.messages.push_back({Role::System, std::move(systemPrompt)});
    sessions_.emplace(s.id, s);
    return s.id;
}
SessionSnapshot& SessionManager::get(const std::string& id)
{
    const auto found = sessions_.find(id);
    require(found != sessions_.end(), ErrorCode::NotFound, "Session not found");
    return found->second;
}
void SessionManager::reset(const std::string& id)
{
    auto& messages = get(id).messages;
    if (!messages.empty() && messages.front().role == Role::System) messages = {messages.front()};
    else messages.clear();
}
void SessionManager::close(const std::string& id) { get(id); sessions_.erase(id); }
bool SessionManager::usesModel(const std::string& id) const
{
    return std::any_of(sessions_.begin(), sessions_.end(), [&](const auto& pair) { return pair.second.modelId == id; });
}
RuntimeContext& ContextCacheManager::acquire(const std::string& id, LoadedModel& model, const CancellationToken& token)
{
    if (auto found = entries_.find(id); found != entries_.end()) {
        found->second.access = ++clock_;
        return *found->second.context;
    }
    const int needed = model.spec.contextTokens;
    require(needed <= maxTokens_, ErrorCode::ResourceLimit, "Model context exceeds cache token budget");
    while (!entries_.empty() && (entries_.size() >= static_cast<size_t>(maxCount_) || reserved_ > maxTokens_ - needed)) {
        const auto oldest = std::min_element(entries_.begin(), entries_.end(), [](const auto& a, const auto& b) {
            return a.second.access < b.second.access;
        });
        erase(oldest->first);
        ++evictions_;
    }
    auto context = model.runtime->createContext(token);
    require(bool(context), ErrorCode::RuntimeFailure, "Runtime returned a null context");
    auto [inserted, ok] = entries_.emplace(id, Entry{model.spec.id, needed, ++clock_, std::move(context)});
    reserved_ += needed;
    return *inserted->second.context;
}
void ContextCacheManager::erase(const std::string& id)
{
    if (auto found = entries_.find(id); found != entries_.end()) {
        reserved_ -= found->second.reservedTokens;
        entries_.erase(found);
    }
}
void ContextCacheManager::eraseModel(const std::string& modelId)
{
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second.modelId == modelId) { reserved_ -= it->second.reservedTokens; it = entries_.erase(it); ++evictions_; }
        else ++it;
    }
}
void ContextCacheManager::describe(ServiceStats& stats) const
{
    stats.cachedContexts = static_cast<int>(entries_.size());
    stats.reservedContextTokens = reserved_;
    stats.cacheEvictions = evictions_;
}
PreparedChat PromptEngine::prepare(const SessionSnapshot& session, const ChatRequest& request,
    LoadedModel& model, const CancellationToken& token, int inputLimit)
{
    const auto& o = request.options;
    require(!ii::core::trim_ascii(request.prompt).empty() && request.prompt.size() <= inputLimit,
            ErrorCode::InvalidArgument, "Prompt is empty or exceeds input limit");
    validateGenerationOptions(o);
    require(o.maxTokens > 0 && o.maxTokens < model.spec.contextTokens && std::isfinite(o.temperature)
            && o.temperature >= 0 && o.temperature <= 10 && std::isfinite(o.topP) && o.topP > 0
            && o.topP <= 1 && o.topK >= 0 && o.stop.size() <= 16,
            ErrorCode::InvalidArgument, "Invalid generation options");
    for (const auto& stop : o.stop)
        require(!stop.empty() && stop.size() <= 1024, ErrorCode::InvalidArgument, "Invalid stop string");
    PreparedChat prepared{session.messages, {}, 0};
    prepared.messages.push_back({Role::User, request.prompt});
    const int firstTurn = !prepared.messages.empty() && prepared.messages.front().role == Role::System ? 1 : 0;
    for (;;) {
        token.throwIfCancelled();
        prepared.tokens = model.runtime->tokenize(prepared.messages, token);
        require(!prepared.tokens.empty(), ErrorCode::RuntimeFailure, "Tokenizer returned an empty prompt");
        if (prepared.tokens.size() <= model.spec.contextTokens - o.maxTokens) return prepared;
        require(prepared.messages.size() > firstTurn + 2, ErrorCode::ContextOverflow,
                "System prompt and newest turn do not fit the context with reserved output tokens");
        prepared.messages.erase(prepared.messages.begin()+firstTurn,prepared.messages.begin()+firstTurn+2);
        prepared.droppedMessages += 2;
    }
}
std::string StopFilter::push(const std::string& text)
{
    if (stopped_) return {};
    pending_ += text;
    std::ptrdiff_t match = -1;
    for (const auto& stop : stops_) {
        const auto pos = pending_.find(stop);
        if (pos != std::string::npos && (match < 0 || pos < match)) match = pos;
    }
    if (match >= 0) {
        stopped_ = true;
        const auto output = pending_.substr(0,match);
        pending_.clear();
        return output;
    }
    std::ptrdiff_t held = 0;
    for (const auto& stop : stops_)
        for (std::ptrdiff_t n = 1; n < stop.size() && n <= pending_.size(); ++n)
            if (pending_.ends_with(stop.substr(0,n))) held = std::max(held, n);
    // The held suffix starts at a leading byte, since the stop prefix is valid UTF-8.
    while (held>0 && std::size_t(held)<pending_.size() && (pending_[pending_.size()-held]&0xc0)==0x80) ++held;
    const auto output = pending_.substr(0,pending_.size() - held);
    pending_.erase(0, output.size());
    return output;
}
std::string StopFilter::finish() { return std::exchange(pending_, {}); }
} // namespace iiLocalLLM::detail
