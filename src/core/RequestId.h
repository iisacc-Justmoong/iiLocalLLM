#pragma once
#include <iiSDKCore/Core/Text/Encoding.h>
#include <random>

namespace iiLocalLLM::detail {
/// Request IDs identify independently cancellable operations. They carry no
/// authorization and have no shared counter or generator lifetime.
[[nodiscard]] inline std::string requestId() {
    std::random_device random;
    return ii::core::uuid_v4(random);
}
}
