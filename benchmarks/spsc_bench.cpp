// spsc_bench.cpp
// Benchmarks SPSCDisruptor against mutex-based queues, plus ablations that
// remove one design choice at a time (cached cursors, cache-line padding).
//
// Build with CMake: configure with -DBUILD_BENCHMARKS=ON -DCMAKE_BUILD_TYPE=Release
// Or directly (from repo root):
//   g++ -std=c++20 -O2 -march=native -pthread -I. benchmarks/spsc_bench.cpp -o spsc_bench
// Run:
//   ./spsc_bench all            (or: throughput | pingpong | audio | audio_noisy)
//
// Linux-only (uses pthread_setaffinity_np for pinning). Pinning is best-effort.

#include "SPSCDisruptor.cpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
static inline void cpu_relax() { _mm_pause(); }
#else
static inline void cpu_relax() {}
#endif

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
static void pin_to(int cpu) {
    if (cpu < 0) return;
    unsigned n = std::thread::hardware_concurrency();
    if (n == 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu % n, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}
#else
static void pin_to(int) {}
#endif

using Clock = std::chrono::steady_clock;
static inline int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               Clock::now().time_since_epoch()).count();
}

// --------------------------------------------------------------------------
// Variants
// --------------------------------------------------------------------------

// 1) The project's queue, unchanged.
template <std::size_t N>
using Disruptor = SPSCDisruptor<float, N>;

// 2) Ablation: no cached cursors. Every op does an acquire-load of the other
//    thread's cursor, so the cursor cache lines ping-pong on every operation.
template <std::size_t N>
class NoCacheSPSC {
public:
    bool try_publish(float v) {
        const int64_t w = write_.load(std::memory_order_relaxed);
        if (w - read_.load(std::memory_order_acquire) >= (int64_t)N) return false;
        buf_[w & (N - 1)] = v;
        write_.store(w + 1, std::memory_order_release);
        return true;
    }
    std::optional<float> try_consume() {
        const int64_t r = read_.load(std::memory_order_relaxed);
        if (r >= write_.load(std::memory_order_acquire)) return std::nullopt;
        float v = buf_[r & (N - 1)];
        read_.store(r + 1, std::memory_order_release);
        return v;
    }
private:
    alignas(kCacheLineSize) std::array<float, N> buf_{};
    alignas(kCacheLineSize) std::atomic<int64_t> write_{0};
    alignas(kCacheLineSize) std::atomic<int64_t> read_{0};
};

// 3) Ablation: cached cursors kept, but NO padding. Both cursors and both
//    caches share one cache line -> false sharing between producer and consumer.
template <std::size_t N>
class NoPadSPSC {
public:
    bool try_publish(float v) {
        const int64_t w = write_.load(std::memory_order_relaxed);
        if (w - cached_read_ >= (int64_t)N) {
            cached_read_ = read_.load(std::memory_order_acquire);
            if (w - cached_read_ >= (int64_t)N) return false;
        }
        buf_[w & (N - 1)] = v;
        write_.store(w + 1, std::memory_order_release);
        return true;
    }
    std::optional<float> try_consume() {
        const int64_t r = read_.load(std::memory_order_relaxed);
        if (r >= cached_write_) {
            cached_write_ = write_.load(std::memory_order_acquire);
            if (r >= cached_write_) return std::nullopt;
        }
        float v = buf_[r & (N - 1)];
        read_.store(r + 1, std::memory_order_release);
        return v;
    }
private:
    alignas(kCacheLineSize) std::array<float, N> buf_{};
    alignas(kCacheLineSize) std::atomic<int64_t> write_{0};
    std::atomic<int64_t> read_{0};
    int64_t cached_read_{0};
    int64_t cached_write_{0};
};

