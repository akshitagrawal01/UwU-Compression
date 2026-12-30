#pragma once
// Threads, planes and the rolling row buffers of the lossy codec.

#include "codec6_kernels.hpp"
#include "codec_thread.hpp"
#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

namespace codec6 {

// Threads for a job of n parts: at most `want`, and no more than the CPU has. Never changes any result.
inline int worker_count(int want, int n) {
    const int hw = int(codec_rt::thread::hardware_concurrency());
    return std::max(1, std::min({want, n, hw > 0 ? hw : 8}));
}

// Jobs with dependencies, run by a few threads. Of the jobs that can start, the lowest priority number goes
// first. A running job may wait for the progress of another one only if that one has already started.
class JobGraph {
public:
    int add(int priority, std::function<void(int)> f) {
        jobs_.push_back({std::move(f), {}, 0, priority});
        return int(jobs_.size()) - 1;
    }
    void after(int job, int earlier) {
        if (job == earlier) throw std::logic_error("Job depends on itself");
        jobs_[size_t(earlier)].next.push_back(job); ++jobs_[size_t(job)].need;
    }
    void hold(int job) { ++jobs_[size_t(job)].need; }  // until release() is called from a running job
    void release(int job) {
        std::lock_guard<std::mutex> lock(mutex_);
        ready(job);
        wake_.notify_one();
    }

    // Waits until p reaches v.
    void wait(const std::atomic<int>& p, int v) {
        for (int spins = 0; p.load(std::memory_order_acquire) < v; ++spins) {
            if (stop_.load(std::memory_order_relaxed)) throw std::runtime_error("Another worker failed");
#if defined(__x86_64__) || defined(_M_X64)
            if (spins < 256) { __builtin_ia32_pause(); continue; }
#endif
            std::this_thread::yield();
        }
    }

    // Runs everything and passes on the first exception. The function of a job gets the worker's number.
    void run(int workers) {
        left_ = int(jobs_.size());
        for (int i = 0; i < left_; ++i) if (jobs_[size_t(i)].need == 0) queue_.push({jobs_[size_t(i)].priority, i});
        std::vector<codec_rt::thread> th;
        try {
            for (int w = 1; w < workers; ++w) th.emplace_back([this, w] { work(w); });
        } catch (const std::system_error&) {
            // out of threads: the ones that started do all the work
        }
        work(0);
        for (auto& t : th) t.join();
        if (error_) std::rethrow_exception(error_);
    }

private:
    struct Job { std::function<void(int)> f; std::vector<int> next; int need; int priority; };

    void ready(int job) { if (--jobs_[size_t(job)].need == 0) queue_.push({jobs_[size_t(job)].priority, job}); }

    void work(int w) {
        std::unique_lock<std::mutex> lock(mutex_);
        while (left_ > 0 && !stop_) {
            if (queue_.empty()) {
                if (running_ == 0) { fail(std::make_exception_ptr(std::logic_error("Circular jobs"))); return; }
                wake_.wait(lock);
                continue;
            }
            const int j = queue_.top().second;
            queue_.pop();
            ++running_;
            lock.unlock();
            std::exception_ptr e;
            try { jobs_[size_t(j)].f(w); } catch (...) { e = std::current_exception(); }
            lock.lock();
            --running_;
            if (e) { fail(e); return; }
            const size_t before = queue_.size();
            for (int n : jobs_[size_t(j)].next) ready(n);
            if (--left_ == 0) wake_.notify_all();
            else for (size_t k = before + 1; k < queue_.size(); ++k) wake_.notify_one();  // this worker takes one
        }
    }
    void fail(std::exception_ptr e) {
        if (!error_) error_ = e;
        stop_ = true;
        wake_.notify_all();
    }

