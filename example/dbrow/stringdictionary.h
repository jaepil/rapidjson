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

#ifndef RAPIDJSON_EXAMPLE_DBROW_STRINGDICTIONARY_H_
#define RAPIDJSON_EXAMPLE_DBROW_STRINGDICTIONARY_H_

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

//! An append-only string dictionary that hands out stable, non-owning pointers.
/*!
    This deliberately lives in the example rather than in RapidJSON, because it belongs in a
    storage/decode layer, not in the JSON library. The measured reason: calling Intern() from
    inside a row-construction loop is a net *loss* above roughly ten distinct values per column.
    A lookup costs about 7 ns against a small hot table and about 40 ns once the table no longer
    fits in cache, while the malloc plus memcpy it replaces is only worth about 10 ns per string.

    Interning pays when it happens once, upstream, and rows are then assembled from pointers that
    are already resolved. In that arrangement a string column costs no allocation on build, no
    free on destroy, and is shared rather than copied when a row is deep-copied, because
    rapidjson::StringRef produces a kConstStringFlag value that does not own its buffer.

    So: intern while decoding a page or building a column dictionary, then hand Handle values to
    the row builder. Do not intern per row.

    \b Lifetime: returned pointers stay valid until the dictionary is destroyed. Every row that
    references them must not outlive it.
*/
class StringDictionary {
public:
    //! A resolved dictionary entry: a stable pointer plus its length.
    struct Handle {
        const char* str;
        uint32_t    length;

        Handle() : str(0), length(0) {}
        Handle(const char* s, uint32_t n) : str(s), length(n) {}
        bool IsValid() const { return str != 0; }
    };

    StringDictionary()
        : table_(0), mask_(0), count_(0), blobUsed_(0), blobCapacity_(0), blobTotal_(0) {
        Rehash(1024);
    }

    ~StringDictionary() {
        std::free(table_);
        for (size_t i = 0; i < chunks_.size(); i++)
            std::free(chunks_[i]);
    }

    //! Return the canonical copy of [s, s + length), inserting it if this is the first sighting.
    Handle Intern(const char* s, size_t length) {
        const uint32_t hash = Hash(s, length);
        uint32_t probe = hash & mask_;
        for (;;) {
            Entry& e = table_[probe];
            if (!e.str)
                break;
            if (e.hash == hash && e.length == length && std::memcmp(e.str, s, length) == 0)
                return Handle(e.str, e.length);
            probe = (probe + 1) & mask_;
        }

        if ((count_ + 1) * 2 > mask_ + 1) {      // keep load factor at or below 0.5
            Rehash((mask_ + 1) * 2);
            return Intern(s, length);
        }

        char* stored = Store(s, length);
        table_[probe].hash   = hash;
        table_[probe].str    = stored;
        table_[probe].length = static_cast<uint32_t>(length);
        count_++;
        return Handle(stored, static_cast<uint32_t>(length));
    }

    Handle Intern(const char* s) { return Intern(s, std::strlen(s)); }

    //! Look up without inserting. Returns an invalid Handle if the value is unknown.
    Handle Find(const char* s, size_t length) const {
        const uint32_t hash = Hash(s, length);
        uint32_t probe = hash & mask_;
        for (;;) {
            const Entry& e = table_[probe];
            if (!e.str)
                return Handle();
            if (e.hash == hash && e.length == length && std::memcmp(e.str, s, length) == 0)
                return Handle(e.str, e.length);
            probe = (probe + 1) & mask_;
        }
    }

    size_t DistinctCount() const { return count_; }
    size_t BytesStored() const { return blobTotal_; }

private:
    StringDictionary(const StringDictionary&);
    StringDictionary& operator=(const StringDictionary&);

    struct Entry {
        uint32_t hash;
        uint32_t length;
        char*    str;       //!< Null marks an empty bucket.
    };

    //! Consumes eight bytes per step so long values avoid a byte-at-a-time dependent chain.
    static uint32_t Hash(const char* s, size_t n) {
        uint64_t h = 0xcbf29ce484222325ull;
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            uint64_t k;
            std::memcpy(&k, s + i, 8);
            h ^= k; h *= 0x100000001b3ull; h ^= h >> 29;
        }
        for (; i < n; i++) {
            h ^= static_cast<uint8_t>(s[i]);
            h *= 0x100000001b3ull;
        }
        h ^= n; h ^= h >> 32;
        return static_cast<uint32_t>(h) | 1u;   // never zero, so an empty slot is unambiguous
    }

    void Rehash(size_t newCapacity) {
        Entry* old = mask_ ? table_ : 0;
        const size_t oldCapacity = mask_ ? mask_ + 1 : 0;
        table_ = static_cast<Entry*>(std::calloc(newCapacity, sizeof(Entry)));
        mask_  = static_cast<uint32_t>(newCapacity - 1);
        if (old) {
            for (size_t i = 0; i < oldCapacity; i++) {
                if (!old[i].str)
                    continue;
                uint32_t probe = old[i].hash & mask_;
                while (table_[probe].str)
                    probe = (probe + 1) & mask_;
                table_[probe] = old[i];
            }
            std::free(old);
        }
    }

    char* Store(const char* s, size_t length) {
        if (blobUsed_ + length + 1 > blobCapacity_) {
            const size_t kChunk = 64 * 1024;
            blobCapacity_ = (length + 1 > kChunk) ? length + 1 : kChunk;
            chunks_.push_back(static_cast<char*>(std::malloc(blobCapacity_)));
            blobUsed_ = 0;
        }
        char* dst = chunks_.back() + blobUsed_;
        std::memcpy(dst, s, length);
        dst[length] = '\0';
        blobUsed_  += length + 1;
        blobTotal_ += length + 1;
        return dst;
    }

    Entry*   table_;
    uint32_t mask_;             //!< capacity - 1, capacity is a power of two
    size_t   count_;
    std::vector<char*> chunks_;
    size_t   blobUsed_, blobCapacity_;
    size_t   blobTotal_;
};

#endif // RAPIDJSON_EXAMPLE_DBROW_STRINGDICTIONARY_H_
