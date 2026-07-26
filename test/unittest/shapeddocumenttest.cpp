// Tencent is pleased to support the open source community by making RapidJSON available.
//
// Licensed under the MIT License (the "License"); you may not use this file except
// in compliance with the License. You may obtain a copy of the License at
//
// http://opensource.org/licenses/MIT
//
// Unless required by applicable law or agreed to in writing, software distributed
// under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
// CONDITIONS OF ANY KIND, either express or implied. See the License for the
// specific language governing permissions and limitations under the License.

#include "unittest.h"
#include "rapidjson/shapeddocument.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace rapidjson;

namespace {

//! Allocation counter, so the tests can assert that parsing leaks nothing. See the matching
//! note in shapedvaluetest.cpp for why a template parameter beats hooking RAPIDJSON_MALLOC.
struct DocCountingAllocator {
    static const bool kNeedFree = true;
    static size_t live;

    void* Malloc(size_t size) {
        if (!size) return NULL;
        ++live;
        return std::malloc(size);
    }
    void* Realloc(void* originalPtr, size_t originalSize, size_t newSize) {
        (void)originalSize;
        if (newSize == 0) { if (originalPtr) { --live; std::free(originalPtr); } return NULL; }
        if (!originalPtr) ++live;
        return std::realloc(originalPtr, newSize);
    }
    static void Free(void* ptr) RAPIDJSON_NOEXCEPT { if (ptr) { --live; std::free(ptr); } }
    bool operator==(const DocCountingAllocator&) const RAPIDJSON_NOEXCEPT { return true; }
    bool operator!=(const DocCountingAllocator&) const RAPIDJSON_NOEXCEPT { return false; }
};
size_t DocCountingAllocator::live = 0;

typedef GenericShape<UTF8<>, DocCountingAllocator>          TestShape;
typedef GenericShapedValue<UTF8<>, DocCountingAllocator>    TestRow;
typedef GenericShapedDocument<UTF8<>, DocCountingAllocator> TestDoc;

const char* kCols[] = { "id", "status", "amount", "region" };
const SizeType kNumCols = 4;
enum { kId = 0, kStatus, kAmount, kRegion };

std::string Serialize(const TestRow& row) {
    StringBuffer sb;
    Writer<StringBuffer> writer(sb);
    row.Accept(writer);
    return std::string(sb.GetString(), sb.GetSize());
}

//! Fixture owning the shape, mirroring a table catalog.
struct Catalog {
    DocCountingAllocator allocator;
    TestShape shape;
    Catalog() { shape.Build(kCols, 0, kNumCols, allocator); }
};

} // namespace

TEST(ShapedDocument, ParsesColumnsIntoSlots) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;

    ASSERT_TRUE(doc.ParseInto(row,
        "{\"id\":42,\"status\":\"settled\",\"amount\":19.5,\"region\":\"us-west-2\"}"));

    EXPECT_EQ(4u, row.MemberCount());
    EXPECT_EQ(42, row.GetSlot(kId).GetInt64());
    EXPECT_STREQ("settled", row.GetSlot(kStatus).GetString());
    EXPECT_DOUBLE_EQ(19.5, row.GetSlot(kAmount).GetDouble());
    EXPECT_STREQ("us-west-2", row.GetSlot(kRegion).GetString());
    EXPECT_TRUE(row.GetOverflow() == 0);
}

TEST(ShapedDocument, WritesRowsInPlace) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    std::vector<TestRow> rows(3);

    const char* lines[] = {
        "{\"id\":1,\"status\":\"a\"}",
        "{\"id\":2,\"status\":\"b\",\"amount\":2.5}",
        "{\"id\":3,\"dynamic\":\"c\"}"
    };
    for (int i = 0; i < 3; i++)
        ASSERT_TRUE(doc.ParseInto(rows[i], lines[i]));

    // No move out of the document is needed; every row was filled where it lives.
    EXPECT_EQ("{\"id\":1,\"status\":\"a\"}", Serialize(rows[0]));
    EXPECT_EQ("{\"id\":2,\"status\":\"b\",\"amount\":2.5}", Serialize(rows[1]));
    EXPECT_EQ("{\"id\":3,\"dynamic\":\"c\"}", Serialize(rows[2]));
}

TEST(ShapedDocument, AbsentColumnsStayAbsent) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":7}"));

    EXPECT_TRUE(row.IsPresent(kId));
    EXPECT_FALSE(row.IsPresent(kStatus));
    EXPECT_FALSE(row.IsPresent(kAmount));
    EXPECT_EQ(1u, row.MemberCount());
    EXPECT_EQ("{\"id\":7}", Serialize(row));
}

TEST(ShapedDocument, NullIsPresentNotAbsent) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":1,\"status\":null}"));

    EXPECT_TRUE(row.IsPresent(kStatus));
    EXPECT_TRUE(row.GetSlot(kStatus).IsNull());
    EXPECT_FALSE(row.IsPresent(kAmount));
    EXPECT_EQ("{\"id\":1,\"status\":null}", Serialize(row));
}