    std::vector<Job> jobs_;
    std::priority_queue<std::pair<int, int>, std::vector<std::pair<int, int>>, std::greater<>> queue_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::atomic<bool> stop_{false};
    std::exception_ptr error_;
    int left_ = 0, running_ = 0;
};

// Calls f(worker, i) for i = 0..n-1 on several threads.
template <class F>
void parallel_for(int threads, int n, F f) {
    const int nw = worker_count(threads, n);
    if (nw == 1) { for (int i = 0; i < n; ++i) f(0, i); return; }
    JobGraph g;
    for (int i = 0; i < n; ++i) g.add(i, [&f, i](int w) { f(w, i); });
    g.run(nw);
}

constexpr int SIDE_PAD = 16;  // columns left and right of a plane

// Repeats the first and the last pixel of n rows into the padding.
inline void pad_sides(float* p, int stride, int W, int n) {
    for (int r = 0; r < n; ++r, p += stride) {
        std::fill_n(p - SIDE_PAD, SIDE_PAD, p[0]);
        std::fill_n(p + W, SIDE_PAD, p[W - 1]);
    }
}
// Copies the padded row src to n rows starting at dst.
inline void repeat_row(const float* src, float* dst, int stride, int n) {
    for (int r = 0; r < n; ++r) std::memcpy(dst + ptrdiff_t(r) * stride - SIDE_PAD, src - SIDE_PAD, size_t(stride) * sizeof(float));
}

// A whole plane with padding, for the encoder.
struct Plane {
    int H = 0, W = 0, stride = 0;
    std::vector<float> buf;

    void init(int h, int w) {
        H = h; W = w; stride = w + 2 * SIDE_PAD;
        buf.assign(size_t(h + 2 * FILTER_PAD) * stride, 0.0f);
    }
    float* at(int y, int x) { return buf.data() + ptrdiff_t(y + FILTER_PAD) * stride + SIDE_PAD + x; }
    const float* at(int y, int x) const { return const_cast<Plane*>(this)->at(y, x); }
    void pad() {
        pad_sides(at(0, 0), stride, W, H);
        repeat_row(at(0, 0), at(-FILTER_PAD, 0), stride, FILTER_PAD);
        repeat_row(at(H - 1, 0), at(H, 0), stride, FILTER_PAD);
    }
};

// The last few CTU rows of a plane. Row k lives in slot k mod slots; the lines next to the first and the last
// slot repeat those on the other side, so that every row can read a few lines above and below itself.
struct Ring {
    int n = 0, W = 0, stride = 0, slots = 0, above = 0;
    std::unique_ptr<float[]> buf;

    void init(int rows, int w, int want_slots, int lines_above) {
        n = rows; W = w; stride = w + 2 * SIDE_PAD; slots = std::min(rows, want_slots); above = lines_above;
        buf.reset(new float[(size_t(slots) * 64 + above + FILTER_PAD) * size_t(stride)]);
    }
    float* row(int k) { return buf.get() + (size_t(k % slots) * 64 + above) * stride + SIDE_PAD; }
    float* line(int y) { return row(y >> 6) + ptrdiff_t(y & 63) * stride; }

    // Repeats columns [x, x + w) of the last lines of row k above the first slot, if row k + 1 goes there.
    void mirror_bottom(int k, int x, int w) {
        if (k % slots != slots - 1 || k + 1 >= n) return;
        const float* s = row(k) + ptrdiff_t(64 - above) * stride + x;
        float* d = row(0) - ptrdiff_t(above) * stride + x;
        for (int r = 0; r < above; ++r) std::memcpy(d + ptrdiff_t(r) * stride, s + ptrdiff_t(r) * stride, size_t(w) * sizeof(float));
    }
    // Makes a finished row readable for the filters: borders of the picture and lines beyond the slots.
    void finish(int k) {
        float* p = row(k);
        pad_sides(p, stride, W, 64);
        if (k == 0) repeat_row(p, p - ptrdiff_t(FILTER_PAD) * stride, stride, FILTER_PAD);
        else if (k % slots == 0)
            std::memcpy(row(slots - 1) + ptrdiff_t(64) * stride - SIDE_PAD, p - SIDE_PAD, size_t(FILTER_PAD) * stride * sizeof(float));
        if (k == n - 1) repeat_row(p + ptrdiff_t(63) * stride, p + ptrdiff_t(64) * stride, stride, FILTER_PAD);
        mirror_bottom(k, -SIDE_PAD, SIDE_PAD);
        mirror_bottom(k, W, SIDE_PAD);
    }
};

} // namespace codec6
