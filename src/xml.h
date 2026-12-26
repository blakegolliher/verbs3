// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The part of XML that S3 uses: elements and text.
#ifndef VERBS3_XML_H_
#define VERBS3_XML_H_

#include <initializer_list>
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

  // These two return the text of the first child with this name, or an empty
  // string if there is none. The raw text is for what only its sender
  // understands, such as names, IDs and tokens: a space can be a part of them.
  // The trimmed text has no spaces around it, for words, numbers and messages.
  std::string RawChildText(std::string_view child_name) const;
  std::string TrimmedChildText(std::string_view child_name) const;
};

// Returns an empty string if the element has at most one child with each of
// these names. Otherwise returns the reason, for the user. Use it before the
// text of a child decides something: of two sizes, nobody knows the right one.
std::string RepetitionProblem(const XmlElement& element,
                              std::initializer_list<std::string_view> names);

// Returns the raw text of the first child with this name that has another one
// than `expected`, or nothing. So a missing child is no contradiction.
std::optional<std::string> Contradiction(const XmlElement& element,
                                         std::string_view child_name,
                                         const std::string& expected);

// Returns the root element, or nothing unless the whole document is there and
// well-formed.
std::optional<XmlElement> ParseXml(std::string_view document);

// Returns the text in the form in which it can stand in an element.
std::string XmlEscape(std::string_view text);

}  // namespace verbs3

#endif  // VERBS3_XML_H_
