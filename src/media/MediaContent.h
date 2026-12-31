#pragma once
#include <iiJson/Document.h>
#include <string>

#include "Types.h"
#include "Multimodal.h"

namespace iiLocalLLM {
// JSON boundary adapter for MCP media. The native policy uses only C++23 masks.
// Inline bytes only: no URL fetching or arbitrary file access during inference.
IILOCALLLM_EXPORT ii::json::Array nativeContent(const ii::json::Array&, int maxCharacters = 1024 * 1024);
IILOCALLLM_EXPORT Modalities contentModalities(const ii::json::Array&);
IILOCALLLM_EXPORT std::string mediaBytes(const ii::json::Object&);
IILOCALLLM_EXPORT ii::json::Array mediaEvidence(const ii::json::Array&); // Digests/size/type, never base64 payloads.
}
