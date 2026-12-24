// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "xml.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <utility>

#include "util.h"

namespace {

constexpr int MAX_DEPTH = 32; // S3 needs 5. The limit protects the stack.
constexpr std::string_view SPACE = " \t\r\n";
constexpr std::pair<std::string_view, char> ENTITIES[] = {
    {"lt", '<'}, {"gt", '>'}, {"amp", '&'}, {"quot", '"'}, {"apos", '\''}};

std::string utf8(uint32_t c)
{
    if(c < 0x80)
        return {char(c)};
    if(c < 0x800)
        return {char(0xc0 | c >> 6), char(0x80 | (c & 63))};
    if(c < 0x10000)
        return {char(0xe0 | c >> 12), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63))};
    return {char(0xf0 | c >> 18), char(0x80 | (c >> 12 & 63)), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63))};
}

// Reads from the front of `rest_`. Every function returns false if the document is broken.
class XmlParser {
public:
    explicit XmlParser(std::string_view document) : rest_(document) {}

    bool parse(XmlElement& root)
    {
        skip("\xef\xbb\xbf"); // byte order mark
        return skipBetweenElements() && parseElement(root, 0) && skipBetweenElements() && rest_.empty();
    }

private:
    bool skip(std::string_view text)
    {
        if(!rest_.starts_with(text))
            return false;
        rest_.remove_prefix(text.size());
        return true;
    }

    void skipSpace() { rest_.remove_prefix(std::min(rest_.find_first_not_of(SPACE), rest_.size())); }

    // Everything before `end`, which is skipped too
    bool readUntil(std::string_view end, std::string_view& out)
    {
        const size_t size = rest_.find(end);
        if(size == rest_.npos)
            return false;
        out = rest_.substr(0, size);
        rest_.remove_prefix(size + end.size());
        return true;
    }

    // A comment or a processing instruction like <?xml ...?>
    bool skipNonElement(bool& found)
    {
        std::string_view ignored;
        found = true;
        if(skip("<!--"))
            return readUntil("-->", ignored);
        if(skip("<?"))
            return readUntil("?>", ignored);
        found = false;
        return true;
    }

    // Spaces are allowed also before the declaration: servers send them to keep a slow request alive.
    bool skipBetweenElements()
    {
        for(bool found = true; found;) {
            skipSpace();
            if(!skipNonElement(found))
                return false;
        }
        return true;
    }

    // With its prefix, because the end tag must repeat it
    bool readName(std::string_view& name)
    {
        name = rest_.substr(0, rest_.find_first_of(" \t\r\n/>=<&\"'"));
        rest_.remove_prefix(name.size());
        return !name.empty();
    }

    bool skipAttributes()
    {
        for(;;) {
            const bool separated = !rest_.empty() && SPACE.find(rest_[0]) != SPACE.npos;
            skipSpace();
            if(rest_.empty() || rest_[0] == '>' || rest_[0] == '/')
                return !rest_.empty();
            std::string_view name, value;
            if(!separated || !readName(name))
                return false;
            skipSpace();
            if(!skip("="))
                return false;
            skipSpace();
            const std::string_view quote = rest_.substr(0, 1);
            if((quote != "\"" && quote != "'") || !skip(quote) || !readUntil(quote, value))
                return false;
        }
    }

    bool parseElement(XmlElement& element, int depth)
    {
        std::string_view name;
        if(depth == MAX_DEPTH || !skip("<") || !readName(name) || !skipAttributes())
            return false;
        element.name = name.substr(name.find(':') + 1);
        if(skip("/>"))
            return true;
        return skip(">") && parseContent(element, depth) && skip(name) && (skipSpace(), skip(">"));
    }

    // Up to the "</" of the element's own end tag
    bool parseContent(XmlElement& element, int depth)
    {
        while(!skip("</")) {
            std::string_view text;
            bool other = false;
            if(rest_.empty() || !skipNonElement(other))
                return false;
            if(other)
                continue;
            if(skip("<![CDATA[")) {
                if(!readUntil("]]>", text))
                    return false;
                element.text += text;
            } else if(rest_[0] == '<') {
                if(!parseElement(element.children.emplace_back(), depth + 1))
                    return false;
            } else if(rest_[0] == '&') {
                if(!parseEntity(element.text))
                    return false;
            } else {
                text = rest_.substr(0, rest_.find_first_of("<&"));
                element.text += text;
                rest_.remove_prefix(text.size());
            }
        }
        return true;
    }

    bool parseEntity(std::string& out)
    {
        std::string_view name;
        if(!skip("&") || !readUntil(";", name))
            return false;
        for(const auto& [known, character] : ENTITIES)
            if(name == known) {
                out += character;
                return true;
            }
        if(!name.starts_with('#'))
            return false;
        const bool isHex = name.starts_with("#x");
        name.remove_prefix(isHex ? 2 : 1);
        uint32_t code = 0;
        const auto [stop, error] = std::from_chars(name.data(), name.data() + name.size(), code, isHex ? 16 : 10);
        const bool surrogate = code >= 0xd800 && code < 0xe000;
        if(error != std::errc() || stop != name.data() + name.size() || code == 0 || code > 0x10ffff || surrogate)
            return false;
        out += utf8(code);
        return true;
    }

    std::string_view rest_;
};

} // namespace

const XmlElement* XmlElement::child(std::string_view childName) const
{
    const auto found = std::find_if(children.begin(), children.end(),
        [&](const XmlElement& e) { return e.name == childName; });
    return found == children.end() ? nullptr : &*found;
}

std::string XmlElement::value(std::string_view childName) const
{
    const XmlElement* found = child(childName);
    return found ? trim(found->text) : "";
}

std::optional<XmlElement> parseXml(std::string_view document)
{
    XmlElement root;
    if(!XmlParser(document).parse(root))
        return {};
    return root;
}

std::string xmlEscape(std::string_view text)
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
