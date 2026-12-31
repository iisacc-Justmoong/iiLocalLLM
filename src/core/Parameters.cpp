#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string_view>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <regex>
#include <limits>
#include <memory>
#include "CatalogBytes.h"
#include "Parameters.h"
#include <algorithm>
#include <cmath>

namespace iiLocalLLM {
namespace {
[[noreturn]] void fail(const std::string& message) { throw Error(ErrorCode::InvalidArgument, message); }
std::vector<std::string> strings(const ii::json::Item& value)
{
    std::vector<std::string> result;
    for (const auto& item : value.array()) result.push_back(item.text());
    return result;
}
ParameterKind kind(const ii::json::Object& schema)
{
    if (schema.contains("anyOf")) return ParameterKind::Union;
    if (schema.contains("enum")) return ParameterKind::Enumeration;
    const auto type = schema.field("type").text();
    if (type == "boolean") return ParameterKind::Boolean;
    if (type == "integer") return ParameterKind::Integer;
    if (type == "number") return ParameterKind::Number;
    if (type == "string") return ParameterKind::String;
    if (type == "array") return ParameterKind::Array;
    if (type == "object" || schema.contains("ref")) return ParameterKind::Object;
    if (type == "null") return ParameterKind::Null;
    if (type == "external") return ParameterKind::External;
    return ParameterKind::Opaque;
}
ParameterPhase phase(const std::string& value)
{
    if (value == "loading") return ParameterPhase::Loading;
    if (value == "training") return ParameterPhase::Training;
    if (value == "fine_tuning") return ParameterPhase::FineTuning;
    if (value == "quantization") return ParameterPhase::Quantization;
    if (value == "serving") return ParameterPhase::Serving;
    if (value == "infrastructure") return ParameterPhase::Infrastructure;
    if (value.empty() || value == "generation") return ParameterPhase::Generation;
    fail("Unknown parameter phase: " + value);
}
ii::json::Item redactValue(const ParameterCatalog& catalog, const ii::json::Object& schema, ii::json::Item value, int depth = 0)
{
    if (depth > 32) return "[REDACTED]";
    for (const auto& branch : schema.field("anyOf").array())
        value = redactValue(catalog, branch.object(), value, depth + 1);
    if (value.is_object()) {
        auto object = value.object();
        const auto reference = schema.field("ref").text();
        if (catalog.contains(reference)) for (const auto& field : catalog.group(reference).parameters) {
            if (!object.contains(field.name)) continue;
            object.set(field.name, field.sensitive ? ii::json::Item("[REDACTED]")
                : redactValue(catalog, field.schema, object.field(field.name), depth + 1));
        }
        const auto properties = schema.field("properties").object();
        for (auto it = object.begin(); it != object.end(); ++it) {
            const auto child = properties.field(it->first).is_object() ? properties.field(it->first).object()
                : schema.field("additionalProperties").object();
            if (!child.empty()) it->second = redactValue(catalog,child,it->second,depth+1);
        }
        return object;
    }
    if (value.is_array()) {
        auto array = value.array();
        const auto prefix = schema.field("prefixItems").array();
        for (std::ptrdiff_t i = 0; i < array.size(); ++i) {
            const auto child = i < prefix.size() ? prefix[i].object() : schema.field("items").object();
            if (!child.empty()) array[i] = redactValue(catalog,child,array[i],depth+1);
        }
        return array;
    }
    return value;
}
}
std::string enumName(ParameterKind value)
{
    switch (value) {
    case ParameterKind::Boolean: return "boolean";
    case ParameterKind::Integer: return "integer";
    case ParameterKind::Number: return "number";
    case ParameterKind::String: return "string";
    case ParameterKind::Array: return "array";
    case ParameterKind::Object: return "object";
    case ParameterKind::Union: return "union";
    case ParameterKind::Enumeration: return "enum";
    case ParameterKind::Null: return "null";
    case ParameterKind::External: return "external";
    case ParameterKind::Opaque: return "opaque";
    }
    return {};
}
std::string enumName(ParameterPhase value)
{
    switch (value) {
    case ParameterPhase::Generation: return "generation";
    case ParameterPhase::Loading: return "loading";
    case ParameterPhase::Training: return "training";
    case ParameterPhase::FineTuning: return "fine_tuning";
    case ParameterPhase::Quantization: return "quantization";
    case ParameterPhase::Serving: return "serving";
    case ParameterPhase::Infrastructure: return "infrastructure";
    }
    return {};
}
class ParameterCatalog::Impl {
public:
    ii::json::Object document;
    std::map<std::string, ParameterGroupDefinition> groups;
    struct GroupIndex {
        std::map<std::string, std::ptrdiff_t> fields;
        std::vector<std::ptrdiff_t> required;
    };
    std::map<std::string, GroupIndex> indexes;
    std::map<std::string, std::regex> patterns;
    void checkSchema(const ii::json::Object& schema, int depth = 0)
    {
        if (depth > 32) fail("Parameter schema exceeds nesting limit");
        static const std::set<std::string> keys = {"type", "enum", "anyOf", "nullable", "ref", "items", "prefixItems",
            "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "minItems", "maxItems",
            "minLength", "maxLength", "additionalProperties", "properties", "required", "pattern"};
        for (auto it = schema.begin(); it != schema.end(); ++it) {
            if (!keys.contains(it->first)) fail("Unsupported parameter schema keyword: " + it->first);
            if (it->first == "type" && !std::set<std::string>{"boolean", "integer", "number", "string", "array", "object", "null", "opaque", "external"}.contains(it->second.text()))
                fail("Unknown parameter schema type");
            if (it->first == "ref" && (!it->second.is_text() || !groups.contains(it->second.text()))) fail("Unknown parameter schema reference");
            if (it->first == "nullable" && !it->second.is_boolean()) fail("nullable must be boolean");
            if (it->first == "enum" && (!it->second.is_array() || it->second.array().empty())) fail("enum must contain choices");
            if (it->first == "anyOf" || it->first == "prefixItems") {
                if (!it->second.is_array() || (it->first == "anyOf" && it->second.array().empty())) fail("Invalid schema alternatives");
                for (const auto& child : it->second.array()) {
                    if (!child.is_object()) fail("Schema alternatives must be objects");
                    checkSchema(child.object(), depth + 1);
                }
            }
            if (it->first == "items" || it->first == "additionalProperties") {
                if (it->second.is_object()) checkSchema(it->second.object(), depth + 1);
                else if (it->first != "additionalProperties" || !it->second.is_boolean()) fail("Invalid item schema");
            }
            if (it->first == "properties") {
                if (!it->second.is_object()) fail("properties must be an object");
                const auto properties = it->second.object();
                for (const auto& [_,child] : properties) {
                    if (!child.is_object()) fail("Property schema must be an object");
                    checkSchema(child.object(), depth + 1);
                }
            }
            if (it->first == "required") {
                if (!it->second.is_array()) fail("required must be an array");
                for (const auto& field : it->second.array()) if (!field.is_text()) fail("required entries must be field names");
            }
            if (it->first == "pattern") {
                if (!it->second.is_text()) fail("Invalid string pattern");
                const auto pattern = it->second.text();
                if (!patterns.contains(pattern)) {
                    try {patterns.emplace(pattern, std::regex(pattern,std::regex::ECMAScript | std::regex::optimize));}
                    catch(const std::regex_error&) {fail("Invalid string pattern");}
                }
            }
            if (it->first.starts_with("min") || it->first.starts_with("max") || it->first.starts_with("exclusive")) {
                if (!it->second.is_number() || !std::isfinite(it->second.number())) fail("Schema bounds must be finite numbers");
                if ((it->first.ends_with("Length") || it->first.ends_with("Items"))
                    && (it->second.number() < 0 || std::trunc(it->second.number()) != it->second.number())) fail("Invalid size bound");
            }
        }
    }
    bool accepts(const ii::json::Object& schema, const ii::json::Item& value, int depth = 0) const
    {
        if (depth > 32 || value.missing()) return false;
        if (value.null() && schema.field("nullable").flag()) return true;
        if (schema.contains("anyOf")) {
            bool matched = false;
            for (const auto& branch : schema.field("anyOf").array()) {
                if (accepts(branch.object(), value, depth + 1)) { matched = true; break; }
            }
            if (!matched) return false;
        }
        if (schema.contains("enum") && !std::ranges::contains(schema.field("enum").array(), value)) return false;
        const auto type = schema.field("type").text();
        if (type == "external") return false;
        if (type == "null") return value.null();
        if (type == "boolean" && !value.is_boolean()) return false;
        if (type == "string" && !value.is_text()) return false;
        if (type == "integer" || type == "number") {
            if (!value.is_number() || !std::isfinite(value.number())) return false;
            if(type=="integer" && (std::trunc(value.number())!=value.number() ||
                value.number() < -0x1p63 || value.number() >= 0x1p63)) return false;
        }
        if (value.is_number()) {
            const auto number = value.number();
            for (const auto* key : {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum"}) {
                if (!schema.contains(key)) continue;
                const auto bound = schema.field(key).number();
                if ((std::string_view(key) == "minimum" && number < bound)
                    || (std::string_view(key) == "maximum" && number > bound)
                    || (std::string_view(key) == "exclusiveMinimum" && number <= bound)
                    || (std::string_view(key) == "exclusiveMaximum" && number >= bound)) return false;
            }
        }
        if (type == "array" && !value.is_array()) return false;
        if (value.is_array()) {
            const auto array = value.array();
            if (schema.contains("minItems") && array.size() < schema.field("minItems").int32()) return false;
            if (schema.contains("maxItems") && array.size() > schema.field("maxItems").int32()) return false;
            if (schema.field("items").is_object()) for (const auto& item : array)
                if (!accepts(schema.field("items").object(), item, depth + 1)) return false;
            if (schema.field("prefixItems").is_array()) {
                const auto items = schema.field("prefixItems").array();
                if (items.size() != array.size()) return false;
                for (std::ptrdiff_t n = 0; n < items.size(); ++n)
                    if (!accepts(items[n].object(), array[n], depth + 1)) return false;
            }
        }
        if (type == "object" || schema.contains("ref")) {
            if (!value.is_object()) return false;
        }
        if (value.is_object()) {
            const auto object = value.object();
            const auto properties = schema.field("properties").object();
            for (const auto& name : schema.field("required").array()) if (!object.contains(name.text())) return false;
            for (auto it = object.begin(); it != object.end(); ++it) {
                if (properties.contains(it->first)) {
                    if (!accepts(properties.field(it->first).object(), it->second, depth + 1)) return false;
                } else if (schema.field("additionalProperties").is_object()) {
                    if (!accepts(schema.field("additionalProperties").object(), it->second, depth + 1)) return false;
                } else if (schema.field("additionalProperties") == false) return false;
            }
            const auto reference = schema.field("ref").text();
            const auto group = groups.find(reference);
            if (group != groups.cend()) {
                const auto& fields = group->second.parameters;
                const auto& index = indexes.find(reference)->second;
                for (auto position : index.required)
                    if (!object.contains(fields[position].name)) return false;
                for (auto it = object.begin(); it != object.end(); ++it) {
                    const auto position = index.fields.find(it->first);
                    if (position == index.fields.cend()) return false;
                    const auto& field = fields[position->second];
                    if (field.readOnly || !accepts(field.schema, it->second, depth + 1)) return false;
                }
            }
        }
        if (value.is_text()) {
            const auto length = ii::core::utf16_units(value.text());
            if (schema.contains("minLength") && length < schema.field("minLength").int32()) return false;
            if (schema.contains("maxLength") && length > schema.field("maxLength").int32()) return false;
            if (schema.contains("pattern") && !std::regex_search(value.text(), patterns.at(schema.field("pattern").text()))) return false;
        }
        // Opaque backend values are retained as JSON, never interpreted as executable code.
        return true;
    }
};
ParameterCatalog::ParameterCatalog(std::shared_ptr<const Impl> impl) : d(std::move(impl)) {}
ParameterCatalog ParameterCatalog::builtin()
{
    static const auto catalog = [] {
        ii::json::Limits limits;
        limits.input_bytes=32*1024*1024;
        limits.items=2'000'000;
        const auto parsed=ii::json::read_document(detail::parameterBytes(),limits);
        if(!parsed || !parsed->is_object()) fail("Invalid built-in parameter catalog");
        const auto& json=*parsed;
        return fromJson(json.object());
    }();
    return catalog;
}
ParameterCatalog ParameterCatalog::fromJson(const ii::json::Object& document)
{
    if (document.field("schema_version") != 1 || !document.field("groups").is_array()) fail("Parameter catalog requires schema_version=1 and groups");
    auto data = std::make_shared<Impl>(); data->document = document;
    for (const auto& item : document.field("groups").array()) {
        if (!item.is_object()) fail("Parameter group must be an object");
        const auto group = item.object();
        ParameterGroupDefinition result;
        result.id = group.field("id").text(); result.description = group.field("description").text();
        result.bases = strings(group.field("bases")); result.phase = phase(group.field("phase").text());
        if (result.id.empty() || data->groups.contains(result.id) || !group.field("parameters").is_array()) fail("Invalid or duplicate parameter group");
        std::set<std::string> names;
        for (const auto& field : group.field("parameters").array()) {
            if (!field.is_object() || !field.object().field("schema").is_object()) fail("Parameter definition requires a schema object");
            const auto object = field.object(); ParameterDefinition p;
            p.name = object.field("name").text(); p.nativeType = object.field("native_type").text();
            p.description = object.field("description").text(); p.schema = object.field("schema").object(); p.kind = kind(p.schema);
            p.phase = result.phase; p.hasDefault = object.contains("default"); p.defaultValue = object.field("default");
            p.defaultExpression = object.field("default_expression").text(); p.required = object.field("required").flag();
            p.readOnly = object.field("read_only").flag(); p.sensitive = object.field("sensitive").flag();
            p.nativeBindings = strings(object.field("native_bindings")); p.bindingNote = object.field("binding_note").text();
            p.bindingKey = object.field("binding_key").text();
            const auto source = object.field("source").object();
            p.source = {source.field("provider").text(), source.field("revision").text(), source.field("path").text(),
                        source.field("url").text(), source.field("sha256").text(), source.field("line").int32()};
            if (p.name.empty() || names.contains(p.name) || p.nativeType.empty() || p.description.empty()) fail("Invalid parameter definition in " + result.id);
            names.insert(p.name); result.parameters.push_back(p);
        }
        data->groups.insert_or_assign(result.id, result);
        Impl::GroupIndex index;
        for (std::ptrdiff_t i = 0; i < result.parameters.size(); ++i) {
            const auto& field = result.parameters[i];
            index.fields.insert_or_assign(field.name, i);
            if (field.required && !field.hasDefault && !field.readOnly) index.required.push_back(i);
        }
        data->indexes.insert_or_assign(result.id, std::move(index));
    }
    for (const auto& [_,group] : data->groups)
        for (const auto& field : group.parameters) data->checkSchema(field.schema);
    return ParameterCatalog(data);
}
std::vector<std::string> ParameterCatalog::groups() const {
    std::vector<std::string> keys;
    for (const auto& [name,_]:d->groups) keys.push_back(name);
    return keys;
}
bool ParameterCatalog::contains(const std::string& group) const { return d->groups.contains(group); }
ParameterGroupDefinition ParameterCatalog::group(const std::string& id) const
{
    const auto found = d->groups.find(id);
    if (found == d->groups.cend()) fail("Unknown parameter group: " + id);
    return found->second;
}
ParameterDefinition ParameterCatalog::parameter(const std::string& id, const std::string& name) const
{
    const auto found = d->groups.find(id);
    if (found == d->groups.cend()) fail("Unknown parameter group: " + id);
    const auto& index = d->indexes.find(id)->second.fields;
    const auto position = index.find(name);
    if (position != index.cend()) return found->second.parameters[position->second];
    fail("Unknown parameter: " + id + "." + name);
}
ii::json::Object ParameterCatalog::toJson() const { return d->document; }
std::vector<ParameterIssue> ParameterCatalog::validateValue(const std::string& group, const std::string& name, const ii::json::Item& value) const
{
    const auto field = parameter(group, name);
    if (field.readOnly) return {{group + "." + name, "Parameter is derived/read-only"}};
    if (!d->accepts(field.schema, value)) return {{group + "." + name, "Expected " + field.nativeType + " satisfying "
        + std::string(ii::json::serialize(field.schema))}};
    return {};
}
ParameterObject::ParameterObject(std::string group, ParameterCatalog catalog) : group_(std::move(group)), catalog_(std::move(catalog))
{ (void)catalog_.group(group_); }
ParameterGroupDefinition ParameterObject::definition() const { return catalog_.group(group_); }
ParameterDefinition ParameterObject::definition(const std::string& name) const { return catalog_.parameter(group_, name); }
bool ParameterObject::isSet(const std::string& field) const { (void)definition(field); return values_.contains(field); }
ii::json::Item ParameterObject::value(const std::string& field) const
{
    const auto p = definition(field);
    return values_.contains(field) ? values_.field(field) : p.defaultValue;
}
void ParameterObject::set(const std::string& field, const ii::json::Item& value)
{
    const auto issues = catalog_.validateValue(group_, field, value);
    if (!issues.empty()) fail(issues.front().path + ": " + issues.front().message);
    values_.set(field, value);
}
void ParameterObject::setNumber(const std::string& field, double value)
{
    if (!std::isfinite(value)) fail(group_ + "." + field + ": Number must be finite");
    set(field, ii::json::Item(value));
}
void ParameterObject::unset(const std::string& field) { (void)definition(field); values_.erase(field); }
std::vector<ParameterIssue> ParameterObject::validate(bool required) const
{
    std::vector<ParameterIssue> issues;
    for (const auto& field : definition().parameters) {
        if (values_.contains(field.name)) {
            auto found=catalog_.validateValue(group_, field.name, values_.field(field.name));
            issues.insert(issues.end(),found.begin(),found.end());
        }
        else if (required && field.required && !field.hasDefault) issues.push_back({group_ + "." + field.name, "Required parameter is unset"});
    }
    if (group_.starts_with("transformers.") || group_.starts_with("trl.")) {
    if (values_.field("fp16").flag() && values_.field("bf16").flag())
        issues.push_back({group_, "fp16 and bf16 are mutually exclusive"});
    }
    return issues;
}
ii::json::Object ParameterObject::toNativeJson(bool defaults, bool redact) const
{
    const auto issues = validate();
    if (!issues.empty()) fail(issues.front().path + ": " + issues.front().message);
    ii::json::Object object = values_;
    for (const auto& field : definition().parameters) {
        if (defaults && field.hasDefault && !field.readOnly && !object.contains(field.name)) object.set(field.name, field.defaultValue);
        if (redact && object.contains(field.name)) object.set(field.name, field.sensitive ? ii::json::Item("[REDACTED]")
            : redactValue(catalog_,field.schema,object.field(field.name)));
    }
    return object;
}
ParameterObject ParameterObject::fromNativeJson(const std::string& group, const ii::json::Object& values, ParameterCatalog catalog)
{
    ParameterObject object(group, std::move(catalog));
    for (auto it = values.begin(); it != values.end(); ++it) object.set(it->first, it->second);
    const auto issues = object.validate();
    if (!issues.empty()) fail(issues.front().message);
    return object;
}
void ParameterObject::requireNativeBinding(const std::string& runtime) const
{
    const auto issues = validate();
    if (!issues.empty()) fail(issues.front().path + ": " + issues.front().message);
    for (auto it = values_.begin(); it != values_.end(); ++it)
        if (!std::ranges::contains(definition(it->first).nativeBindings, runtime))
            throw Error(ErrorCode::RuntimeUnavailable, group_ + "." + it->first + " has no execution binding for " + runtime);
}
ControlParameters::ControlParameters(ParameterCatalog catalog) : catalog_(std::move(catalog)) {}
void ControlParameters::set(const ParameterObject& object)
{
    objects_.insert_or_assign(object.group(), ParameterObject::fromNativeJson(object.group(), object.toNativeJson(), catalog_));
}
bool ControlParameters::contains(const std::string& group) const { return objects_.contains(group); }
ParameterObject ControlParameters::object(const std::string& group) const
{
    const auto found = objects_.find(group);
    return found == objects_.cend() ? ParameterObject(group, catalog_) : found->second;
}
std::vector<std::string> ControlParameters::groups() const {
    std::vector<std::string> keys;
    for (const auto& [name,_]:objects_) keys.push_back(name);
    return keys;
}
ii::json::Object ControlParameters::toJson(bool defaults, bool redact) const
{
    ii::json::Object objects;
    for (auto it = objects_.begin(); it != objects_.end(); ++it) objects.set(it->first, it->second.toNativeJson(defaults, redact));
    return {{"schema_version", 1}, {"objects", objects}};
}
ControlParameters ControlParameters::fromJson(const ii::json::Object& document, ParameterCatalog catalog)
{
    if (document.field("schema_version") != 1 || !document.field("objects").is_object()) fail("Control parameters require schema_version=1 and objects");
    for (auto it = document.begin(); it != document.end(); ++it)
        if (it->first != "schema_version" && it->first != "objects") fail("Unknown control document field: " + it->first);
    ControlParameters result(catalog);
    const auto objects = document.field("objects").object();
    for (auto it = objects.begin(); it != objects.end(); ++it) {
        if (!it->second.is_object()) fail("Control parameter groups must be objects");
        result.set(ParameterObject::fromNativeJson(it->first, it->second.object(), catalog));
    }
    return result;
}
ii::json::Object generationOptionsToJson(const GenerationOptions& o)
{
    return {{"max_tokens",o.maxTokens},{"temperature",o.temperature},{"top_p",o.topP},{"top_k",o.topK},
        {"seed",std::int64_t(o.seed)},{"stop",ii::json::string_array(o.stop)},{"min_p",o.minP},
        {"typical_p",o.typicalP},{"min_keep",o.minKeep},{"repetition_penalty",o.repetitionPenalty},
        {"repetition_context_size",o.repetitionContextSize},{"presence_penalty",o.presencePenalty},
        {"frequency_penalty",o.frequencyPenalty},{"xtc_probability",o.xtcProbability},
        {"xtc_threshold",o.xtcThreshold},{"logit_bias",o.logitBias}};
}
GenerationOptions generationOptionsFromJson(const ii::json::Object& values)
{
    const auto p = ParameterObject::fromNativeJson("iiLocalLLM.GenerationOptions",values);
    GenerationOptions o;
    o.maxTokens = p.value("max_tokens").int32(); o.temperature = p.value("temperature").number();
    o.topP = p.value("top_p").number(); o.topK = p.value("top_k").int32(); o.seed = std::uint32_t(p.value("seed").integer());
    o.stop = strings(p.value("stop")); o.minP = p.value("min_p").number(); o.typicalP = p.value("typical_p").number();
    o.minKeep = p.value("min_keep").int32(); o.repetitionPenalty = p.value("repetition_penalty").number();
    o.repetitionContextSize = p.value("repetition_context_size").int32(); o.presencePenalty = p.value("presence_penalty").number();
    o.frequencyPenalty = p.value("frequency_penalty").number(); o.xtcProbability = p.value("xtc_probability").number();
    o.xtcThreshold = p.value("xtc_threshold").number(); o.logitBias = p.value("logit_bias").object();
    for (auto it = o.logitBias.begin(); it != o.logitBias.end(); ++it) {
        const auto parsed=ii::core::parse_integer(it->first);
        const bool valid=parsed.has_value();
        const auto id=parsed.value_or(-1);
        if (!valid || id < 0 || id > std::numeric_limits<std::int32_t>::max() || std::to_string(id) != it->first)
            fail("logit_bias keys must be canonical non-negative int32 token IDs");
    }
    return o;
}
GenerationOptions generationOptionsFromParameters(const ParameterObject& object)
{
    ii::json::Object mapped;
    const auto values = object.toNativeJson();
    for (auto it = values.begin(); it != values.end(); ++it) {
        const auto definition = object.definition(it->first);
        if (definition.bindingKey.empty() || definition.nativeBindings.empty())
            throw Error(ErrorCode::RuntimeUnavailable, object.group() + "." + it->first + " has no generation binding");
        if (mapped.contains(definition.bindingKey)) fail("Conflicting generation bindings: " + definition.bindingKey);
        mapped.set(definition.bindingKey,it->second);
    }
    return generationOptionsFromJson(mapped);
}
void validateGenerationOptions(const GenerationOptions& options, const std::string& runtime)
{
    (void)generationOptionsFromJson(generationOptionsToJson(options));
    if (!runtime.empty() && runtime != "llama.cpp" && runtime != "mlx") fail("Unknown generation runtime: " + runtime);
    if (runtime == "mlx" && options.typicalP != 1)
        throw Error(ErrorCode::RuntimeUnavailable, "MLX does not support typical_p; use 1 to disable it");
}
} // namespace iiLocalLLM
