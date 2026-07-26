# Shaped Rows

A shaped row is an alternative in-memory representation for JSON objects where many values share
the same set of keys -- rows of a database table. It trades the generality of `GenericValue` for
a flat, indexed layout that is smaller and faster to build, read and destroy.

This is a fork-specific extension. It coexists with `GenericValue`; nothing in the DOM changes.

[TOC]

# Motivation {#Motivation}

A `GenericValue` object stores each member as a `{name, value}` pair. After the 48-bit pointer
packing described in [Sizes](#Sizes), a `Value` is 16 bytes and a `Member` is 32 -- **exactly half
name, half value**. A table of one million 12-column rows therefore stores the same twelve column
name strings one million times.

That redundancy is structural, not a constant factor to tune away. Shaped rows remove it by
pointing every row of a table at one shared `GenericShape` and storing only the values:

~~~~~~~~~~
GenericShape        (one per table)          GenericShapedValue  (one per row, 24 bytes)
  "id"        -> 0                             shape_    ------> the shared shape
  "user_id"   -> 1                             values_   ------> Value[count] + presence bitmap
  "status"    -> 2                             overflow_ ------> null in the common case
  ...
~~~~~~~~~~

The second gain is access. Because a column's position is fixed for the whole table, a query
planner can resolve a name to a slot index once and then subscript every row directly, instead of
searching each row for the name.

# The three types {#Types}

~~~~~~~~~~cpp
namespace rapidjson {

template <typename Encoding, typename Allocator = CrtAllocator>
class GenericShape;              // column name -> slot index, one per table

template <typename Encoding, typename Allocator = CrtAllocator>
class GenericShapedValue;        // a row

template <typename Encoding, typename Allocator = CrtAllocator,
          typename StackAllocator = CrtAllocator>
class GenericShapedDocument;     // parses JSON directly into a row

typedef GenericShape<UTF8<> >              Shape;
typedef GenericShapedValue<UTF8<> >        ShapedValue;
typedef GenericShapedDocument<UTF8<> >     ShapedDocument;
typedef GenericValue<UTF8<>, CrtAllocator> ColumnValue;   // type held in a slot

} // namespace rapidjson
~~~~~~~~~~

Headers: `rapidjson/shape.h`, `rapidjson/shapedvalue.h`, `rapidjson/shapeddocument.h`.

The default allocator is `CrtAllocator`, not `MemoryPoolAllocator`. A database engine holding
long-lived, mutable rows cannot use RapidJSON's arena: the arena never frees, so a row mutated
over its lifetime would grow without bound. The parameter is kept so tests can substitute a
counting allocator and so a caller can pool a read-only batch.

# Basic usage {#Usage}

~~~~~~~~~~cpp
#include "rapidjson/shapedvalue.h"

using namespace rapidjson;

const char* columns[] = { "id", "user_id", "status", "amount" };

CrtAllocator allocator;                       // owned by the table, shared by all its rows
Shape shape;
shape.Build(columns, 0, 4, allocator);        // once per table

ShapedValue row(shape, allocator);

ColumnValue v;
v.SetInt64(1001);                  row.SetSlot(0, v);
v.SetString("settled", allocator); row.SetSlot(2, v);

printf("%lld\n", (long long)row.GetSlot(0).GetInt64());
~~~~~~~~~~

`Build` also accepts `std::string` and `std::string_view` arrays, which is usually how a catalog
holds column names:

~~~~~~~~~~cpp
std::vector<std::string> columns = { "id", "user_id", "status", "amount" };
shape.Build(&columns[0], static_cast<SizeType>(columns.size()), allocator);
~~~~~~~~~~

The shape's names are copied into it, so the caller's buffers need not outlive it.

# Access {#Access}

## By index -- the fast path {#ByIndex}

Resolve names once, while planning. Everything after that is an array subscript.

~~~~~~~~~~cpp
// Planning, once per query.
const SizeType statusCol = shape.IndexOf("status", 6);
const SizeType amountCol = shape.IndexOf("amount", 6);
if (statusCol == Shape::kNotFound)
    return UnknownColumn("status");

// Execution, per row.
for (size_t i = 0; i < rows.size(); i++) {
    if (!rows[i].IsPresent(statusCol))
        continue;
    total += rows[i].GetSlot(amountCol).GetDouble();
}
~~~~~~~~~~

## By name {#ByName}

`FindMember` returns a pointer to the value, or null. It consults the shape index first and only
falls back to the overflow object on a miss.

~~~~~~~~~~cpp
if (const ColumnValue* v = row.FindMember("status"))
    Use(v->GetString());
~~~~~~~~~~

Name lookup is **not** automatically faster than a plain object. Hashing `"created_at"` is ten
dependent FNV-1a steps, which can cost more than scanning a short member list -- especially since
`GenericValue::StringEqual` short-circuits when the key happens to be the same pointer as the
stored name. Measured on a 12-column row:

| key form                             | `GenericValue` | shaped, by name    | shaped, cached hash |
|--------------------------------------|----------------|--------------------|---------------------|
| key is the *same pointer* as the name | 114.04 ns      | 123.11 ns (0.93x)  | 85.73 ns (1.33x)    |
| key is a distinct copy (realistic)    | 168.51 ns      | 122.96 ns (1.37x)  | 86.29 ns (1.95x)    |

If you must look up by name in a loop, cache the hash:

~~~~~~~~~~cpp
const uint32_t h = Shape::HashName("status", 6);
for (size_t i = 0; i < rows.size(); i++)
    if (const ColumnValue* v = rows[i].FindMember("status", 6, h))
        Use(*v);
~~~~~~~~~~

The large, reliable win is the index path, not a faster name lookup.

# Presence: absent is not NULL {#Presence}

Every slot is either **present** (it holds a value, which may itself be JSON null) or **absent**
(never set, or removed). Slots start absent. This distinguishes a SQL `NULL` from a column that a
projection did not produce, and lets `Accept()` emit only what was actually written rather than
padding a 50-column schema with nulls.

~~~~~~~~~~cpp
ColumnValue nul;                    // JSON null
row.SetSlot(statusCol, nul);        // SQL NULL: present, value is null
// amountCol never written          // absent

row.IsPresent(statusCol);           // true
row.GetSlot(statusCol).IsNull();    // true
row.IsPresent(amountCol);           // false

// Serializes as {"status":null} -- "amount" is skipped entirely.
~~~~~~~~~~

`ClearSlot(i)` returns a slot to absent, destroying whatever it held. `GetSlot` asserts presence;
check `IsPresent` first when the column may not have been projected.

The presence bitmap costs `(count + 7) / 8` bytes and lives in the same allocation as the value
array, immediately after it, so a row is one allocation and the bitmap address is derived rather
than stored.

# Overflow: keys outside the schema {#Overflow}

A key the shape does not know spills into a per-row overflow object -- an ordinary unshaped
`GenericValue` object, allocated on first use and null otherwise. Schema columns are unaffected
and keep their indexed path.

~~~~~~~~~~cpp
ColumnValue tag;
tag.SetString("flagged-for-review", allocator);
row.AddMember("audit_note", tag, allocator);   // not a column -> overflow

row.GetOverflow();                             // non-null now
row.FindMember("audit_note");                  // found via the overflow object
row.FindMember("status");                      // still the shaped fast path
~~~~~~~~~~

This makes the representation a hybrid: mostly-relational rows keep the fast layout while still
tolerating a JSON sidecar. `AddMember` routes to a slot when the name is a column, so it is safe
to use uniformly when you do not know which case you are in.

# Parsing {#Parsing}

`GenericShapedDocument` parses JSON straight into a row, with no intermediate object tree. It
differs from `GenericDocument` in three ways.

It **is not itself a value**. Rather than inheriting from the row type and holding the result, it
writes into a row you supply:

~~~~~~~~~~cpp
#include "rapidjson/shapeddocument.h"

ShapedDocument doc(shape, allocator);          // one per parse site, reused
std::vector<ShapedValue> rows(n);

for (size_t i = 0; i < n; i++)
    if (!doc.ParseInto(rows[i], line[i]))
        return HandleError(doc.GetParseError(), doc.GetErrorOffset());
~~~~~~~~~~

It **holds the allocator** rather than taking one per call, since it is created once per parse
site while rows are created in bulk.

And it **holds no per-parse state**. The destination row, current slot and nesting depth live in
a handler created on the stack for the duration of the call. What persists is only the shape
binding, the allocator, the scratch stack and the last error -- 32 bytes.

Available forms: `ParseInto` (zero-terminated, or pointer plus length, or `std::string` /
`std::string_view`), `ParseInsituInto`, and `ParseStreamInto`. All take parse flags as a template
parameter exactly as `GenericDocument` does.

Nested objects and arrays are built on the document's scratch stack and moved into their column,
so a column may hold an arbitrary JSON subtree. That stack is created only when a nested value or
an overflow key is actually encountered -- **a table whose columns are all scalars never allocates
one** -- and `ReleaseStack()` frees it again.

~~~~~~~~~~cpp
doc.HasParseStack();      // false until a nested value or overflow key appears
doc.ReleaseStack();       // free it; recreated on demand
~~~~~~~~~~

The root must be a JSON object; a bare scalar or array is a parse error.

# String interning {#Interning}

Row construction is bound by the heap allocations for string columns, which both representations
pay identically. Interning fixes that, but **only if it happens upstream of row construction**.

`SetString(StringRef(...))` produces a value that points at external memory and neither copies nor
owns it. Its destructor is a no-op, and a deep copy shares it by pointer rather than duplicating.
So an interned string is free to build, free to destroy and free to copy.

Calling into an intern pool *from inside* the row loop is a net loss above roughly ten distinct
values per column: a pool lookup costs about 7 ns against a small hot table and about 40 ns once
the table no longer fits in cache, while the `malloc` plus `memcpy` it replaces is only worth
about 10 ns per string.

| distinct values      | copy per row | intern at build | presolved pointer |
|----------------------|--------------|-----------------|-------------------|
| 2                    | 71.6 ns      | 64.2 ns (1.12x) | 53.1 ns (1.35x)   |
| 20                   | 71.7 ns      | 93.4 ns (0.77x) | 52.7 ns (1.36x)   |
| 2 000                | 72.9 ns      | 91.2 ns (0.80x) | 52.3 ns (1.39x)   |
| 100 000 (all unique) | 75.7 ns      | 158.7 ns (0.48x)| 52.1 ns (1.45x)   |

Intern while decoding a page or building a column dictionary, then hand resolved pointers to the
row builder. See `example/dbrow/` for a worked `StringDictionary`, deliberately placed in the
example rather than the library because it belongs in a storage layer.

Where interning actually pays, at cardinality 1000 with values already resolved:

| operation   | owned strings | interned refs | speedup |
|-------------|---------------|---------------|---------|
| destroy row | 54.93 ns      | 30.87 ns      | 1.78x   |
| deep copy   | 136.03 ns     | 85.34 ns      | 1.59x   |

# Copying and detaching {#Copying}

Copying is explicit and takes an allocator, as `GenericValue` does.

~~~~~~~~~~cpp
ShapedValue copy(row, allocator);                 // shares non-owning strings
ShapedValue detached(row, allocator, true);       // duplicates them
target.CopyFrom(row, allocator, copyConstStrings);
~~~~~~~~~~

By default a non-owning string -- an interned dictionary value -- is shared with the source rather
than duplicated. That is what makes copying a dictionary-backed row cheap, but it means the copy
stays bound to the dictionary's lifetime. Pass `copyConstStrings = true` to duplicate them so the
copy owns its own text and can outlive the dictionary.

This detaches from the string dictionary **only**. The copy still points at the same shape, which
must outlive it either way; a shape is per-table state and is not duplicated. A row that must be
free of all shared state has to be converted to a plain object value instead.

# Lifetime rules {#Lifetime}

Two things are held by bare pointer and are deliberately not reference counted, to keep atomics
off the hot path:

- **The shape** must outlive every row bound to it, and every document that writes such rows.
- **The string dictionary**, if you intern, must outlive every row referencing it, unless those
  rows were copied with `copyConstStrings = true`.

Both are naturally satisfied when a table catalog owns the shape, the dictionary and the rows --
see `example/dbrow/dbrow.cpp`. If your catalog can drop a table definition while rows are still
live, that invariant needs enforcing a level up.

A shape is immutable once built, so concurrent lookups are safe. `Build` and `Destroy` are not.

# Performance {#Performance}

Measured on Apple M1 Ultra, clang `-O2 -DNDEBUG`, `CrtAllocator`, 12-column mixed-type row,
100k rows. Variants are measured interleaved -- each runs once per round, for 15 rounds -- so
background load hits them equally; the figure reported is the minimum, because contention can
only add time. A sequential harness on the same machine produced numbers that moved 33% between
identical runs, so interleaving is not optional here.

| operation                         | `GenericValue` | `ShapedValue` | speedup    |
|-----------------------------------|----------------|---------------|------------|
| build row (12 cols, 2 strings)    | 89.54 ns       | 78.23 ns      | 1.14x      |
| build row (all-integer)           | 78.00 ns       | 61.92 ns      | 1.26x      |
| lookup 12 cols, same-pointer key  | 114.04 ns      | 16.19 ns      | **7.04x**  |
| lookup 12 cols, distinct key      | 168.51 ns      | 16.20 ns      | **10.40x** |
| deep copy row                     | 161.43 ns      | 133.00 ns     | 1.21x      |
| destroy row                       | 81.69 ns       | 53.32 ns      | 1.53x      |
| live heap bytes per row           | 453            | 263           | **1.72x**  |

The `GenericValue` baseline is given its best case: `MemberReserve(12)` before the first
`AddMember`.

Single-column read and mutation depend strongly on working-set size, so both are reported:

| operation          | rows | working set    | `GenericValue` | `ShapedValue` | speedup   |
|--------------------|------|----------------|----------------|---------------|-----------|
| single column read | 10k  | cache-resident | 16.96 ns       | 2.51 ns       | **6.75x** |
| single column read | 100k | streaming      | 15.94 ns       | 7.37 ns       | 2.16x     |
| mutate one column  | 10k  | cache-resident | 14.20 ns       | 2.60 ns       | **5.47x** |
| mutate one column  | 100k | streaming      | 13.99 ns       | 8.54 ns       | 1.64x     |

Point lookups on a hot working set get the large number; full scans get the small one. The 10k
shaped figures carry a 27-35% spread because the measured region is only about 25 microseconds;
treat them as "very fast" rather than as precise values.

Parsing, 8-column row:

| path                                              | ns/row     |
|---------------------------------------------------|------------|
| Parse into `GenericDocument`, keep it as the row  | 421.9      |
| Parse into a scratch `Document`, move into a row  | 515.0      |
| `ShapedDocument::ParseInto`                       | **403.0**  |

Note that parsing costs roughly five times what building a row from decoded values does. If rows
reach you as JSON text at volume, the parser dominates and the layout work is secondary.

Combined with upstream interning, against the original representation:

| operation      | `GenericValue` + copied strings | `ShapedValue` + interned |            |
|----------------|---------------------------------|--------------------------|------------|
| build row      | 96.78 ns                        | 51.85 ns                 | **1.87x**  |
| destroy row    | 74.76 ns                        | 29.07 ns                 | **2.57x**  |
| heap bytes/row | 462                             | 194                      | **2.38x**  |

# Sizes {#Sizes}

| type                    | bytes |                                              |
|-------------------------|-------|----------------------------------------------|
| `GenericValue`          | 16    | with 48-bit pointer packing                  |
| `GenericValue::Member`  | 32    | exactly half name, half value                |
| `GenericShapedValue`    | 24    | shape, values block, overflow                |
| `GenericShapedDocument` | 32    | half a cache line                            |
| `GenericShape`          | 40    | one per table, not per row                   |
| `GenericDocument`       | 96    | for comparison                               |

`GenericShapedDocument` layout, with no padding except three trailing bytes:

~~~~~~~~~~
offset  size  field
     0     8  const ShapeType* shape_
     8     8  Allocator*       allocator_     referenced, never owned
    16     8  StackType*       stack_         null until a nested value needs it
    24     4  uint32_t         errorOffset_   narrowed from size_t
    28     1  uint8_t          errorCode_     ParseErrorCode, well under 256 values
~~~~~~~~~~

The narrowed error offset caps a single parsed row at 4 GB, asserted in debug builds.

# Related notes {#Related}

Two findings from the same work apply to plain `GenericValue` and are worth knowing even if you
never use shaped rows.

**Always `MemberReserve` an exact column count.** `kDefaultObjectCapacity` is 16, so the first
`AddMember` on any object allocates 512 bytes regardless of how many members follow.

| columns | default capacity 16 | `MemberReserve(n)` | speedup | memory    |
|---------|---------------------|--------------------|---------|-----------|
| 2       | 34.6 ns / 512 B     | 20.1 ns / 64 B     | 1.72x   | 8.0x less |
| 3       | 57.1 ns / 512 B     | 23.8 ns / 96 B     | 2.40x   | 5.3x less |
| 6       | 69.9 ns / 512 B     | 39.2 ns / 192 B    | 1.78x   | 2.7x less |
| 12      | 78.3 ns / 512 B     | 77.3 ns / 384 B    | 1.01x   | 1.33x less|

**Do not lower `RAPIDJSON_VALUE_DEFAULT_OBJECT_CAPACITY` instead.** Growth is 1.5x and every
regrowth under `CrtAllocator` is a real `realloc` plus copy, so the ladder allocates more
cumulative memory than one larger block. At capacity 4 a 12-column row costs **2.7x more time and
2x more memory** than at 16. Exact `MemberReserve` is the correct fix.

| default capacity | 3 columns       | 12 columns              |
|------------------|-----------------|-------------------------|
| 16               | 57.2 ns / 512 B | 77.5 ns / 512 B         |
| 8                | 25.3 ns / 256 B | 112.7 ns / 640 B        |
| 4                | 25.8 ns / 128 B | **208.0 ns / 1056 B**   |
| 2                | 57.2 ns / 160 B | **231.0 ns / 960 B**    |

# Example {#Example}

`example/dbrow/` is a complete worked example: a table catalog owning a shape, a string
dictionary and its rows; ingest with upstream interning; a query that resolves column indices at
plan time; overflow keys; and the absent-versus-NULL distinction. Build it with the `dbrow` CMake
target.
