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

#ifndef RAPIDJSON_SHAPEDVALUE_H_
#define RAPIDJSON_SHAPEDVALUE_H_

#include "document.h"
#include "shape.h"

RAPIDJSON_NAMESPACE_BEGIN

//! A database row: a shared column layout plus a flat value array, with overflow for extra keys.
/*!
    GenericShapedValue is an alternative to a GenericValue object, specialized for the case
    where many values share the same set of keys -- that is, rows of a database table.

    A plain GenericValue object stores every member as a {name, value} pair, so a table of one
    million 12-column rows stores the same twelve column-name strings one million times. Exactly
    half of each Member is name. GenericShapedValue instead points at a GenericShape owned by
    the table catalog and stores only the values:

    \code
        shape_    -> shared GenericShape (column name -> slot index), one per table
        values_   -> Value[shape_->Count()] followed by a presence bitmap, one allocation
        overflow_ -> null in the common case; an unshaped object Value for non-schema keys
    \endcode

    \b Allocation. The allocator is passed to each mutating call rather than stored, exactly as
    GenericValue does, so a row stays 24 bytes however many of them you hold. The default is
    CrtAllocator (malloc/free) rather than RapidJSON's arena: a database engine holding
    long-lived, mutable rows cannot use an arena, since it never frees and a row mutated over
    its lifetime would grow without bound.

    \b Access. A column that the shape knows about is reached by slot index, which is a plain
    array subscript. A query planner should resolve names to indices once via
    GenericShape::IndexOf() and then use GetSlot()/SetSlot() on every row. Name-based
    FindMember() is also provided: it tries the shape index first and only falls back to the
    overflow object on a miss.

    \b Presence. A slot is either present (it holds a value, which may itself be JSON null) or
    absent (never set, or removed). This distinguishes a SQL NULL from a column that was not
    projected, and lets Accept() emit only the columns a projection actually produced. Slots
    start absent.

    \b Ownership. The shape is a bare pointer and is not reference counted; the caller must keep
    it alive for as long as any row references it. See GenericShape.

    \tparam Encoding Character encoding, must match the shape's.
    \tparam Allocator Allocator for the value block and the overflow object.
*/
template <typename Encoding, typename Allocator = CrtAllocator>
class GenericShapedValue {
public:
    typedef Encoding  EncodingType;
    typedef Allocator AllocatorType;
    typedef typename Encoding::Ch Ch;
    typedef GenericShape<Encoding, Allocator> ShapeType;
    typedef GenericValue<Encoding, Allocator> ValueType;   //!< Type of a column value.

    //! Slot index meaning "not a column of this shape".
    static const SizeType kNotFound = ShapeType::kNotFound;

    GenericShapedValue() RAPIDJSON_NOEXCEPT : shape_(0), values_(0), overflow_(0) {}

    //! Construct a row over \c shape with every slot absent.
    GenericShapedValue(const ShapeType& shape, Allocator& allocator)
        : shape_(0), values_(0), overflow_(0)
    {
        SetShape(shape, allocator);
    }

#if RAPIDJSON_HAS_CXX11_RVALUE_REFS
    GenericShapedValue(GenericShapedValue&& rhs) RAPIDJSON_NOEXCEPT
        : shape_(rhs.shape_), values_(rhs.values_), overflow_(rhs.overflow_)
    {
        rhs.shape_ = 0; rhs.values_ = 0; rhs.overflow_ = 0;
    }

    GenericShapedValue& operator=(GenericShapedValue&& rhs) RAPIDJSON_NOEXCEPT {
        if (RAPIDJSON_LIKELY(this != &rhs)) {
            Destroy();
            shape_ = rhs.shape_; values_ = rhs.values_; overflow_ = rhs.overflow_;
            rhs.shape_ = 0; rhs.values_ = 0; rhs.overflow_ = 0;
        }
        return *this;
    }
#endif

    //! Deep copy constructor.
    GenericShapedValue(const GenericShapedValue& rhs, Allocator& allocator,
                       bool copyConstStrings = false)
        : shape_(0), values_(0), overflow_(0)
    {
        CopyFrom(rhs, allocator, copyConstStrings);
    }

