// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "run_state.h"

#include <cstddef>
#include <exception>
#include <mutex>
#include <new>
#include <string>
#include <utility>

#include "run_stats.h"
#include "util.h"

namespace verbs3 {
namespace {

// How many retries are explained to the user.
constexpr size_t kMaxReasons = 20;

}  // namespace

void RunState::Reset() {
  const std::lock_guard lock(mutex_);
  stop_ = false;
  failure_ = nullptr;
  retries_ = {};
}

void RunState::Fail(std::exception_ptr failure) noexcept {
  const std::lock_guard lock(mutex_);
  if (!failure_) {
    failure_ = std::move(failure);
  }
  stop_ = true;
}

void RunState::ThrowFailure() {
  std::exception_ptr failure;
  {
    const std::lock_guard lock(mutex_);
    failure = std::exchange(failure_, nullptr);
  }
  if (!failure) {
    return;
  }
  try {
    std::rethrow_exception(failure);
  } catch (const Error&) {
    throw;
  } catch (const std::bad_alloc&) {
    throw Error("not enough memory");
  } catch (const std::exception& e) {
    throw Error(e.what());
  } catch (...) {
    throw Error("unknown error");
  }
}

void RunState::AddRetry(int failures, const std::string& problem) {
  const std::lock_guard lock(mutex_);
  if (failures == 1) {
    ++retries_.requests;
  }
  ++retries_.retries;
  if (retries_.reasons.size() < kMaxReasons) {
    retries_.reasons.push_back(problem);
  }
}

RetryStats RunState::retries() const {
  const std::lock_guard lock(mutex_);
  return retries_;
}

}  // namespace verbs3
