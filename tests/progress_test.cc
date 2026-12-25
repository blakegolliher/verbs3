// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The line that shows how far a transfer is, on a terminal and elsewhere.
#include "progress.h"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <thread>

#include "file.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr uint64_t kGigabyte = 1'000'000'000;

TransferTotals MakeTotals() {
  return {.verb = "Uploading", .total_bytes = 4 * kGigabyte, .total_files = 3};
}

// Returns what `function` prints if stdout is a terminal. That must fit into
// the memory of the terminal, some kilobytes. Throws Error.
std::string TerminalOutputOf(const std::function<void()>& function) {
  constexpr char kEnd = '#';  // No line has it. The terminal needs some time.
  const FileDescriptor reader(posix_openpt(O_RDWR | O_NOCTTY));
  if (!reader.is_open() || grantpt(reader.get()) != 0 ||
      unlockpt(reader.get()) != 0) {
    throw Error("no terminal for this test");
  }
  const int terminal = open(ptsname(reader.get()), O_RDWR | O_NOCTTY);
  std::fflush(stdout);
  const int stdout_before = dup(STDOUT_FILENO);
  dup2(terminal, STDOUT_FILENO);
  function();
  std::putchar(kEnd);
  std::fflush(stdout);
  std::string text;
  std::array<char, 4096> piece{};
  while (!text.ends_with(kEnd)) {
    const ssize_t size = read(reader.get(), piece.data(), piece.size());
    if (size <= 0) {
      break;
    }
    text.append(piece.data(), static_cast<size_t>(size));
  }
  dup2(stdout_before, STDOUT_FILENO);
  close(stdout_before);
  close(terminal);
  return text.substr(0, text.find(kEnd));
}

// Returns the number in front of `unit`.
double NumberBefore(const std::string& text, const std::string& unit) {
  const size_t end = text.rfind(unit);
  const size_t start = text.rfind(' ', end - 1);
  return end == std::string::npos
             ? -1
             : std::strtod(text.c_str() + start + 1, /*end=*/nullptr);
}

TEST(FilesGetALineEveryFewSeconds) {
  const std::string output = testing::OutputOf([] {
    ProgressLine line(MakeTotals(), Now() - 100);
    line.Update(kGigabyte, 1);
    line.Update(2 * kGigabyte, 2);  // Too soon after the first one.
    line.Finish(4 * kGigabyte, 3, /*seconds=*/100);
  });
  EXPECT_EQ(output,
            "Uploading  25%  953.7 MiB / 3.7 GiB  0.01 GB/s now, 0.01 GB/s "
            "average, 1/3 files\n");
}

TEST(NothingIsPrintedTooSoonOrWithoutTotals) {
  EXPECT_EQ(testing::OutputOf([] {
              ProgressLine line(MakeTotals(), Now());
              line.Update(kGigabyte, 1);
            }),
            "");
  const auto without_totals = [] {
    ProgressLine line(std::nullopt, Now() - 100);
    line.Update(kGigabyte, 1);
    line.Finish(kGigabyte, 1, /*seconds=*/1);
  };
  EXPECT_EQ(testing::OutputOf(without_totals), "");
  EXPECT_EQ(TerminalOutputOf(without_totals), "");
}

TEST(EmptyFilesAreCompleteAtOnce) {
  const std::string output = testing::OutputOf([] {
    ProgressLine line(TransferTotals{.verb = "Uploading", .total_files = 2},
                      Now() - 100);
    line.Update(0, 1);
  });
  EXPECT_CONTAINS(output, "Uploading 100%  0 B / 0 B  0.00 GB/s now");
  EXPECT_CONTAINS(output, " 1/2 files");
}

// The first rate is that since the line before, and the other one that since
// the start.
TEST(BothRatesAreShown) {
  static constexpr auto kPause = std::chrono::milliseconds(300);
  const std::string output = TerminalOutputOf([] {
    ProgressLine line(MakeTotals(), Now() - 10);
    line.Update(kGigabyte, 1);
    std::this_thread::sleep_for(kPause);
    line.Update(2 * kGigabyte, 1);
  });
  const std::string second = output.substr(output.rfind('\r'));
  const double current = NumberBefore(second, " GB/s now");
  const double average = NumberBefore(second, " GB/s average");
  // 1 GB in 0.3 s, and 2 GB in 10.3 s. A busy machine makes both smaller.
  EXPECT_GE(3.34, current);
  EXPECT_GE(0.2, average);
  EXPECT_LT(2 * average, current);
}

TEST(ATerminalHasOneLineThatStays) {
  const std::string output = TerminalOutputOf([] {
    ProgressLine line(MakeTotals(), Now() - 100);
    line.Update(kGigabyte, 1);
    line.Finish(4 * kGigabyte, 3, /*seconds=*/2);
  });
  // The terminal makes "\r\n" of the line end.
  EXPECT_EQ(output,
            "\r\033[KUploading  25%  953.7 MiB / 3.7 GiB  0.01 GB/s now, 0.01 "
            "GB/s average, 1/3 files"
            "\r\033[KUploading 100%  3.7 GiB / 3.7 GiB  2.00 GB/s now, 2.00 "
            "GB/s average, 3/3 files\r\n");
}

}  // namespace
}  // namespace verbs3