    ~GenericShapedValue() { Destroy(); }

    //! Deep copy \c rhs into this row, releasing whatever it held.
    /*!
        \param rhs Source row.
        \param copyConstStrings Whether to duplicate strings that this row does not own.

        By default (\c false) a non-owning string -- one set from a StringRef, as an interned
        dictionary value is -- is shared with \c rhs rather than duplicated. That is what makes
        copying a dictionary-backed row cheap, but it means the copy stays bound to the
        dictionary's lifetime.

        Pass \c true to duplicate those strings so the copy owns its own text and can outlive
        the dictionary.

        \note This detaches from the string dictionary only. The copy still points at the same
            GenericShape, which must outlive it either way; a shape is per-table state and is
            not duplicated. A row that must be free of \em all shared state has to be converted
            to a plain object value instead.
    */
    GenericShapedValue& CopyFrom(const GenericShapedValue& rhs, Allocator& allocator,
                                 bool copyConstStrings = false) {
        if (RAPIDJSON_UNLIKELY(this == &rhs))
            return *this;
        Destroy();
        if (!rhs.shape_)
            return *this;
        SetShape(*rhs.shape_, allocator);
        const SizeType n = rhs.shape_->Count();
        for (SizeType i = 0; i < n; i++)
            if (rhs.IsPresent(i)) {
                new (&values_[i]) ValueType(rhs.values_[i], allocator, copyConstStrings);
                MarkPresent(i);
            }
        if (rhs.overflow_) {
            overflow_ = static_cast<ValueType*>(allocator.Malloc(sizeof(ValueType)));
            new (overflow_) ValueType(*rhs.overflow_, allocator, copyConstStrings);
        }
        return *this;
    }

    //! Bind the row to \c shape and reset every slot to absent.
    /*!
        \note One allocation: Value[count] followed by the presence bitmap.
    */
    bool SetShape(const ShapeType& shape, Allocator& allocator) {
        Destroy();
        shape_ = &shape;
        const SizeType n = shape.Count();
        if (n == 0)
            return true;
        const size_t bytes = BlockSize(n);
        values_ = static_cast<ValueType*>(allocator.Malloc(bytes));
        if (!values_) {
            shape_ = 0;
            return false;
        }
        // A default-constructed GenericValue is all-zero (data_ is value-initialized and
        // kNullFlag == kNullType == 0), so one memset both nulls every slot and clears the
        // presence bitmap. AssertNullValueIsZeroed() checks that invariant in debug builds.
        RAPIDJSON_ASSERT(AssertNullValueIsZeroed());
        std::memset(static_cast<void*>(values_), 0, bytes);
        return true;
    }

    //! The shape this row is bound to, or null.
    const ShapeType* GetShape() const { return shape_; }

    //! Number of slots in the shape, present or absent.
    SizeType SlotCount() const { return shape_ ? shape_->Count() : 0; }

    //! Number of present shaped slots plus overflow members.
    SizeType MemberCount() const {
        SizeType n = 0;
        for (SizeType i = 0; i < SlotCount(); i++)
            if (IsPresent(i))
                n++;
        if (overflow_)
            n += overflow_->MemberCount();
        return n;
    }

    // ---- slot access: the planner path, a plain array subscript ----

    //! Whether the slot at \c index holds a value.
    bool IsPresent(SizeType index) const {
        RAPIDJSON_ASSERT(index < SlotCount());
        return (Bitmap()[index >> 3] & (1u << (index & 7))) != 0;
    }

    //! Value at \c index.
    /*! \pre IsPresent(index) */
    ValueType& GetSlot(SizeType index) {
        RAPIDJSON_ASSERT(IsPresent(index));
        return values_[index];
    }
    const ValueType& GetSlot(SizeType index) const {
        RAPIDJSON_ASSERT(IsPresent(index));
        return values_[index];
    }

