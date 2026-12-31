#pragma once
#include <FileOperations.h>
inline bool createNativeTestLink(const std::string& source,const std::string& destination){
    auto path=iiFileProvider::fsio::path(source), link=iiFileProvider::fsio::path(destination);
    std::error_code error;
    if(std::filesystem::is_directory(path))std::filesystem::create_directory_symlink(path,link,error);
    else std::filesystem::create_symlink(path,link,error);
    return !error;
}
inline bool removeNativeTestLink(const std::string& link){
    return std::filesystem::remove(iiFileProvider::fsio::path(link));
}
