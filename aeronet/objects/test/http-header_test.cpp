#include "aeronet/http-header.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/is-header-whitespace.hpp"
#include "aeronet/sys-test-support.hpp"

#if AERONET_WANT_MALLOC_OVERRIDES
#include <new>
#endif

namespace aeronet {

TEST(HttpHeader, IsHeaderWhitespace) {
  EXPECT_TRUE(http::IsHeaderWhitespace(' '));
  EXPECT_TRUE(http::IsHeaderWhitespace('\t'));
  EXPECT_FALSE(http::IsHeaderWhitespace('A'));
  EXPECT_FALSE(http::IsHeaderWhitespace('\n'));
}

TEST(HttpHeader, HeaderName) {
  EXPECT_EQ(http::Header("X-Test", "ValidValue ").name(), "X-Test");
  EXPECT_EQ(http::Header("Content-Length", " \t12345 ").name(), "Content-Length");
}

TEST(HttpHeader, MoveConstructor) {
  http::Header original("X-Move-Test", "MoveValue");
  http::Header moved(std::move(original));

  EXPECT_EQ(moved.name(), "X-Move-Test");
  EXPECT_EQ(moved.value(), "MoveValue");
}

TEST(HttpHeader, BufferStealingConstructorKeepsTheNameOfTheStolenHeader) {
  // The name of the stolen header is kept in place, whether its buffer is large enough or reallocated.
  for (const std::size_t valueSize : {1U, 200U}) {
    http::Header stolen("x-name", "old-value");
    const std::string_view name = stolen.name();
    const std::string value(valueSize, 'v');

    const http::Header header(std::move(stolen), name, value);

    EXPECT_EQ(header.name(), "x-name");
    EXPECT_EQ(header.value(), value);
  }
}

TEST(HttpHeader, MoveAssignment) {
  http::Header original("X-Move-Assign", "MoveAssignValue");
  http::Header toBeMoved("Temp-Header", "TempValue");
  toBeMoved = std::move(original);

  EXPECT_EQ(toBeMoved.name(), "X-Move-Assign");
  EXPECT_EQ(toBeMoved.value(), "MoveAssignValue");

  // self move-assignment should be safe
  auto& self = toBeMoved;
  toBeMoved = std::move(self);
  EXPECT_EQ(toBeMoved.name(), "X-Move-Assign");
  EXPECT_EQ(toBeMoved.value(), "MoveAssignValue");
}

TEST(HttpHeader, CopyConstructor) {
  http::Header original("X-Copy-Test", "CopyValue");
  http::Header copy(original);  // NOLINT(performance-unnecessary-copy-initialization)

  EXPECT_EQ(copy.name(), original.name());
  EXPECT_EQ(copy.value(), original.value());

  // copying an empty header should not throw
  http::Header empty;
  http::Header emptyCopy(empty);  // NOLINT(performance-unnecessary-copy-initialization)
  EXPECT_EQ(emptyCopy.name(), "");
  EXPECT_EQ(emptyCopy.value(), "");
}

TEST(HttpHeader, CopyAssignment) {
  http::Header original("X-Assign-Test", "AssignValue");
  http::Header assigned("Temp-Header", "TempValue");
  assigned = original;
  EXPECT_EQ(assigned.name(), original.name());
  EXPECT_EQ(assigned.value(), original.value());

  original = assigned;
  EXPECT_EQ(original.name(), assigned.name());
  EXPECT_EQ(original.value(), assigned.value());

  // assigning an empty header should not throw
  http::Header empty;
  http::Header another("Another-Header", "AnotherValue");
  another = empty;
  EXPECT_EQ(another.name(), "");
  EXPECT_EQ(another.value(), "");
}

TEST(HttpHeader, SelfCopyAssignment) {
  http::Header original("X-Self-Assign", "SelfValue");
  auto& alias = original;
  original = alias;  // Self-assignment
  EXPECT_EQ(original.name(), "X-Self-Assign");
  EXPECT_EQ(original.value(), "SelfValue");
}

TEST(HttpHeader, ReverseIteratorEmpty) {
  std::string_view headerValue;
  http::HeaderValueReverseTokensIterator it(headerValue);

  EXPECT_FALSE(it.hasNext());
}

TEST(HttpHeader, ReverseIteratorSingleValue) {
  std::string_view headerValue = "singleValue";
  http::HeaderValueReverseTokensIterator it(headerValue);

  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "singleValue");

