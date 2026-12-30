#pragma once
// Thread type used by the codecs. Define CODEC_NO_THREADS for targets without threads (for example a
// WebAssembly build for pages that are not cross-origin isolated): work then runs inline, one worker at
// a time. hardware_concurrency() reports 1 there, so the wavefront loops never wait on another worker.
#include <functional>
#include <thread>
#include <utility>

namespace codec_rt {
#if defined(CODEC_NO_THREADS)
class thread {
public:
    thread() = default;
    template <typename F, typename... Args>
    explicit thread(F&& f, Args&&... args) { std::invoke(std::forward<F>(f), std::forward<Args>(args)...); }
    void join() {}
    static unsigned hardware_concurrency() { return 1; }
};
#else
using thread = std::thread;
#endif
} // namespace codec_rt
