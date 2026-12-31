#include <algorithm>
#include "ModelRegistry.h"
#include "CatalogBytes.h"
#include "ModelDigest.h"
#include <iiNetwork/Http.h>
#include <iiFileProviderNativeDevice.h>
#include <FileOperations.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiJson/Document.h>
#include <curl/curl.h>
#include <chrono>
#include <limits>
#include <regex>

namespace iiLocalLLM::detail {
namespace {
namespace io=iiFileProvider::fsio;
namespace native=iiFileProvider::native;
void require(bool ok,const std::string& message){
    if(!ok)throw Error(ErrorCode::InvalidManifest,message);
}
/// Resolve and validate every redirect with the same URL parser as the
/// transport. Only numeric loopback may use HTTP. Credentials and fragments
/// are forbidden even when the redirect uses a relative reference.
std::string checkedUrl(const std::string& address,const std::string& base={}) {
    std::unique_ptr<CURLU,decltype(&curl_url_cleanup)> url(curl_url(),curl_url_cleanup);
    require(url && !address.empty() && !address.contains('\0') && !address.contains('#'),"Invalid registry URL");
    if(!base.empty())require(curl_url_set(url.get(),CURLUPART_URL,base.c_str(),CURLU_DISALLOW_USER)==CURLUE_OK,
        "Invalid registry base URL");
    require(curl_url_set(url.get(),CURLUPART_URL,address.c_str(),CURLU_DISALLOW_USER)==CURLUE_OK,"Invalid registry source URL");
    auto part=[&](CURLUPart key){
        char* raw=nullptr;
        require(curl_url_get(url.get(),key,&raw,0)==CURLUE_OK,"Missing registry URL field");
        std::unique_ptr<char,decltype(&curl_free)> bytes(raw,curl_free);
        return std::string(bytes.get());
    };
    const auto scheme=ii::core::ascii_lower(part(CURLUPART_SCHEME));
    const auto host=part(CURLUPART_HOST);
    const bool loopback=host=="[::1]" || (host.starts_with("127.") &&
        std::ranges::all_of(host,[](char c){return c=='.' || (c>='0' && c<='9');}) &&
        std::ranges::count(host,'.')==3);
    require(!host.empty() && (scheme=="https" || (scheme=="http" && loopback &&
        !ii::core::ascii_lower(base).starts_with("https:"))),"Registry source requires HTTPS or literal HTTP loopback");
    return part(CURLUPART_URL);
}
/// Stage the body incrementally under a caller-owned directory. Block hashes
/// and callbacks run on this worker. Errors leave no partially published file.
void download(std::string url,const ModelFile& file,const std::filesystem::path& destination,
              const std::string& uri,const CancellationToken& token,const PullCallback& progress) {
    native::Device output(false);
    output.open(destination,{.write=true,.exclusive=true,.noFollow=true});
    ModelDigest hash;
    std::int64_t received=0;
    auto next=std::chrono::steady_clock::now();
    for(unsigned redirects=0;;++redirects){
        token.throwIfCancelled();
        ii::network::HttpRequest request;
        request.url=url;
        request.user_agent="iiLocalLLMD";
        request.headers.emplace("Accept-Encoding","identity");
        request.maximum_bytes=static_cast<std::size_t>(std::min<std::uint64_t>(file.size,SIZE_MAX));
        request.timeout=std::chrono::hours(24);
        request.initial_response_timeout=request.inactivity_timeout=request.connect_timeout=std::chrono::seconds(30);
        long status=0;
        request.received_headers=[&](long code,const ii::network::HeaderFields&){status=code;return true;};
        std::exception_ptr failure;
        request.consume=[&](std::string_view data){
            try{
                token.throwIfCancelled();
                if(status!=200)return true;
                if(data.size()>file.size-received)throw Error(ErrorCode::IntegrityFailure,"Download exceeds pinned file size");
                if(output.write(data.data(),data.size())!=data.size())throw Error(ErrorCode::StorageFailure,"Model staging write failed");
                hash.addData(data);
                received+=data.size();
                auto now=std::chrono::steady_clock::now();
                if(progress && now>=next){
                    progress({uri,file.path,received,file.size});
                    next=now+std::chrono::milliseconds(50);
                }
                return true;
            }catch(...){failure=std::current_exception();return false;}
        };
        auto response=ii::network::perform_http(std::move(request),[&]{return token.isCancelled();});
        if(failure)std::rethrow_exception(failure);
        token.throwIfCancelled();
        if(response.too_large)throw Error(ErrorCode::IntegrityFailure,"Download exceeds pinned file size");
        if(response.status==301 || response.status==302 || response.status==303 ||
           response.status==307 || response.status==308){
            auto location=response.header_fields.get("location");
            require(redirects<8 && location && !received,"Invalid registry redirect");
            url=checkedUrl(*location,url);
            continue;
        }
        if(response.status!=200 || !response.ok()) throw Error(ErrorCode::RuntimeFailure,"Model download failed: "+response.error);
        break;
    }
    if(received!=file.size || ii::core::encode_hex(hash.result())!=file.sha256)
        throw Error(ErrorCode::IntegrityFailure,"Downloaded size or SHA-256 does not match the registry");
    output.flush();
    if(progress)progress({uri,file.path,received,file.size});
}
}
ModelRegistry::ModelRegistry(const std::string& path)
{
    const auto bytes=path.empty()?registryBytes():native::File::read(io::path(path),1024*1024);
    const auto document=ii::json::read_document(bytes).value_or(ii::json::Item{});
    require(document.is_object() && document.field("models").is_array(),
        std::string("Registry must contain a models array"));
    for (const auto& value : document.object().field("models").array()) {
        const auto object = value.object();
        Package package{parseModelManifest(object.field("manifest").object()), {}};
        require(!package.manifest.files.empty(), std::string("Registry files need pinned size and SHA-256"));
        const auto sources = object.field("sources").object();
        require(sources.size() == package.manifest.files.size(), std::string("Registry sources must match every manifest file"));
        for (const auto& file : package.manifest.files) {
            const auto url=checkedUrl(sources.field(file.path).text());
            require(file.size > 0 && file.size <= (std::int64_t(1) << 40) && file.sha256.size() == 64,
                std::string("Registry source requires HTTPS (or literal loopback HTTP), a positive size and SHA-256"));
            package.urls.push_back(url);
        }
        const auto uri = modelUri(package.manifest.id);
        require(packages_.emplace(uri, package).second, std::string("Duplicate registry model"));
        require(object.field("aliases").is_array(), std::string("Registry aliases must be an array"));
        static const std::regex aliasPattern(std::string("^[a-z0-9][a-z0-9._-]*(?::[a-z0-9][a-z0-9._-]*)?$"));
        for (const auto& alias : object.field("aliases").array()) {
            require(alias.is_text() && alias.text().size() <= 128 && std::regex_search(alias.text(), aliasPattern), std::string("Invalid model alias"));
            require(aliases_.emplace(alias.text(), uri).second, std::string("Duplicate registry alias"));
        }
    }
}
std::string ModelRegistry::canonical(const std::string& reference) const
{
    const auto it = aliases_.find(reference);
    if (it != aliases_.end()) return it->second;
    (void)modelId(reference); // Preserve strict model:// identifiers and reject file paths.
    return reference;
}
ModelRecord ModelRegistry::pull(const std::string& reference, ModelCatalog& catalog, const std::string& root,
                              const CancellationToken& token, const PullCallback& progress) const
{
    const auto uri = canonical(reference);
    token.throwIfCancelled();
    try {
        const auto existing = catalog.resolve(uri).record;
        const auto check = catalog.verify(uri, token);
        if (!check.valid) throw Error(ErrorCode::IntegrityFailure, ii::core::join_fields(check.issues, std::string("; ")));
        return existing;
    } catch (const Error& error) { if (error.code() != ErrorCode::NotFound) throw; }
    const auto entry = packages_.find(uri);
    if (entry == packages_.end()) throw Error(ErrorCode::NotFound, std::string("Model has no download source in the service registry"));
    const auto& package = entry->second;
    std::int64_t bytes = 0;
    for (const auto& file : package.manifest.files) {
        if (file.size > (std::numeric_limits<std::int64_t>::max() - bytes) / 2) throw Error(ErrorCode::ResourceLimit, std::string("Package is too large"));
        bytes += file.size * 2; // Download staging + atomic catalog copy coexist during installation.
    }
    std::error_code spaceError;
    const auto space=std::filesystem::space(io::path(root),spaceError);
    if(!spaceError && space.available<bytes)throw Error(ErrorCode::StorageFailure,"Insufficient disk space for download and atomic installation");
    native::TemporaryDirectory stage(io::path(root));
    for (std::ptrdiff_t i = 0; i < package.manifest.files.size(); ++i) {
        token.throwIfCancelled();
        const auto& file = package.manifest.files[i];
        const auto destination=stage.path()/io::path(file.path);
        native::File::createDirectories(destination.parent_path());
        download(package.urls[i], file, destination, uri, token, progress);
    }
    native::File::create(stage.path()/"manifest.json",ii::json::serialize(manifestObject(package.manifest)));
    token.throwIfCancelled();
    return catalog.install(io::text(stage.path()), token);
}
} // namespace iiLocalLLM::detail
