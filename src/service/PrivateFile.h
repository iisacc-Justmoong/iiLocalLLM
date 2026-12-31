#pragma once
#include <iiFileProviderNativeDevice.h>
#include <FileOperations.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace iiLocalLLMClient {
/// Credentials stay out of argv, prompts and diagnostics. Validate the
/// opened descriptor and bound reads even if the file grows concurrently.
[[nodiscard]] inline std::string readPrivateFile(const std::string& name,std::int64_t maximum=65536){
    const auto path=iiFileProvider::fsio::path(name);
    if(maximum<=0 || !iiFileProvider::fsio::ordinary(path))
        throw std::runtime_error("Credential file must be an existing regular file, not a symlink");
    iiFileProvider::native::Device file(false);
    file.open(path,{.read=true,.noFollow=true});
#ifndef _WIN32
    struct stat state{};
    if(::fstat(file.handle(),&state) || !S_ISREG(state.st_mode) || state.st_uid!=::geteuid() || (state.st_mode&0077))
        throw std::runtime_error("Credential file must be owned by the current user and private (chmod 600)");
#endif
    auto size=file.size();
    if(size<=0 || size>maximum)throw std::runtime_error("Credential file is empty, unreadable or too large");
    std::string bytes(size,'\0');
    char last;
    if(file.read(bytes.data(),size)!=size || file.read(&last,1)!=0)
        throw std::runtime_error("Credential file changed or is unreadable");
    return bytes;
}
}
