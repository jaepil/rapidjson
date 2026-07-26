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

#ifndef RAPIDJSON_SHAPEDDOCUMENT_H_
#define RAPIDJSON_SHAPEDDOCUMENT_H_

#include "shapedvalue.h"
#include "reader.h"
#include "encodedstream.h"

RAPIDJSON_NAMESPACE_BEGIN

//! Parses JSON directly into a shaped row, without an intermediate object tree.
/*!
    GenericShapedDocument differs from GenericDocument in three deliberate ways.

    It is not itself a value. Rather than inheriting from the row type and holding the parse
    result, it writes into a row you supply:

    \code
        GenericShapedDocument<UTF8<> > doc(shape, allocator);
        std::vector<ShapedValue> rows(n);
        for (size_t i = 0; i < n; i++)
            if (!doc.ParseInto(rows[i], line[i]))
                return HandleError(doc.GetParseError(), doc.GetErrorOffset());
    \endcode

    It holds the allocator rather than taking one per call, since it is created once per parse
    site while rows are created in bulk. Rows themselves take the allocator as an argument so
    they stay 24 bytes; this object stores it and is 32.

    And it holds no per-parse state. Everything that is only meaningful while a parse is running
    -- the destination row, the current slot, the nesting depth -- lives in a handler object
    created on the stack for the duration of the call. What persists is only the shape binding,
    the allocator, the scratch stack and the last error: 32 bytes, half a cache line.

    Keys matching a shaped column go straight into that column's slot. Keys outside the schema
    spill into the row's overflow object, exactly as GenericShapedValue::AddMember does. Nested
    objects and arrays are built on the scratch stack and moved into their column, so a column
    may hold an arbitrary JSON subtree.

    The scratch stack is created only when a nested column value or an overflow key is actually
    encountered, so a table whose columns are all scalars never allocates one. ReleaseStack()
    frees it again.

    \tparam Encoding Character encoding of the resulting row.
    \tparam Allocator Allocator for row storage. Referenced, never owned.
    \tparam StackAllocator Allocator for the parse stack.
*/
template <typename Encoding, typename Allocator = CrtAllocator,
          typename StackAllocator = CrtAllocator>
class GenericShapedDocument {
public:
    typedef GenericShapedValue<Encoding, Allocator> RowType;
    typedef GenericShape<Encoding, Allocator>       ShapeType;
    typedef typename RowType::ValueType             ValueType;
    typedef typename Encoding::Ch                   Ch;
    typedef Allocator                               AllocatorType;
    typedef internal::Stack<StackAllocator>         StackType;

    //! Bind to a shape and an allocator that the caller continues to own.
    /*!
        \param shape Column layout, must outlive this object and every row it writes.
        \param allocator Row storage allocator, owned by the caller.
    */
    GenericShapedDocument(const ShapeType& shape, Allocator& allocator)
        : shape_(&shape), allocator_(&allocator), stack_(0), errorOffset_(0),
          errorCode_(static_cast<uint8_t>(kParseErrorNone))
    {
    }

    ~GenericShapedDocument() { ReleaseStack(); }

    //! The shape every parsed row is bound to.
    const ShapeType& GetShape() const { return *shape_; }

    //! The allocator rows are written with. Not owned.
    Allocator& GetAllocator() const { return *allocator_; }

    // ---- parsing ----------------------------------------------------------------------------

    //! Parse from an input stream into \c out. Returns false on error.
    template <unsigned parseFlags, typename SourceEncoding, typename InputStream>
    bool ParseStreamInto(RowType& out, InputStream& is) {
        GenericReader<SourceEncoding, Encoding, StackAllocator> reader;
        Handler handler(*this, out);
        out.Destroy();
        errorCode_   = static_cast<uint8_t>(kParseErrorNone);
        errorOffset_ = 0;
        const ParseResult result = reader.template Parse<parseFlags>(is, handler);
        // A row far larger than 4 GB is not a thing; the narrow offset keeps this object small.
        // The assert catches the impossible case in debug builds.
        RAPIDJSON_ASSERT(result.Offset() <= 0xFFFFFFFFu);
        errorCode_   = static_cast<uint8_t>(result.Code());
        errorOffset_ = static_cast<uint32_t>(result.Offset());
        ClearStack();
        return !HasParseError();
    }

