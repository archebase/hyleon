#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "pgwire/binary.hpp"
#include "session_internal.hpp"

#include "catch.hpp"
#include "pgwire/buffer.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/whitespace.hpp"
#include "sql_escapes.hpp"

namespace {

using hyleon::pgwire::BackslashEscapeSyntax;
using hyleon::pgwire::DecodeBackslashEscape;
using hyleon::pgwire::DecodeSqlLiteral;
using hyleon::pgwire::EncodeSettingList;
using hyleon::pgwire::FindMatchingParen;
using hyleon::pgwire::IsExtendedStringPrefix;
using hyleon::pgwire::NextLexeme;
using hyleon::pgwire::NextWord;
using hyleon::pgwire::QuoteSettingValue;
using hyleon::pgwire::ScanQuoted;
using hyleon::pgwire::SetTimeZoneSql;
using hyleon::pgwire::SkipBlockComment;
using hyleon::pgwire::SkipComment;
using hyleon::pgwire::SkipDollarQuoted;
using hyleon::pgwire::SkipLineComment;
using hyleon::pgwire::SkipQuotedLiteral;
using hyleon::pgwire::SkipSpace;
using hyleon::pgwire::SkipSqlAtom;
using hyleon::pgwire::SkipTrivia;
using hyleon::pgwire::SplitSettingList;
using hyleon::pgwire::SplitTopLevel;
using hyleon::pgwire::SqlLexemeKind;
using hyleon::pgwire::SqlLiteralKind;
using hyleon::pgwire::TrimmedEnd;
using hyleon::pgwire::UnquoteSettingValue;

using Strings = std::vector<std::string>;
using Views = std::vector<std::string_view>;

int16_t RowCount(const std::string& data, size_t offset) {
  REQUIRE((data.size() > offset + 1));
  return static_cast<int16_t>(hyleon::pgwire::ReadBigEndianUInt16(data, offset));
}

void DecodesLiteral(std::string_view value, const std::string& expected) {
  INFO(value);
  std::string decoded;
  REQUIRE(DecodeSqlLiteral(value, SqlLiteralKind::kString, decoded));
  REQUIRE((decoded == expected));
}

void RejectsLiteral(std::string_view value) {
  INFO(value);
  std::string decoded;
  REQUIRE(!DecodeSqlLiteral(value, SqlLiteralKind::kString, decoded));
}

void RejectsCopyDataEscape(std::string_view digits) {
  INFO(digits);
  std::string decoded;
  size_t pos = 0;
  REQUIRE(!DecodeBackslashEscape(digits, pos, 'x', BackslashEscapeSyntax::kCopyData, decoded));
}

}

