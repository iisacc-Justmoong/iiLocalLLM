#pragma once
#include <iiJson/Document.h>
#include <string>


#include "../core/Types.h"

namespace iiLocalLLM::detail {
inline bool useCpuRepack(const ii::json::Object& options)
{
    const auto value = options.field("cpu_repack");
    if (value.missing()) return true;
    if (!value.is_boolean())
        throw Error(ErrorCode::InvalidArgument, std::string("cpu_repack must be a boolean"));
    return value.flag();
}
}