    //! Move \c value into the slot at \c index and mark it present.
    /*! \post value is null. */
    GenericShapedValue& SetSlot(SizeType index, ValueType& value) {
        RAPIDJSON_ASSERT(index < SlotCount());
        // An absent slot is already a valid null Value (SetShape memsets the block), and
        // GenericValue's move assignment releases whatever the slot held before. So this one
        // assignment covers both the present and absent cases with no presence branch.
        values_[index] = value;
        MarkPresent(index);
        return *this;
    }

#if RAPIDJSON_HAS_CXX11_RVALUE_REFS
    GenericShapedValue& SetSlot(SizeType index, ValueType&& value) {
        return SetSlot(index, value);
    }
#endif

    //! Mark the slot at \c index absent, destroying any value it held.
    GenericShapedValue& ClearSlot(SizeType index) {
        RAPIDJSON_ASSERT(index < SlotCount());
        if (IsPresent(index)) {
            values_[index].~ValueType();
            std::memset(static_cast<void*>(&values_[index]), 0, sizeof(ValueType));
            Bitmap()[index >> 3] = static_cast<unsigned char>(Bitmap()[index >> 3] & ~(1u << (index & 7)));
        }
        return *this;
    }

    // ---- name access: shape index first, overflow only on a miss ----

    //! Slot index of \c name, or kNotFound if it is not a shaped column.
    SizeType IndexOf(const Ch* name, SizeType length) const {
        return shape_ ? shape_->IndexOf(name, length) : kNotFound;
    }

    //! Slot index of \c name using a hash precomputed with GenericShape::HashName().
    SizeType IndexOf(const Ch* name, SizeType length, uint32_t hash) const {
        return shape_ ? shape_->IndexOf(name, length, hash) : kNotFound;
    }

    //! Find a member by name, or null.
    /*!
        \note Hashing the name costs more than scanning a short member list, so this is only a
            win over a plain object when the hash is reused. Prefer the GetSlot() index path;
            failing that, cache the hash with GenericShape::HashName() and use the three
            argument overload below.
    */
    ValueType* FindMember(const Ch* name, SizeType length) {
        const SizeType i = IndexOf(name, length);
        if (i != kNotFound)
            return IsPresent(i) ? &values_[i] : 0;
        return FindOverflow(name, length);
    }
    const ValueType* FindMember(const Ch* name, SizeType length) const {
        return const_cast<GenericShapedValue&>(*this).FindMember(name, length);
    }

    //! Find a member using a hash precomputed with GenericShape::HashName().
    ValueType* FindMember(const Ch* name, SizeType length, uint32_t hash) {
        const SizeType i = IndexOf(name, length, hash);
        if (i != kNotFound)
            return IsPresent(i) ? &values_[i] : 0;
        return FindOverflow(name, length);
    }
    const ValueType* FindMember(const Ch* name, SizeType length, uint32_t hash) const {
        return const_cast<GenericShapedValue&>(*this).FindMember(name, length, hash);
    }

    ValueType* FindMember(const Ch* name) { return FindMember(name, internal::StrLen(name)); }
    const ValueType* FindMember(const Ch* name) const { return FindMember(name, internal::StrLen(name)); }

    bool HasMember(const Ch* name, SizeType length) const { return FindMember(name, length) != 0; }
    bool HasMember(const Ch* name) const { return FindMember(name) != 0; }

    //! Add or replace a member by name.
    /*!
        If \c name is a shaped column the value goes into its slot. Otherwise it spills into the
        overflow object, which is allocated on first use.
        \post value is null.
    */
    GenericShapedValue& AddMember(const Ch* name, SizeType length, ValueType& value,
                                  Allocator& allocator) {
        const SizeType i = IndexOf(name, length);
        if (i != kNotFound)
            return SetSlot(i, value);
        ValueType n(name, length, allocator);
        return AddOverflowMember(n, value, allocator);
    }

    //! Add or replace a member whose name is already a string Value.
    /*!
        Mirrors GenericValue::AddMember(GenericValue&, GenericValue&, Allocator&). If the name
        matches a shaped column its slot is used and the name Value is discarded; otherwise the
        name is moved into the overflow object.
        \post name and value are null.
    */
    GenericShapedValue& AddMember(ValueType& name, ValueType& value, Allocator& allocator) {
        RAPIDJSON_ASSERT(name.IsString());
        const SizeType i = IndexOf(name.GetString(), name.GetStringLength());
        if (i != kNotFound) {
            name.SetNull();
            return SetSlot(i, value);
        }
        return AddOverflowMember(name, value, allocator);
    }