  EXPECT_FALSE(it.hasNext());
}

TEST(HttpHeader, ReverseIteratorTwoValuesNoSpaces) {
  std::string_view headerValue = "gzip,deflate";
  http::HeaderValueReverseTokensIterator it(headerValue);

  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "deflate");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "gzip");

  EXPECT_FALSE(it.hasNext());
}

TEST(HttpHeader, ReverseIteratorMultipleWithSpacesAndEmpty) {
  std::string_view headerValue = "gzip, deflate , br ,  ,  identity";
  http::HeaderValueReverseTokensIterator it(headerValue);

  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "identity");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "br");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "deflate");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "gzip");

  EXPECT_FALSE(it.hasNext());
}

TEST(HttpHeader, ReverseIteratorEmptyOnSides1) {
  std::string_view headerValue = ", value1 ,\tvalue2 ,";
  http::HeaderValueReverseTokensIterator it(headerValue);

  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "value2");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "value1");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");

  EXPECT_FALSE(it.hasNext());
}

TEST(HttpHeader, ReverseIteratorEmptyOnSides2) {
  std::string_view headerValue = ", ,, , value2 ,";
  http::HeaderValueReverseTokensIterator it(headerValue);

  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "value2");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");

  EXPECT_FALSE(it.hasNext());
}

TEST(HttpHeader, ReverseIteratorWithQuotedValues) {
  std::string_view headerValue = R"(gzip, ," ","quoted, value")";
  http::HeaderValueReverseTokensIterator it(headerValue);

  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), R"("quoted, value")");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), R"(" ")");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "gzip");

  EXPECT_FALSE(it.hasNext());
}

TEST(HttpHeader, ReverseIteratorWithEscapedQuotes) {
  std::string_view headerValue = R"hdr("\"gzip", "value with \"escaped\" quotes", "deflate\"")hdr";
  http::HeaderValueReverseTokensIterator it(headerValue);

  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "\"deflate\\\"\"");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "\"value with \\\"escaped\\\" quotes\"");
  ASSERT_TRUE(it.hasNext());
  EXPECT_EQ(it.next(), "\"\\\"gzip\"");

  EXPECT_FALSE(it.hasNext());
}

TEST(HttpHeader, HeaderValueListContains) {
  EXPECT_FALSE(http::HeaderValueListContains("", "a"));
  EXPECT_TRUE(http::HeaderValueListContains("a", "a"));
  EXPECT_TRUE(http::HeaderValueListContains(" \tPUT ,, PATCH\t", "PUT"));
  EXPECT_TRUE(http::HeaderValueListContains(",PUT,", "PUT"));
  EXPECT_FALSE(http::HeaderValueListContains("put, PATCH", "PUT"));
  EXPECT_FALSE(http::HeaderValueListContains("PUTS, xPUT", "PUT"));
  EXPECT_FALSE(http::HeaderValueListContains(R"("a,PUT", b)", "PUT"));
  EXPECT_TRUE(http::HeaderValueListContains("GET, *", "*"));
}

TEST(HttpHeader, HeaderValueListContainsCI) {
  EXPECT_FALSE(http::HeaderValueListContainsCI("", "x-a"));
  EXPECT_TRUE(http::HeaderValueListContainsCI("X-A", "x-a"));
  EXPECT_TRUE(http::HeaderValueListContainsCI(" x-b ,\tX-a ", "x-a"));
  EXPECT_TRUE(http::HeaderValueListContainsCI("x-A,,", "X-a"));
  EXPECT_FALSE(http::HeaderValueListContainsCI("x-ab, x", "x-a"));
  EXPECT_FALSE(http::HeaderValueListContainsCI(R"("x-b, x-a")", "x-a"));
  EXPECT_FALSE(http::HeaderValueListContainsCI("x-b, *", "x-a"));
}

