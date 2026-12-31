#pragma once
#include <string>

namespace iiLocalLLM::detail {
/// Each caller owns the bytes it parses. No global registry, resource
/// installation or access to the application's working directory is needed.
[[nodiscard]] std::string parameterBytes();
[[nodiscard]] std::string registryBytes();
}
