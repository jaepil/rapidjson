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
#include "rapidjson/shapedvalue.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace rapidjson;

namespace {

//! Allocation counter, so the tests can assert that nothing leaks.
/*! Mirrors CrtAllocator (malloc/free, kNeedFree == true), which is the configuration a database
    engine holding long-lived, mutable rows uses. Having the allocator as a template parameter is
    what makes this possible without hooking RAPIDJSON_MALLOC, which would be an ODR hazard:
    CrtAllocator's members are inline, so two translation units hooking them differently would
    give the linker two conflicting definitions to choose between.
*/
struct CountingAllocator {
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
    bool operator==(const CountingAllocator&) const RAPIDJSON_NOEXCEPT { return true; }
    bool operator!=(const CountingAllocator&) const RAPIDJSON_NOEXCEPT { return false; }
};
size_t CountingAllocator::live = 0;

//! Stateless apart from the static counter, so one instance serves every test.
CountingAllocator allocator;

typedef GenericShape<UTF8<>, CountingAllocator>       TestShape;
typedef GenericShapedValue<UTF8<>, CountingAllocator> TestRow;
typedef GenericValue<UTF8<>, CountingAllocator>       TestValue;

const char* kCols[] = { "id", "user_id", "status", "amount", "region_code" };
const SizeType kNumCols = 5;

SizeType Len(const char* s) { return static_cast<SizeType>(std::strlen(s)); }

std::string Serialize(const TestRow& row) {
    StringBuffer sb;
    Writer<StringBuffer> writer(sb);
    row.Accept(writer);
    return std::string(sb.GetString(), sb.GetSize());
}

} // namespace

TEST(ShapedValue, ShapeBuildAndLookup) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));

    EXPECT_EQ(kNumCols, shape.Count());
    for (SizeType i = 0; i < kNumCols; i++) {
        EXPECT_EQ(i, shape.IndexOf(kCols[i], Len(kCols[i])));
        EXPECT_EQ(Len(kCols[i]), shape.GetNameLength(i));
        EXPECT_EQ(0, std::memcmp(shape.GetName(i), kCols[i], shape.GetNameLength(i)));
    }
    EXPECT_EQ(TestShape::kNotFound, shape.IndexOf("nope", 4));
    EXPECT_EQ(TestShape::kNotFound, shape.IndexOf("", 0));
    EXPECT_EQ(TestShape::kNotFound, shape.IndexOf("i", 1));   // prefix must not match
}

TEST(ShapedValue, ShapePrecomputedHash) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    for (SizeType i = 0; i < kNumCols; i++) {
        const uint32_t h = TestShape::HashName(kCols[i], Len(kCols[i]));
        EXPECT_EQ(i, shape.IndexOf(kCols[i], Len(kCols[i]), h));
    }
}

TEST(ShapedValue, ShapeExplicitLengths) {
    const char* names[] = { "a\0b", "c" };          // embedded null, addressed by length
    const SizeType lengths[] = { 3, 1 };
    TestShape shape;
    ASSERT_TRUE(shape.Build(names, lengths, 2, allocator));

    EXPECT_EQ(0u, shape.IndexOf("a\0b", 3));
    EXPECT_EQ(1u, shape.IndexOf("c", 1));
    EXPECT_EQ(TestShape::kNotFound, shape.IndexOf("a", 1));
}

TEST(ShapedValue, ShapeManyColumns) {
    // Exercise probing and bucket growth well past one cache line.
    const SizeType n = 257;
    std::vector<std::string> owned;
    std::vector<const char*> names;
    for (SizeType i = 0; i < n; i++) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "column_%u", i);
        owned.push_back(std::string(buf));
    }
    for (SizeType i = 0; i < n; i++)
        names.push_back(owned[i].c_str());

    TestShape shape;
    ASSERT_TRUE(shape.Build(&names[0], 0, n, allocator));
    EXPECT_EQ(n, shape.Count());
    for (SizeType i = 0; i < n; i++)
        EXPECT_EQ(i, shape.IndexOf(owned[i].c_str(), Len(owned[i].c_str())));
    EXPECT_EQ(TestShape::kNotFound, shape.IndexOf("column_999", 10));
}