    template <unsigned parseFlags, typename InputStream>
    bool ParseStreamInto(RowType& out, InputStream& is) {
        return ParseStreamInto<parseFlags, Encoding, InputStream>(out, is);
    }

    template <typename InputStream>
    bool ParseStreamInto(RowType& out, InputStream& is) {
        return ParseStreamInto<kParseDefaultFlags, Encoding, InputStream>(out, is);
    }

    //! Parse in situ, modifying the supplied buffer.
    template <unsigned parseFlags>
    bool ParseInsituInto(RowType& out, Ch* str) {
        GenericInsituStringStream<Encoding> s(str);
        return ParseStreamInto<parseFlags | kParseInsituFlag>(out, s);
    }

    bool ParseInsituInto(RowType& out, Ch* str) {
        return ParseInsituInto<kParseDefaultFlags>(out, str);
    }

    //! Parse a zero-terminated JSON string into \c out.
    template <unsigned parseFlags, typename SourceEncoding>
    bool ParseInto(RowType& out, const typename SourceEncoding::Ch* str) {
        RAPIDJSON_ASSERT(!(parseFlags & kParseInsituFlag));
        GenericStringStream<SourceEncoding> s(str);
        return ParseStreamInto<parseFlags, SourceEncoding>(out, s);
    }

    template <unsigned parseFlags>
    bool ParseInto(RowType& out, const Ch* str) {
        return ParseInto<parseFlags, Encoding>(out, str);
    }

    bool ParseInto(RowType& out, const Ch* str) {
        return ParseInto<kParseDefaultFlags>(out, str);
    }

    //! Parse a JSON buffer of known length, which may contain null characters.
    template <unsigned parseFlags, typename SourceEncoding>
    bool ParseInto(RowType& out, const typename SourceEncoding::Ch* str, size_t length) {
        RAPIDJSON_ASSERT(!(parseFlags & kParseInsituFlag));
        MemoryStream ms(reinterpret_cast<const char*>(str), length * sizeof(typename SourceEncoding::Ch));
        EncodedInputStream<SourceEncoding, MemoryStream> is(ms);
        return ParseStreamInto<parseFlags, SourceEncoding>(out, is);
    }

    template <unsigned parseFlags>
    bool ParseInto(RowType& out, const Ch* str, size_t length) {
        return ParseInto<parseFlags, Encoding>(out, str, length);
    }

    bool ParseInto(RowType& out, const Ch* str, size_t length) {
        return ParseInto<kParseDefaultFlags>(out, str, length);
    }

#if RAPIDJSON_HAS_STDSTRING
    template <unsigned parseFlags>
    bool ParseInto(RowType& out, const std::basic_string<Ch>& str) {
        return ParseInto<parseFlags, Encoding>(out, str.data(), str.size());
    }
    bool ParseInto(RowType& out, const std::basic_string<Ch>& str) {
        return ParseInto<kParseDefaultFlags>(out, str);
    }
#endif

#if RAPIDJSON_HAS_STD_STRING_VIEW
    template <unsigned parseFlags>
    bool ParseInto(RowType& out, const std::basic_string_view<Ch>& str) {
        return ParseInto<parseFlags, Encoding>(out, str.data(), str.size());
    }
    bool ParseInto(RowType& out, const std::basic_string_view<Ch>& str) {
        return ParseInto<kParseDefaultFlags>(out, str);
    }
#endif

    // ---- error state ------------------------------------------------------------------------

    bool HasParseError() const { return errorCode_ != kParseErrorNone; }
    ParseErrorCode GetParseError() const { return static_cast<ParseErrorCode>(errorCode_); }
    size_t GetErrorOffset() const { return errorOffset_; }
    ParseResult GetParseResult() const { return ParseResult(GetParseError(), errorOffset_); }

    // ---- scratch stack ----------------------------------------------------------------------