    GenericShapedValue& AddMember(const Ch* name, ValueType& value, Allocator& allocator) {
        return AddMember(name, internal::StrLen(name), value, allocator);
    }

    //! Remove a member by name. Returns true if it was present.
    bool RemoveMember(const Ch* name, SizeType length) {
        const SizeType i = IndexOf(name, length);
        if (i != kNotFound) {
            if (!IsPresent(i))
                return false;
            ClearSlot(i);
            return true;
        }
        if (overflow_)
            return overflow_->RemoveMember(ValueType(StringRef(name, length)));
        return false;
    }
    bool RemoveMember(const Ch* name) { return RemoveMember(name, internal::StrLen(name)); }

#if RAPIDJSON_HAS_STDSTRING
    SizeType IndexOf(const std::basic_string<Ch>& name) const {
        return IndexOf(name.data(), static_cast<SizeType>(name.size()));
    }
    ValueType* FindMember(const std::basic_string<Ch>& name) {
        return FindMember(name.data(), static_cast<SizeType>(name.size()));
    }
    const ValueType* FindMember(const std::basic_string<Ch>& name) const {
        return FindMember(name.data(), static_cast<SizeType>(name.size()));
    }
    ValueType* FindMember(const std::basic_string<Ch>& name, uint32_t hash) {
        return FindMember(name.data(), static_cast<SizeType>(name.size()), hash);
    }
    const ValueType* FindMember(const std::basic_string<Ch>& name, uint32_t hash) const {
        return FindMember(name.data(), static_cast<SizeType>(name.size()), hash);
    }
    bool HasMember(const std::basic_string<Ch>& name) const { return FindMember(name) != 0; }
    GenericShapedValue& AddMember(const std::basic_string<Ch>& name, ValueType& value,
                                  Allocator& allocator) {
        return AddMember(name.data(), static_cast<SizeType>(name.size()), value, allocator);
    }
    bool RemoveMember(const std::basic_string<Ch>& name) {
        return RemoveMember(name.data(), static_cast<SizeType>(name.size()));
    }
#endif

#if RAPIDJSON_HAS_STD_STRING_VIEW
    SizeType IndexOf(const std::basic_string_view<Ch>& name) const {
        return IndexOf(name.data(), static_cast<SizeType>(name.size()));
    }
    ValueType* FindMember(const std::basic_string_view<Ch>& name) {
        return FindMember(name.data(), static_cast<SizeType>(name.size()));
    }
    const ValueType* FindMember(const std::basic_string_view<Ch>& name) const {
        return FindMember(name.data(), static_cast<SizeType>(name.size()));
    }
    ValueType* FindMember(const std::basic_string_view<Ch>& name, uint32_t hash) {
        return FindMember(name.data(), static_cast<SizeType>(name.size()), hash);
    }
    const ValueType* FindMember(const std::basic_string_view<Ch>& name, uint32_t hash) const {
        return FindMember(name.data(), static_cast<SizeType>(name.size()), hash);
    }
    bool HasMember(const std::basic_string_view<Ch>& name) const { return FindMember(name) != 0; }
    GenericShapedValue& AddMember(const std::basic_string_view<Ch>& name, ValueType& value,
                                  Allocator& allocator) {
        return AddMember(name.data(), static_cast<SizeType>(name.size()), value, allocator);
    }
    bool RemoveMember(const std::basic_string_view<Ch>& name) {
        return RemoveMember(name.data(), static_cast<SizeType>(name.size()));
    }
#endif

    //! The overflow object, or null if no non-schema key was ever added.
    const ValueType* GetOverflow() const { return overflow_; }

