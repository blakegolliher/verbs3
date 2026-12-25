// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "xml.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <utility>

#include "util.h"

namespace verbs3 {

namespace {

constexpr int kMaxDepth = 32; // S3 needs 5. The limit protects the stack.
constexpr std::string_view kSpace = " \t\r\n";
constexpr std::pair<std::string_view, char> kEntities[] = {
    {"lt", '<'}, {"gt", '>'}, {"amp", '&'}, {"quot", '"'}, {"apos", '\''}};

std::string Utf8(uint32_t c)
{
    // The six bits from `shift` on, as a byte that continues a character
    const auto more = [c](int shift) { return static_cast<char>(0x80 | (c >> shift & 63)); };
    if(c < 0x80)
        return {static_cast<char>(c)};
    if(c < 0x800)
        return {static_cast<char>(0xc0 | c >> 6), more(0)};
    if(c < 0x10000)
        return {static_cast<char>(0xe0 | c >> 12), more(6), more(0)};
    return {static_cast<char>(0xf0 | c >> 18), more(12), more(6), more(0)};
}

// Reads from the front of `rest_`. Every function returns false if the document is broken.
class XmlParser {
public:
    explicit XmlParser(std::string_view document) : rest_(document) {}

    bool Parse(XmlElement& root)
    {
        Skip("\xef\xbb\xbf"); // byte order mark
        return SkipBetweenElements() && ParseElement(root, 0) && SkipBetweenElements() && rest_.empty();
    }

private:
    bool Skip(std::string_view text)
    {
        if(!rest_.starts_with(text))
            return false;
        rest_.remove_prefix(text.size());
        return true;
    }

    void SkipSpace() { rest_.remove_prefix(std::min(rest_.find_first_not_of(kSpace), rest_.size())); }

    // Everything before `end`, which is skipped too
    bool ReadUntil(std::string_view end, std::string_view& out)
    {
        const size_t size = rest_.find(end);
        if(size == rest_.npos)
            return false;
        out = rest_.substr(0, size);
        rest_.remove_prefix(size + end.size());
        return true;
    }

    // A comment or a processing instruction like <?xml ...?>
    bool SkipNonElement(bool& found)
    {
        std::string_view ignored;
        found = true;
        if(Skip("<!--"))
            return ReadUntil("-->", ignored);
        if(Skip("<?"))
            return ReadUntil("?>", ignored);
        found = false;
        return true;
    }

    // Spaces are allowed also before the declaration: servers send them to keep a slow request alive.
    bool SkipBetweenElements()
    {
        for(bool found = true; found;) {
            SkipSpace();
            if(!SkipNonElement(found))
                return false;
        }
        return true;
    }

    // With its prefix, because the end tag must repeat it
    bool ReadName(std::string_view& name)
    {
        name = rest_.substr(0, rest_.find_first_of(" \t\r\n/>=<&\"'"));
        rest_.remove_prefix(name.size());
        return !name.empty();
    }

    bool SkipAttributes()
    {
        for(;;) {
            const bool separated = !rest_.empty() && kSpace.find(rest_[0]) != kSpace.npos;
            SkipSpace();
            if(rest_.empty() || rest_[0] == '>' || rest_[0] == '/')
                return !rest_.empty();
            std::string_view name, value;
            if(!separated || !ReadName(name))
                return false;
            SkipSpace();
            if(!Skip("="))
                return false;
            SkipSpace();
            const std::string_view quote = rest_.substr(0, 1);
            if((quote != "\"" && quote != "'") || !Skip(quote) || !ReadUntil(quote, value))
                return false;
        }
    }

    bool ParseElement(XmlElement& element, int depth)
    {
        std::string_view name;
        if(depth == kMaxDepth || !Skip("<") || !ReadName(name) || !SkipAttributes())
            return false;
        element.name = name.substr(name.find(':') + 1);
        if(Skip("/>"))
            return true;
        if(!Skip(">") || !ParseContent(element, depth) || !Skip(name))
            return false;
        SkipSpace();
        return Skip(">");
    }

    // Up to the "</" of the element's own end tag
    bool ParseContent(XmlElement& element, int depth)
    {
        while(!Skip("</")) {
            std::string_view text;
            bool other = false;
            if(rest_.empty() || !SkipNonElement(other))
                return false;
            if(other)
                continue;
            if(Skip("<![CDATA[")) {
                if(!ReadUntil("]]>", text))
                    return false;
                element.text += text;
            } else if(rest_[0] == '<') {
                if(!ParseElement(element.children.emplace_back(), depth + 1))
                    return false;
            } else if(rest_[0] == '&') {
                if(!ParseEntity(element.text))
                    return false;
            } else {
                text = rest_.substr(0, rest_.find_first_of("<&"));
                element.text += text;
                rest_.remove_prefix(text.size());
            }
        }
        return true;
    }

    bool ParseEntity(std::string& out)
    {
        std::string_view name;
        if(!Skip("&") || !ReadUntil(";", name))
            return false;
        for(const auto& [known, character] : kEntities)
            if(name == known) {
                out += character;
                return true;
            }
        if(!name.starts_with('#'))
            return false;
        const bool is_hex = name.starts_with("#x");
        name.remove_prefix(is_hex ? 2 : 1);
        uint32_t code = 0;
        const auto [stop, error] = std::from_chars(name.data(), name.data() + name.size(), code, is_hex ? 16 : 10);
        const bool surrogate = code >= 0xd800 && code < 0xe000;
        if(error != std::errc() || stop != name.data() + name.size() || code == 0 || code > 0x10ffff || surrogate)
            return false;
        out += Utf8(code);
        return true;
    }

    std::string_view rest_;
};

} // namespace

const XmlElement* XmlElement::Child(std::string_view child_name) const
{
    const auto found = std::find_if(children.begin(), children.end(),
        [&](const XmlElement& e) { return e.name == child_name; });
    return found == children.end() ? nullptr : &*found;
}

std::string XmlElement::Value(std::string_view child_name) const
{
    const XmlElement* found = Child(child_name);
    return found ? Trim(found->text) : "";
}

std::optional<XmlElement> ParseXml(std::string_view document)
{
    XmlElement root;
    if(!XmlParser(document).Parse(root))
        return {};
    return root;
}

std::string XmlEscape(std::string_view text)
{
    std::string out;
    for(const char c : text)
        if(c == '<')
            out += "&lt;";
        else if(c == '>')
            out += "&gt;";
        else if(c == '&')
            out += "&amp;";
        else
            out += c;
    return out;
}

} // namespace verbs3