    //! Capacity of the parse scratch stack, or 0 while it does not exist.
    size_t GetStackCapacity() const { return stack_ ? stack_->GetCapacity() : 0; }

    //! Whether the parse scratch stack has been created.
    /*! It is created the first time a nested column value or an overflow key is parsed, so a
        table whose columns are all scalars never allocates one. */
    bool HasParseStack() const { return stack_ != 0; }

    //! Destroy the parse scratch stack, releasing its memory.
    /*!
        Safe to call at any time between parses; the stack is recreated on demand. Useful after
        a bulk load, or on an object that saw one unusually deep row and should not keep the
        grown buffer resident.
    */
    void ReleaseStack() {
        if (stack_) {
            ClearStack();
            RAPIDJSON_DELETE(stack_);
            stack_ = 0;
        }
    }

private:
    GenericShapedDocument(const GenericShapedDocument&);
    GenericShapedDocument& operator=(const GenericShapedDocument&);

    static const size_t kDefaultStackCapacity = 1024;

    //! Create the scratch stack the first time a nested value or overflow key needs it.
    StackType* EnsureStack() {
        if (!stack_)
            stack_ = RAPIDJSON_NEW(StackType)(0, kDefaultStackCapacity);
        return stack_;
    }

    //! Destroy anything left on the parse stack, keeping the stack itself for reuse.
    void ClearStack() {
        if (!stack_)
            return;
        while (stack_->GetSize() > 0)
            (stack_->template Pop<ValueType>(1))->~ValueType();
    }

    //! The SAX handler. Created on the stack for one parse and discarded, so none of the state
    //! it needs -- destination row, current slot, nesting depth -- costs the document anything.
    /*!
        Two modes. At row level (depth_ == 1) a value goes straight into its column slot. Inside
        a nested column value (depth_ > 1) values accumulate on the scratch stack and are
        assembled by EndObject/EndArray, which is exactly what GenericDocument does.
    */
    class Handler {
    public:
        Handler(GenericShapedDocument& doc, RowType& row)
            : doc_(doc), row_(row), shape_(doc.shape_), stack_(doc.stack_),
              slot_(ShapeType::kNotFound), nextSlot_(0), depth_(0), hasPendingName_(false)
        {
        }

        bool Null()             { return Scalar(ValueType()); }
        bool Bool(bool b)       { return Scalar(ValueType(b)); }
        bool Int(int i)         { return Scalar(ValueType(i)); }
        bool Uint(unsigned i)   { return Scalar(ValueType(i)); }
        bool Int64(int64_t i)   { return Scalar(ValueType(i)); }
        bool Uint64(uint64_t i) { return Scalar(ValueType(i)); }
        bool Double(double d)   { return Scalar(ValueType(d)); }

        bool RawNumber(const Ch* str, SizeType length, bool copy) {
            return copy ? Scalar(ValueType(str, length, doc_.GetAllocator()))
                        : Scalar(ValueType(str, length));
        }

        bool String(const Ch* str, SizeType length, bool copy) {
            return copy ? Scalar(ValueType(str, length, doc_.GetAllocator()))
                        : Scalar(ValueType(str, length));
        }

        bool Key(const Ch* str, SizeType length, bool copy) {
            if (depth_ > 1)                     // a nested object's member name
                return String(str, length, copy);

            // Rows are nearly always serialized in column order, so try the slot after the last
            // match before hashing. A short memcmp beats FNV-1a plus a probe, and a miss just
            // falls through to the general lookup below.
            if (nextSlot_ < shape_->Count() &&
                shape_->GetNameLength(nextSlot_) == length &&
                std::memcmp(shape_->GetName(nextSlot_), str, length * sizeof(Ch)) == 0) {
                slot_ = nextSlot_++;
                return true;
            }

            slot_ = shape_->IndexOf(str, length);
            if (slot_ != ShapeType::kNotFound) {
                nextSlot_ = slot_ + 1;
                return true;
            }

            // Not a schema column, so it is headed for the overflow object. The name has to
            // survive until the value arrives on a later callback, and when copy is set the
            // reader's buffer is transient -- so park it on the scratch stack, copying if
            // required. A nested value is pushed above it, which keeps the pop order right:
            // value first, then name.
            if (!EnsureStack())
                return false;
            if (copy)
                new (stack_->template Push<ValueType>()) ValueType(str, length, doc_.GetAllocator());
            else
                new (stack_->template Push<ValueType>()) ValueType(str, length);
            hasPendingName_ = true;
            return true;
        }

