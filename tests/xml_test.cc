// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The XML that a server can send, and what isn't XML.
#include "xml.h"

#include <cstddef>
#include <optional>
#include <string>

#include "support/testing.h"

namespace verbs3 {
namespace {

// Returns the text of this child of the root element, without spaces around it.
std::string TextIn(const std::string& document, const char* child) {
  const std::optional<XmlElement> root = ParseXml(document);
  return root ? root->TrimmedChildText(child) : "(broken)";
}

TEST(ElementsAreFoundWhateverTheirPrefix) {
  EXPECT_EQ(TextIn("<A><Code>NoSuchKey</Code></A>", "Code"), "NoSuchKey");
  EXPECT_EQ(TextIn("<A xmlns='u'><Code>x</Code></A>", "Code"), "x");
  EXPECT_EQ(
      TextIn("<s:A xmlns:s=\"u\" a = 'b>' ><s:Code >x</s:Code ></s:A>", "Code"),
      "x");
  EXPECT_EQ(TextIn("<A><KeyCount>1</KeyCount><Key>k</Key></A>", "Key"), "k");
  EXPECT_EQ(TextIn("<A><B><Code>inner</Code></B></A>", "Code"), "");
  EXPECT_EQ(TextIn("<A><Code/><Code>second</Code></A>", "Code"), "");
  EXPECT_EQ(ParseXml("<x:Name/>")->name, "Name");
}

TEST(WhatSurroundsTheRootIsSkipped) {
  EXPECT_EQ(
      TextIn("\xef\xbb\xbf<?xml version=\"1.0\"?>\n<!-- <A> --><A><B>x</B>"
             "</A>\n<!-- end -->\n",
             "B"),
      "x");
  EXPECT_EQ(TextIn("  \r\n <?xml version=\"1.0\"?> <A><B> x\n</B></A>", "B"),
            "x");
}

TEST(TextIsDecoded) {
  EXPECT_EQ(TextIn("<A><B>&lt;a&gt; &amp;amp; &quot;&apos;</B></A>", "B"),
            "<a> &amp; \"'");
  EXPECT_EQ(TextIn("<A><B>&#65;&#x42;&#xe9;&#x20AC;&#x1F600;</B></A>", "B"),
            "AB\u00e9\u20ac\U0001F600");
  EXPECT_EQ(TextIn("<A><B>1<![CDATA[<&]]>2<!-- 3 -->4</B></A>", "B"), "1<&24");
}

TEST(OnlyTheRawTextHasAllSpaces) {
  const XmlElement root =
      ParseXml("<A><B> x&#32;\n</B><B>y</B><C> </C></A>").value();
  EXPECT_EQ(root.RawChildText("B"), " x \n");
  EXPECT_EQ(root.TrimmedChildText("B"), "x");
  EXPECT_EQ(root.RawChildText("C"), " ");
  EXPECT_EQ(root.TrimmedChildText("C"), "");
  EXPECT_EQ(root.RawChildText("D"), "");
  EXPECT_EQ(root.TrimmedChildText("D"), "");
}

TEST(RepeatedChildrenAreNamed) {
  const XmlElement root = ParseXml("<A><B/><s:C/><C>x</C><D/></A>").value();
  EXPECT_EQ(RepetitionProblem(root, {"B", "D", "E"}), "");
  EXPECT_EQ(RepetitionProblem(root, {"B", "C"}),
            "there is more than one <C> in <A>");
}

constexpr const char* kBrokenDocuments[] = {"",
                                            " ",
                                            "text",
                                            "<",
                                            "<A",
                                            "<A>",
                                            "<A><B></A>",
                                            "<A></B>",
                                            "<A></A",
                                            "<A/",
                                            "<A></A><B/>",
                                            "<A/>text",
                                            "x<A/>",
                                            "< A/>",
                                            "<A></ A>",
                                            "<A b/>",
                                            "<A b=c/>",
                                            "<A b='c/>",
                                            "<A b='c'd='e'/>",
                                            "<A><!-- </A>",
                                            "<?xml <A/>",
                                            "<A><![CDATA[</A>",
                                            "<A>&unknown;</A>",
                                            "<A>&lt</A>",
                                            "<A>&#;</A>",
                                            "<A>&#0;</A>",
                                            "<A>&#xD800;</A>",
                                            "<A>&#x110000;</A>",
                                            "<A>&#99999999999;</A>",
                                            "<A>&#12x;</A>",
                                            "<!DOCTYPE A><A/>",
                                            "<a:A></b:A>"};

TEST(BrokenDocumentsHaveNoRoot) {
  for (const char* text : kBrokenDocuments) {
    EXPECT_OR_SAY(!ParseXml(text), std::string("accepted: ") + text);
  }
  const std::string whole = "<?xml version='1.0'?><A x='1'><B>&lt;</B><C/></A>";
  EXPECT(ParseXml(whole).has_value());
  for (size_t size = 0; size < whole.size(); ++size) {
    EXPECT(!ParseXml(whole.substr(0, size)));
  }
}

TEST(NestingIsLimited) {
  const auto nested = [](int depth) {
    std::string start;
    std::string end;
    for (int i = 0; i < depth; ++i) {
      start += "<A>";
      end += "</A>";
    }
    return start + end;
  };
  EXPECT(ParseXml(nested(10)).has_value());
  EXPECT(!ParseXml(nested(100000)));
}

TEST(EscapedTextComesBack) {
  const std::string text = "\"<&>'é ]]>&amp;\"";
  EXPECT_EQ(ParseXml("<A>" + XmlEscape(text) + "</A>")->text, text);
}

}  // namespace
}  // namespace verbs3
