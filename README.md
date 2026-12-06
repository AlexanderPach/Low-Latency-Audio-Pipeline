# Lock-Free Audio Pipeline

A real-time audio streaming pipeline in C++ that generates a sine wave and pushes it to your speakers through a lock-free SPSC (single-producer single-consumer) ring buffer I built from scratch, instead of relying on OS locks or a generic queue.

I got the idea after covering concurrency and synchronization in my Operating Systems course and wanted to see how far I could push this design in practice.

Ring buffer design based on [this article on Disruptor-style queues in C++](https://towardsdev.com/disruptor-style-queues-in-cpp-for-low-latency-software-835721d644dc).

## How it works

Two threads talk to each other through the ring buffer:

- **Producer thread** — runs in the background, computes a 440 Hz sine wave (musical note A) sample by sample, and writes it into the buffer.
- **Consumer thread** — owned by [miniaudio](https://miniaud.io/), which pulls samples out of the buffer and sends them to the audio device.

## Why a custom ring buffer

A `std::queue` with a mutex would work, but it isn't safe for real-time audio — a lock can stall the audio thread and cause audible glitches. `SPSCDisruptor` avoids that:

- **Lock-free** — synchronization is done with `std::atomic` and acquire/release memory ordering instead of a mutex, so the audio thread never blocks.
- **No false sharing** — the read/write indices are `alignas`-padded to a cache line so the two threads aren't invalidating each other's CPU cache on every access.
- **Power-of-2 sizing** — buffer capacity is fixed to a power of 2 at compile time, so index wraparound is a bitwise `&` instead of a `%`.
- **Zero runtime allocation** — backed by a fixed `std::array`, with samples constructed in place via placement `new`. No heap activity once audio starts.

## Building

Requires a C++20 compiler. Build with Visual Studio on Windows or CMake on Linux.

### Visual Studio (MSVC)

1. Set the build configuration to **Release (x64)**.
2. Project Properties → set C++ Language Standard to **C++20**.
3. Ctrl+F5 to build and run. `winmm.lib` and `ole32.lib` are linked automatically for the Windows multimedia driver.

### macOS / Linux

Linux builds and headless tests have been verified with GCC. Audio-device playback
on Linux and macOS builds remain unverified. See the CMake commands below.

## Tests

The test suite uses CTest and the C++ standard library, with no downloads or extra
test framework. It covers queue empty/full behavior, FIFO ordering, wraparound,
move-only values, object lifetimes, and concurrent transfers with both a two-slot
queue and the audio queue's 65,536-slot capacity. Audio-engine tests check callback
consumption, stop/restart, and destruction during playback using miniaudio's silent
backend. They do not need speakers or an audio server, and do not verify audible
output or the generated sine wave.

With a C++20 compiler and CMake 3.21 or newer, run from the repository root:

```sh
cmake -S . -B out/build/tests -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build out/build/tests --parallel 2
ctest --test-dir out/build/tests --output-on-failure
```

For a multi-configuration generator such as Visual Studio, add `--config Debug`
to the build command and `-C Debug` to CTest. Checks remain enabled in Release
builds. Use `ctest --test-dir out/build/tests -R '^spsc\.' --output-on-failure`
to run only the queue tests, or configure with `-DBUILD_TESTING=OFF` to omit the
test executables. CI builds and tests both Debug and Release on Linux.

## Benchmarks: how much faster is it than a mutex?

I always said a mutex queue "wouldn't be safe" for audio, but I'd never actually
measured it, so I wrote a benchmark to find out. It lives in
`benchmarks/spsc_bench.cpp` and runs my queue against two mutex versions: a
`std::queue` behind a `std::mutex`, and a fixed ring buffer behind a
`std::mutex`. The second one is the fairer fight since it's laid out exactly
like mine and the only difference is the lock.

Here's what I got (medians across several runs):

| Test | SPSCDisruptor | Mutex queues | Difference |
| --- | --- | --- | --- |
| Raw throughput, 65,536 slots | 285 M items/s | 2.5–2.9 M items/s | ~100x |
| Audio callback, 512 frames (median) | 3.0 µs | 126–176 µs | 43–59x |
| Audio callback, 512 frames (p99) | 10.8 µs | 300–538 µs | 28–50x |
| One item passed back and forth (median) | 0.74 µs | 1.7–2.1 µs | 2–3x |
| One item passed back and forth (p99) | 1.1 µs | 20–24 µs | ~20x |

The audio callback test copies how LLAP actually works: the producer pushes
one sample at a time and yields when the buffer is full, and the consumer
drains 512 frames per callback.

A few things surprised me:

- **The lock itself isn't the expensive part. Fighting over it is.** When only
  one item is in flight, the mutex is just 2–3x slower. Once the producer
  starts hammering `try_publish` on a full buffer, every one of those calls
  grabs the lock, and the audio callback has to win it 512 times per block.
  That's where the 50x comes from.
- **Both design choices actually matter.** I made versions of my queue with
  each one removed. Without the cache-line padding, throughput drops about
  4.5x. Without the cached cursors, it drops about 2.7x.
- **Draining a whole block at once is even faster.** A `try_consume_n` that
  reads the write cursor once per callback (instead of once per sample) cut
  the callback time another 2.7x. That's on my list to add properly.
- **The buffer is way too big for "low latency."** 65,536 samples at 44.1 kHz
  is about 1.5 seconds of audio. Once it fills up, anything the producer
  changes takes 1.5 s to reach the speakers. The queue is fast, but that size
  isn't. Shrinking it is next.

Caveat: I ran these on a small 2-core Linux VM, so the exact numbers bounced
around between runs and will look different on real hardware. The rankings
stayed the same every time though. I haven't run it on Windows yet.

To run it yourself (Linux only for now):

```sh
cmake -S . -B out/build/bench -DCMAKE_BUILD_TYPE=Release -DBUILD_BENCHMARKS=ON
cmake --build out/build/bench --target spsc_bench
./out/build/bench/spsc_bench all
```

You can also pass `throughput`, `pingpong`, `audio`, or `audio_noisy` to run
just one test. The full run takes about 6 minutes, mostly because the mutex
versions are so slow.
