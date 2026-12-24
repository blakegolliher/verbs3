// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The transfer engine: threads x concurrency slots, each with a registered buffer and a connection of its own. Every
// worker thread drives its slots with one curl_multi loop. Disk I/O runs on separate threads, so that the disk and the
// network never wait for each other.
#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "buffer.h"
#include "cancel.h"
#include "io_pool.h"
#include "plan.h"
#include "protocol.h"
#include "rdma.h"
#include "s3.h"

enum class Transfer { kNone, kUpload, kDownload };

// One S3 request and, for data requests, the object range that moves with it. The engine sets req.payload.
struct Task {
    S3Request req;
    Transfer transfer = Transfer::kNone;
    size_t len = 0;      // payload bytes, 0 also for an empty object
    uint64_t offset = 0; // in the object
    size_t item = 0;     // which file or object this is a part of. Only the source knows what the number means.
    uint32_t part = 0;   // from 0
    size_t slot = 0;     // where the engine runs it, and only it. Known in next() already.
    int attempts = 4;
};

// What has to happen after a request that succeeded
enum class FinishAction {
    kComplete, // nothing, the task is done
    kDrain,    // drain(), and then the task is done
};

// Where the engine gets its work from. next() and finish() run on worker threads and must not block.
// fill() and drain() run on I/O threads and may, but return soon after control.cancelled().
// All can be called from several threads at once, but only by one for the same task. None is called after run().
class Source {
public:
    virtual ~Source() = default;
    // False: no task has a payload, and `buf` may be null. Such work can be done even if memory is short.
    virtual bool usesBuffers() const { return true; }
    virtual bool next(Task& t, char* buf) = 0; // false: nothing left to do
    virtual bool needsFill(const Task&) { return false; }
    virtual void fill(Task&, char* /*buf*/, S3Conn& /*control*/) {} // before the request
    virtual FinishAction finish(Task&, const S3Response&, char* /*buf*/) { return FinishAction::kComplete; }
    virtual void drain(Task&, char* /*buf*/, S3Conn& /*control*/) {} // after the request
    // The request of this task failed for good. False: that ends the run.
    virtual bool tolerate(const Task&, const S3Response&, const std::string& /*problem*/) { return false; }
    // For the progress, while the run goes on
    virtual size_t filesDone() const { return 0; }
    virtual bool complete() const { return false; } // everything was transferred and finished
};

struct EngineConfig {
    BufferPlan buffers;
    int verbose = 0;
    double (*retryDelay)(int failures) = ::retryDelay; // seconds
};

// What a run shows of its progress. The source counts the files.
struct Progress {
    std::string verb; // "Uploading"
    uint64_t totalBytes = 0;
    size_t totalFiles = 0;
};

struct RetryStats {
    uint64_t requests = 0; // that had to be sent more than once
    uint64_t retries = 0;  // how often in all
    std::vector<std::string> reasons; // of the first few
};
void printRetries(const RetryStats& stats); // nothing if there were none

// What the slots did, in seconds, added up over all of them. What is missing to slots x time had nothing to do.
struct SlotSeconds {
    double queue = 0;   // waited for an I/O thread
    double files = 0;   // was in fill() or drain(), but not in a control request there
    double control = 0; // control requests of fill() and drain(), with the pauses between their attempts
    double data = 0;    // requests of the engine, every attempt from its start to its complete reply
    double backoff = 0; // waited before another attempt
};

struct RunStats {
    uint64_t bytes = 0;
    double seconds = 0;
    size_t slots = 0;
    SlotSeconds slotSeconds; // incomplete if the run failed
    RetryStats retries;
};
// Several lines for the user, or nothing if nothing was measured
std::string slotTimeText(const RunStats& stats);

class Engine {
public:
    // `rdma` is null for TCP. Allocates and registers all buffers of the plan.
    Engine(const S3Config& s3, const EngineConfig& cfg, Rdma* rdma);
    // A run leaves nothing behind that could still use a member, so the order of the members is all that matters here.
    ~Engine() = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Opens the connections before the first run, so that a measurement doesn't include it. It takes a request for the
    // bucket on each of them. Not being allowed to make it is no error, because runs need permissions only for objects.
    void openConnections(const std::string& bucket);
    // Runs until the source has no more work. Throws the first error, or Interrupted after Ctrl-C. The engine can be
    // used again in every case.
    RunStats run(Source& source, const Progress* progress = nullptr);
    // The same for work that has to be done even after Ctrl-C, but with an end: gives up after `seconds`.
    void cleanUp(Source& source, double seconds);

