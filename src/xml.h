// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The part of XML that S3 uses: elements and text. Attributes are skipped. Namespace prefixes are too, because no
// answer of S3 has two elements that differ only in them.
struct XmlElement {
    std::string name; // without the prefix
    std::string text; // directly in this element, with entities resolved
    std::vector<XmlElement> children;

    const XmlElement* child(std::string_view childName) const; // the first one, or null
    std::string value(std::string_view childName) const;       // its text without spaces around it, or ""
};

// The root element. Empty unless the whole document is there and well-formed.
std::optional<XmlElement> parseXml(std::string_view document);

std::string xmlEscape(std::string_view text);
