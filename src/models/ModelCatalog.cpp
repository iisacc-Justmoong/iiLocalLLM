#include "ModelCatalog.h"
#include "ModelDigest.h"
#include "ModelReadAhead.h"
#include <iiFileProviderCompatibility.h>
#include <iiFileProviderNativeDevice.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <algorithm>
#include <map>
#include <set>
#include <optional>

namespace iiLocalLLM {
namespace {
namespace fs=std::filesystem;
namespace provider=iiFileProvider::native;
namespace io=iiFileProvider::fsio;
constexpr std::int64_t maxManifestBytes=4*1024*1024;
void require(bool ok, ErrorCode code, const std::string& message) {
    if(!ok) throw Error(code,message);
}
/// A package manifest has a separate limit from model payloads. Reject links
/// before opening and limit the actual read as well as the initial size check.
ModelManifest readManifest(const std::string& directory) {
    const auto file=io::path(directory)/"manifest.json";
    require(io::ordinary(file),ErrorCode::InvalidManifest,"Package requires a regular manifest.json");
    provider::Device handle(false);
    handle.open(file,{.read=true,.noFollow=true});
    require(handle.size()>=0 && handle.size()<=maxManifestBytes,ErrorCode::InvalidManifest,"Manifest exceeds 4 MiB");
    std::string bytes(handle.size(), '\0');
    std::int64_t received=0;
    while(received<bytes.size()){
        const auto count=handle.read(bytes.data()+received,bytes.size()-received);
        require(count>0,ErrorCode::StorageFailure,"Manifest read failed");
        received+=count;
    }
    char extra;
    require(handle.read(&extra,1)==0,ErrorCode::InvalidManifest,"Manifest changed during read");
    const auto document=ii::json::read_document(bytes);
    require(document && document->is_object(),ErrorCode::InvalidManifest,"Invalid manifest JSON");
    return parseModelManifest(document->object());
}
/// Inspect all entries including hidden files. A source cannot hide payloads
/// behind a symlink, reparse point, special file or nonempty lock file.
void assetPaths(const fs::path& root,const fs::path& relative,std::vector<std::string>& files,
                const CancellationToken& token,int depth=0) {
    token.throwIfCancelled();
    require(depth<=64,ErrorCode::InvalidManifest,"Package directory nesting exceeds 64 levels");
    for (const auto& entry:fs::directory_iterator(root/relative)){
        token.throwIfCancelled();
        auto child=relative/entry.path().filename();
        auto path=io::text(child);
        if(io::ordinary(entry.path(),true)) {assetPaths(root,child,files,token,depth+1);continue;}
        require(io::ordinary(entry.path()),ErrorCode::IntegrityFailure,"Package contains a linked or special file: "+path);
        // Atomic provider writes may leave an empty coordination file in
        // each parent, including tokenizer and weight subdirectories.
        if(entry.path().filename()==".iisacc-temporary.lock"){
            require(entry.file_size()==0,ErrorCode::IntegrityFailure,"Invalid provider temporary lock: "+path);
            continue;
        }
        if(path=="manifest.json")continue;
        require(!ii::core::ascii_lower(path).ends_with(".onnx"),ErrorCode::InvalidManifest,"ONNX model files are not supported: "+path);
        files.push_back(std::move(path));
        require(files.size()<=10000,ErrorCode::ResourceLimit,"Package exceeds 10000 files");
    }
}
/// Hash each exact input block while copying to an exclusively created
/// staging file. Cancellation never publishes a prefix as a complete model.
ModelFile hashFile(const fs::path& root,const std::string& relative,const CancellationToken& token,
                   const std::string& outputDirectory={}) {
    provider::Device input(false),output(false);
    const auto asset=io::path(relative);
    require(io::confined(root,root/asset),ErrorCode::IntegrityFailure,"Asset escaped model directory");
    input.open(root/asset,{.read=true,.noFollow=true});
    if(!outputDirectory.empty()){
        const auto path=io::path(outputDirectory)/asset;
        provider::File::createDirectories(path.parent_path());
        output.open(path,{.write=true,.exclusive=true,.noFollow=true});
    }
    detail::ModelDigest hash;
    detail::ModelReadAhead readAhead(input);
    std::int64_t size=0;
    std::string buffer(1024*1024,'\0');
    for(;;){
        token.throwIfCancelled();readAhead.prepare(size);
        const auto count=input.read(buffer.data(),buffer.size());
        require(count>=0,ErrorCode::StorageFailure,"Model read failed");
        if(!count)break;
        hash.addData(std::string_view(buffer.data(),count));
        size+=count;
        if(output.isOpen())require(output.write(buffer.data(),count)==count,ErrorCode::StorageFailure,"Model write failed");
    }
    if(output.isOpen())output.flush();
    return {relative,size,ii::core::encode_hex(hash.result())};
}
/// Validate only the required headers. Loading weights is a later operation.
std::string entryProblem(const std::string& directory,const ModelManifest& manifest) {
    const auto root=io::path(directory);
    const auto gguf=[](const fs::path& file){
        return io::ordinary(file) && provider::File::openRead(file)->read(4)=="GGUF";
    };
    if(!manifest.projector.empty() && !gguf(root/io::path(manifest.projector)))
        return "Multimodal projector is missing or has invalid GGUF magic";
    auto path=root/io::path(manifest.entryPoint);
    if(manifest.format=="mlx") {
        if(!io::ordinary(path,true) || !io::ordinary(path/"config.json") ||
            (!io::ordinary(path/"tokenizer.json") && !io::ordinary(path/"tokenizer.model")) ||
            std::ranges::none_of(fs::directory_iterator(path),[](const auto& entry){
                return entry.path().extension()==".safetensors" && io::ordinary(entry.path());
            })) return "MLX entry_point requires config, tokenizer and safetensors files";
    } else {
        if(!io::ordinary(path))return "entry_point is not a model file";
        if(manifest.format=="gguf" && !gguf(path))return "GGUF entry_point has invalid magic";
    }
    return {};
}
ModelVerification inspect(const std::string& directory, const ModelManifest& manifest, const CancellationToken& token,
                          std::vector<ModelFile>* inventory = nullptr, const std::string& outputDirectory = {})
{
    ModelVerification result{modelUri(manifest.id)};
    std::vector<std::string> paths;
    assetPaths(io::path(directory), {}, paths, token);
    std::sort(paths.begin(), paths.end());
    std::map<std::string, ModelFile> expected;
    for (const auto& file : manifest.files) expected.emplace(file.path, file);
    for (const auto& path : paths) {
        const auto file = hashFile(io::path(directory), path, token, outputDirectory);
        ++result.checkedFiles;
        result.checkedBytes += file.size;
        if (inventory) inventory->push_back(file);
        if (manifest.files.empty()) continue; // Source manifest: installation records its complete inventory.
        const auto found = expected.find(path);
        if (found == expected.end()) result.issues.push_back(std::string("Unlisted file: ") + path);
        else {
            if (file.size != found->second.size || file.sha256 != found->second.sha256)
                result.issues.push_back(std::string("Size/SHA-256 mismatch: ") + path);
            expected.erase(found);
        }
    }
    for (const auto& [path, file] : expected) result.issues.push_back(std::string("Missing file: ") + path);
    const auto problem = entryProblem(directory, manifest);
    if (!problem.empty()) result.issues.push_back(problem);
    result.valid = result.issues.empty();
    return result;
}
}
class ModelCatalog::Impl {
public:
    explicit Impl(std::string directory) {
        require(!ii::core::trim_ascii(directory).empty() && !directory.starts_with(':'),ErrorCode::InvalidArgument,"Models directory is required");
        const auto selected=fs::absolute(io::path(directory)).lexically_normal();
        require(selected!=selected.root_path(),ErrorCode::InvalidArgument,"Models directory cannot be a filesystem root");
        root=io::text(selected);
    }
    std::string root;
    std::unique_ptr<provider::FileWriteLock> lock;
    /// Claim one canonical catalog per process or report contention. The
    /// provider owns lock metadata and removes only locks acquired by us.
    void own(){
        if(lock)return;
        provider::File::createDirectories(io::path(root));
        const auto path=fs::canonical(io::path(root));
        require(path!=path.root_path(),ErrorCode::InvalidArgument,"Models directory cannot be a filesystem root");
        root=io::text(path);
        try{lock=std::make_unique<provider::FileWriteLock>(path/".iilocal-llm.lock");}
        catch(const provider::FileError&){throw Error(ErrorCode::ModelInUse,"Models directory is owned by another catalog/service");}
    }
    std::vector<ResolvedModel> scan(std::vector<CatalogIssue>& issues) {
        own();
        std::vector<ResolvedModel> models;
        std::set<std::string> ids;
        std::set<fs::path> paths;
        for(const auto& entry:fs::directory_iterator(io::path(root))){
            if(entry.is_directory() || entry.is_symlink()) paths.insert(entry.path());
        }
        for(const auto& path:paths){
            const auto name=io::text(path.filename());
            if(name.starts_with('.'))continue;
            try {
                require(io::ordinary(path,true),ErrorCode::InvalidManifest,"Model directory must not be a symlink");
                auto manifest=readManifest(io::text(path));
                require(!manifest.files.empty(),ErrorCode::InvalidManifest,"Package has no integrity inventory; use install()");
                if(!ids.insert(manifest.id).second) issues.push_back({name,ErrorCode::AlreadyExists,"Duplicate manifest id: "+manifest.id});
                models.push_back({{modelUri(manifest.id),manifest},io::text(path),io::text(path/io::path(manifest.entryPoint))});
            }catch(const Error& error){issues.push_back({name,error.code(),error.what()});}
            catch(const std::exception& error){issues.push_back({name,ErrorCode::StorageFailure,error.what()});}
        }
        return models;
    }
    ResolvedModel find(const std::string& uri)
    {
        const auto id = modelId(uri);
        std::vector<CatalogIssue> issues;
        std::optional<ResolvedModel> found;
        for (auto& model : scan(issues)) {
            if (model.record.manifest.id != id) continue;
            require(!found.has_value(), ErrorCode::AlreadyExists, std::string("Ambiguous model URI: duplicate manifest id"));
            found = std::move(model);
        }
        require(found.has_value(), ErrorCode::NotFound, std::string("Model is not installed; inspect models.list issues for invalid packages"));
        return std::move(*found);
    }
};
ModelCatalog::ModelCatalog(std::string directory) : d(std::make_unique<Impl>(std::move(directory))) {}
ModelCatalog::~ModelCatalog() = default;
ModelListing ModelCatalog::list()
{
    ModelListing listing;
    for (const auto& model : d->scan(listing.issues)) listing.models.push_back(model.record);
    return listing;
}
ResolvedModel ModelCatalog::resolve(const std::string& uri) { return d->find(uri); }
ModelVerification ModelCatalog::verify(const std::string& uri, const CancellationToken& token)
{
    token.throwIfCancelled();
    const auto model = d->find(uri);
    try { return inspect(model.directory, model.record.manifest, token); }
    catch (const Error& error) {
        if (error.code() == ErrorCode::Cancelled) throw;
        return {uri, false, 0, 0, {std::string(error.what())}};
    }
}
ModelRecord ModelCatalog::install(const std::string& packageDirectory, const CancellationToken& token)
{
    token.throwIfCancelled();
    const auto source=io::path(packageDirectory);
    require(io::ordinary(source,true),ErrorCode::InvalidArgument,"Installation requires a local package directory");
    const auto canonical=fs::canonical(source);
    const auto sourcePath=io::text(canonical);
    auto manifest=readManifest(sourcePath);
    d->own();
    const auto root=io::path(d->root);
    for(auto path=root;;path=path.parent_path()){
        require(!fs::equivalent(path,canonical),ErrorCode::InvalidArgument,"Models storage must not be inside the installation source");
        if(path==path.root_path())break;
    }
    std::vector<CatalogIssue> issues;
    for(const auto& model:d->scan(issues))require(model.record.manifest.id!=manifest.id,ErrorCode::AlreadyExists,"Model id is already installed");
    const auto destination=root/io::path(manifest.id);
    require(fs::symlink_status(destination).type()==fs::file_type::not_found,ErrorCode::AlreadyExists,"Installation directory already exists");
    provider::TemporaryDirectory staging(root);
    std::vector<ModelFile> inventory;
    const auto result=inspect(sourcePath,manifest,token,&inventory,io::text(staging.path()));
    require(result.valid,ErrorCode::IntegrityFailure,ii::core::join_fields(result.issues,"; "));
    manifest.files=std::move(inventory);
    manifest=parseModelManifest(manifestObject(manifest));
    require(!manifest.files.empty(),ErrorCode::InvalidManifest,"Empty model package");
    const auto bytes=ii::json::serialize(manifestObject(manifest));
    require(bytes.size()<=maxManifestBytes,ErrorCode::ResourceLimit,"Generated manifest exceeds 4 MiB");
    provider::File::create(staging.path()/"manifest.json",bytes);
    const auto copied=inspect(io::text(staging.path()),manifest,token);
    require(copied.valid,ErrorCode::IntegrityFailure,"Copied package verification failed: "+ii::core::join_fields(copied.issues,"; "));
    token.throwIfCancelled();
    std::error_code ec;
    fs::rename(staging.path(),destination,ec);
    require(!ec,ErrorCode::StorageFailure,"Cannot publish staged model directory");
    staging.release();
    return {modelUri(manifest.id),manifest};
}
void ModelCatalog::remove(const std::string& uri) {
    const auto model=d->find(uri);
    provider::TemporaryDirectory trash(io::path(d->root));
    std::error_code ec;
    fs::rename(io::path(model.directory),trash.path()/"package",ec);
    require(!ec,ErrorCode::StorageFailure,"Cannot detach model directory for removal");
    fs::remove_all(trash.path(),ec);
    auto path=io::text(trash.path());
    trash.release();
    require(!ec,ErrorCode::StorageFailure,"Model detached, but removal is incomplete at "+path);
}
} // namespace iiLocalLLM