    void fillBuffers(); // with random data
    // For the next runs. At first it is RDMA if the buffers are registered, and they stay so in any case. Throws Error if
    // RDMA is asked for without them.
    void setTransport(Transport transport);
    const BufferPlan& buffers() const { return cfg_.buffers; }
    size_t slots() const { return cfg_.buffers.slots(); }
    bool hugePages() const; // for all buffers

private:
    // Where a slot is, and so who may touch it: the I/O thread while it fills or drains, otherwise only the worker.
    //
    //   kIdle -> kFilling -> kSending -> kDraining -> kIdle
    //                          |   ^
    //                          v   |
    //                        kBackoff
    //
    // Without a need to fill or drain, those are left out. enter() is the only place that changes the state.
    enum class SlotState {
        kIdle, // no task, or the worker is just deciding what comes next
        kFilling,
        kSending,  // libcurl has the request
        kDraining,
        kBackoff, // waits until retryAt
    };
    static constexpr size_t SLOT_STATES = 5;
    enum class IoOperation { kFill, kDrain };

    struct Slot {
        size_t index = 0;
        std::unique_ptr<S3Conn> conn;           // null: prepare() makes one, like for the buffer
        std::unique_ptr<TransferBuffer> buffer;
        // A server got a token for the buffer, and there is no sign that it is done with it.
        bool exposed = false;
        uint64_t stamp = 0; // see arrival.h
        Task task;
        SlotState state = SlotState::kIdle;
        int failures = 0; // of the task's request
        double backoffSince = 0, retryAt = 0;

        char* data() const { return buffer ? buffer->data() : nullptr; }
    };

    struct MultiCleanup {
        void operator()(CURLM* multi) const { curl_multi_cleanup(multi); }
    };
    struct Worker {
        std::unique_ptr<CURLM, MultiCleanup> multi; // above the slots, so that their connections end first
        std::vector<std::unique_ptr<Slot>> slots;
        std::unordered_map<CURL*, Slot*> slotOf;
        std::array<size_t, SLOT_STATES> slotsIn{};
        double dataSeconds = 0, backoffSeconds = 0; // see SlotSeconds
        std::atomic<uint64_t> bytes{0};             // only the worker changes it, others may read it

        // The slots whose fill or drain ended. An I/O thread that puts one here is done with it.
        std::mutex mutex;
        std::condition_variable slotReturned;
        std::vector<Slot*> returned; // guarded by mutex; has room for all slots, so adding one can't fail
        SlotSeconds ioSeconds;       // guarded by mutex

        size_t count(SlotState state) const { return slotsIn[size_t(state)]; }
        size_t slotsInIo() const { return count(SlotState::kFilling) + count(SlotState::kDraining); }
        size_t slotsWithTask() const { return slots.size() - count(SlotState::kIdle); }
    };

    // Calls the function for each worker, on a thread of its own. If a thread can't start, that counts as a failure of
    // the run, so the others end soon. Destroying the result waits for them.
    std::vector<std::jthread> startThreads(const std::function<void(Worker&)>& function);
    void prepare(Worker& w, Slot& s, bool buffer);
    RunStats execute(Source& source, const Progress* progress, const CancelFlag* interrupt, double deadline);

    uint64_t bytesDone() const;
    SlotSeconds slotSeconds();

    void work(Worker& w) noexcept;
    void handleReturnedSlots(Worker& w);
    void startDueRetries(Worker& w);
    bool handleFinishedRequests(Worker& w); // false: there were none
    void wait(Worker& w);
    void shutDown(Worker& w) noexcept;

    static void enter(Worker& w, Slot& s, SlotState state);
    void begin(Worker& w, Slot& s);
    void checkTask(const Slot& s) const;
    void submit(Worker& w, Slot& s, IoOperation operation);
    void runIo(Slot& s, IoOperation operation, S3Conn& control) noexcept;
    Payload payloadFor(const Slot& s) const;
    void startRequest(Worker& w, Slot& s);
    void requestDone(Worker& w, Slot& s, CURLcode result);
    void retry(Worker& w, Slot& s, const std::string& problem);
    void retireBuffer(Slot& s);
    void replaceBuffer(Slot& s);
    void taskDone(Worker& w, Slot& s);
    void logRequest(const Slot& s, const S3Response& r);

    // Ends the run. Only the first failure is kept.
    void fail(std::exception_ptr reason) noexcept;
    void throwFailure(); // if there is one, and forgets it

    const S3Config& s3_;
    const EngineConfig cfg_;
    Rdma* const rdma_; // buffers are registered with this one
    Transport transport_;
    const size_t bufSize_;
    std::vector<std::unique_ptr<Worker>> workers_;

    Source* source_ = nullptr; // only during a run
    CancelFlag stop_{false};
    std::mutex mutex_;
    std::exception_ptr failure_; // guarded by mutex_
    RetryStats retries_;         // guarded by mutex_

    std::unique_ptr<IoPool> pool_; // last, so that its threads end before anything they use
};

// Keep this process (and the memory it touches first) on the NIC's NUMA node.
void bindToNode(int numaNode);
