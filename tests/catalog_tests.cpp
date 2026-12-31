#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <algorithm>
#include "native_link.h"
#include <iiLocalLLM.h>
#include "CTestSupport.h"

using namespace iiLocalLLM;
namespace {
ii::json::Object minimal(const std::string& id = std::string("qwen3-8b-q4"))
{
    return {{"id", id}, {"architecture", "qwen3"}, {"format", "gguf"}, {"quantization", "Q4_K_M"},
        {"context_length", 32768}, {"capabilities", ii::json::Array{"text-generation", "chat", "tool-calling"}}};
}
void write(const std::string& path, const std::string& bytes)
{
    auto location=iiFileProvider::fsio::path(path);
    iiFileProvider::native::File::createDirectories(location.parent_path());
    iiFileProvider::native::File::write(location,bytes);
}
std::string package(const std::string& directory, const ii::json::Object& manifest = minimal())
{
    write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(directory)/"manifest.json"), ii::json::serialize(manifest));
    write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(directory)/"model.gguf"), std::string("GGUF-test-fixture"));
    write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(directory)/"tokenizer/vocab.json"), std::string("{}"));
    return directory;
}
}
class CatalogTests {
public:
    void minimalManifestAndCanonicalUri()
    {
        const auto m = parseModelManifest(minimal());
        CTEST_COMPARE(m.id, std::string("qwen3-8b-q4"));
        CTEST_COMPARE(m.entryPoint, std::string("model.gguf"));
        CTEST_COMPARE(m.contextLength, 32768);
        CTEST_CHECK(m.files.empty());
        CTEST_CHECK(std::ranges::contains(m.capabilities, "tool-calling"));
        CTEST_COMPARE(modelId(modelUri(m.id)), m.id);
        for (const std::string uri : {"qwen3-8b-q4", "/model.gguf", "model://../secret", "model://id/path", "model://id?x=1", "model://id#x", "model://%69d", "model://ID", "model://id:42", "model://con"})
            CTEST_THROWS(Error, modelId(uri));
    }
    void invalidManifestsAreRejected()
    {
        for (const std::string key : {"id", "architecture", "format", "quantization", "context_length", "capabilities"}) {
            auto object = minimal(); object.erase(key);
            CTEST_THROWS(Error, parseModelManifest(object));
        }
        for (const auto& patch : std::vector<ii::json::Object>{{{"context_length", 2.5}}, {{"context_length", 0}}, {{"schema_version", 2}},
            {{"runtime", "llama.cpp"}}, {{"entry_point", "../model.gguf"}}, {{"entry_point", "/model.gguf"}},
            {{"entry_point", "C:\\model.gguf"}}, {{"capabilities", ii::json::Array{"chat", "chat"}}}}) {
            auto object = minimal();
            for (auto it = patch.begin(); it != patch.end(); ++it) object.set(it->first, it->second);
            CTEST_THROWS(Error, parseModelManifest(object));
        }
        auto custom = minimal(); custom["format"] = "safetensors"; custom["entry_point"] = "model.safetensors";
        CTEST_COMPARE(parseModelManifest(custom).format, std::string("safetensors"));
        for (const auto& name : {"model.onnx", "MODEL.ONNX"}) {
            auto invalid = custom; invalid["entry_point"] = name;
            CTEST_THROWS(Error, parseModelManifest(invalid));
            invalid = minimal(); invalid["projector"] = name;
            CTEST_THROWS(Error, parseModelManifest(invalid));
            invalid = minimal(); invalid["files"] = ii::json::Array{ii::json::Object{{"path", name}, {"size", 1}, {"sha256", std::string(64, 'a')}}};
            CTEST_THROWS(Error, parseModelManifest(invalid));
        }
        auto onnx = custom; onnx["format"] = "onnx";
        CTEST_THROWS(Error, parseModelManifest(onnx));
    }
    void installRejectsUnlistedOnnxWithoutChangingSource() {
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path()); CTEST_CHECK(root.isValid());
        const auto source = package(iiFileProvider::fsio::text(root.path()/"source"));
        write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(source)/"nested/unsafe.ONNX"), "fixture");
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        CTEST_THROWS(Error, catalog.install(source));
        CTEST_CHECK(std::filesystem::exists(iiFileProvider::fsio::text(iiFileProvider::fsio::path(source)/"model.gguf")));
        CTEST_CHECK(std::filesystem::exists(iiFileProvider::fsio::text(iiFileProvider::fsio::path(source)/"nested/unsafe.ONNX")));
        CTEST_CHECK(!std::filesystem::exists(iiFileProvider::fsio::text(root.path()/"Models/qwen3-8b-q4")));
    }
    void projectorIsPackageOwnedAndIntegrityChecked() {
        auto manifest=minimal();manifest["projector"]="mmproj.gguf";
        CTEST_COMPARE(manifestObject(parseModelManifest(manifest))["projector"],"mmproj.gguf");
        for(const auto& value:std::vector<std::string>{"../mmproj.gguf","/mmproj.gguf","model.gguf"}) {
            auto invalid=manifest;invalid["projector"]=value;CTEST_THROWS(Error,parseModelManifest(invalid));
        }
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path());CTEST_CHECK(root.isValid());
        const auto source=package(iiFileProvider::fsio::text(root.path()/"package"));
        write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(source)/"manifest.json"),ii::json::serialize(manifest));
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        CTEST_THROWS(Error,catalog.install(source));
        write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(source)/"mmproj.gguf"),"GGUF-projector-fixture");
        const auto installed=catalog.install(source);CTEST_CHECK(catalog.verify(installed.uri).valid);
        const auto resolved=catalog.resolve(installed.uri);CTEST_COMPARE(resolved.record.manifest.projector,"mmproj.gguf");
        write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(resolved.directory)/"mmproj.gguf"),"GGUF-tampered-projector");
        CTEST_CHECK(!catalog.verify(installed.uri).valid);
    }
    void installVerifyResolvePersistAndRemove()
    {
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path()); CTEST_CHECK(root.isValid());
        const auto source = package(iiFileProvider::fsio::text(root.path()/"source/qwen3-8b"));
        const auto storage = iiFileProvider::fsio::text(root.path()/"Models");
        const auto uri = std::string("model://qwen3-8b-q4");
        {
            ModelCatalog catalog(storage);
            const auto installed = catalog.install(source);
            CTEST_COMPARE(installed.uri, uri);
            CTEST_COMPARE(installed.manifest.files.size(), 2);
            CTEST_COMPARE(catalog.list().models.size(), 1);
            CTEST_CHECK(catalog.list().issues.empty());
            const auto verified = catalog.verify(uri);
            CTEST_CHECK(verified.valid); CTEST_COMPARE(verified.checkedFiles, 2); CTEST_COMPARE(verified.checkedBytes, std::int64_t(19));
            const auto resolved = catalog.resolve(uri);
            CTEST_COMPARE(resolved.entryPath, storage + std::string("/qwen3-8b-q4/model.gguf"));
            CTEST_CHECK(!modelRecordObject(installed).contains("path"));
            CTEST_THROWS(Error, catalog.install(source));
            ModelCatalog competing(storage);
            CTEST_THROWS(Error, competing.resolve(uri));
        }
        ModelCatalog catalog(storage);
        CTEST_CHECK(catalog.verify(uri).valid); // Survives object/process lifetimes with no in-memory registry.
        std::filesystem::rename(iiFileProvider::fsio::path(storage)/"qwen3-8b-q4",iiFileProvider::fsio::path(storage)/"qwen3-8b");
        CTEST_CHECK(std::filesystem::is_directory(iiFileProvider::fsio::path(storage)/"qwen3-8b"));
        CTEST_CHECK(catalog.resolve(uri).directory.ends_with("/qwen3-8b")); // Identity comes from manifest, not folder name.
        catalog.remove(uri);
        CTEST_CHECK(catalog.list().models.empty());
        CTEST_CHECK(std::filesystem::exists(iiFileProvider::fsio::path(source)/"model.gguf"));
        CTEST_THROWS(Error, catalog.resolve(uri));
    }
    void integrityDetectsChangedMissingAndUnlistedFiles()
    {
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path()); CTEST_CHECK(root.isValid());
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        const auto installed = catalog.install(package(iiFileProvider::fsio::text(root.path()/"source")));
        const auto resolved = catalog.resolve(installed.uri);
        write(resolved.entryPath, std::string("GGUF-tampered!!!!"));
        CTEST_CHECK(!catalog.verify(installed.uri).valid);
        write(resolved.entryPath, std::string("GGUF-test-fixture"));
        CTEST_CHECK(std::filesystem::remove(iiFileProvider::fsio::text(iiFileProvider::fsio::path(resolved.directory)/"tokenizer/vocab.json")));
        CTEST_CHECK(!catalog.verify(installed.uri).valid);
        write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(resolved.directory)/"tokenizer/vocab.json"), std::string("{}"));
        write(iiFileProvider::fsio::text(iiFileProvider::fsio::path(resolved.directory)/"extra.bin"), std::string("extra"));
        CTEST_CHECK(!catalog.verify(installed.uri).valid);
        catalog.remove(installed.uri); // Broken weights remain removable.
        CTEST_CHECK(catalog.list().models.empty());
    }
    // iiFileProvider keeps an empty, stable lock inode next to an atomic
    // manifest write. It is provider state, while nonempty or redirected
    // entries must never be hidden from package integrity checks.
    void providerTemporarySentinelIsNotModelPayload()
    {
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path()); CTEST_CHECK(root.isValid());
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        const auto installed = catalog.install(package(iiFileProvider::fsio::text(root.path()/"source")));
        const auto directory = catalog.resolve(installed.uri).directory;
        const auto sentinel = iiFileProvider::fsio::text(iiFileProvider::fsio::path(directory)/".iisacc-temporary.lock");
        // Exercise previously published packages carrying an empty atomic-write sentinel.
        if(!std::filesystem::exists(sentinel))write(sentinel,"");
        CTEST_CHECK(std::filesystem::is_regular_file(sentinel));
        CTEST_COMPARE(std::filesystem::file_size(sentinel),std::uintmax_t(0));
        CTEST_CHECK(catalog.verify(installed.uri).valid);
        write(sentinel, "unexpected payload");
        CTEST_CHECK(!catalog.verify(installed.uri).valid);