#if RAPIDJSON_HAS_STDSTRING
TEST(ShapedValue, StdStringSupport) {
    std::vector<std::string> columns;
    for (SizeType i = 0; i < kNumCols; i++)
        columns.push_back(std::string(kCols[i]));

    TestShape shape;
    ASSERT_TRUE(shape.Build(&columns[0], kNumCols, allocator));
    EXPECT_EQ(kNumCols, shape.Count());
    for (SizeType i = 0; i < kNumCols; i++) {
        EXPECT_EQ(i, shape.IndexOf(columns[i]));
        EXPECT_EQ(i, shape.IndexOf(columns[i], TestShape::HashName(columns[i])));
    }
    EXPECT_EQ(TestShape::kNotFound, shape.IndexOf(std::string("nope")));

    TestRow row(shape, allocator);
    TestValue v;
    v.SetInt64(11);
    row.AddMember(std::string("user_id"), v, allocator);
    EXPECT_EQ(1u, row.IndexOf(std::string("user_id")));
    EXPECT_TRUE(row.HasMember(std::string("user_id")));
    EXPECT_FALSE(row.HasMember(std::string("status")));
    EXPECT_EQ(11, row.FindMember(std::string("user_id"))->GetInt64());

    TestValue o;
    o.SetInt64(22);
    row.AddMember(std::string("dynamic_key"), o, allocator);
    EXPECT_EQ(22, row.FindMember(std::string("dynamic_key"))->GetInt64());

    EXPECT_TRUE(row.RemoveMember(std::string("user_id")));
    EXPECT_TRUE(row.RemoveMember(std::string("dynamic_key")));
    EXPECT_EQ(0u, row.MemberCount());
}
#endif

#if RAPIDJSON_HAS_STD_STRING_VIEW
TEST(ShapedValue, StdStringViewSupport) {
    std::vector<std::string_view> columns;
    for (SizeType i = 0; i < kNumCols; i++)
        columns.push_back(std::string_view(kCols[i]));

    TestShape shape;
    ASSERT_TRUE(shape.Build(&columns[0], kNumCols, allocator));
    for (SizeType i = 0; i < kNumCols; i++) {
        EXPECT_EQ(i, shape.IndexOf(columns[i]));
        EXPECT_EQ(columns[i], shape.GetNameView(i));
    }

    TestRow row(shape, allocator);
    TestValue v;
    v.SetInt64(33);
    row.AddMember(std::string_view("amount"), v, allocator);
    EXPECT_EQ(3u, row.IndexOf(std::string_view("amount")));
    EXPECT_EQ(33, row.FindMember(std::string_view("amount"))->GetInt64());

    // A view over a larger buffer must be honoured by length, not read to a terminator.
    const char* backing = "amount_and_then_some_trailing_text";
    EXPECT_EQ(3u, row.IndexOf(std::string_view(backing, 6)));
    EXPECT_EQ(TestShape::kNotFound, shape.IndexOf(std::string_view(backing, 7)));

    EXPECT_TRUE(row.RemoveMember(std::string_view("amount")));
    EXPECT_EQ(0u, row.MemberCount());
}
#endif

TEST(ShapedValue, SlotsStartAbsent) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));

    TestRow row(shape, allocator);
    EXPECT_EQ(kNumCols, row.SlotCount());
    EXPECT_EQ(0u, row.MemberCount());
    for (SizeType i = 0; i < kNumCols; i++)
        EXPECT_FALSE(row.IsPresent(i));
    EXPECT_TRUE(row.FindMember("id") == 0);
    EXPECT_EQ("{}", Serialize(row));
}

