// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "listing.h"

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

#include "util.h"
#include "xml.h"

namespace verbs3 {
namespace {

// Returns a key as it is, from the form that "encoding-type=url" asks for.
// Throws Error.
std::string UrlDecode(const std::string& text) {
  std::string decoded;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') {
      decoded += text[i] == '+' ? ' ' : text[i];
      continue;
    }
    const std::string digits = text.substr(i + 1, 2);
    const char* const end = digits.data() + digits.size();
    uint8_t value = 0;
    if (digits.size() != 2 ||
        std::from_chars(digits.data(), end, value, 16).ptr != end) {
      throw Error("the name '" + text + "' is not encoded correctly");
    }
    decoded += static_cast<char>(value);
    i += 2;
  }
  return decoded;
}

// Returns true if `text` starts with `form`, where a 'd' stands for any digit.
bool HasForm(std::string_view text, std::string_view form) {
  if (text.size() < form.size()) {
    return false;
  }
  for (size_t i = 0; i < form.size(); ++i) {
    const bool is_digit = text[i] >= '0' && text[i] <= '9';
    if (form[i] == 'd' ? !is_digit : text[i] != form[i]) {
      return false;
    }
  }
  return true;
}

// Returns true for "" and for text like ".000".
bool IsFraction(std::string_view text) {
  return text.empty() ||
         (text.size() > 1 && text[0] == '.' &&
          text.find_first_not_of("0123456789", 1) == std::string_view::npos);
}

// Reads a time such as 2026-12-31T23:59:59.000Z. Returns nothing if any of it
// is missing or impossible: another date in the place of February 31 could
// make sync skip a file. Ignores the fraction of the second, but only if there
// is one.
std::optional<time_t> ParseTime(std::string_view text) {
  constexpr std::string_view kForm = "dddd-dd-ddTdd:dd:dd";
  if (!HasForm(text, kForm) || !text.ends_with('Z') ||
      !IsFraction(text.substr(kForm.size(), text.size() - kForm.size() - 1))) {
    return std::nullopt;
  }
  const std::optional<int> year = ParseInt(text.substr(0, 4), 0, 9999);
  const std::optional<int> month = ParseInt(text.substr(5, 2), 1, 12);
  const std::optional<int> day = ParseInt(text.substr(8, 2), 1, 31);
  const std::optional<int> hour = ParseInt(text.substr(11, 2), 0, 23);
  const std::optional<int> minute = ParseInt(text.substr(14, 2), 0, 59);
  const std::optional<int> second = ParseInt(text.substr(17, 2), 0, 59);
  if (!year || !month || !day || !hour || !minute || !second) {
    return std::nullopt;
  }
  const std::chrono::year_month_day date{
      std::chrono::year(*year),
      std::chrono::month(static_cast<unsigned>(*month)),
      std::chrono::day(static_cast<unsigned>(*day))};
  if (!date.ok()) {  // Not every month has 31 days.
    return std::nullopt;
  }
  // Not system_clock::to_time_t(), which goes through nanoseconds: 64 bits of
  // them are only enough for the years from 1678 to 2262.
  const std::chrono::sys_seconds time =
      std::chrono::sys_days(date) + std::chrono::hours(*hour) +
      std::chrono::minutes(*minute) + std::chrono::seconds(*second);
  return time.time_since_epoch().count();
}

// Throws Error if the element has several children with one of these names.
void RequireSingle(const XmlElement& element,
                   std::initializer_list<std::string_view> names) {
  const std::string problem = RepetitionProblem(element, names);
  if (!problem.empty()) {
    throw Error(problem);
  }
}

// Reads a <Contents> element. Throws Error.
ListedObject ParseListedObject(const XmlElement& item, bool is_encoded) {
  RequireSingle(item, {"Key", "Size", "LastModified"});
  const std::string name = item.RawChildText("Key");
  if (name.empty()) {
    throw Error("there is an object without a name");
  }
  ListedObject object;
  object.key = is_encoded ? UrlDecode(name) : name;

  const std::string stated_size = item.RawChildText("Size");
  const std::optional<uint64_t> size = ParseUint64(stated_size);
  if (!size) {
    throw Error("the size of " + object.key + " is '" + stated_size + "'");
  }
  object.size = *size;

  const std::string stated_time = item.TrimmedChildText("LastModified");
  const std::optional<time_t> modified = ParseTime(stated_time);
  if (!modified) {
    throw Error("the date of " + object.key + " is '" + stated_time + "'");
  }
  object.modified = *modified;
  return object;
}

}  // namespace

ListingPage ParseListingPage(const XmlElement& root) {
  RequireSingle(root, {"EncodingType", "IsTruncated", "NextContinuationToken"});
  ListingPage page;
  const bool is_encoded = root.TrimmedChildText("EncodingType") == "url";
  for (const XmlElement& item : root.children) {
    if (item.name == "Contents") {
      page.objects.push_back(ParseListedObject(item, is_encoded));
    }
  }
  const std::string has_more = root.TrimmedChildText("IsTruncated");
  if (has_more != "true" && has_more != "false") {
    throw Error("the server doesn't say whether there are more objects");
  }
  if (has_more == "true") {
    page.next_token = root.RawChildText("NextContinuationToken");
    if (page.next_token.empty()) {
      throw Error(
          "there are more objects, but the server doesn't say how to get them");
    }
  }
  return page;
}

}  // namespace verbs3
