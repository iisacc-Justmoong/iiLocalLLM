#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <map>
#include <memory>

#include "Types.h"
#include <optional>
#include <concepts>

namespace iiLocalLLM {

enum class ParameterKind { Boolean, Integer, Number, String, Array, Object, Union, Enumeration, Null, External, Opaque };
enum class ParameterPhase { Generation, Loading, Training, FineTuning, Quantization, Serving, Infrastructure };
IILOCALLLM_EXPORT std::string enumName(ParameterKind kind);
IILOCALLLM_EXPORT std::string enumName(ParameterPhase phase);

struct ParameterSource {
    std::string provider;
    std::string revision;
    std::string file;
    std::string url;
    std::string sha256;
    int line = 0;
};

// Default expressions are preserved separately: an unevaluated backend expression is not JSON null.
struct ParameterDefinition {
    std::string name;
    std::string nativeType;
    std::string description;
    ParameterKind kind = ParameterKind::Opaque;
    ParameterPhase phase = ParameterPhase::Generation;
    ii::json::Object schema;
    bool hasDefault = false;
    ii::json::Item defaultValue = ii::json::Item{};
    std::string defaultExpression;
    bool required = false;
    bool readOnly = false;
    bool sensitive = false;
    std::vector<std::string> nativeBindings;
    std::string bindingKey;
    std::string bindingNote;
    ParameterSource source;
};

struct ParameterGroupDefinition {
    std::string id;
    std::string description;
    std::vector<std::string> bases;
    ParameterPhase phase = ParameterPhase::Generation;
    std::vector<ParameterDefinition> parameters;
};

struct ParameterIssue {
    std::string path;
    std::string message;
};

class IILOCALLLM_EXPORT ParameterCatalog {
public:
    static ParameterCatalog builtin();
    // A caller may import another published catalog without losing provider-specific field names.
    static ParameterCatalog fromJson(const ii::json::Object& document);
    std::vector<std::string> groups() const;
    bool contains(const std::string& group) const;
    ParameterGroupDefinition group(const std::string& id) const;
    ParameterDefinition parameter(const std::string& group, const std::string& name) const;
    ii::json::Object toJson() const;
    std::vector<ParameterIssue> validateValue(const std::string& group, const std::string& name, const ii::json::Item& value) const;
private:
    class Impl;
    explicit ParameterCatalog(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> d;
};

// An instance of one provider's detailed configuration object. Unset, null and default are distinct.
class IILOCALLLM_EXPORT ParameterObject {
public:
    explicit ParameterObject(std::string group, ParameterCatalog catalog = ParameterCatalog::builtin());
    std::string group() const { return group_; }
    ParameterGroupDefinition definition() const;
    ParameterDefinition definition(const std::string& field) const;
    bool isSet(const std::string& field) const;
    ii::json::Item value(const std::string& field) const;
    void set(const std::string& field, const ii::json::Item& value);
    // ii::json::Item converts NaN/Infinity to null; floating-point setters reject them first.
    template<std::floating_point T> void set(const std::string& field, T value) { setNumber(field, double(value)); }
    void setNumber(const std::string& field, double value);
    void unset(const std::string& field);
    std::vector<ParameterIssue> validate(bool requireRequiredFields = false) const;
    // Explicitly-set values only by default; optional defaults are resolved only when literal.
    ii::json::Object toNativeJson(bool includeDefaults = false, bool redactSecrets = false) const;
    static ParameterObject fromNativeJson(const std::string& group, const ii::json::Object& values,
                                         ParameterCatalog catalog = ParameterCatalog::builtin());
    // Configuration export is distinct from execution. Reject every explicitly-set unbound field.
    void requireNativeBinding(const std::string& runtime) const;
private:
    std::string group_;
    ParameterCatalog catalog_;
    ii::json::Object values_;
};

class IILOCALLLM_EXPORT ControlParameters {
public:
    explicit ControlParameters(ParameterCatalog catalog = ParameterCatalog::builtin());
    void set(const ParameterObject& object);
    bool contains(const std::string& group) const;
    ParameterObject object(const std::string& group) const;
    std::vector<std::string> groups() const;
    ii::json::Object toJson(bool includeDefaults = false, bool redactSecrets = false) const;
    static ControlParameters fromJson(const ii::json::Object& document, ParameterCatalog catalog = ParameterCatalog::builtin());
private:
    ParameterCatalog catalog_;
    std::map<std::string, ParameterObject> objects_;
};

// These bridges apply only fields with a verified generation binding; unbound fields fail.
IILOCALLLM_EXPORT GenerationOptions generationOptionsFromJson(const ii::json::Object& values);
IILOCALLLM_EXPORT GenerationOptions generationOptionsFromParameters(const ParameterObject& object);
IILOCALLLM_EXPORT ii::json::Object generationOptionsToJson(const GenerationOptions& options);
IILOCALLLM_EXPORT void validateGenerationOptions(const GenerationOptions& options, const std::string& runtime = {});

} // namespace iiLocalLLM