TEST(ShapedValue, SetGetClearSlot) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue v;
    v.SetInt64(1234);
    row.SetSlot(0, v);
    EXPECT_TRUE(row.IsPresent(0));
    EXPECT_EQ(1234, row.GetSlot(0).GetInt64());
    EXPECT_EQ(1u, row.MemberCount());
    EXPECT_TRUE(v.IsNull());                        // moved from

    // Overwriting a present slot must not leak the old value.
    TestValue v2;
    v2.SetString("replacement string long enough to heap allocate", allocator);
    row.SetSlot(0, v2);
    EXPECT_STREQ("replacement string long enough to heap allocate", row.GetSlot(0).GetString());
    EXPECT_EQ(1u, row.MemberCount());

    row.ClearSlot(0);
    EXPECT_FALSE(row.IsPresent(0));
    EXPECT_EQ(0u, row.MemberCount());
    row.ClearSlot(0);                               // clearing twice is harmless
    EXPECT_FALSE(row.IsPresent(0));
}

TEST(ShapedValue, PresentNullIsNotAbsent) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    // A SQL NULL is a present slot holding a JSON null -- distinct from a column that was
    // never projected.
    TestValue nullValue;
    row.SetSlot(2, nullValue);
    EXPECT_TRUE(row.IsPresent(2));
    EXPECT_TRUE(row.GetSlot(2).IsNull());
    EXPECT_EQ(1u, row.MemberCount());
    EXPECT_EQ("{\"status\":null}", Serialize(row));
    EXPECT_FALSE(row.IsPresent(0));                 // never set
}

TEST(ShapedValue, AddMemberShapedGoesToSlot) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue v;
    v.SetInt64(7);
    row.AddMember("user_id", v, allocator);
    EXPECT_TRUE(row.IsPresent(1));
    EXPECT_TRUE(row.GetOverflow() == 0);            // no overflow for a schema column
    EXPECT_EQ(7, row.FindMember("user_id")->GetInt64());
}

TEST(ShapedValue, AddMemberUnknownSpillsToOverflow) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue v;
    v.SetString("dynamic", allocator);
    row.AddMember("adhoc_tag", v, allocator);
    ASSERT_TRUE(row.GetOverflow() != 0);
    EXPECT_EQ(1u, row.MemberCount());
    EXPECT_STREQ("dynamic", row.FindMember("adhoc_tag")->GetString());

    // Replacing an overflow member must not duplicate it.
    TestValue v2;
    v2.SetInt64(99);
    row.AddMember("adhoc_tag", v2, allocator);
    EXPECT_EQ(1u, row.MemberCount());
    EXPECT_EQ(99, row.FindMember("adhoc_tag")->GetInt64());
}

TEST(ShapedValue, AddMemberWithValueName) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue shapedName;
    shapedName.SetString("status", allocator);
    TestValue a;
    a.SetInt64(1);
    row.AddMember(shapedName, a, allocator);
    EXPECT_TRUE(shapedName.IsNull());               // consumed
    EXPECT_EQ(1, row.GetSlot(2).GetInt64());

    TestValue overflowName;
    overflowName.SetString("not_a_column", allocator);
    TestValue b;
    b.SetInt64(2);
    row.AddMember(overflowName, b, allocator);
    EXPECT_EQ(2, row.FindMember("not_a_column")->GetInt64());
}

TEST(ShapedValue, FindMember) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue a; a.SetInt64(1);
    row.AddMember("id", a, allocator);
    TestValue b; b.SetString("extra", allocator);
    row.AddMember("not_a_column", b, allocator);

    EXPECT_TRUE(row.FindMember("id") != 0);             // shaped, present
    EXPECT_TRUE(row.FindMember("status") == 0);         // shaped, absent
    EXPECT_TRUE(row.FindMember("not_a_column") != 0);   // overflow
    EXPECT_TRUE(row.FindMember("missing") == 0);        // neither
    EXPECT_TRUE(row.HasMember("id"));
    EXPECT_FALSE(row.HasMember("status"));

    const TestRow& constRow = row;
    EXPECT_TRUE(constRow.FindMember("id") != 0);
}