// 4) Mutex + fixed ring. Same memory layout/no allocation as the Disruptor:
//    isolates the cost of the lock itself.
template <std::size_t N>
class MutexRing {
public:
    bool try_publish(float v) {
        std::lock_guard<std::mutex> lk(m_);
        if (w_ - r_ >= (int64_t)N) return false;
        buf_[w_ & (N - 1)] = v;
        ++w_;
        return true;
    }
    std::optional<float> try_consume() {
        std::lock_guard<std::mutex> lk(m_);
        if (r_ >= w_) return std::nullopt;
        float v = buf_[r_ & (N - 1)];
        ++r_;
        return v;
    }
private:
    std::mutex m_;
    int64_t w_{0}, r_{0};
    std::array<float, N> buf_{};
};

// 5) Mutex + std::queue (std::deque). The "obvious" version from the README.
//    Bounded at N to match semantics.
template <std::size_t N>
class MutexStdQueue {
public:
    bool try_publish(float v) {
        std::lock_guard<std::mutex> lk(m_);
        if (q_.size() >= N) return false;
        q_.push(v);
        return true;
    }
    std::optional<float> try_consume() {
        std::lock_guard<std::mutex> lk(m_);
        if (q_.empty()) return std::nullopt;
        float v = q_.front();
        q_.pop();
        return v;
    }
private:
    std::mutex m_;
    std::queue<float> q_;
};

// 6) Proposed improvement: the Disruptor design + a batch consume that reads
//    the write cursor once and publishes the read cursor once per block.
//    (Only used by the audio scenario.)
template <std::size_t N>
class BatchDisruptor {
public:
    bool try_publish(float v) {
        const int64_t w = write_.load(std::memory_order_relaxed);
        if (w - cached_read_ >= (int64_t)N) {
            cached_read_ = read_.load(std::memory_order_acquire);
            if (w - cached_read_ >= (int64_t)N) return false;
        }
        buf_[w & (N - 1)] = v;
        write_.store(w + 1, std::memory_order_release);
        return true;
    }
    std::optional<float> try_consume() {
        float v;
        return try_consume_n(&v, 1) ? std::optional<float>(v) : std::nullopt;
    }
    // Copies up to max items into out; returns count.
    std::size_t try_consume_n(float* out, std::size_t max) {
        const int64_t r = read_.load(std::memory_order_relaxed);
        int64_t avail = cached_write_ - r;
        if (avail < (int64_t)max) {
            cached_write_ = write_.load(std::memory_order_acquire);
            avail = cached_write_ - r;
        }
        const std::size_t n = (std::size_t)std::min<int64_t>(avail, (int64_t)max);
        for (std::size_t i = 0; i < n; ++i) out[i] = buf_[(r + i) & (N - 1)];
        if (n) read_.store(r + (int64_t)n, std::memory_order_release);
        return n;
    }
private:
    alignas(kCacheLineSize) std::array<float, N> buf_{};
    alignas(kCacheLineSize) std::atomic<int64_t> write_{0};
    int64_t cached_read_{0};
    alignas(kCacheLineSize) std::atomic<int64_t> read_{0};
    int64_t cached_write_{0};
};

// --------------------------------------------------------------------------
// Helpers
// --------------------------------------------------------------------------

static double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
static double pct(std::vector<int64_t>& v, double p) {  // v must be sorted
    if (v.empty()) return 0;
    std::size_t i = (std::size_t)(p / 100.0 * (v.size() - 1));
    return (double)v[i];
}

// --------------------------------------------------------------------------
// 1) Throughput: producer pushes `items` floats as fast as possible.
// --------------------------------------------------------------------------

template <class Q>
static double throughput_once(std::size_t items) {
    auto q = std::make_unique<Q>();
    std::atomic<bool> go{false};
    double sink = 0;

    std::thread consumer([&] {
        pin_to(1);
        while (!go.load(std::memory_order_acquire)) cpu_relax();
        double acc = 0;
        for (std::size_t i = 0; i < items;) {
            if (auto v = q->try_consume()) { acc += *v; ++i; }
            else cpu_relax();
        }
        sink = acc;
    });

    pin_to(0);
    const int64_t t0 = now_ns();
    go.store(true, std::memory_order_release);
    for (std::size_t i = 0; i < items;) {
        if (q->try_publish((float)(i & 1023))) ++i;
        else cpu_relax();
    }
    consumer.join();
    const int64_t t1 = now_ns();
    if (sink < 0) std::puts("");  // keep sink alive
    return (double)items / ((t1 - t0) / 1e9) / 1e6;  // Mops/s
}

