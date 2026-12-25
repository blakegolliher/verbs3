// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the stamps in a download buffer notice, and what they don't.
#include "arrival.h"

#include <cstdint>
#include <cstring>
#include <vector>

#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

// A download in which every byte arrives but those of one gap. Arriving bytes
// always differ from what was there, so that no result depends on chance.
class Download {
 public:
  explicit Download(size_t size, size_t misalignment = 0)
      : stamped_(size + misalignment),
        received_(size + misalignment),
        misalignment_(misalignment),
        size_(size) {
    seed_ = StampBuffer(stamped_.data() + misalignment, size);
    for (size_t i = 0; i < stamped_.size(); ++i) {
      received_[i] = static_cast<char>(stamped_[i] ^ 1);
    }
  }
  Download(const Download&) = delete;
  Download& operator=(const Download&) = delete;

  // Returns true if the stamps say that data is missing when these bytes don't
  // arrive.
  bool Notices(size_t gap_start, size_t gap_size) {
    char* const gap = received_.data() + misalignment_ + gap_start;
    std::memcpy(gap, stamped_.data() + misalignment_ + gap_start, gap_size);
    const bool noticed =
        UnchangedStamps(received_.data() + misalignment_, size_, seed_) > 0;
    for (size_t i = 0; i < gap_size; ++i) {
      gap[i] = static_cast<char>(gap[i] ^ 1);
    }
    return noticed;
  }

  // Tries a gap of this size at every place. Returns how many go unnoticed.
  size_t CountUnnoticedGaps(size_t gap_size) {
    size_t unnoticed = 0;
    for (size_t start = 0; start + gap_size <= size_; ++start) {
      if (!Notices(start, gap_size)) {
        ++unnoticed;
      }
    }
    return unnoticed;
  }

 private:
  std::vector<char> stamped_;
  std::vector<char> received_;
  const size_t misalignment_;
  const size_t size_;
  uint64_t seed_;
};

// A lost packet of 1 KiB or more is noticed wherever it starts.
TEST(EveryGapOfAPacketIsNoticed) {
  for (const size_t gap : {1024U, 2048U, 4096U}) {
    EXPECT_EQ(Download(4096).CountUnnoticedGaps(gap), 0U);
  }
}

// The distance to the last stamp depends on the size of the download.
TEST(EveryGapIsNoticedInDownloadsOfAnySize) {
  size_t unnoticed = 0;
  for (size_t size = 1024; size <= 3 * 1024 + 64;
       size += size % 1024 < 64 ? 1U : 7U) {
    unnoticed += Download(size).CountUnnoticedGaps(1024);
  }
  for (const size_t misalignment : {1U, 7U, 8U, 63U}) {
    for (const size_t size : {1025U, 4095U, 4096U, 4097U, 8191U}) {
      unnoticed += Download(size, misalignment).CountUnnoticedGaps(1024);
    }
  }
  EXPECT_EQ(unnoticed, 0U);
}

TEST(CompleteAndEmptyDownloadsAreToldApart) {
  for (const size_t size :
       {1U,    2U,    7U,    8U,    9U,    15U,   16U,
        17U,   23U,   24U,   1007U, 1008U, 1015U, 1016U,
        1023U, 1024U, 1025U, 4095U, 4096U, 4097U, 100001U}) {
    EXPECT(!Download(size).Notices(0, 0));
    EXPECT(Download(size).Notices(0, size));
  }
}

// The limit of this check. RDMA loses whole packets, but the last packet can be
// this short. Only a comparison of the content finds that, see the README.
TEST(MissingTailsOfLessThan8BytesAreNotNoticed) {
  for (const size_t size : {4096U, 4099U, 5000U}) {
    for (size_t tail = 1; tail <= 16; ++tail) {
      EXPECT_EQ(Download(size + tail).Notices(size, tail), tail >= 8);
    }
  }
}

// Here random data arrives, and not data that always differs from the stamps.
TEST(RandomDataIsNotMistakenForMissingData) {
  constexpr size_t kDownloads = 300'000;
  std::vector<char> data(kMib);
  std::vector<char> buffer(data.size());
  FillRandom(data.data(), data.size());
  size_t missed = 0;
  size_t false_alarms = 0;
  for (size_t i = 0; i < kDownloads; ++i) {
    // All sizes from 8 to 31 and from 1000 to 1047 bytes take turns.
    const size_t size = i % 2 == 0 ? 8 + i / 2 % 24 : 1000 + i / 2 % 48;
    const size_t start = i * 8 % (data.size() - size);
    const uint64_t seed = StampBuffer(buffer.data(), size);
    if (UnchangedStamps(buffer.data(), size, seed) == 0) {
      ++missed;
    }
    std::memcpy(buffer.data(), &data[start], size);
    if (UnchangedStamps(buffer.data(), size, seed) > 0) {
      ++false_alarms;
    }
  }
  // Lost packets at aligned and at other places. 7912 is any number that isn't
  // a multiple of a page.
  for (const size_t packet : {1024U, 2048U, 4096U}) {
    for (size_t start = 0; start + packet <= data.size();
         start += start % 3 == 0 ? 4096U : 7912U) {
      const size_t end = start + packet;
      const uint64_t seed = StampBuffer(buffer.data(), buffer.size());
      std::memcpy(buffer.data(), data.data(), start);
      std::memcpy(&buffer[0] + end, &data[0] + end, data.size() - end);
      if (UnchangedStamps(buffer.data(), buffer.size(), seed) == 0) {
        ++missed;
      }
    }
  }
  EXPECT_EQ(missed, 0U);
  EXPECT_EQ(false_alarms, 0U);
}

// A late write of an earlier request must not look like the stamps of this one.
TEST(EveryRequestHasOtherStamps) {
  std::vector<char> first(4096);
  std::vector<char> second(4096);
  StampBuffer(first.data(), first.size());
  const uint64_t seed = StampBuffer(second.data(), second.size());
  EXPECT(UnchangedStamps(second.data(), second.size(), seed) > 0);
  EXPECT_EQ(UnchangedStamps(first.data(), first.size(), seed), 0U);
}

}  // namespace
}  // namespace verbs3