TEST(ShapedValue, FindMemberWithCachedHash) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue a; a.SetInt64(5);
    row.SetSlot(0, a);
    TestValue b; b.SetInt64(6);
    row.AddMember("overflow_key", b, allocator);

    for (SizeType i = 0; i < kNumCols; i++) {
        const uint32_t h = TestShape::HashName(kCols[i], Len(kCols[i]));
        EXPECT_EQ(row.FindMember(kCols[i], Len(kCols[i])),
                  row.FindMember(kCols[i], Len(kCols[i]), h));
    }
    const uint32_t ho = TestShape::HashName("overflow_key", 12);
    ASSERT_TRUE(row.FindMember("overflow_key", 12, ho) != 0);
    EXPECT_EQ(6, row.FindMember("overflow_key", 12, ho)->GetInt64());
    EXPECT_TRUE(row.FindMember("missing", 7, TestShape::HashName("missing", 7)) == 0);
}

TEST(ShapedValue, RemoveMember) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue a; a.SetInt64(1);
    row.AddMember("id", a, allocator);
    TestValue b; b.SetString("extra", allocator);
    row.AddMember("not_a_column", b, allocator);

    EXPECT_TRUE(row.RemoveMember("id"));
    EXPECT_FALSE(row.RemoveMember("id"));            // already absent
    EXPECT_FALSE(row.RemoveMember("status"));        // shaped but never present
    EXPECT_TRUE(row.RemoveMember("not_a_column"));
    EXPECT_FALSE(row.RemoveMember("not_a_column"));
    EXPECT_FALSE(row.RemoveMember("never_existed"));
    EXPECT_EQ(0u, row.MemberCount());
}

TEST(ShapedValue, AcceptSkipsAbsentSlots) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue a; a.SetInt64(42);
    row.SetSlot(0, a);
    TestValue b; b.SetDouble(19.5);
    row.SetSlot(3, b);
    TestValue c; c.SetBool(true);
    row.AddMember("dynamic_flag", c, allocator);

    // Only projected columns are emitted, in shape order, overflow last.
    EXPECT_EQ("{\"id\":42,\"amount\":19.5,\"dynamic_flag\":true}", Serialize(row));
}

TEST(ShapedValue, NestedValuesInSlots) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue nested(kObjectType);
    TestValue inner;
    inner.SetString("nested string value that is long", allocator);
    nested.AddMember("k", inner, allocator);

    TestValue arr(kArrayType);
    for (int i = 0; i < 5; i++)
        arr.PushBack(TestValue(i), allocator);

    row.SetSlot(0, nested);
    row.SetSlot(1, arr);

    EXPECT_TRUE(row.GetSlot(0).IsObject());
    EXPECT_TRUE(row.GetSlot(1).IsArray());
    EXPECT_EQ(5u, row.GetSlot(1).Size());
    EXPECT_STREQ("nested string value that is long", row.GetSlot(0)["k"].GetString());
}

TEST(ShapedValue, DeepCopyIsIndependent) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    TestValue a;
    a.SetString("original value long enough to heap allocate", allocator);
    row.SetSlot(0, a);
    TestValue b;
    b.SetString("overflow value", allocator);
    row.AddMember("extra", b, allocator);

    const std::string before = Serialize(row);
    TestRow copy(row, allocator);
    EXPECT_EQ(before, Serialize(copy));

    row.ClearSlot(0);
    row.RemoveMember("extra");
    EXPECT_EQ(before, Serialize(copy));
    EXPECT_EQ("{}", Serialize(row));
}