        bool StartObject() {
            if (depth_ == 0) {                  // the row itself
                depth_ = 1;
                nextSlot_ = 0;
                return row_.SetShape(*shape_, doc_.GetAllocator());
            }
            if (!EnsureStack())
                return false;
            new (stack_->template Push<ValueType>()) ValueType(kObjectType);
            ++depth_;
            return true;
        }

        bool EndObject(SizeType memberCount) {
            if (depth_ == 1) {                  // end of the row
                depth_ = 0;
                return true;
            }
            typename ValueType::Member* members =
                stack_->template Pop<typename ValueType::Member>(memberCount);
            stack_->template Top<ValueType>()->SetObjectRaw(members, memberCount, doc_.GetAllocator());
            return CloseNested();
        }

        bool StartArray() {
            if (depth_ == 0)
                return false;                   // a row must be a JSON object
            if (!EnsureStack())
                return false;
            new (stack_->template Push<ValueType>()) ValueType(kArrayType);
            ++depth_;
            return true;
        }

        bool EndArray(SizeType elementCount) {
            ValueType* elements = stack_->template Pop<ValueType>(elementCount);
            stack_->template Top<ValueType>()->SetArrayRaw(elements, elementCount, doc_.GetAllocator());
            return CloseNested();
        }

    private:
        //! Cache the document's stack locally so the hot path is one load, not two.
        bool EnsureStack() {
            if (!stack_)
                stack_ = doc_.EnsureStack();
            return stack_ != 0;
        }

        //! Route one finished value either into its column slot or onto the nesting stack.
        bool Scalar(ValueType v) {
            if (depth_ > 1) {
                if (!EnsureStack())
                    return false;
                new (stack_->template Push<ValueType>()) ValueType();
                *stack_->template Top<ValueType>() = v;
                return true;
            }
            if (depth_ == 0)
                return false;                   // a bare scalar is not a row
            return StoreValue(v);
        }

        //! Pop a completed nested value and store it, if this closes the outermost nesting.
        bool CloseNested() {
            if (--depth_ > 1)
                return true;
            ValueType completed;
            completed = *stack_->template Pop<ValueType>(1);
            return StoreValue(completed);
        }

        //! Put a row-level value into its slot, or into overflow when the key was not a column.
        bool StoreValue(ValueType& v) {
            if (slot_ != ShapeType::kNotFound) {
                row_.SetSlot(slot_, v);
                slot_ = ShapeType::kNotFound;
                return true;
            }
            if (!hasPendingName_)
                return false;                   // a value with no preceding key
            ValueType name;
            name = *stack_->template Pop<ValueType>(1);
            hasPendingName_ = false;
            row_.AddMember(name, v, doc_.GetAllocator());
            return true;
        }

        GenericShapedDocument& doc_;
        RowType&               row_;
        const ShapeType*       shape_;
        StackType*             stack_;      //!< Cached from doc_; null until first needed.
        SizeType               slot_;
        SizeType               nextSlot_;
        uint16_t               depth_;
        bool                   hasPendingName_;
    };

    // 32 bytes, half a cache line: only what outlives a single parse.
    const ShapeType* shape_;        //  8
    Allocator*       allocator_;    //  8   Referenced, never owned.
    StackType*       stack_;        //  8   Null until a nested value or overflow key needs it.
    uint32_t         errorOffset_;  //  4   Narrowed from size_t; a row cannot reach 4 GB.
    uint8_t          errorCode_;    //  1   ParseErrorCode; there are well under 256 of them.
};

//! Shaped document with UTF8 encoding and malloc/free allocation.
typedef GenericShapedDocument<UTF8<> > ShapedDocument;

RAPIDJSON_NAMESPACE_END

#endif // RAPIDJSON_SHAPEDDOCUMENT_H_