TEST_CASE("a setting list splits on the commas outside its quotes",
          "[pgwire_session_internal][settings]") {
  const auto splits = [](std::string_view value, const Strings& expected) {
    INFO(value);
    Strings elements;
    REQUIRE(SplitSettingList(value, elements));
    REQUIRE((elements == expected));
  };
  splits("", Strings{""});
  splits("public", Strings{"public"});
  splits("public, extensions", Strings{"public", "extensions"});
  splits(" 'a,b' , c ", Strings{"a,b", "c"});
  splits("a, ,b", Strings{"a", "", "b"});
  splits("'a''b'", Strings{"a'b"});
  splits(R"("q""r", s)", Strings{R"(q"r)", "s"});
  splits("'open, tail", Strings{"open, tail"});
  splits(R"("$user", public)", Strings{"$user", "public"});
  splits("E'a', b", Strings{"a", "b"});
  splits(R"(E'it''s', "q""r")", Strings{"it's", R"(q"r)"});
  splits(R"("my schema", public)", Strings{"my schema", "public"});
  splits(R"(public, "a,b")", Strings{"public", "a,b"});
}

TEST_CASE("an invalid escape sequence fails the setting list",
          "[pgwire_session_internal][settings]") {
  Strings elements;
  REQUIRE(!SplitSettingList("E'a\\u00zz', b", elements));
}

TEST_CASE("a setting list element is encoded for the engine's list syntax",
          "[pgwire_session_internal][settings]") {
  REQUIRE((EncodeSettingList({"$user", "public"}) == "$user,public"));
  REQUIRE((EncodeSettingList({"my schema"}) == "my schema"));
  REQUIRE((EncodeSettingList({"a,b", "c"}) == "\"a,b\",c"));
  REQUIRE((EncodeSettingList({"a.b"}) == "\"a.b\""));
  REQUIRE((EncodeSettingList({"q\"r"}) == "\"q\"\"r\""));
}

TEST_CASE("a setting value is unquoted by the dialect that writes it",
          "[pgwire_session_internal][settings]") {
  const auto unquotes = [](std::string_view value, std::string_view expected) {
    INFO(value);
    std::string unquoted;
    REQUIRE(UnquoteSettingValue(value, unquoted));
    REQUIRE((unquoted == expected));
  };
  unquotes("plain", "plain");
  unquotes(R"("$user")", "$user");
  unquotes(R"("q""r")", R"(q"r)");
  unquotes("'it''s'", "it's");
  unquotes("E'it\\'s'", "it's");
  unquotes("E'a\\nb'", "a\nb");
  unquotes("E'a\\\\b'", "a\\b");
  std::string unquoted;
  REQUIRE(!UnquoteSettingValue("E'\\u00zz'", unquoted));
}

TEST_CASE("a setting value is quoted with its inner quotes doubled",
          "[pgwire_session_internal][settings]") {
  REQUIRE((QuoteSettingValue("") == "''"));
  REQUIRE((QuoteSettingValue("plain") == "'plain'"));
  REQUIRE((QuoteSettingValue("it's") == "'it''s'"));
  REQUIRE((QuoteSettingValue("'quoted'") == "'''quoted'''"));
}

TEST_CASE("a session time zone is set through one quoted statement",
          "[pgwire_session_internal][settings]") {
  REQUIRE((SetTimeZoneSql("") == "SET TimeZone=''"));
  REQUIRE((SetTimeZoneSql("UTC") == "SET TimeZone='UTC'"));
  REQUIRE((SetTimeZoneSql("Asia/Shanghai") == "SET TimeZone='Asia/Shanghai'"));
  REQUIRE((SetTimeZoneSql("UTC';DROP TABLE t;--") == "SET TimeZone='UTC'';DROP TABLE t;--'"));
}

TEST_CASE("a quoted literal ends at the delimiter that is not doubled",
          "[pgwire_session_internal][scan]") {
  REQUIRE((SkipQuotedLiteral("'abc'", 0) == 5));
  REQUIRE((SkipQuotedLiteral("'it''s'", 0) == 7));
  REQUIRE((SkipQuotedLiteral("\"a\"\"b\"", 0) == 6));
  REQUIRE((SkipQuotedLiteral("'abc", 0) == 4));

  const auto closed = ScanQuoted("'it''s'", 0, true, false);
  REQUIRE((closed.end == 7));
  REQUIRE(closed.terminated);
  const auto open = ScanQuoted("'abc", 0, true, false);
  REQUIRE((open.end == 4));
  REQUIRE(!open.terminated);
}

TEST_CASE("an extended string honours its backslash escapes", "[pgwire_session_internal][scan]") {
  REQUIRE(IsExtendedStringPrefix("E'a'", 1));
  REQUIRE(IsExtendedStringPrefix("e'a'", 1));
  REQUIRE(!IsExtendedStringPrefix("'a'", 0));
  REQUIRE(!IsExtendedStringPrefix("'a'", 1));
  REQUIRE(!IsExtendedStringPrefix("XE'a'", 2));
  REQUIRE(!IsExtendedStringPrefix("1E'a'", 2));
  REQUIRE(!IsExtendedStringPrefix("_E'a'", 2));

  REQUIRE((SkipQuotedLiteral("E'\\'x'", 1) == 6));
  REQUIRE(!ScanQuoted("E'\\'", 1, true, true).terminated);
  REQUIRE((ScanQuoted("E'\\'", 1, false, true).end == 4));
}

TEST_CASE("a dollar-quoted body is skipped as one piece", "[pgwire_session_internal][scan]") {
  REQUIRE((SkipDollarQuoted("$$a$$", 0) == 5));
  REQUIRE((SkipDollarQuoted("$tag$a$tag$", 0) == 11));
  REQUIRE((SkipDollarQuoted("$1$a$1$", 0) == 7));
  REQUIRE((SkipDollarQuoted("$$$$", 0) == 4));
  REQUIRE((SkipDollarQuoted("$tag", 0) == 1));
  REQUIRE((SkipDollarQuoted("$", 0) == 1));
  REQUIRE((SkipDollarQuoted("$tag$a", 0) == 6));
}

TEST_CASE("comments and whitespace are trivia", "[pgwire_session_internal][scan]") {
  REQUIRE((SkipLineComment("--x\ny", 0) == 4));
  REQUIRE((SkipLineComment("--x", 0) == 3));
  REQUIRE((SkipBlockComment("/*x*/y", 0) == 5));
  REQUIRE((SkipBlockComment("/*x", 0) == 3));

  REQUIRE((SkipTrivia("   abc", 0) == 3));
  REQUIRE((SkipTrivia("--x\nabc", 0) == 4));
  REQUIRE((SkipTrivia("/*x*/  abc", 0) == 7));
  REQUIRE((SkipTrivia("", 0) == 0));
  REQUIRE((SkipTrivia("abc", 0) == 0));
}

TEST_CASE("trivia is the one space skip and the one comment skip stacked",
          "[pgwire_session_internal][scan]") {
  REQUIRE((SkipSpace("   abc", 0) == 3));
  REQUIRE((SkipSpace("abc", 0) == 0));
  REQUIRE((SkipSpace("abc", 3) == 3));
  REQUIRE((SkipSpace("\t\n\v\f\r abc", 0) == 6));
  REQUIRE((SkipSpace(std::string("\x1C") + "abc", 0) == 0));

  REQUIRE((SkipComment("--x\nabc", 0) == 4));
  REQUIRE((SkipComment("/*x*/abc", 0) == 5));
  REQUIRE((SkipComment("abc", 0) == 0));
  REQUIRE((SkipComment("-", 0) == 0));
  REQUIRE((SkipComment("/", 0) == 0));

  REQUIRE((SkipTrivia("--x\n  abc", 0) == 6));
  REQUIRE((SkipTrivia("/*x*/--y\nabc", 0) == 9));
  REQUIRE((SkipTrivia("  --x", 0) == 5));
  REQUIRE((SkipTrivia(std::string("\x1C") + "abc", 0) == 0));
}

TEST_CASE("a comment is not a space and the space skip stops at one",
          "[pgwire_session_internal][scan]") {
  REQUIRE((SkipSpace(" /*x*/ abc", 0) == 1));
  REQUIRE((SkipComment(" /*x*/ abc", 0) == 0));
  REQUIRE((SkipTrivia(" /*x*/ abc", 0) == 7));
}

TEST_CASE("a quoted body or comment is one atom the scanners step over",
          "[pgwire_session_internal][scan]") {
  REQUIRE((SkipSqlAtom("'a''b'x", 0) == 6));
  REQUIRE((SkipSqlAtom("\"a\"\"b\"x", 0) == 6));
  REQUIRE((SkipSqlAtom("$tag$a\tb$tag$x", 0) == 13));
  REQUIRE((SkipSqlAtom("--x\ny", 0) == 4));
  REQUIRE((SkipSqlAtom("/* /* x */ */y", 0) == 13));
  REQUIRE((SkipSqlAtom("abc", 0) == 0));
  REQUIRE((SkipSqlAtom("-x", 0) == 0));
  REQUIRE((SkipSqlAtom("$x", 0) == 1));
}

TEST_CASE("the trailing space of a lexeme is dropped without touching the rest",
          "[pgwire_session_internal][scan]") {
  REQUIRE((TrimmedEnd("abc   ", 6) == 3));
  REQUIRE((TrimmedEnd("abc", 3) == 3));
  REQUIRE((TrimmedEnd("   ", 3) == 0));
  REQUIRE((TrimmedEnd("", 0) == 0));
  REQUIRE((TrimmedEnd("a b  ", 5) == 3));
  const std::string trailing_separator = std::string("ab \x1C  ");
  REQUIRE((TrimmedEnd(trailing_separator, trailing_separator.size()) == 4));
  const std::string leading_space = std::string(" \x1C") + "ab";
  REQUIRE((TrimmedEnd(leading_space, leading_space.size()) == 4));
}

TEST_CASE("the next word stops at a character that cannot continue it",
          "[pgwire_session_internal][scan]") {
  size_t pos = 0;
  REQUIRE((NextWord("  SELECT x", pos) == "SELECT"));
  REQUIRE((pos == 8));
  pos = 7;
  REQUIRE((NextWord("SELECT a$b c", pos) == "a$b"));
  REQUIRE((pos == 10));
  pos = 6;
  REQUIRE(NextWord("SELECT", pos).empty());
  REQUIRE((pos == 6));
}

TEST_CASE("a nested block comment is one comment until its matching close",
          "[pgwire_session_internal][scan]") {
  REQUIRE((SkipBlockComment("/* /* x */ */y", 0) == 13));
  REQUIRE((SkipBlockComment("/* /* x */ y", 0) == 12));
  REQUIRE((SkipBlockComment("/* /* /* x */ */ */y", 0) == 19));
  REQUIRE((SkipBlockComment("/* a /* b */ c */", 0) == 17));
  REQUIRE((SplitTopLevel("a,/* /* x */ , y */b", ',') == Views{"a", "/* /* x */ , y */b"}));
  REQUIRE((SplitTopLevel("/* /* x */ ; */b", ';') == Views{"/* /* x */ ; */b"}));
  REQUIRE((FindMatchingParen("f(/* /* ) */ */)x", 1) == 15));
  size_t pos = 0;
  REQUIRE((NextWord("/* /* a */ w */word", pos) == "word"));
}

TEST_CASE("the top-level split ignores separators inside quoted bodies and comments",
          "[pgwire_session_internal][split]") {
  REQUIRE((SplitTopLevel("a,b", ',') == Views{"a", "b"}));
  REQUIRE((SplitTopLevel("", ',') == Views{""}));
  REQUIRE((SplitTopLevel("a,'b,c',d", ',') == Views{"a", "'b,c'", "d"}));
  REQUIRE((SplitTopLevel("a,\"b,c\",d", ',') == Views{"a", "\"b,c\"", "d"}));
  REQUIRE((SplitTopLevel("a,$$b,c$$,d", ',') == Views{"a", "$$b,c$$", "d"}));
  REQUIRE((SplitTopLevel("a,--x,y\nb", ',') == Views{"a", "--x,y\nb"}));
  REQUIRE((SplitTopLevel("a,/*x,y*/b", ',') == Views{"a", "/*x,y*/b"}));
  REQUIRE((SplitTopLevel("a;b;c", ';') == Views{"a", "b", "c"}));
}

TEST_CASE("the top-level split tracks parentheses only when it is asked to",
          "[pgwire_session_internal][split]") {
  REQUIRE((SplitTopLevel("f(a,b),c", ',', true) == Views{"f(a,b)", "c"}));
  REQUIRE((SplitTopLevel("f(a,(b,c),d),e", ',', true) == Views{"f(a,(b,c),d)", "e"}));
  REQUIRE((SplitTopLevel("a),b", ',', true) == Views{"a)", "b"}));
  REQUIRE((SplitTopLevel("f(')'),c", ',', true) == Views{"f(')')", "c"}));
  REQUIRE((SplitTopLevel("f(a,b),c", ',', false) == Views{"f(a", "b)", "c"}));
}

TEST_CASE("a matching parenthesis accounts for quoted bodies and comments",
          "[pgwire_session_internal][parens]") {
  REQUIRE((FindMatchingParen("f(a(b)c)d", 1) == 7));
  REQUIRE((FindMatchingParen("f('a)b')x", 1) == 7));
  REQUIRE((FindMatchingParen("f($$a)b$$)x", 1) == 9));
  REQUIRE((FindMatchingParen("f(-- a)\n)x", 1) == 8));
  REQUIRE((FindMatchingParen("f(/* ) */)x", 1) == 9));
  REQUIRE((FindMatchingParen("f(abc", 1) == std::string_view::npos));
  REQUIRE((FindMatchingParen("f(a))", 1) == 3));
}

TEST_CASE("an unbalanced parenthesis has one answer on every path",
          "[pgwire_session_internal][parens]") {
  REQUIRE((FindMatchingParen("f(abc", 1) == std::string_view::npos));
  REQUIRE((FindMatchingParen("f(a", 1) == std::string_view::npos));
  REQUIRE((FindMatchingParen("(", 0) == std::string_view::npos));
  REQUIRE((FindMatchingParen("f(a))g(", 1) == 3));
}

TEST_CASE("a SQL literal is decoded by the kind of name it belongs to",
          "[pgwire_session_internal][unquote]") {
  const auto decodes = [](std::string_view value, SqlLiteralKind kind, std::string_view expected) {
    INFO(value);
    std::string decoded;
    REQUIRE(DecodeSqlLiteral(value, kind, decoded));
    REQUIRE((decoded == expected));
  };
  decodes("plain", SqlLiteralKind::kString, "plain");
  decodes("'plain'", SqlLiteralKind::kString, "plain");
  decodes("''", SqlLiteralKind::kString, "");
  decodes("'it''s'", SqlLiteralKind::kString, "it's");
  decodes("'a''''b'", SqlLiteralKind::kString, "a''b");
  decodes("'a\\x41'", SqlLiteralKind::kString, "a\\x41");
  decodes("E'a\\x41'", SqlLiteralKind::kString, "aA");
  decodes(R"("q""r")", SqlLiteralKind::kString, R"(q"r)");
  decodes("plain", SqlLiteralKind::kIdentifier, "plain");
  decodes(R"("q""r")", SqlLiteralKind::kIdentifier, R"(q"r)");
  decodes(R"("a\x41")", SqlLiteralKind::kIdentifier, R"(a\x41)");
}

TEST_CASE("a data row entry point counts the fields it writes", "[pgwire_session_internal]") {
  hyleon::pgwire::Buffer out;
  std::string error;
  REQUIRE(hyleon::pgwire::AppendRowTextFields(out, {}, error));
  REQUIRE(error.empty());
  REQUIRE((out.Data().size() == 1 + 4 + 2));
  REQUIRE((out.Data()[0] == 'D'));
  REQUIRE((RowCount(out.Data(), 5) == 0));

  const std::string field = "value";
  out.Clear();
  REQUIRE(hyleon::pgwire::AppendRowTextFields(out, {field, field, field}, error));
  REQUIRE((RowCount(out.Data(), 5) == 3));
  REQUIRE((out.Data().size() == 1 + 4 + 2 + 3 * (4 + field.size())));
}

TEST_CASE("a field over the length prefix is refused before it reaches the buffer",
          "[pgwire_session_internal]") {
  const std::string oversized(static_cast<size_t>(std::numeric_limits<int32_t>::max()) + 1, 'x');
  hyleon::pgwire::Buffer out;
  std::string error;
  REQUIRE_FALSE(hyleon::pgwire::AppendRowField(out, oversized, error));
  REQUIRE((error.find("field length") != std::string::npos));
  REQUIRE((out.Size() == 0));
}

TEST_CASE("an oversized message is rewound to the message start", "[pgwire_session_internal]") {
  hyleon::pgwire::Buffer out;
  out.WriteRaw("prefix");
  const size_t message_start = hyleon::pgwire::BeginMessage(out, 'D');
  out.WriteRaw("body");
  const auto limit = static_cast<size_t>(std::numeric_limits<int32_t>::max());
  out.Data().resize(message_start + 4 + limit + 1, 'y');
  REQUIRE_THROWS_AS(hyleon::pgwire::EndMessage(out, message_start), hyleon::pgwire::ProtocolError);
  REQUIRE((out.Data() == "prefix"));
}

namespace {

void RequireUnquoted(std::string_view value, std::string_view expected) {
  std::string unquoted;
  INFO(std::string(value));
  REQUIRE(UnquoteSettingValue(value, unquoted));
  REQUIRE((unquoted == expected));
}

}

TEST_CASE("an extended string value expands every backslash escape it names",
          "[pgwire_session_internal][settings]") {
  RequireUnquoted("E'a\\tb'", "a\tb");
  RequireUnquoted("E'a\\rb'", "a\rb");
  RequireUnquoted("E'a\\bb'", "a\bb");
  RequireUnquoted("E'a\\fb'", "a\fb");
  RequireUnquoted("E'a\\vb'", "a\vb");
  RequireUnquoted("E'a\\zb'", "azb");
  RequireUnquoted("E'a''b'", "a'b");
  RequireUnquoted("E'open", "open");
}

TEST_CASE("the lexeme scanner classifies each piece of a statement",
          "[pgwire_session_internal][scan]") {
  const std::string_view sql = "SELECT $tag$a b$tag$, 'x', \"y\", (";
  size_t pos = 0;
  const auto word = NextLexeme(sql, pos);
  REQUIRE((word.kind == SqlLexemeKind::kWord));
  REQUIRE((word.text == "SELECT"));
  REQUIRE((pos == 6));

  pos = 7;
  const auto dollar = NextLexeme(sql, pos);
  REQUIRE((dollar.kind == SqlLexemeKind::kDollarQuoted));
  REQUIRE((dollar.text == "$tag$a b$tag$"));
  REQUIRE((pos == 20));

  pos = 21;
  const auto literal = NextLexeme(sql, pos);
  REQUIRE((literal.kind == SqlLexemeKind::kString));
  REQUIRE((literal.text == "'x'"));
  REQUIRE((pos == 25));

  pos = 26;
  const auto quoted = NextLexeme(sql, pos);
  REQUIRE((quoted.kind == SqlLexemeKind::kQuotedIdentifier));
  REQUIRE((quoted.text == "\"y\""));
  REQUIRE((pos == 30));

  pos = 31;
  const auto symbol = NextLexeme(sql, pos);
  REQUIRE((symbol.kind == SqlLexemeKind::kSymbol));
  REQUIRE((symbol.text == "("));
  REQUIRE(symbol.IsSymbol('('));
  REQUIRE(!symbol.IsSymbol(')'));

  pos = 33;
  REQUIRE((NextLexeme(sql, pos).kind == SqlLexemeKind::kEnd));
  REQUIRE((pos == sql.size()));

  pos = 0;
  const auto dollar_prefix = NextLexeme("$$a$$", pos);
  REQUIRE((dollar_prefix.kind == SqlLexemeKind::kDollarQuoted));
  REQUIRE((dollar_prefix.text == "$$a$$"));

  pos = 0;
  const auto bare_dollar = NextLexeme("$x", pos);
  REQUIRE((bare_dollar.kind == SqlLexemeKind::kWord));
  REQUIRE((bare_dollar.text == "$x"));
}

TEST_CASE("the control escapes decode to their characters", "[pgwire_session_internal][escapes]") {
  DecodesLiteral("E'\\b'", "\b");
  DecodesLiteral("E'\\f'", "\f");
  DecodesLiteral("E'\\n'", "\n");
  DecodesLiteral("E'\\r'", "\r");
  DecodesLiteral("E'\\t'", "\t");
  DecodesLiteral("E'\\v'", "\v");
  DecodesLiteral("E'\\x'", "x");
  DecodesLiteral("E'\\xzz'", "xzz");
  DecodesLiteral("E'\\x7'", "\x07");
  DecodesLiteral("E'\\x411'", "A1");
  DecodesLiteral("E'\\X41'", "X41");
  DecodesLiteral("E'a\\qz'", "aqz");
  DecodesLiteral("E'\\1'", "\x01");
  DecodesLiteral("E'\\8'", "8");
  RejectsCopyDataEscape("");
  RejectsCopyDataEscape("zz");
}

TEST_CASE("the unicode escapes decode and refuse the same forms",
          "[pgwire_session_internal][escapes]") {
  constexpr std::string_view kEmoji = "\xf0\x9f\x98\x80";
  DecodesLiteral("E'\\u0041'", "A");
  DecodesLiteral("E'\\U00000041'", "A");
  DecodesLiteral("E'\\u00e9'", "\xc3\xa9");
  DecodesLiteral("E'\\u0800'", "\xe0\xa0\x80");
  DecodesLiteral("E'\\u0000'", std::string("\0", 1));
  DecodesLiteral("E'\\U00010000'", "\xf0\x90\x80\x80");
  DecodesLiteral("E'\\uD83D\\uDE00'", std::string(kEmoji));
  DecodesLiteral("E'\\uD83D\\uDE00x'", std::string(kEmoji) + "x");
  RejectsLiteral("E'\\u'");
  RejectsLiteral("E'\\u041'");
  RejectsLiteral("E'\\u00zz'");
  RejectsLiteral("E'\\uD83D'");
  RejectsLiteral("E'\\uD83Dx'");
  RejectsLiteral("E'\\uD83D\\u0041'");
  RejectsLiteral("E'\\uD83D\\uD83D'");
  RejectsLiteral("E'\\uDE00'");
  RejectsLiteral("E'\\U0000D800'");
  RejectsLiteral("E'\\U00110000'");
  RejectsLiteral("E'\\U0001F60'");
  RejectsLiteral("E'\\U'");
}

TEST_CASE("a server version number is read from its decimal parts",
          "[pgwire_session_internal][version]") {
  using hyleon::pgwire::ParseServerVersionNum;
  REQUIRE((ParseServerVersionNum("16") == 160000));
  REQUIRE((ParseServerVersionNum("16.0") == 160000));
  REQUIRE((ParseServerVersionNum("16.4") == 160004));
  REQUIRE((ParseServerVersionNum("9.6") == 90006));
  REQUIRE((ParseServerVersionNum("00016.004") == 160004));
  REQUIRE((ParseServerVersionNum("") == 0));
  REQUIRE((ParseServerVersionNum("16.") == 160000));
  REQUIRE((ParseServerVersionNum(".4") == 4));
}

TEST_CASE("a server version part that does not fit fails instead of wrapping",
          "[pgwire_session_internal][version]") {
  using hyleon::pgwire::ParseServerVersionNum;
  REQUIRE((ParseServerVersionNum("4294967296.0") == 0));
  REQUIRE((ParseServerVersionNum("99999999999.0") == 0));
  REQUIRE((ParseServerVersionNum("16.4294967296") == 0));
  REQUIRE((ParseServerVersionNum("16.99999999999") == 0));
  REQUIRE((ParseServerVersionNum("16.0.1") == 0));
  REQUIRE((ParseServerVersionNum("16'0") == 0));
  REQUIRE((ParseServerVersionNum("sixteen") == 0));
  REQUIRE((ParseServerVersionNum("+16") == 0));
  REQUIRE((ParseServerVersionNum(" 16") == 0));
  REQUIRE((ParseServerVersionNum("16 ") == 0));
}
