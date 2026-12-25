// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_XML_H_
#define VERBS3_XML_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace verbs3 {

// The part of XML that S3 uses: elements and text. Attributes are skipped.
// Namespace prefixes are too, because no answer of S3 has two elements that
// differ only in them.
struct XmlElement {
  std::string name;  // without the prefix
  std::string text;  // directly in this element, with entities resolved
  std::vector<XmlElement> children;

  // the first one, or null
  const XmlElement* Child(std::string_view child_name) const;
  // its text without spaces around it, or ""
  std::string Value(std::string_view child_name) const;
};

// The root element. Empty unless the whole document is there and well-formed.
std::optional<XmlElement> ParseXml(std::string_view document);

std::string XmlEscape(std::string_view text);

}  // namespace verbs3

#endif  // VERBS3_XML_H_