    //! Serialize as a JSON object. Absent slots are skipped.
    template <typename Handler>
    bool Accept(Handler& handler) const {
        if (!handler.StartObject())
            return false;
        SizeType emitted = 0;
        for (SizeType i = 0; i < SlotCount(); i++) {
            if (!IsPresent(i))
                continue;
            if (!handler.Key(shape_->GetName(i), shape_->GetNameLength(i), false))
                return false;
            if (!values_[i].Accept(handler))
                return false;
            emitted++;
        }
        if (overflow_)
            for (typename ValueType::ConstMemberIterator m = overflow_->MemberBegin();
                 m != overflow_->MemberEnd(); ++m) {
                if (!handler.Key(m->name.GetString(), m->name.GetStringLength(), false))
                    return false;
                if (!m->value.Accept(handler))
                    return false;
                emitted++;
            }
        return handler.EndObject(emitted);
    }

    //! Release everything and return to the empty state.
    void Destroy() {
        if (values_) {
            for (SizeType i = 0; i < shape_->Count(); i++)
                if (IsPresent(i))
                    values_[i].~ValueType();
            if (Allocator::kNeedFree)
                Allocator::Free(values_);
            values_ = 0;
        }
        if (overflow_) {
            overflow_->~ValueType();
            if (Allocator::kNeedFree)
                Allocator::Free(overflow_);
            overflow_ = 0;
        }
        shape_ = 0;
    }

private:
    GenericShapedValue& operator=(const GenericShapedValue&);

    ValueType* FindOverflow(const Ch* name, SizeType length) {
        if (!overflow_)
            return 0;
        typename ValueType::MemberIterator m =
            overflow_->FindMember(ValueType(StringRef(name, length)));
        return m != overflow_->MemberEnd() ? &m->value : 0;
    }

    //! Move \c name and \c value into the overflow object, allocating it on first use.
    GenericShapedValue& AddOverflowMember(ValueType& name, ValueType& value, Allocator& allocator) {
        if (!overflow_) {
            overflow_ = static_cast<ValueType*>(allocator.Malloc(sizeof(ValueType)));
            new (overflow_) ValueType(kObjectType);
        }
        typename ValueType::MemberIterator m = overflow_->FindMember(name);
        if (m != overflow_->MemberEnd()) {
            m->value = value;
            name.SetNull();
        }
        else
            overflow_->AddMember(name, value, allocator);
        return *this;
    }

    static size_t BlockSize(SizeType n) {
        return RAPIDJSON_ALIGN(n * sizeof(ValueType)) + ((n + 7) / 8);
    }

    unsigned char* Bitmap() {
        return reinterpret_cast<unsigned char*>(values_) +
               RAPIDJSON_ALIGN(shape_->Count() * sizeof(ValueType));
    }
    const unsigned char* Bitmap() const {
        return const_cast<GenericShapedValue*>(this)->Bitmap();
    }

    void MarkPresent(SizeType index) {
        Bitmap()[index >> 3] = static_cast<unsigned char>(Bitmap()[index >> 3] | (1u << (index & 7)));
    }

    //! Checks that a default-constructed value really is all-zero, which SetShape() relies on.
    static bool AssertNullValueIsZeroed() {
        ValueType v;
        const unsigned char* p = reinterpret_cast<const unsigned char*>(&v);
        for (size_t i = 0; i < sizeof(ValueType); i++)
            if (p[i] != 0)
                return false;
        return true;
    }

    const ShapeType* shape_;
    ValueType*       values_;    //!< Value[count] followed by the presence bitmap.
    ValueType*       overflow_;  //!< Unshaped object for non-schema keys; null in the common case.
};

// Out-of-class definition, see the matching note in shape.h.
template <typename Encoding, typename Allocator>
const SizeType GenericShapedValue<Encoding, Allocator>::kNotFound;

//! Shaped value with UTF8 encoding and malloc/free allocation.
typedef GenericShapedValue<UTF8<> > ShapedValue;

//! The value type stored in a shaped row's column slot.
typedef GenericValue<UTF8<>, CrtAllocator> ColumnValue;

RAPIDJSON_NAMESPACE_END

#endif // RAPIDJSON_SHAPEDVALUE_H_
