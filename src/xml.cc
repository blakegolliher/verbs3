// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "xml.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "util.h"

namespace verbs3 {
namespace {

// S3 needs 5. The limit protects the stack.
constexpr int kMaxDepth = 32;
constexpr std::string_view kSpace = " \t\r\n";
constexpr std::string_view kCommentStart = "<!--";
constexpr std::string_view kInstructionStart = "<?";
constexpr std::pair<std::string_view, char> kEntities[] = {
    {"lt", '<'}, {"gt", '>'}, {"amp", '&'}, {"quot", '"'}, {"apos", '\''}};

// Returns the character with this number in UTF-8.
std::string Utf8(uint32_t code) {
  // Returns the six bits from `shift` on, as a byte that continues a character.
  const auto continuation = [code](int shift) {
    return static_cast<char>(0x80 | ((code >> shift) & 0x3f));
  };
  if (code < 0x80) {
    return {static_cast<char>(code)};
  }
  if (code < 0x800) {
    return {static_cast<char>(0xc0 | (code >> 6)), continuation(0)};
  }
  if (code < 0x10000) {
    return {static_cast<char>(0xe0 | (code >> 12)), continuation(6),
            continuation(0)};
  }
  return {static_cast<char>(0xf0 | (code >> 18)), continuation(12),
          continuation(6), continuation(0)};
}

// Returns the character that "&name;" stands for, or nothing if it is unknown.
std::optional<std::string> ResolveEntity(std::string_view name) {
  for (const auto& [known, character] : kEntities) {
    if (name == known) {
      return std::string(1, character);
    }
  }
  if (!name.starts_with('#')) {
    return std::nullopt;
  }
  const bool is_hex = name.starts_with("#x");
  name.remove_prefix(is_hex ? 2 : 1);
  const char* const end = name.data() + name.size();
  uint32_t code = 0;
  const auto [stop, error] =
      std::from_chars(name.data(), end, code, is_hex ? 16 : 10);
  const bool is_surrogate = code >= 0xd800 && code < 0xe000;
  if (error != std::errc() || stop != end || code == 0 || code > 0x10ffff ||
      is_surrogate) {
    return std::nullopt;
  }
  return Utf8(code);
}

// Reads a document from its start to its end. The private functions read what
// comes next. If the document is broken there, those with a result return false
// or nothing. After that, none of them may be called any more.
class XmlParser {
 public:
  // The text of the document must outlive this.
  explicit XmlParser(std::string_view document) : rest_(document) {}
  XmlParser(const XmlParser&) = delete;
  XmlParser& operator=(const XmlParser&) = delete;

  // Returns the root element, or nothing if the document is broken. Call this
  // only once.
  std::optional<XmlElement> Parse();

 private:
  // Skips the text if it is next. Returns true if it was.
  bool SkipIf(std::string_view text);
  // Skips spaces and line ends, if there are any.
  void SkipSpace();
  // Skips a comment or a processing instruction, such as <?xml ...?>.
  bool SkipNonElement();
  // Skips everything that can stand before or after the root element.
  bool SkipBetweenElements();
  // Skips everything up to the end of a start tag.
  bool SkipAttributes();

  bool IsAtSpace() const {
    return !rest_.empty() &&
           kSpace.find(rest_.front()) != std::string_view::npos;
  }
  bool IsAtNonElement() const {
    return rest_.starts_with(kCommentStart) ||
           rest_.starts_with(kInstructionStart);
  }

  // Returns everything before `end`, which is skipped, too.
  std::optional<std::string_view> ReadUntil(std::string_view end);
  // Returns the name with its prefix, because the end tag must repeat it.
  std::optional<std::string_view> ReadName();
  // Returns the element with everything in it. `depth` is the number of
  // elements around it.
  std::optional<XmlElement> ReadElement(int depth);
  // Reads the text and the children of the element, up to and with the "</" of
  // its end tag.
  bool ReadContent(int depth, XmlElement& element);