TEST(ShapedValue, CopySharesConstStringsByDefault) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
    TestRow row(shape, allocator);

    // Stands in for an interned dictionary value: the row points at it, it does not own it.
    const char* dictionaryValue = "a dictionary value far too long to be stored inline";
    TestValue v;
    v.SetString(StringRef(dictionaryValue, Len(dictionaryValue)));
    row.SetSlot(0, v);
    TestValue o;
    o.SetString(StringRef(dictionaryValue, Len(dictionaryValue)));
    row.AddMember("overflow_key", o, allocator);

    TestRow copy(row, allocator);                              // default: copyConstStrings == false

    EXPECT_EQ(dictionaryValue, copy.GetSlot(0).GetString());
    EXPECT_EQ(dictionaryValue, copy.FindMember("overflow_key")->GetString());
}

TEST(ShapedValue, CopyConstStringsDetachesFromDictionary) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));

    // A heap-allocated stand-in for the dictionary, so it can actually be freed below and any
    // surviving reference becomes a use-after-free that ASan will catch.
    const char* kText = "a dictionary value far too long to be stored inline";
    const size_t textLen = std::strlen(kText);
    char* dictionary = static_cast<char*>(std::malloc(textLen + 1));
    std::memcpy(dictionary, kText, textLen + 1);
    const char* shortText = "USD";
    char* shortDict = static_cast<char*>(std::malloc(4));
    std::memcpy(shortDict, shortText, 4);

    TestRow detached;
    {
        TestRow row(shape, allocator);
        TestValue v;
        v.SetString(StringRef(dictionary, static_cast<SizeType>(textLen)));
        row.SetSlot(0, v);
        TestValue s;
        s.SetString(StringRef(shortDict, 3));
        row.SetSlot(1, s);                          // short enough to be inlined by the copy
        TestValue o;
        o.SetString(StringRef(dictionary, static_cast<SizeType>(textLen)));
        row.AddMember("overflow_key", o, allocator);

        detached.CopyFrom(row, allocator, true);

        EXPECT_NE(dictionary, detached.GetSlot(0).GetString());
        EXPECT_NE(dictionary, detached.FindMember("overflow_key")->GetString());
    }

    // Drop the dictionary. A correctly detached row is unaffected.
    std::free(dictionary);
    std::free(shortDict);

    EXPECT_STREQ(kText, detached.GetSlot(0).GetString());
    EXPECT_STREQ(shortText, detached.GetSlot(1).GetString());
    EXPECT_STREQ(kText, detached.FindMember("overflow_key")->GetString());
}

TEST(ShapedValue, CopyFromReplacesExistingContent) {
    TestShape shapeA, shapeB;
    const char* colsB[] = { "x", "y" };
    ASSERT_TRUE(shapeA.Build(kCols, 0, kNumCols, allocator));
    ASSERT_TRUE(shapeB.Build(colsB, 0, 2, allocator));

    TestRow target(shapeB, allocator);
    TestValue x;
    x.SetString("content that target holds before being overwritten", allocator);
    target.SetSlot(0, x);

    TestRow source(shapeA, allocator);
    TestValue v;
    v.SetInt64(7);
    source.SetSlot(3, v);

    target.CopyFrom(source, allocator);
    EXPECT_EQ(kNumCols, target.SlotCount());        // rebound to shapeA
    EXPECT_EQ(1u, target.MemberCount());
    EXPECT_EQ(7, target.GetSlot(3).GetInt64());
    EXPECT_TRUE(target.FindMember("x") == 0);

    // Self-assignment must be a no-op, not a use-after-free.
    target.CopyFrom(target, allocator);
    EXPECT_EQ(1u, target.MemberCount());
    EXPECT_EQ(7, target.GetSlot(3).GetInt64());
}

