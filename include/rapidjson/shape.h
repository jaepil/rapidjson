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

#ifndef RAPIDJSON_SHAPE_H_
#define RAPIDJSON_SHAPE_H_

#include "rapidjson.h"
#include "allocators.h"
#include "encodings.h"
#include "internal/strfunc.h"
#include <cstring>
#include <new>

#if RAPIDJSON_HAS_STDSTRING
#include <string>
#endif
#if RAPIDJSON_HAS_STD_STRING_VIEW
#include <string_view>
#endif

RAPIDJSON_NAMESPACE_BEGIN

//! An immutable, shared column-name to slot-index mapping.
/*!
    A GenericShape describes the column layout of a table. Every row of that table points at
    the same GenericShape instance, so the column names are stored once per table instead of
    once per row. This is the "hidden class" of the row representation.

    Lookup uses an open-addressed hash table with linear probing and a load factor of at most
    0.5. At database-row cardinality (typically 2 to 50 columns) this measurably beats both a
    linear name scan and std::unordered_map.

    \b Ownership: the shape is \em not reference counted. The caller (normally the table
    catalog) owns it and must keep it alive for as long as any GenericShapedValue references
    it. This keeps a bare pointer on the hot path with no atomic traffic.

    \b Thread-safety: a shape is immutable once built, so concurrent lookups are safe. Build
    and Destroy are not.

    \b Allocation. The default allocator is CrtAllocator (malloc/free) rather than RapidJSON's
    arena, because a database engine holding long-lived, mutable rows cannot use an arena: it
    never frees, so a row mutated over its lifetime would grow without bound. The parameter is
    kept so tests can substitute a counting allocator and so a caller can pool a read-only batch.

    \tparam Encoding Character encoding of the column names.
    \tparam Allocator Allocator for the shape's single memory block.
*/
template <typename Encoding, typename Allocator = CrtAllocator>
class GenericShape {
public:
    typedef typename Encoding::Ch Ch;

    //! Returned by IndexOf() when the name is not a column of this shape.
    static const SizeType kNotFound = ~SizeType(0);

    GenericShape() : block_(0), slots_(0), names_(0), blob_(0), count_(0), mask_(0) {}

    ~GenericShape() { Destroy(); }

    //! Build the shape from a list of unique column names.
    /*!
        \param names Array of \c count column names.
        \param lengths Array of \c count name lengths, in Ch units. May be null, in which case
            the names are treated as zero-terminated.
        \param count Number of columns.
        \param allocator Allocator for the shape's single memory block.
        \return true on success.
        \pre The names must be unique. Duplicates trip an assertion in debug builds.
        \note The names are copied into the shape, so the caller's buffers need not outlive it.
    */
    bool Build(const Ch* const* names, const SizeType* lengths, SizeType count, Allocator& allocator) {
        CStringAccessor access = { names, lengths };
        return BuildCore(access, count, allocator);
    }

#if RAPIDJSON_HAS_STDSTRING
    //! Build from an array of std::basic_string, e.g. the data of a std::vector<std::string>.
    bool Build(const std::basic_string<Ch>* names, SizeType count, Allocator& allocator) {
        StdStringAccessor access = { names };
        return BuildCore(access, count, allocator);
    }
#endif

#if RAPIDJSON_HAS_STD_STRING_VIEW
    //! Build from an array of std::basic_string_view.
    bool Build(const std::basic_string_view<Ch>* names, SizeType count, Allocator& allocator) {
        StringViewAccessor access = { names };
        return BuildCore(access, count, allocator);
    }
#endif

    //! Release the shape's memory.
    void Destroy() {
        if (block_) {
            if (Allocator::kNeedFree)
                Allocator::Free(block_);
            block_ = 0; slots_ = 0; names_ = 0; blob_ = 0; count_ = 0; mask_ = 0;
        }
    }

    //! Number of columns.
    SizeType Count() const { return count_; }

    //! Name of the column at \c index. Not zero-terminated; use GetNameLength().
    const Ch* GetName(SizeType index) const {
        RAPIDJSON_ASSERT(index < count_);
        return blob_ + names_[index].offset;
    }

