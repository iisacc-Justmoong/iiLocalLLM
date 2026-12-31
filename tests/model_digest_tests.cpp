#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <string>
#include <string_view>
#include <cstdint>
#include <filesystem>
#include <iiFileProviderNativeDevice.h>
#include "ModelDigest.h"
#include "ModelReadAhead.h"
#include <algorithm>
#include <iostream>
using iiLocalLLM::detail::ModelDigest;
int main() {
    struct Vector {std::string text;std::string expected;};
    const Vector vectors[]{
        {{},"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc","ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {std::string(1000000,'a'),"cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"}};
    for(const auto& vector:vectors) {
        ModelDigest whole;whole.addData(vector.text);
        if(ii::core::encode_hex(whole.result())!=vector.expected||ii::core::encode_hex(whole.result())!=vector.expected)return 1;
        for(const std::size_t block:{std::size_t(1),std::size_t(31),std::size_t(65536)}) {
            ModelDigest chunked;
            for(std::size_t offset=0;offset<vector.text.size();offset+=block)
                chunked.addData(std::string_view(vector.text).substr(offset,std::min(block,vector.text.size()-offset)));
            if(ii::core::encode_hex(chunked.result())!=vector.expected)return 2;
        }
    }
    ModelDigest continued;continued.addData("a");(void)continued.result();continued.addData("bc");
    if(ii::core::encode_hex(continued.result())!=vectors[1].expected)return 3;
    iiFileProvider::native::TemporaryDirectory directory(std::filesystem::temp_directory_path());
    iiFileProvider::native::Device file(false);
    file.open(directory.path()/"payload",{.read=true,.write=true,.exclusive=true});
    if(!file.isOpen())return 4;
    const std::string payload(2*iiLocalLLM::detail::ModelReadAhead::windowBytes+17,'x');
    if(file.write(payload.data(),payload.size())!=payload.size())return 5;
    file.flush();
    if(!file.seek(0))return 5;
    iiLocalLLM::detail::ModelReadAhead readAhead(file);ModelDigest hinted;
    // The read-ahead policy only borrows a descriptor and size.
    struct IndependentDevice {
        iiFileProvider::native::Device &file;
        bool isOpen() const { return file.isOpen(); }
        int handle() const { return file.handle(); }
        std::int64_t size() const { return file.size(); }
    } independent{file};
    iiLocalLLM::detail::ModelReadAhead providerReadAhead(independent);
    for(std::int64_t offset=0;offset<payload.size();) {
        const auto before=file.pos();readAhead.prepare(offset);providerReadAhead.prepare(offset);if(file.pos()!=before)return 6;
        std::string bytes(1024*1024,'\0');auto count=file.read(bytes.data(),bytes.size());if(count<=0)return 7;bytes.resize(count);
        hinted.addData(bytes);offset+=bytes.size();
    }
    if(ii::core::encode_hex(hinted.result())!=iiFileProvider::native::sha256(payload))return 8;
    readAhead.prepare(-1);readAhead.prepare(payload.size());file.close();readAhead.prepare(0);providerReadAhead.prepare(0);
    std::cout<<"Complete SHA-256 vectors and streaming boundaries verified\n";
}
