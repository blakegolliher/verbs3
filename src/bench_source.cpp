// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "bench_source.h"

#include <algorithm>
#include <cstring>

#include "scratch.h"

BenchSource::BenchSource(const S3Url& url, const Setup& setup) :
    url_(url), capacity_(setup.capacity), size_(setup.objectSize), seed_(setup.seed), clock_(setup.clock),
    slots_(setup.slots)
{
}

std::string BenchSource::prefix() const
{
    return url_.key + strFormat("verbs3-bench-%016llx/", (unsigned long long)seed_);
}

std::string BenchSource::keyOf(size_t object) const
{
    return prefix() + strFormat("%06zu", object);
}

uint64_t BenchSource::ended() const
{
    uint64_t sum = 0;
    for(const SlotCounts& s : slots_)
        sum += s.ended;
    return sum;
}

void BenchSource::startPhase(bool put, double warmup, double seconds)
{
    if(put_) { // before this phase
        if(issued_ != ended())
            throw Error("not all uploads ended, so it isn't known which objects exist");
        written_ = std::min<size_t>(issued_, capacity_);
    }
    if(!put && written_ == 0)
        throw Error("there is nothing to read, because the phase before uploaded nothing");
    put_ = put;
    inUse_ = put ? capacity_ : written_;
    issued_ = 0;
    for(SlotCounts& s : slots_) {
        s.ended = s.measured = 0;
        s.latencies.clear();
    }
    start_ = clock_() + warmup;
    deadline_ = start_ + seconds;
}

PhaseCounts BenchSource::counts() const
{
    PhaseCounts sum;
    for(const SlotCounts& s : slots_) {
        sum.requests += s.measured;
        sum.latencies.add(s.latencies);
    }
    sum.bytes = sum.requests * size_;
    sum.objects = std::min<size_t>(issued_, inUse_);
    return sum;
}

void BenchSource::mark(char* data, size_t size, uint64_t value)
{
    memcpy(data, &value, sizeof value);
    memcpy(data + size - sizeof value, &value, sizeof value);
}

bool BenchSource::next(Task& t, char* buf)
{
    if(clock_() >= deadline_)
        return false;
    // If there are fewer objects than requests in flight, two uploads can be for the same one. That does no harm, because
    // every upload of an object has the same data.
    const size_t object = issued_++ % inUse_;
    if(put_)
        for(size_t most = attempted_; most <= object && !attempted_.compare_exchange_weak(most, object + 1);) {}
    t.req.method = put_ ? "PUT" : "GET";
    t.req.bucket = url_.bucket;
    t.req.key = keyOf(object);
    t.transfer = put_ ? Transfer::kUpload : Transfer::kDownload;
    t.len = size_;
    t.item = object;
    mark(buf, size_, put_ ? markOf(object) : ~markOf(object));
    return true;
}

FinishAction BenchSource::finish(Task& t, const S3Response& r, char* buf)
{
    const double time = clock_();
    if(put_)
        remember(t.req.key, createdVersion(r));
    uint64_t first, last;
    memcpy(&first, buf, sizeof first);
    memcpy(&last, buf + size_ - sizeof last, sizeof last);
    if(first != markOf(t.item) || last != markOf(t.item))
        throw Error(t.req.method + " s3://" + url_.bucket + "/" + t.req.key + (put_ ?
            ": the data in the buffer changed during the upload" : " reported success, but delivered the wrong data"));
    SlotCounts& slot = slots_[t.slot];
    slot.ended++;
    if(time >= start_ && time < deadline_) {
        slot.measured++;
        slot.latencies.add(r.seconds);
    }
    return FinishAction::kComplete;
}

void BenchSource::remember(const std::string& key, const std::string& version)
{
    if(version.empty())
        return;
    const std::lock_guard lock(mutex_);
    versions_.push_back({key, version});
    throw Error("s3://" + url_.bucket + " keeps old versions of its objects, so the data of a benchmark would stay "
        "there after its objects are deleted. Use a bucket without versioning.");
}
