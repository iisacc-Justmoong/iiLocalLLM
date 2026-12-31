#pragma once
#include <openssl/evp.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace iiLocalLLM::detail {
/// Hash the complete byte stream without copying the file into memory.
/// Contexts are confined to one catalog operation. Taking a snapshot does
/// not consume the running state, including after an empty update.
class ModelDigest final {
    using State=std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)>;
    State state_{EVP_MD_CTX_new(),EVP_MD_CTX_free};
public:
    ModelDigest(){
        if(!state_ || EVP_DigestInit_ex(state_.get(),EVP_sha256(),nullptr)!=1)
            throw std::runtime_error("Model digest initialization failed");
    }
    void addData(std::string_view bytes){
        if(EVP_DigestUpdate(state_.get(),bytes.data(),bytes.size())!=1)
            throw std::runtime_error("Model digest update failed");
    }
    [[nodiscard]] std::string result() const {
        State copy(EVP_MD_CTX_new(),EVP_MD_CTX_free);
        std::string bytes(32,'\0');
        unsigned size=0;
        if(!copy || EVP_MD_CTX_copy_ex(copy.get(),state_.get())!=1 ||
            EVP_DigestFinal_ex(copy.get(),reinterpret_cast<unsigned char*>(bytes.data()),&size)!=1 ||
            size!=bytes.size()) throw std::runtime_error("Model digest snapshot failed");
        return bytes;
    }
};
}