TEST(ShapedDocument, UnknownKeysSpillToOverflow) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row,
        "{\"id\":1,\"extra\":\"value\",\"status\":\"ok\",\"another\":5}"));

    ASSERT_TRUE(row.GetOverflow() != 0);
    EXPECT_EQ(4u, row.MemberCount());
    EXPECT_STREQ("value", row.FindMember("extra")->GetString());
    EXPECT_EQ(5, row.FindMember("another")->GetInt64());
    EXPECT_STREQ("ok", row.GetSlot(kStatus).GetString());   // schema columns keep the fast path
}

TEST(ShapedDocument, NestedObjectAndArrayColumns) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row,
        "{\"id\":1,\"status\":{\"a\":[1,2,{\"deep\":true}],\"b\":\"x\"},\"amount\":[10,20]}"));

    ASSERT_TRUE(row.GetSlot(kStatus).IsObject());
    EXPECT_EQ(3u, row.GetSlot(kStatus)["a"].Size());
    EXPECT_TRUE(row.GetSlot(kStatus)["a"][2]["deep"].GetBool());
    EXPECT_STREQ("x", row.GetSlot(kStatus)["b"].GetString());

    ASSERT_TRUE(row.GetSlot(kAmount).IsArray());
    EXPECT_EQ(20, row.GetSlot(kAmount)[1].GetInt64());
}

TEST(ShapedDocument, NestedValueInOverflowColumn) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":1,\"meta\":{\"k\":[1,2]}}"));

    ASSERT_TRUE(row.FindMember("meta") != 0);
    ASSERT_TRUE(row.FindMember("meta")->IsObject());
    EXPECT_EQ(2u, (*row.FindMember("meta"))["k"].Size());
}

TEST(ShapedDocument, EscapedStringsAreCopied) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    // Escapes force the reader to hand the handler a transient buffer (copy == true), for both
    // the key and the value.
    ASSERT_TRUE(doc.ParseInto(row,
        "{\"id\":1,\"stat\\u0075s\":\"esc\\u0041ped\\n\",\"ex\\u0074ra\":\"v\"}"));

    EXPECT_TRUE(row.IsPresent(kStatus));
    EXPECT_STREQ("escAped\n", row.GetSlot(kStatus).GetString());
    EXPECT_STREQ("v", row.FindMember("extra")->GetString());
}

TEST(ShapedDocument, OutOfOrderKeys) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    // Defeats the in-order slot guess, so every key falls back to the hash lookup.
    ASSERT_TRUE(doc.ParseInto(row,
        "{\"region\":\"eu\",\"amount\":1.5,\"id\":9,\"status\":\"s\"}"));

    EXPECT_EQ(9, row.GetSlot(kId).GetInt64());
    EXPECT_STREQ("s", row.GetSlot(kStatus).GetString());
    EXPECT_DOUBLE_EQ(1.5, row.GetSlot(kAmount).GetDouble());
    EXPECT_STREQ("eu", row.GetSlot(kRegion).GetString());
}

TEST(ShapedDocument, DuplicateKeyKeepsLastValue) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":1,\"id\":2,\"extra\":\"a\",\"extra\":\"b\"}"));

    EXPECT_EQ(2, row.GetSlot(kId).GetInt64());
    EXPECT_EQ(2u, row.MemberCount());               // id plus one overflow entry
    EXPECT_STREQ("b", row.FindMember("extra")->GetString());
}

TEST(ShapedDocument, EmptyObject) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row, "{}"));
    EXPECT_EQ(0u, row.MemberCount());
    EXPECT_EQ("{}", Serialize(row));
}

TEST(ShapedDocument, RejectsNonObjectRoot) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    EXPECT_FALSE(doc.ParseInto(row, "[1,2,3]"));
    EXPECT_TRUE(doc.HasParseError());
    EXPECT_FALSE(doc.ParseInto(row, "42"));
    EXPECT_FALSE(doc.ParseInto(row, "\"bare string\""));
    EXPECT_FALSE(doc.ParseInto(row, "null"));
}

TEST(ShapedDocument, ParseErrorAndRecovery) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;

    EXPECT_FALSE(doc.ParseInto(row, "{\"id\":1,"));
    EXPECT_TRUE(doc.HasParseError());
    EXPECT_NE(0u, doc.GetErrorOffset());

    // The document must be reusable after a failure.
    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":42,\"status\":\"ok\"}"));
    EXPECT_FALSE(doc.HasParseError());
    EXPECT_EQ(42, row.GetSlot(kId).GetInt64());
    EXPECT_EQ(2u, row.MemberCount());
}

TEST(ShapedDocument, ParseInsitu) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    char buffer[] = "{\"id\":5,\"status\":\"insitu\"}";
    ASSERT_TRUE(doc.ParseInsituInto(row, buffer));
    EXPECT_EQ(5, row.GetSlot(kId).GetInt64());
    EXPECT_STREQ("insitu", row.GetSlot(kStatus).GetString());
}

