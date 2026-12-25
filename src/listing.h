// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Reads what a server says about the objects in a bucket.
#ifndef VERBS3_LISTING_H_
#define VERBS3_LISTING_H_

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

#include "xml.h"

namespace verbs3 {

// What a listing says about an object.
struct ListedObject {
  std::string key;
  uint64_t size = 0;
  time_t modified = 0;
};

// One answer of the server, which has at most 1,000 objects.
struct ListingPage {
  std::vector<ListedObject> objects;
  // The token to ask for the next page with. Empty if this is the last one.
  std::string next_token;
};

// Reads the answer to a ListObjectsV2 request. Throws Error if anything in it
// is missing or makes no sense.
ListingPage ParseListingPage(const XmlElement& root);

}  // namespace verbs3

#endif  // VERBS3_LISTING_H_
