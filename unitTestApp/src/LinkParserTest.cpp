/*************************************************************************\
* Copyright (c) 2021 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 */

#include <list>
#include <gtest/gtest.h>

#include <epicsTime.h>

#include "linkParser.h"

namespace {

using namespace DevOpcua;

/* std::list<std::string> splitString(const std::string &str,
 *                                    const char delim = defaultElementDelimiter);
 *
 * @brief Split configuration string along delimiters into a list<string>.
 *
 * Delimiters at the beginning or end of the string or multiple delimiters in a row
 * generate empty list elements.
 *
 * @param str  string to split
 * @param delim  token delimiter
 *
 * @return  tokens in order of appearance as list<string>
 */

TEST(LinkParserTest, splitString_empty)
{
    const std::string s = "";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 1u) << "path doesn't have 1 element after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "") << "path[0] not empty after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_justOneDelimiter)
{
    const std::string s = ".";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 2u) << "path doesn't have 2 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "") << "path[0] not empty after splitting '" << s << "'";
    EXPECT_EQ(*it++, "") << "path[1] not empty after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_justTwoDelimiters)
{
    const std::string s = "..";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 3u) << "path doesn't have 3 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "") << "path[0] not empty after splitting '" << s << "'";
    EXPECT_EQ(*it++, "") << "path[1] not empty after splitting '" << s << "'";
    EXPECT_EQ(*it++, "") << "path[2] not empty after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_oneElem) {
    const std::string s = "one";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 1u) << "path doesn't have 1 element after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one") << "path[0] not 'one' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_twoElem) {
    const std::string s = "one.two";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 2u) << "path doesn't have 2 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one") << "path[0] not 'one' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "two") << "path[1] not 'two' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_threeElem) {
    const std::string s = "one.two.three";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 3u) << "path doesn't have 3 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one") << "path[0] not 'one' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "two") << "path[1] not 'two' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "three") << "path[2] not 'three' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_escapedDelimiter) {
    const std::string s = R"(one\.two)";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 1u) << "path doesn't have 1 element after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one.two") << "path[0] not 'one.two' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_twoEscapedDelimiters) {
    const std::string s = R"(one\.two\.three)";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 1u) << "path doesn't have 1 element after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one.two.three") << "path[0] not 'one.two.three' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_seriesOfEscapedDelimiters) {
    const std::string s = R"(one\.\.\.two\.\.three)";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 1u) << "path doesn't have 1 element after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one...two..three") << "path[0] not 'one...two..three' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_seriesOfEscapedBackslashesAndDelimiters) {
    const std::string s = R"(one\.\.\\.two\.\.\three)";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 1u) << "path doesn't have 1 element after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one..\\.two..\\three") << "path[0] not 'one..\\.two..\\three' after splitting '" << s << "'";
}

/* std::list<std::string> splitOptions(const std::string &str);
 *
 * @brief Split an iocsh option string ("key=value:key=value...") into options.
 *
 * Like splitString() with ':' as delimiter, but a colon after a single letter value
 * followed by '/' or '\' (Windows drive letter) does not split.
 */

static std::list<std::string> L(std::initializer_list<std::string> l) { return l; }

TEST(LinkParserTest, splitOptions_plain) {
    EXPECT_EQ(splitOptions("a=1"), L({"a=1"}));
    EXPECT_EQ(splitOptions("a=1:b=2:c"), L({"a=1", "b=2", "c"}));
    EXPECT_EQ(splitOptions("sec-id=/ioc/cred:debug=1"), L({"sec-id=/ioc/cred", "debug=1"}));
}

TEST(LinkParserTest, splitOptions_windowsDriveLetter) {
    EXPECT_EQ(splitOptions("sec-id=C:/ioc/cred"), L({"sec-id=C:/ioc/cred"}));
    EXPECT_EQ(splitOptions(R"(sec-id=d:\ioc\cred)"), L({R"(sec-id=d:\ioc\cred)"}));
    EXPECT_EQ(splitOptions("debug=1:sec-id=C:/ioc/cred:sec-mode=Sign"),
              L({"debug=1", "sec-id=C:/ioc/cred", "sec-mode=Sign"}));
}

TEST(LinkParserTest, splitOptions_noDriveLetter) {
    // single letter value, but next option does not start with a path separator
    EXPECT_EQ(splitOptions("autoconnect=y:debug=1"), L({"autoconnect=y", "debug=1"}));
    // more than one letter before the colon
    EXPECT_EQ(splitOptions("a=bc:/x"), L({"a=bc", "/x"}));
    // trailing colon
    EXPECT_EQ(splitOptions("a=C:"), L({"a=C", ""}));
}

TEST(LinkParserTest, splitOptions_escapedColon) {
    EXPECT_EQ(splitOptions(R"(sec-id=C\:/ioc/cred)"), L({"sec-id=C:/ioc/cred"}));
}

TEST(LinkParserTest, splitString_startsWithDelimiter) {
    const std::string s = ".two.three";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 3u) << "path doesn't have 3 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "") << "path[0] not empty after splitting '" << s << "'";
    EXPECT_EQ(*it++, "two") << "path[1] not 'two' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "three") << "path[2] not 'three' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_startsWithEscapedDelimiter) {
    const std::string s = R"(\..two.three)";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 3u) << "path doesn't have 3 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, ".") << "path[0] not '.' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "two") << "path[1] not 'two' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "three") << "path[2] not 'three' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_startsWithTwoDelimiters) {
    const std::string s = "..three";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 3u) << "path doesn't have 3 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "") << "path[0] not empty after splitting '" << s << "'";
    EXPECT_EQ(*it++, "") << "path[1] not empty after splitting '" << s << "'";
    EXPECT_EQ(*it++, "three") << "path[2] not 'three' after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_endsWithDelimiter) {
    const std::string s = "one.two.";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 3u) << "path doesn't have 3 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one") << "path[0] not 'one' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "two") << "path[1] not 'two' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "") << "path[2] not empty after splitting '" << s << "'";
}

TEST(LinkParserTest, splitString_endsWithTwoDelimiters) {
    const std::string s = "one..";
    auto path = splitString(s);
    EXPECT_EQ(path.size(), 3u) << "path doesn't have 3 elements after splitting '" << s << "'";
    auto it = path.begin();
    EXPECT_EQ(*it++, "one") << "path[0] not 'one' after splitting '" << s << "'";
    EXPECT_EQ(*it++, "") << "path[1] not empty after splitting '" << s << "'";
    EXPECT_EQ(*it++, "") << "path[2] not empty after splitting '" << s << "'";
}

} // namespace