TEST(ShapedDocument, ParseLengthWithEmbeddedNull) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    const char json[] = "{\"id\":1,\"status\":\"a\\u0000b\"}";
    ASSERT_TRUE(doc.ParseInto(row, json, sizeof(json) - 1));
    EXPECT_EQ(3u, row.GetSlot(kStatus).GetStringLength());
}

TEST(ShapedDocument, NumberTypes) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row,
        "{\"id\":-9223372036854775807,\"amount\":18446744073709551615}"));
    EXPECT_TRUE(row.GetSlot(kId).IsInt64());
    EXPECT_EQ(-9223372036854775807LL, row.GetSlot(kId).GetInt64());
    EXPECT_TRUE(row.GetSlot(kAmount).IsUint64());
    EXPECT_EQ(18446744073709551615ULL, row.GetSlot(kAmount).GetUint64());

    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":true,\"status\":false}"));
    EXPECT_TRUE(row.GetSlot(kId).GetBool());
    EXPECT_FALSE(row.GetSlot(kStatus).GetBool());
}

#if RAPIDJSON_HAS_STDSTRING
TEST(ShapedDocument, ParseStdString) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    ASSERT_TRUE(doc.ParseInto(row, std::string("{\"id\":11,\"status\":\"s\"}")));
    EXPECT_EQ(11, row.GetSlot(kId).GetInt64());
}
#endif

#if RAPIDJSON_HAS_STD_STRING_VIEW
TEST(ShapedDocument, ParseStdStringView) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    const char* backing = "{\"id\":12,\"status\":\"s\"}  trailing garbage";
    ASSERT_TRUE(doc.ParseInto(row, std::string_view(backing, 23)));
    EXPECT_EQ(12, row.GetSlot(kId).GetInt64());
}
#endif

TEST(ShapedDocument, ScalarRowsNeverAllocateParseStack) {
    Catalog cat;
    TestDoc doc(cat.shape, cat.allocator);
    TestRow row;
    EXPECT_FALSE(doc.HasParseStack());

    // A row of plain scalar columns needs no scratch space at all.
    for (int i = 0; i < 10; i++) {
        ASSERT_TRUE(doc.ParseInto(row, "{\"id\":1,\"status\":\"a\",\"amount\":2.5,\"region\":\"r\"}"));
        EXPECT_FALSE(doc.HasParseStack());
    }

    // A nested column value creates it on demand.
    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":1,\"status\":{\"a\":1}}"));
    EXPECT_TRUE(doc.HasParseStack());
    EXPECT_TRUE(row.GetSlot(kStatus).IsObject());

    // So does an overflow key, whose name is parked on the stack until its value arrives.
    doc.ReleaseStack();
    EXPECT_FALSE(doc.HasParseStack());
    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":1,\"unknown\":2}"));
    EXPECT_TRUE(doc.HasParseStack());
    EXPECT_EQ(2, row.FindMember("unknown")->GetInt64());

    // Releasing is safe between parses and the stack comes back when needed.
    doc.ReleaseStack();
    EXPECT_EQ(0u, doc.GetStackCapacity());
    ASSERT_TRUE(doc.ParseInto(row, "{\"id\":3,\"status\":[1,2]}"));
    EXPECT_TRUE(doc.HasParseStack());
    EXPECT_EQ(2u, row.GetSlot(kStatus).Size());
}

TEST(ShapedDocument, Sizes) {
    // Per-parse state lives in a stack-local handler, so only the shape binding, the allocator,
    // the scratch stack and the last error persist -- 32 bytes, half a cache line. If this
    // regresses, check what was added to the class rather than simply relaxing the bound.
    EXPECT_EQ(32u, sizeof(TestDoc));
    EXPECT_EQ(24u, sizeof(TestRow));
}

TEST(ShapedDocument, NoLeaks) {
    const size_t liveBefore = DocCountingAllocator::live;
    {
        Catalog cat;
        {
            TestDoc doc(cat.shape, cat.allocator);
            std::vector<TestRow> rows(50);
            for (int i = 0; i < 50; i++) {
                ASSERT_TRUE(doc.ParseInto(rows[i],
                    "{\"id\":1,\"status\":\"a string long enough to force a heap allocation\","
                    "\"amount\":{\"nested\":[1,2,3,\"another long string value here\"]},"
                    "\"overflow_key\":\"and one more long string for the overflow object\"}"));
            }
            // Failures must not leak either.
            TestRow scratch;
            for (int i = 0; i < 50; i++)
                EXPECT_FALSE(doc.ParseInto(scratch, "{\"id\":1,\"status\":\"unterminated"));
        }
        cat.shape.Destroy();
    }
    EXPECT_EQ(liveBefore, DocCountingAllocator::live);
}