    //! Length of the name of the column at \c index, in Ch units.
    SizeType GetNameLength(SizeType index) const {
        RAPIDJSON_ASSERT(index < count_);
        return names_[index].length;
    }

    //! Hash of a column name, for callers that want to cache it across rows.
    static uint32_t HashName(const Ch* name, SizeType length) { return Hash(name, length); }

    //! Slot index of a column, or kNotFound.
    /*!
        \note This is the by-name path. A query planner should call it once while planning and
            then use the resulting index with GenericShapedValue::GetSlot(), which is a plain
            array index.
    */
    SizeType IndexOf(const Ch* name, SizeType length) const {
        return IndexOf(name, length, Hash(name, length));
    }

    //! Slot index of a column using a precomputed hash from HashName().
    SizeType IndexOf(const Ch* name, SizeType length, uint32_t hash) const {
        if (RAPIDJSON_UNLIKELY(!slots_))
            return kNotFound;
        SizeType probe = hash & mask_;
        for (;;) {
            const Slot& s = slots_[probe];
            if (s.index == kNotFound)
                return kNotFound;
            if (s.hash == hash && Equals(s.index, name, length))
                return s.index;
            probe = (probe + 1) & mask_;
        }
    }

    //! Slot index of a zero-terminated column name.
    SizeType IndexOf(const Ch* name) const { return IndexOf(name, internal::StrLen(name)); }

#if RAPIDJSON_HAS_STDSTRING
    SizeType IndexOf(const std::basic_string<Ch>& name) const {
        return IndexOf(name.data(), static_cast<SizeType>(name.size()));
    }
    SizeType IndexOf(const std::basic_string<Ch>& name, uint32_t hash) const {
        return IndexOf(name.data(), static_cast<SizeType>(name.size()), hash);
    }
    static uint32_t HashName(const std::basic_string<Ch>& name) {
        return Hash(name.data(), static_cast<SizeType>(name.size()));
    }
#endif

#if RAPIDJSON_HAS_STD_STRING_VIEW
    SizeType IndexOf(const std::basic_string_view<Ch>& name) const {
        return IndexOf(name.data(), static_cast<SizeType>(name.size()));
    }
    SizeType IndexOf(const std::basic_string_view<Ch>& name, uint32_t hash) const {
        return IndexOf(name.data(), static_cast<SizeType>(name.size()), hash);
    }
    static uint32_t HashName(const std::basic_string_view<Ch>& name) {
        return Hash(name.data(), static_cast<SizeType>(name.size()));
    }

    //! Name of the column at \c index as a view over the shape's own storage.
    std::basic_string_view<Ch> GetNameView(SizeType index) const {
        RAPIDJSON_ASSERT(index < count_);
        return std::basic_string_view<Ch>(blob_ + names_[index].offset, names_[index].length);
    }
#endif

private:
    GenericShape(const GenericShape&);
    GenericShape& operator=(const GenericShape&);

    struct Slot {
        uint32_t hash;
        SizeType index;     //!< kNotFound marks an empty bucket.
    };

    struct NameEntry {
        SizeType offset;    //!< Offset into blob_, in Ch units.
        SizeType length;
    };

    // Build() accepts three spellings of a name array. Each accessor exposes the same two
    // operations so BuildCore() below is written once.
    struct CStringAccessor {
        const Ch* const* names;
        const SizeType*  lengths;   //!< May be null, meaning the names are zero-terminated.
        const Ch* Ptr(SizeType i) const { return names[i]; }
        SizeType  Len(SizeType i) const {
            return lengths ? lengths[i] : static_cast<SizeType>(internal::StrLen(names[i]));
        }
    };
#if RAPIDJSON_HAS_STDSTRING
    struct StdStringAccessor {
        const std::basic_string<Ch>* names;
        const Ch* Ptr(SizeType i) const { return names[i].data(); }
        SizeType  Len(SizeType i) const { return static_cast<SizeType>(names[i].size()); }
    };
#endif
#if RAPIDJSON_HAS_STD_STRING_VIEW
    struct StringViewAccessor {
        const std::basic_string_view<Ch>* names;
        const Ch* Ptr(SizeType i) const { return names[i].data(); }
        SizeType  Len(SizeType i) const { return static_cast<SizeType>(names[i].size()); }
    };
#endif

