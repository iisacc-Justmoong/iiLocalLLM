#pragma once
#include <FileOperations.h>
#include <cstdlib>
#include <stdexcept>
namespace iiLocalLLMClient {
/// Normalize the explicit CLI option or environment override only at the
/// host boundary. The stream itself never searches for another endpoint.
inline std::filesystem::path socketPath(std::string_view name){
    auto path=iiFileProvider::fsio::path(name);
#ifndef _WIN32
    if(path.is_relative())path=std::filesystem::temp_directory_path()/path;
#endif
    return path.lexically_normal();
}
inline std::string defaultEndpoint(){
    if(const auto* p=std::getenv("IILLM_SOCKET");p && *p)return p;
#ifdef _WIN32
    const auto* home=std::getenv("USERPROFILE");
#else
    const auto* home=std::getenv("HOME");
#endif
    if(!home || !*home)throw std::runtime_error("Provide --socket or set a home directory");
    const auto owner=iiFileProvider::fsio::text(iiFileProvider::fsio::path(home));
    const auto name="iiLocalLLMD-"+iiFileProvider::native::sha256(owner).substr(0,12);
#ifdef _WIN32
    return name;
#else
    return iiFileProvider::fsio::text(socketPath(name+".sock"));
#endif
}
}
