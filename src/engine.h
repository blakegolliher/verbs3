// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The transfer engine: threads x concurrency slots, each with its own registered buffer and its own
// connection. Every worker thread drives its slots with one curl_multi loop. Disk I/O runs on
// separate threads, so that the disk and the network never wait for each other.
#pragma once
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "nic.h"
#include "rdma.h"
#include "s3.h"

extern volatile sig_atomic_t interrupted; // set by the SIGINT/SIGTERM handler

enum class Transfer { kNone, kUpload, kDownload };

// One S3 request and, for data requests, the object range that moves with it. The engine sets req.payload.
struct Task {
    S3Request req;
    Transfer transfer = Transfer::kNone;
    size_t len = 0;      // payload bytes, 0 also for an empty object
    uint64_t offset = 0; // in the object
    size_t file = 0;     // which file, for the Source's own use
    uint32_t part = 0;   // from 0
    int attempts = 4;
};

// Where the engine gets its work from. next() and finish() run on worker threads and must not block.
// fill() and drain() run on I/O threads and may, but return soon after control.cancelled().
// All can be called from several threads at once.
class Source {
public:
    virtual ~Source() = default;
    virtual bool next(size_t slot, Task& t, char* buf) = 0; // false: nothing left to do
    virtual bool needsFill(const Task&) { return false; }
    virtual void fill(Task&, char*, S3Conn&) {}             // before the request
    virtual bool finish(Task&, const S3Response&, char*) { return false; } // true: call drain()
    virtual void drain(Task&, char*, S3Conn&) {}            // after the request
    virtual bool complete() const { return false; }         // everything was transferred and finished
    virtual double start() const { return 0; }              // latencies of earlier requests don't count
};

struct EngineConfig {
    int threads = 0;
    int concurrency = 0; // per thread
    size_t partSize = 0;
    int verbose = 0;
};

struct Progress {
    std::string verb;        // "Uploading"
    uint64_t totalBytes = 0;
    size_t totalFiles = 0;
    std::atomic<size_t>* filesDone = nullptr;
};

struct RunStats {
    uint64_t bytes = 0;
    double seconds = 0;
    std::vector<float> latencies; // of data requests, in seconds
    double waitingForDisk = 0, waitingForNetwork = 0; // average number of slots
    uint64_t retries = 0;
    std::vector<std::string> retryReasons; // of the first few
};
void printRetries(const RunStats& st); // nothing if there were none


class Engine {
public:
    // `rdma` is null for TCP. Allocates and registers all buffers.
    Engine(const S3Config& s3, const EngineConfig& cfg, Rdma* rdma);
    ~Engine();

    // Open every connection and check that the bucket is reachable.
    void connect(const std::string& bucket);
    // Run until the source has no more work. Throws Error on failure or Ctrl-C.
    RunStats run(Source& source, const Progress* progress = nullptr);

    void fillBuffers(); // with random data
    void useRdma(Rdma* rdma) { active_ = rdma; } // switch transport between runs; buffers stay registered
    size_t slots() const { return size_t(cfg_.threads) * cfg_.concurrency; }
    size_t bufferBytes() const { return slots() * bufSize_; }
    bool hugePages() const { return hugePages_; }

private:
    struct Slot {
        size_t index;
        char* buf = nullptr;
        std::unique_ptr<S3Conn> conn;
        std::unique_ptr<RdmaBuffer> reg; // null in a TCP-only run
        uint64_t stamp = 0;              // see arrival.h
        Task task;
        enum { Done, Fill, Net, Drain, Backoff } state = Done;
        int attempt = 0;
        double t0 = 0, retryAt = 0;
    };
    struct Worker {
        CURLM* multi = nullptr;
        std::vector<std::unique_ptr<Slot>> slots;
        size_t busy = 0;
        std::mutex mutex;
        std::vector<Slot*> ioDone;
        std::atomic<int> ioPending{0};
        std::vector<float> latencies;
    };

    void newBuffer(Slot& s);
    void replaceBuffer(Slot& s, bool keepData);
    void work(Worker& w);
    void begin(Worker& w, Slot& s);
    void startRequest(Worker& w, Slot& s);
    void requestDone(Worker& w, Slot& s, CURLcode code);
    void taskDone(Worker& w, Slot& s);
    void submit(Worker& w, Slot& s, bool fill);
    void ioThread(size_t index);
    void fail(const std::string& message);
    void logRequest(const Slot& s, const S3Response& r);

    const S3Config& s3_;
    EngineConfig cfg_;
    Rdma* const rdma_;       // buffers are registered with this one
    Rdma* active_;           // null while running over TCP
    size_t bufSize_;
    std::atomic<bool> hugePages_{true};
    std::vector<std::unique_ptr<Worker>> workers_;

    std::vector<std::thread> ioThreads_;
    std::mutex ioMutex_;
    std::condition_variable ioCond_;
    std::deque<std::function<void(S3Conn&)>> ioQueue_;
    bool ioStop_ = false;

    Source* source_ = nullptr;
    std::atomic<bool> stop_{false};
    std::mutex errorMutex_;
    std::string error_;                     // guarded by errorMutex_
    std::vector<std::string> retryReasons_; // guarded by errorMutex_
    std::atomic<uint64_t> bytes_{0}, retries_{0};
    std::atomic<int> inDisk_{0}, inNet_{0};
};

// Keep this process (and the memory it touches first) on the NIC's NUMA node.
void bindToNode(int numaNode);
void installSignalHandlers();