TEST(ShapedValue, SetShapeRebinds) {
    TestShape shapeA, shapeB;
    const char* colsB[] = { "x", "y" };
    ASSERT_TRUE(shapeA.Build(kCols, 0, kNumCols, allocator));
    ASSERT_TRUE(shapeB.Build(colsB, 0, 2, allocator));

    TestRow row(shapeA, allocator);
    TestValue a;
    a.SetString("value held across the rebind", allocator);
    row.SetSlot(0, a);
    EXPECT_EQ(kNumCols, row.SlotCount());

    ASSERT_TRUE(row.SetShape(shapeB, allocator));
    EXPECT_EQ(2u, row.SlotCount());
    EXPECT_EQ(0u, row.MemberCount());
    EXPECT_TRUE(row.FindMember("id") == 0);
    EXPECT_EQ(0u, row.IndexOf("x", 1));
}

TEST(ShapedValue, EmptyShape) {
    TestShape shape;
    const char* none = 0;
    ASSERT_TRUE(shape.Build(&none, 0, 0, allocator));

    TestRow row(shape, allocator);
    EXPECT_EQ(0u, row.SlotCount());
    EXPECT_EQ(0u, row.MemberCount());
    EXPECT_TRUE(row.FindMember("anything") == 0);
    EXPECT_EQ("{}", Serialize(row));

    TestValue v; v.SetInt64(1);
    row.AddMember("only_key", v, allocator);
    EXPECT_EQ(1u, row.MemberCount());
    EXPECT_EQ("{\"only_key\":1}", Serialize(row));
}

TEST(ShapedValue, DefaultConstructedIsInert) {
    TestRow row;
    EXPECT_TRUE(row.GetShape() == 0);
    EXPECT_EQ(0u, row.SlotCount());
    EXPECT_EQ(0u, row.MemberCount());
    EXPECT_TRUE(row.FindMember("anything") == 0);
    EXPECT_FALSE(row.RemoveMember("anything"));
    EXPECT_EQ("{}", Serialize(row));
}

#if RAPIDJSON_HAS_CXX11_RVALUE_REFS
TEST(ShapedValue, MoveSemantics) {
    TestShape shape;
    ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));

    TestRow row(shape, allocator);
    TestValue a;
    a.SetString("moved value long enough to heap allocate", allocator);
    row.SetSlot(0, a);
    const std::string before = Serialize(row);

    TestRow moved(std::move(row));
    EXPECT_EQ(before, Serialize(moved));
    EXPECT_TRUE(row.GetShape() == 0);
    EXPECT_EQ(0u, row.SlotCount());

    TestRow assigned;
    assigned = std::move(moved);
    EXPECT_EQ(before, Serialize(assigned));
    EXPECT_TRUE(moved.GetShape() == 0);
}
#endif

TEST(ShapedValue, Sizes) {
    // The layouts in shape.h / shapedvalue.h are chosen for these. If one regresses, check
    // what was added rather than simply relaxing the bound.
    EXPECT_EQ(24u, sizeof(TestRow));
    EXPECT_EQ(16u, sizeof(TestValue));
}

TEST(ShapedValue, NoLeaks) {
    const size_t liveBefore = CountingAllocator::live;
    {
        TestShape shape;
        ASSERT_TRUE(shape.Build(kCols, 0, kNumCols, allocator));
        for (int iteration = 0; iteration < 50; iteration++) {
            TestRow row(shape, allocator);
            for (SizeType i = 0; i < kNumCols; i++) {
                TestValue v;
                v.SetString("a string long enough to force a heap allocation", allocator);
                row.SetSlot(i, v);
            }
            TestValue extra;
            extra.SetString("overflow string long enough to heap allocate", allocator);
            row.AddMember("dynamic_key", extra, allocator);

            TestRow copy(row, allocator);
            EXPECT_EQ(Serialize(row), Serialize(copy));
            TestRow detached(row, allocator, true);
            EXPECT_EQ(Serialize(row), Serialize(detached));

            row.ClearSlot(0);
            row.RemoveMember("dynamic_key");
            row.RemoveMember("status");
        }
        shape.Destroy();
    }
    EXPECT_EQ(liveBefore, CountingAllocator::live);
}
