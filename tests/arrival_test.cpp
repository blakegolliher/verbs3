// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the samples in a download buffer notice, and what they don't.
#include "arrival.h"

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

// W06.01: a lost packet of 1 KiB or more is noticed wherever it starts.
TEST(EveryGapOfAPacketIsNoticed) {
  for (const size_t gap : {1024u, 2048u, 4096u}) {
    EXPECT_EQ(Download(4096).CountUnnoticedGaps(gap), 0u);
  }
}

// W06.02: the distance to the last sample depends on the size of the download.
TEST(EveryGapIsNoticedInDownloadsOfAnySize) {
  size_t unnoticed = 0;
  for (size_t size = 1024; size <= 3 * 1024 + 64;
       size += size % 1024 < 64 ? 1u : 7u) {
    unnoticed += Download(size).CountUnnoticedGaps(1024);
  }
  for (const size_t misalignment : {1u, 7u, 8u, 63u}) {
    for (const size_t size : {1025u, 4095u, 4096u, 4097u, 8191u}) {
      unnoticed += Download(size, misalignment).CountUnnoticedGaps(1024);
    }
  }
  EXPECT_EQ(unnoticed, 0u);
}

TEST(CompleteAndEmptyDownloadsAreToldApart) {
  for (const size_t size :
       {1u,    2u,    7u,    8u,    9u,    15u,   16u,
        17u,   23u,   24u,   1007u, 1008u, 1015u, 1016u,
        1023u, 1024u, 1025u, 4095u, 4096u, 4097u, 100001u}) {
    EXPECT(!Download(size).Notices(0, 0));
    EXPECT(Download(size).Notices(0, size));
  }
}

// The limit of this check. RDMA loses whole packets, but the last packet can be
// this short. Only a comparison of the content finds that, see the README.
TEST(MissingTailsOfLessThan8BytesAreNotNoticed) {
  for (const size_t size : {4096u, 4099u, 5000u}) {
    for (size_t tail = 1; tail <= 16; ++tail) {
      EXPECT_EQ(Download(size + tail).Notices(size, tail), tail >= 8);
    }
  }
}

// Random data instead of data that always differs
TEST(RandomDataIsNotMistakenForMissingData) {
  std::vector<char> data(1 << 20);
  std::vector<char> buffer(data.size());
  FillRandom(data.data(), data.size());
  size_t missed = 0;
  size_t false_alarms = 0;
  for (size_t i = 0; i < 300000; ++i) {
    const size_t size = i % 2 == 0 ? 8 + i % 24 : 1000 + i % 48;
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
  for (const size_t packet : {1024u, 2048u, 4096u}) {
    for (size_t start = 0; start + packet <= data.size();
         start += start % 3 == 0 ? 4096u : 7912u) {
      const size_t end = start + packet;
      const uint64_t seed = StampBuffer(buffer.data(), buffer.size());
      std::memcpy(buffer.data(), data.data(), start);
      std::memcpy(&buffer[0] + end, &data[0] + end, data.size() - end);
      if (UnchangedStamps(buffer.data(), buffer.size(), seed) == 0) {
        ++missed;
      }
    }
  }
  EXPECT_EQ(missed, 0u);
  EXPECT_EQ(false_alarms, 0u);
}

// A late write of an earlier request must not look like the stamps of this one.
TEST(EveryRequestHasOtherStamps) {
  std::vector<char> first(4096);
  std::vector<char> second(4096);
  StampBuffer(first.data(), first.size());
  const uint64_t seed = StampBuffer(second.data(), second.size());
  EXPECT(UnchangedStamps(second.data(), second.size(), seed) > 0);
  EXPECT_EQ(UnchangedStamps(first.data(), first.size(), seed), 0u);
}

}  // namespace
}  // namespace verbs3