#if defined(__unix__) || defined(__APPLE__)
        CTEST_CHECK(std::filesystem::remove(sentinel));
        write(iiFileProvider::fsio::text(root.path()/"outside.txt"), "outside");
        CTEST_CHECK(createNativeTestLink(iiFileProvider::fsio::text(root.path()/"outside.txt"), sentinel));
        CTEST_CHECK(!catalog.verify(installed.uri).valid);
        CTEST_CHECK(std::filesystem::remove(sentinel));
#endif
        catalog.remove(installed.uri);
    }
    void expectedHashesAndInterruptedInstallationNeverPublish()
    {
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path()); CTEST_CHECK(root.isValid());
        auto m = minimal();
        m["files"] = ii::json::Array{ii::json::Object{{"path", "model.gguf"}, {"size", 17}, {"sha256", std::string(64, char('0'))}}};
        const auto source = package(iiFileProvider::fsio::text(root.path()/"source"), m);
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        CTEST_THROWS(Error, catalog.install(source));
        CTEST_CHECK(catalog.list().models.empty());
        for(const auto& entry:std::filesystem::directory_iterator(root.path()/"Models")){
            CTEST_CHECK(!entry.path().filename().string().starts_with(".iisacc-native-directory-"));
            CTEST_CHECK(!entry.path().filename().string().starts_with(".install-"));
        }
        CancellationToken token; token.cancel();
        CTEST_THROWS(Error, catalog.install(package(iiFileProvider::fsio::text(root.path()/"other")), token));
        CTEST_CHECK(catalog.list().models.empty());
    }
    void metadataProblemsAreVisibleAndDoNotHideOtherModels()
    {
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path()); CTEST_CHECK(root.isValid());
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        const auto installed = catalog.install(package(iiFileProvider::fsio::text(root.path()/"source")));
        write(iiFileProvider::fsio::text(root.path()/"Models/broken/manifest.json"), std::string("not json"));
        CTEST_COMPARE(catalog.list().models.size(), 1);
        CTEST_COMPARE(catalog.list().issues.size(), 1);
        CTEST_COMPARE(catalog.resolve(installed.uri).record.uri, installed.uri);
        write(iiFileProvider::fsio::text(root.path()/"Models/duplicate/manifest.json"), ii::json::serialize(manifestObject(installed.manifest)));
        CTEST_THROWS(Error, catalog.resolve(installed.uri));
        CTEST_CHECK(!catalog.list().issues.empty());
    }
    void mlxDirectoryAndDeclaredFormat()
    {
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path()); CTEST_CHECK(root.isValid());
        auto m = minimal("mlx-fixture"); m["format"] = "mlx"; m["quantization"] = "4bit";
        const auto source = iiFileProvider::fsio::text(root.path()/"source");
        write(source + "/manifest.json", ii::json::serialize(m));
        write(source + "/config.json", "{}"); write(source + "/tokenizer.json", "{}"); write(source + "/model.safetensors", "fixture");
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        const auto installed = catalog.install(source);
        CTEST_COMPARE(installed.manifest.entryPoint, std::string("."));
        CTEST_CHECK(catalog.verify(installed.uri).valid);
        auto gguf = minimal("bad-format");
        package(iiFileProvider::fsio::text(root.path()/"bad"), gguf);
        write(iiFileProvider::fsio::text(root.path()/"bad/model.gguf"), "not a GGUF file");
        CTEST_THROWS(Error, catalog.install(iiFileProvider::fsio::text(root.path()/"bad")));
    }
    void nestedStorageMarkersAreNotPayloads()
    {
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path());
        const auto source=package(iiFileProvider::fsio::text(root.path()/"nested"));
        const auto marker=root.path()/"nested/tokenizer/.iisacc-temporary.lock";
        iiFileProvider::native::File::write(marker,"untrusted bytes");
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        CTEST_THROWS(Error,catalog.install(source));
        CTEST_CHECK(!std::filesystem::exists(root.path()/"Models/qwen3-8b-q4"));
        CTEST_CHECK(iiFileProvider::native::File::read(marker)=="untrusted bytes");
    }
    void symlinksAndManifestTraversalAreRejected()
    {
        auto m = minimal();
        m["files"] = ii::json::Array{ii::json::Object{{"path", "../outside"}, {"size", 1}, {"sha256", std::string(64, char('0'))}}};
        CTEST_THROWS(Error, parseModelManifest(m));
#if defined(__unix__) || defined(__APPLE__)
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path()); CTEST_CHECK(root.isValid());
        const auto source = package(iiFileProvider::fsio::text(root.path()/"source"));
        write(iiFileProvider::fsio::text(root.path()/"outside/keep.txt"), "keep");
        CTEST_CHECK(createNativeTestLink(iiFileProvider::fsio::text(root.path()/"outside"), source + "/linked"));
        ModelCatalog catalog(iiFileProvider::fsio::text(root.path()/"Models"));
        CTEST_THROWS(Error, catalog.install(source));
        CTEST_CHECK(std::filesystem::exists(root.path()/"outside/keep.txt"));
        CTEST_CHECK(std::filesystem::remove(source + "/linked"));
        const auto installed = catalog.install(source);
        CTEST_CHECK(createNativeTestLink(iiFileProvider::fsio::text(root.path()/"outside"), catalog.resolve(installed.uri).directory + "/linked"));
        CTEST_CHECK(!catalog.verify(installed.uri).valid);
        catalog.remove(installed.uri);
        CTEST_CHECK(std::filesystem::exists(root.path()/"outside/keep.txt"));