TEST(HttpHeader, HeaderValueListContainsCIOrWildcard) {
  EXPECT_FALSE(http::HeaderValueListContainsCIOrWildcard("", "x-a"));
  EXPECT_FALSE(http::HeaderValueListContainsCIOrWildcard(",", "x-a"));
  EXPECT_TRUE(http::HeaderValueListContainsCIOrWildcard("X-A", "x-a"));
  EXPECT_TRUE(http::HeaderValueListContainsCIOrWildcard(" X-a\t, x-b ", "x-a"));
  EXPECT_TRUE(http::HeaderValueListContainsCIOrWildcard("*", "x-a"));
  EXPECT_TRUE(http::HeaderValueListContainsCIOrWildcard("* , x-b,", "x-a"));
  EXPECT_FALSE(http::HeaderValueListContainsCIOrWildcard("x-ab, **, x-*", "x-a"));
  EXPECT_FALSE(http::HeaderValueListContainsCIOrWildcard(R"("x-b, *, x-a", "*")", "x-a"));
}

TEST(HttpHeader, HeaderValueListFindCI) {
  // The element found is a view of the list, in its spelling.
  static constexpr std::string_view kList = " chat ,\tGraphQL-WS , x";
  const std::string_view found = http::HeaderValueListFindCI(kList, "graphql-ws");
  EXPECT_EQ(found, "GraphQL-WS");
  EXPECT_EQ(found.data(), kList.data() + kList.find("GraphQL-WS"));

  EXPECT_EQ(http::HeaderValueListFindCI("CHAT, x, Chat", "chat"), "Chat");  // the last one
  EXPECT_TRUE(http::HeaderValueListFindCI("", "chat").empty());
  EXPECT_TRUE(http::HeaderValueListFindCI("chats, xchat", "chat").empty());
  EXPECT_TRUE(http::HeaderValueListFindCI(R"("x, chat")", "chat").empty());
  EXPECT_TRUE(http::HeaderValueListFindCI("chat,, x", "").empty());
}

// ============================
// Allocation Failure Tests
// ============================

#if AERONET_WANT_MALLOC_OVERRIDES

TEST(HttpHeader, ConstructorMallocFailureThrowsBadAlloc) {
  // The http::Header(name, value) constructor calls malloc.
  // When malloc returns nullptr, it must throw std::bad_alloc.
  test::FailNextMalloc();
  EXPECT_THROW(http::Header("test-name", "test-value"), std::bad_alloc);
}

TEST(HttpHeader, CopyConstructorAllocationFailureThrowsBadAlloc) {
  // The http::Header(const Header&) constructor calls malloc.
  // When malloc returns nullptr, it must throw std::bad_alloc.
  http::Header original("X-Copy-Test", "CopyValue");
  test::FailNextMalloc();
  EXPECT_THROW(http::Header copy(original), std::bad_alloc);  // NOLINT(performance-unnecessary-copy-initialization)

  http::Header empty;
  test::FailNextRealloc();
  EXPECT_THROW(empty = original, std::bad_alloc);
}

TEST(HttpHeader, BufferStealingConstructorReallocFailureThrowsBadAlloc) {
  // The http::Header(rhs&&, name, value) constructor calls realloc
  // when the new entry is larger than the stolen buffer.
  // When realloc returns nullptr, it must throw std::bad_alloc.
  http::Header small("a", "b");

  // The buffer-stealing constructor needs a larger entry to trigger realloc.
  const std::string longName(200, 'x');
  const std::string longValue(200, 'y');

  test::FailNextRealloc();
  EXPECT_THROW(http::Header(std::move(small), longName, longValue), std::bad_alloc);
}

#endif  // AERONET_WANT_MALLOC_OVERRIDES

}  // namespace aeronet