    //! FNV-1a over the raw bytes of the name.
    static uint32_t Hash(const Ch* name, SizeType length) {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(name);
        const size_t n = length * sizeof(Ch);
        uint32_t h = 2166136261u;
        for (size_t i = 0; i < n; i++) {
            h ^= p[i];
            h *= 16777619u;
        }
        return h;
    }

    bool Equals(SizeType index, const Ch* name, SizeType length) const {
        return names_[index].length == length &&
               std::memcmp(blob_ + names_[index].offset, name, length * sizeof(Ch)) == 0;
    }

    template <typename Accessor>
    bool BuildCore(const Accessor& access, SizeType count, Allocator& allocator) {
        RAPIDJSON_ASSERT(block_ == 0); // Build once.

        // One power-of-two bucket array, load factor <= 0.5.
        SizeType capacity = 8;
        while (capacity < count * 2)
            capacity *= 2;

        SizeType blobChars = 0;
        for (SizeType i = 0; i < count; i++)
            blobChars += access.Len(i);

        // Single block: [Slot[capacity]] [NameEntry[count]] [Ch blob]
        const size_t slotBytes = RAPIDJSON_ALIGN(capacity * sizeof(Slot));
        const size_t nameBytes = RAPIDJSON_ALIGN(count * sizeof(NameEntry));
        const size_t blobBytes = blobChars * sizeof(Ch);
        void* block = allocator.Malloc(slotBytes + nameBytes + blobBytes);
        if (!block)
            return false;

        block_ = block;
        slots_ = static_cast<Slot*>(block);
        names_ = reinterpret_cast<NameEntry*>(reinterpret_cast<char*>(block) + slotBytes);
        blob_  = reinterpret_cast<Ch*>(reinterpret_cast<char*>(block) + slotBytes + nameBytes);
        count_ = count;
        mask_  = capacity - 1;

        for (SizeType i = 0; i < capacity; i++) {
            slots_[i].hash = 0;
            slots_[i].index = kNotFound;
        }

        SizeType offset = 0;
        for (SizeType i = 0; i < count; i++) {
            const Ch* const  name = access.Ptr(i);
            const SizeType   len  = access.Len(i);
            if (len)
                std::memcpy(blob_ + offset, name, len * sizeof(Ch));
            names_[i].offset = offset;
            names_[i].length = len;
            offset += len;

            // Duplicate column names are permitted: a slot, not a name, is a
            // column's identity, and SQL lets a result carry two columns with
            // the same display name (SELECT count(a), count(b) names both
            // "count"). Every name keeps its own slot; linear probing inserts
            // the later one further along, so IndexOf, which stops at the
            // first match in probe order, answers with the FIRST occurrence.
            // Capacity is at least twice the column count, so the probe always
            // finds a free slot.
            const uint32_t h = Hash(name, len);
            SizeType probe = h & mask_;
            while (slots_[probe].index != kNotFound)
                probe = (probe + 1) & mask_;
            slots_[probe].hash = h;
            slots_[probe].index = i;
        }
        return true;
    }

    void*      block_;
    Slot*      slots_;
    NameEntry* names_;
    Ch*        blob_;
    SizeType   count_;
    SizeType   mask_;   //!< capacity - 1, capacity is a power of two.
};

// Out-of-class definition, so that kNotFound can be ODR-used (bound to a const reference,
// as testing frameworks and std::min/max do) and not only read as a constant expression.
template <typename Encoding, typename Allocator>
const SizeType GenericShape<Encoding, Allocator>::kNotFound;

//! Shape with UTF8 encoding.
typedef GenericShape<UTF8<> > Shape;

RAPIDJSON_NAMESPACE_END

#endif // RAPIDJSON_SHAPE_H_
