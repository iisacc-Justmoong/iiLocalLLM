#pragma once
#include <cstdint>

#include <algorithm>
#include <functional>
#ifdef __APPLE__
#include <fcntl.h>
#endif

namespace iiLocalLLM::detail {
// An optional kernel I/O hint. Reads, hashes, cancellation and file ownership
// remain with the caller; an unsupported hint falls back to ordinary reads.
class ModelReadAhead final {
public:
    static constexpr std::int64_t windowBytes=8*1024*1024;
    // The caller retains the open file for this helper's lifetime. The file
    // borrows the native descriptor for page hints. Reads and checksums remain
    // correct when the operating system rejects a hint.
    template<class File> explicit ModelReadAhead(const File& file)
        : handle_([&file] { return file.isOpen() ? file.handle() : -1; }),size_(file.size()) {}
    void prepare(std::int64_t position) {
#ifdef __APPLE__
        if(disabled_||position<0||position>=size_||position<next_)return;
        const auto descriptor=handle_();if(descriptor<0)return;
        radvisory advice{};advice.ra_offset=position;
        advice.ra_count=static_cast<int>(std::min(windowBytes,size_-position));
        if(fcntl(descriptor,F_RDADVISE,&advice)<0){disabled_=true;return;}
        next_=position+std::min(windowBytes/2,size_-position);
#else
        (void)position;
#endif
    }
private:
    std::function<int()> handle_;std::int64_t size_=0,next_=0;bool disabled_=false;
};
}