#endif
    }
};
int main(int argc, char** argv)
{
    
    iillm_ctest::CTestRunner runner;
    CatalogTests tests;
    runner.run("minimalManifestAndCanonicalUri", [&] { tests.minimalManifestAndCanonicalUri(); });
    runner.run("invalidManifestsAreRejected", [&] { tests.invalidManifestsAreRejected(); });
    runner.run("installRejectsUnlistedOnnxWithoutChangingSource", [&] { tests.installRejectsUnlistedOnnxWithoutChangingSource(); });
    runner.run("projectorIsPackageOwnedAndIntegrityChecked", [&] { tests.projectorIsPackageOwnedAndIntegrityChecked(); });
    runner.run("installVerifyResolvePersistAndRemove", [&] { tests.installVerifyResolvePersistAndRemove(); });
    runner.run("integrityDetectsChangedMissingAndUnlistedFiles", [&] { tests.integrityDetectsChangedMissingAndUnlistedFiles(); });
    runner.run("providerTemporarySentinelIsNotModelPayload", [&] { tests.providerTemporarySentinelIsNotModelPayload(); });
    runner.run("expectedHashesAndInterruptedInstallationNeverPublish", [&] { tests.expectedHashesAndInterruptedInstallationNeverPublish(); });
    runner.run("metadataProblemsAreVisibleAndDoNotHideOtherModels", [&] { tests.metadataProblemsAreVisibleAndDoNotHideOtherModels(); });
    runner.run("mlxDirectoryAndDeclaredFormat", [&] { tests.mlxDirectoryAndDeclaredFormat(); });
    runner.run("nestedStorageMarkersAreNotPayloads", [&] { tests.nestedStorageMarkersAreNotPayloads(); });
    runner.run("symlinksAndManifestTraversalAreRejected", [&] { tests.symlinksAndManifestTraversalAreRejected(); });
    return runner.result();
}