template <class Q>
static void throughput(const char* name, std::size_t cap, std::size_t items, int reps) {
    std::vector<double> r;
    throughput_once<Q>(items / 10);  // warm-up
    for (int i = 0; i < reps; ++i) r.push_back(throughput_once<Q>(items));
    std::sort(r.begin(), r.end());
    std::printf("throughput,%s,%zu,%.2f,%.2f,%.2f\n", name, cap,
                median(r), r.front(), r.back());
}

// --------------------------------------------------------------------------
// 2) Ping-pong round-trip latency: two queues, one item in flight.
// --------------------------------------------------------------------------

template <class Q>
static void pingpong(const char* name, int iters) {
    auto a = std::make_unique<Q>();
    auto b = std::make_unique<Q>();
    std::vector<int64_t> rtt;
    rtt.reserve(iters);

    std::thread echo([&] {
        pin_to(1);
        for (int i = 0; i < iters + 1000; ++i) {
            std::optional<float> v;
            while (!(v = a->try_consume())) cpu_relax();
            while (!b->try_publish(*v)) cpu_relax();
        }
    });

    pin_to(0);
    for (int i = 0; i < iters + 1000; ++i) {
        const int64_t t0 = now_ns();
        while (!a->try_publish((float)i)) cpu_relax();
        std::optional<float> v;
        while (!(v = b->try_consume())) cpu_relax();
        const int64_t t1 = now_ns();
        if (i >= 1000) rtt.push_back(t1 - t0);  // skip warm-up
    }
    echo.join();
    std::sort(rtt.begin(), rtt.end());
    std::printf("pingpong,%s,%.0f,%.0f,%.0f,%.0f\n", name,
                pct(rtt, 50), pct(rtt, 99), pct(rtt, 99.9), pct(rtt, 100));
}

// --------------------------------------------------------------------------
// 3) Audio scenario: mirrors LLAP. Producer publishes one sample at a time
//    and yields when full (exactly like runAudioProducer). Consumer wakes on
//    a period and drains `frames` samples per "callback" (like
//    maAudioCallback). We record how long each callback takes.
//
//    noisy=true adds CPU-hog threads competing for the producer's core, so
//    the producer is sometimes descheduled -- including, for the mutex
//    variants, while it holds the lock.
// --------------------------------------------------------------------------

template <class Q, bool Batch = false>
static void audio(const char* name, int callbacks, int frames, int period_us, bool noisy) {
    constexpr std::size_t N = 1 << 16;  // AudioEngine::kBufferSize
    auto q = std::make_unique<Q>();
    std::atomic<bool> run{true};
    std::vector<int64_t> dur;
    dur.reserve(callbacks);
    int64_t underruns = 0;

    std::thread producer([&] {
        pin_to(0);
        uint64_t i = 0;
        while (run.load(std::memory_order_relaxed)) {
            float s = (float)(i & 1023) * 1e-3f;
            while (!q->try_publish(s)) {
                if (!run.load(std::memory_order_relaxed)) return;
                std::this_thread::yield();
            }
            ++i;
        }
    });

    std::vector<std::thread> hogs;
    if (noisy) {
        for (int h = 0; h < 2; ++h)
            hogs.emplace_back([&] {
                pin_to(0);  // fight the producer for its core
                volatile uint64_t x = 0;
                while (run.load(std::memory_order_relaxed)) x = x + 1;
            });
    }

    std::thread consumer([&] {
        pin_to(1);
        std::vector<float> out(frames);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // let buffer fill
        int64_t next = now_ns();
        for (int c = 0; c < callbacks; ++c) {
            next += (int64_t)period_us * 1000;
            while (now_ns() < next) std::this_thread::sleep_for(std::chrono::microseconds(20));

            const int64_t t0 = now_ns();
            if constexpr (Batch) {
                std::size_t got = q->try_consume_n(out.data(), frames);
                for (std::size_t k = got; k < (std::size_t)frames; ++k) out[k] = 0.f;
                underruns += (frames - (int64_t)got);
            } else {
                for (int k = 0; k < frames; ++k) {
                    auto s = q->try_consume();
                    if (s) out[k] = *s; else { out[k] = 0.f; ++underruns; }
                }
            }
            const int64_t t1 = now_ns();
            dur.push_back(t1 - t0);
        }
        run.store(false);
    });

    consumer.join();
    producer.join();
    for (auto& h : hogs) h.join();
    std::sort(dur.begin(), dur.end());
    (void)N;
    std::printf("%s,%s,%d,%.0f,%.0f,%.0f,%.0f,%lld\n", noisy ? "audio_noisy" : "audio",
                name, frames, pct(dur, 50), pct(dur, 99), pct(dur, 99.9), pct(dur, 100),
                (long long)underruns);
}