  std::string_view rest_;
};

std::optional<XmlElement> XmlParser::Parse() {
  SkipIf("\xef\xbb\xbf");  // A byte order mark.
  if (!SkipBetweenElements()) {
    return std::nullopt;
  }
  std::optional<XmlElement> root = ReadElement(/*depth=*/0);
  if (!root || !SkipBetweenElements() || !rest_.empty()) {
    return std::nullopt;
  }
  return root;
}

bool XmlParser::SkipIf(std::string_view text) {
  if (!rest_.starts_with(text)) {
    return false;
  }
  rest_.remove_prefix(text.size());
  return true;
}

void XmlParser::SkipSpace() {
  rest_.remove_prefix(std::min(rest_.find_first_not_of(kSpace), rest_.size()));
}

bool XmlParser::SkipNonElement() {
  const bool is_comment = SkipIf(kCommentStart);
  return ReadUntil(is_comment ? "-->" : "?>").has_value();
}

// Spaces are allowed also before the declaration: servers send them to keep a
// slow request alive.
bool XmlParser::SkipBetweenElements() {
  SkipSpace();
  while (IsAtNonElement()) {
    if (!SkipNonElement()) {
      return false;
    }
    SkipSpace();
  }
  return true;
}

bool XmlParser::SkipAttributes() {
  while (true) {
    const bool is_separated = IsAtSpace();
    SkipSpace();
    if (rest_.starts_with('>') || rest_.starts_with('/')) {
      return true;
    }
    if (!is_separated || !ReadName()) {
      return false;
    }
    SkipSpace();
    if (!SkipIf("=")) {
      return false;
    }
    SkipSpace();
    const std::string_view quote = rest_.substr(0, 1);
    if (quote != "\"" && quote != "'") {
      return false;
    }
    SkipIf(quote);
    if (!ReadUntil(quote)) {
      return false;
    }
  }
}

std::optional<std::string_view> XmlParser::ReadUntil(std::string_view end) {
  const size_t size = rest_.find(end);
  if (size == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view text = rest_.substr(0, size);
  rest_.remove_prefix(size + end.size());
  return text;
}

std::optional<std::string_view> XmlParser::ReadName() {
  const std::string_view name =
      rest_.substr(0, rest_.find_first_of(" \t\r\n/>=<&\"'"));
  if (name.empty()) {
    return std::nullopt;
  }
  rest_.remove_prefix(name.size());
  return name;
}

std::optional<XmlElement> XmlParser::ReadElement(int depth) {
  if (depth == kMaxDepth || !SkipIf("<")) {
    return std::nullopt;
  }
  const std::optional<std::string_view> name = ReadName();
  if (!name || !SkipAttributes()) {
    return std::nullopt;
  }
  XmlElement element;
  element.name = name->substr(name->find(':') + 1);  // npos + 1 is 0.
  if (SkipIf("/>")) {
    return element;
  }
  if (!SkipIf(">") || !ReadContent(depth, element) || !SkipIf(*name)) {
    return std::nullopt;
  }
  SkipSpace();
  if (!SkipIf(">")) {
    return std::nullopt;
  }
  return element;
}

bool XmlParser::ReadContent(int depth, XmlElement& element) {
  while (!SkipIf("</")) {
    if (rest_.empty()) {
      return false;
    }
    if (IsAtNonElement()) {
      if (!SkipNonElement()) {
        return false;
      }
    } else if (SkipIf("<![CDATA[")) {
      const std::optional<std::string_view> text = ReadUntil("]]>");
      if (!text) {
        return false;
      }
      element.text += *text;
    } else if (rest_.front() == '<') {
      std::optional<XmlElement> child = ReadElement(depth + 1);
      if (!child) {
        return false;
      }
      element.children.push_back(std::move(*child));
    } else if (SkipIf("&")) {
      const std::optional<std::string_view> name = ReadUntil(";");
      const std::optional<std::string> character =
          name ? ResolveEntity(*name) : std::nullopt;
      if (!character) {
        return false;
      }
      element.text += *character;
    } else {
      const std::string_view text = rest_.substr(0, rest_.find_first_of("<&"));
      element.text += text;
      rest_.remove_prefix(text.size());
    }
  }
  return true;
}

}  // namespace

std::string XmlElement::RawChildText(std::string_view child_name) const {
  const auto found = std::find_if(
      children.begin(), children.end(),
      [&](const XmlElement& child) { return child.name == child_name; });
  return found == children.end() ? "" : found->text;
}

std::string XmlElement::TrimmedChildText(std::string_view child_name) const {
  return Trim(RawChildText(child_name));
}

std::string RepetitionProblem(const XmlElement& element,
                              std::initializer_list<std::string_view> names) {
  for (const std::string_view name : names) {
    const auto count = std::count_if(
        element.children.begin(), element.children.end(),
        [&](const XmlElement& child) { return child.name == name; });
    if (count > 1) {
      return "there is more than one <" + std::string(name) + "> in <" +
             element.name + ">";
    }
  }
  return "";
}

std::optional<std::string> Contradiction(const XmlElement& element,
                                         std::string_view child_name,
                                         const std::string& expected) {
  for (const XmlElement& child : element.children) {
    if (child.name == child_name && child.text != expected) {
      return child.text;
    }
  }
  return std::nullopt;
}

std::optional<XmlElement> ParseXml(std::string_view document) {
  return XmlParser(document).Parse();
}

std::string XmlEscape(std::string_view text) {
  std::string escaped;
  for (const char character : text) {
    if (character == '<') {
      escaped += "&lt;";
    } else if (character == '>') {
      escaped += "&gt;";
    } else if (character == '&') {
      escaped += "&amp;";
    } else {
      escaped += character;
    }
  }
  return escaped;
}

}  // namespace verbs3
