#include <string>
#include "Types.h"

namespace iiLocalLLM {

Error::Error(ErrorCode code, const std::string& message)
    : std::runtime_error(message), code_(code) {}
CancellationToken::CancellationToken() : flag_(std::make_shared<std::atomic_bool>(false)) {}
CancellationToken CancellationToken::linkedTo(const CancellationToken& parent) {
    CancellationToken child; child.parent_ = std::make_shared<CancellationToken>(parent); return child;
}
void CancellationToken::cancel() const noexcept { flag_->store(true, std::memory_order_relaxed); }
bool CancellationToken::isCancelled() const noexcept { return flag_->load(std::memory_order_relaxed) || (parent_ && parent_->isCancelled()); }
void CancellationToken::throwIfCancelled() const
{
    if (isCancelled()) throw Error(ErrorCode::Cancelled, std::string("Request cancelled"));
}
std::string enumName(ErrorCode code)
{
    switch (code) {
    case ErrorCode::None: return "none";
    case ErrorCode::InvalidArgument: return "invalid_argument";
    case ErrorCode::NotFound: return "not_found";
    case ErrorCode::AlreadyExists: return "already_exists";
    case ErrorCode::ModelInUse: return "model_in_use";
    case ErrorCode::QueueFull: return "queue_full";
    case ErrorCode::Cancelled: return "cancelled";
    case ErrorCode::ContextOverflow: return "context_overflow";
    case ErrorCode::ResourceLimit: return "resource_limit";
    case ErrorCode::RuntimeUnavailable: return "runtime_unavailable";
    case ErrorCode::RuntimeFailure: return "runtime_failure";
    case ErrorCode::Timeout: return "timeout";
    case ErrorCode::ConsumerFailure: return "consumer_failure";
    case ErrorCode::ShuttingDown: return "shutting_down";
    case ErrorCode::ProtocolError: return "protocol_error";
    case ErrorCode::InvalidManifest: return "invalid_manifest";
    case ErrorCode::IntegrityFailure: return "integrity_failure";
    case ErrorCode::StorageFailure: return "storage_failure";
    case ErrorCode::Unauthorized: return "unauthorized";
    }
    return "unknown";
}
std::string enumName(Role role)
{
    switch (role) {
    case Role::System: return "system";
    case Role::User: return "user";
    case Role::Assistant: return "assistant";
    }
    return {};
}
std::string enumName(FinishReason reason)
{
    switch (reason) {
    case FinishReason::Stop: return "stop";
    case FinishReason::Length: return "length";
    case FinishReason::Cancelled: return "cancelled";
    case FinishReason::Error: return "error";
    }
    return {};
}
} // namespace iiLocalLLM
