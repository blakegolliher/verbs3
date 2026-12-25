// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The part of XML that S3 uses: elements and text.
#ifndef VERBS3_XML_H_
#define VERBS3_XML_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace verbs3 {

// An element without its attributes, which mean nothing here.
struct XmlElement {
  // Without the prefix for the namespace, because no answer of S3 has two
  // elements that differ only in that.
  std::string name;
  // What stands directly in this element, with all entities resolved.
  std::string text;
  std::vector<XmlElement> children;

  // Returns the first child with this name, or null.
  const XmlElement* Child(std::string_view child_name) const;
  // Returns the text of that child without spaces around it. That is an empty
  // string if there is no such child.
  std::string Value(std::string_view child_name) const;
};

// Returns the root element, or nothing unless the whole document is there and
// well-formed.
std::optional<XmlElement> ParseXml(std::string_view document);

// Returns the text in the form in which it can stand in an element.
std::string XmlEscape(std::string_view text);

}  // namespace verbs3

#endif  // VERBS3_XML_H_