// --------------------------------------------------------------------------

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "all";
    const bool all = mode == "all";
    constexpr std::size_t BIG = 1 << 16, SMALL = 1 << 8;
    const std::size_t ITEMS = 20'000'000;
    const int REPS = 7;

    if (all || mode == "throughput") {
        std::puts("# throughput,variant,capacity,median_Mops,min_Mops,max_Mops");
        throughput<Disruptor<BIG>>("SPSCDisruptor", BIG, ITEMS, REPS);
        throughput<NoPadSPSC<BIG>>("NoPadding", BIG, ITEMS, REPS);
        throughput<NoCacheSPSC<BIG>>("NoCachedCursors", BIG, ITEMS, REPS);
        throughput<MutexRing<BIG>>("Mutex+Ring", BIG, ITEMS, REPS);
        throughput<MutexStdQueue<BIG>>("Mutex+std::queue", BIG, ITEMS, REPS);
        throughput<Disruptor<SMALL>>("SPSCDisruptor", SMALL, ITEMS, REPS);
        throughput<NoPadSPSC<SMALL>>("NoPadding", SMALL, ITEMS, REPS);
        throughput<NoCacheSPSC<SMALL>>("NoCachedCursors", SMALL, ITEMS, REPS);
        throughput<MutexRing<SMALL>>("Mutex+Ring", SMALL, ITEMS, REPS);
        throughput<MutexStdQueue<SMALL>>("Mutex+std::queue", SMALL, ITEMS, REPS);
    }
    if (all || mode == "pingpong") {
        const int IT = 200'000;
        std::puts("# pingpong,variant,p50_ns,p99_ns,p99.9_ns,max_ns");
        pingpong<Disruptor<SMALL>>("SPSCDisruptor", IT);
        pingpong<NoPadSPSC<SMALL>>("NoPadding", IT);
        pingpong<NoCacheSPSC<SMALL>>("NoCachedCursors", IT);
        pingpong<MutexRing<SMALL>>("Mutex+Ring", IT);
        pingpong<MutexStdQueue<SMALL>>("Mutex+std::queue", IT);
    }
    for (bool noisy : {false, true}) {
        if (!(all || mode == (noisy ? "audio_noisy" : "audio"))) continue;
        constexpr std::size_t N = 1 << 16;
        const int CB = 20'000, FR = 512, PERIOD = 500;
        std::puts(noisy ? "# audio_noisy,variant,frames,p50_ns,p99_ns,p99.9_ns,max_ns,underrun_samples"
                        : "# audio,variant,frames,p50_ns,p99_ns,p99.9_ns,max_ns,underrun_samples");
        audio<Disruptor<N>>("SPSCDisruptor", CB, FR, PERIOD, noisy);
        audio<BatchDisruptor<N>, true>("SPSCDisruptor+batch", CB, FR, PERIOD, noisy);
        audio<MutexRing<N>>("Mutex+Ring", CB, FR, PERIOD, noisy);
        audio<MutexStdQueue<N>>("Mutex+std::queue", CB, FR, PERIOD, noisy);
    }
    return 0;
}
