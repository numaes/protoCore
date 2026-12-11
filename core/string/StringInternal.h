/*
 * string/StringInternal.h
 *
 * Strings: the symbol table, rope nodes, inline-string constructors and the
 * string iterator.
 */

#ifndef PROTOCORE_STRING_STRINGINTERNAL_H
#define PROTOCORE_STRING_STRINGINTERNAL_H

#include "../base/BaseInternal.h"

namespace proto {

    /** Creates an inline string from up to 6 UTF-8 bytes. bytes must be valid UTF-8. */
    const ProtoObject* createInlineStringUTF8(ProtoContext* context,
                                               const uint8_t* bytes,
                                               uint8_t byte_count);

    bool isInlineString(const ProtoObject* o);
    proto_ulong getProtoStringHash(ProtoContext* context, const ProtoObject* o);
    /** Builds inline string (no allocation). codepoints must be 0..127, len 0..6. */
    const ProtoObject* createInlineString(ProtoContext* context, int len, const unsigned int* codepoints);

    /** Builds a string object from `len` UTF-8 bytes in one bottom-up pass.
     *  Shared by ProtoContext::fromUTF8String and ProtoString::fromStdString.
     *  A result of at most INLINE_STRING_MAX_BYTES bytes is an inline string,
     *  the canonical form of every short spelling; malformed input
     *  is normalised here exactly as the historical codepoint-list route did
     *  (a truncated sequence degrades to its lead byte, an overlong sequence
     *  collapses to its shortest form). Allocates no intermediate objects. */
    const ProtoObject* buildStringFromUTF8Bytes(ProtoContext* context,
                                                 const uint8_t* bytes,
                                                 size_t len);

    /** The inline string with the content of string `strObj` (inline or
     *  heap), or nullptr when the content exceeds INLINE_STRING_MAX_BYTES or
     *  `strObj` is not a string.  Allocates nothing.  The symbol table uses
     *  it so that it never holds a spelling whose canonical form is inline. */
    const ProtoObject* inlineFormOfString(ProtoContext* context,
                                          const ProtoObject* strObj);


    // ---- SymbolTable ----------------------------------------------------------
    // The process-wide string interning table: a lock-free, write-once hash
    // trie (core/string/SymbolTable.cpp).
    //
    // Every interned string (symbol) is PERENNIAL: its Cells are allocated with
    // a null ProtoContext, so they bypass every thread freelist and context
    // young chain and live for the lifetime of the process. Symbols are
    // therefore never analysed by the GC's mark/sweep and never participate in
    // root collection — there is nothing to protect and nothing to evict. A
    // name, once interned, keeps its canonical pointer forever, which is what
    // makes pointer-identity symbol comparison sound.
    //
    // Because nothing is ever removed, the index needs no lock and no
    // reclamation scheme: every published node, leaf and chain entry is
    // immutable, and a slot changes from empty to a leaf, or from a leaf to a
    // child node, once.  (The one exception, a full 64-bit hash collision,
    // turns its slot into a write-once chain that grows by prepending.)
    // Nothing a reader has seen ever changes, so a lookup is a few acquire
    // loads and an in-place comparison: no lock, no allocation, no store.
#define PROTO_SYMBOL_TABLE_TRIE 1
    class SymbolTable {
    public:
        // Applied to the 64-bit FNV-1a content hash before it indexes the
        // trie.  nullptr selects fmix64 (MurmurHash3's finalizer), which makes
        // every bit depend on every input bit.  Tests construct private tables
        // with a degenerate mixer to force deep paths and full collisions; the
        // process-wide table always uses the default.
        using HashMix = uint64_t (*)(uint64_t);

        static constexpr int         kRootBits  = 10;   // level 0: 1024 slots
        static constexpr int         kNodeBits  = 6;    // deeper levels: 64 slots
        static constexpr std::size_t kRootSlots = std::size_t(1) << kRootBits;
        static constexpr std::size_t kNodeSlots = std::size_t(1) << kNodeBits;
        // Levels 1..kMaxLevel consume the remaining 54 hash bits.
        static constexpr int         kMaxLevel  = (64 - kRootBits) / kNodeBits;

        // A published symbol: immutable, perennial (never freed).
        struct Leaf {
            uint64_t           hash;     // mixed content hash
            const ProtoObject* symbol;   // POINTER_TAG_SYMBOL pointer
        };
        // An entry of a full-hash collision chain: every leaf of one chain has
        // the same 64-bit hash.  Immutable once published.
        struct Chain {
            const Leaf*  leaf;
            const Chain* next;
        };
        // An interior node: one atomic tagged slot per index value.
        struct Node {
            std::atomic<uintptr_t> slots[kNodeSlots];
        };

        explicit SymbolTable(HashMix mix = nullptr);
        ~SymbolTable();
        SymbolTable(const SymbolTable&) = delete;
        SymbolTable& operator=(const SymbolTable&) = delete;

        // Return the canonical, perennial symbol for `strObj`, interning it on
        // first sight. The interned string is always built with a null
        // ProtoContext (see SymbolTable.cpp) — there is deliberately no
        // "weak"/collectible variant.
        const ProtoObject* intern(ProtoContext* ctx,
                                   const ProtoObject* strObj);

        // Read-only lookup — returns existing symbol if found, nullptr if not interned.
        // Does NOT insert into the table. Lock-free and allocation-free.
        const ProtoObject* lookupByContent(ProtoContext* ctx,
                                            const ProtoObject* strObj) const;

        // Read-only lookup keyed by raw UTF-8 bytes.  Allocates nothing and
        // builds no ProtoString, so a caller that already holds the bytes (
        // ProtoString::createSymbol) can find an existing symbol without
        // creating the perennial cells that a lookup through a ProtoString
        // would need.  Returns nullptr when the spelling is not interned yet.
        const ProtoObject* lookupUTF8(ProtoContext* ctx,
                                       const uint8_t* bytes, size_t len) const;

        // Intern a spelling given as UTF-8 bytes.  Returns the existing symbol
        // when the spelling is interned already; otherwise builds exactly one
        // perennial copy from the bytes and publishes it.  What
        // ProtoString::createSymbol uses for every spelling that is not an
        // inline string.
        const ProtoObject* internUTF8(ProtoContext* ctx,
                                       const uint8_t* bytes, size_t len);

        static bool isSymbol(const ProtoObject* obj);

        // Number of symbols published in this table.  One relaxed load.
        proto_ulong entryCount() const;

        // The trie's shape, by a full walk.  Diagnostics and tests only.
        struct Shape {
            proto_ulong leaves = 0;      // published symbols
            proto_ulong nodes = 0;       // interior nodes below level 0
            proto_ulong chainEntries = 0;
            proto_ulong maxDepth = 0;    // deepest level holding a leaf (0 = root)
            std::size_t indexBytes = 0;  // root + nodes + leaves + chain entries
        };
        Shape shape() const;

        // The trie index of a mixed hash at `level` (0 = root).
        static std::size_t indexAt(uint64_t hash, int level) {
            return level == 0
                ? static_cast<std::size_t>(hash & (kRootSlots - 1))
                : static_cast<std::size_t>(
                      (hash >> (kRootBits + kNodeBits * (level - 1))) & (kNodeSlots - 1));
        }

    private:
        struct Key;   // what a lookup compares against (core/string/SymbolTable.cpp)

        uint64_t mixed(uint64_t contentHash) const;
        const ProtoObject* find(uint64_t hash, const Key& key) const;
        // Publish `candidate` (a perennial symbol whose mixed hash is `hash`)
        // unless a symbol with the same content is published first; returns
        // the canonical symbol either way.
        const ProtoObject* insert(uint64_t hash, const Key& key,
                                  const ProtoObject* candidate);

        HashMix                  mix_;
        std::atomic<uintptr_t>   root_[kRootSlots];
        std::atomic<proto_ulong> count_{0};
    };

    // The process-wide symbol table.
    //
    // P3 (2026-09-24, maintainer's ruling): all interning is GLOBAL.  An
    // attribute key is the address of an interned symbol, so a per-space table
    // made two spaces of one process disagree about the key for the same name —
    // except for names within INLINE_STRING_MAX_BYTES, which are embedded in the
    // pointer word and matched by accident.  Half-global identity with silent
    // partial failure was the worst available state; one table makes it uniform.
    //
    // Interned objects are perennial, so a global table has no lifecycle
    // problem: there is nothing to hand back when a space dies.  The instance is
    // created on first use and DELIBERATELY NEVER DESTROYED — its cells outlive
    // every space, and a static destructor would race the exit-time teardown of
    // SharedModuleCache and ProviderRegistry.
    //
    // Thread-safety: lock-free (see SymbolTable).  It takes no lock at all, so
    // it can be ordered against nothing: interning from inside a critical
    // section, a collector or another space's thread is always safe.
    SymbolTable& globalSymbolTable();

    // Attribute operations that received a non-interned name
    // (ProtoSpace::nonInternedNameCounts; core/string/NonInternedNames.cpp).
    namespace nonInterned {
        enum Kind { Get, Has, HasOwn, Set, SetBulk, SetIfEqual, Remove, kKinds };
        // One relaxed increment; with PROTOCORE_NONINTERNED_NAMES set, also
        // records `caller` (the operation's return address).
        void note(Kind kind, const void* caller);
    }
#if defined(_MSC_VER)
#define PROTO_RETURN_ADDRESS() _ReturnAddress()
#else
#define PROTO_RETURN_ADDRESS() __builtin_return_address(0)
#endif

    // Number of symbols this process has interned.  Diagnostics and tests only
    // (P3 D8: a second ProtoSpace must intern nothing its predecessor already
    // did).  One relaxed load.
    proto_ulong globalSymbolCount();

    // ---- String rope nodes ----------------------------------------------------
    // A heap string IS its rope root: the handle (POINTER_TAG_STRING, or
    // POINTER_TAG_SYMBOL for a symbol) points directly at a StringLeafNode or a
    // StringInternalNode, with no header cell.  A string that fits in one leaf
    // is one Cell.  Inside the rope, children carry the node tags
    // POINTER_TAG_STRING_LEAF_NODE / POINTER_TAG_STRING_INTERNAL_NODE; the
    // handle cannot (isStringTagFast is inlined in embedders and knows only
    // tags 6 and 22), so both node types start with `node_kind`, the first
    // data member after Cell (offset 16 in every ABI: Cell is 16 bytes with no
    // tail padding), and heapStringRoot reads it to re-tag the root.
    // StringRootLayout (test/StringRootTests.cpp) checks the offset.
#define STRING_NODE_KIND_OFFSET 16
#define STRING_NODE_KIND_MASK   0x03
#define STRING_NODE_LEAF        0x01
#define STRING_NODE_INTERNAL    0x02
#define STRING_LEAF_PARTIAL     0x80    // node_kind bit of a partial leaf

    // ---- StringLeafNode -------------------------------------------------------
    // 64-byte Cell. Stores up to MAX_PAYLOAD bytes of UTF-8 content in one chunk.
    // Layout (64 bytes total):
    //   Cell base (vtable 8 + next_and_flags 8)            = 16 bytes
    //   node_kind     (1) @16 : STRING_NODE_LEAF [| STRING_LEAF_PARTIAL]
    //   byte_count    (1) @17 : bytes used in utf8_payload
    //   char_count    (2) @18 : Unicode codepoints in this leaf
    //   utf8_payload (36) @20 : UTF-8 bytes
    //   content_hash  (8) @56 : FNV-1a of utf8_payload[0..byte_count)
    class StringLeafNode final : public Cell {
    public:
        uint8_t  node_kind;
        uint8_t  byte_count;
        uint16_t char_count;
        uint8_t  utf8_payload[36];
        uint64_t content_hash;

        static constexpr uint8_t MAX_PAYLOAD        = sizeof(utf8_payload);   // 36
        static constexpr uint8_t PARTIAL_THRESHOLD  = 8;
        static constexpr uint8_t MERGE_FILL         = 16;

        StringLeafNode(ProtoContext* ctx,
                       const uint8_t* bytes, uint8_t byte_cnt,
                       uint16_t char_cnt, bool partial = false);

        bool isPartial() const { return (node_kind & STRING_LEAF_PARTIAL) != 0; }
        uint32_t charToByteOffset(uint32_t char_index) const;
        uint32_t codepointAt(uint32_t byte_pos) const;

        const ProtoObject* asObject() const;
        static const StringLeafNode* fromObject(const ProtoObject* obj);
        static bool isStringLeafNode(const ProtoObject* obj);

        CellType getType() const override { return CellType::StringLeafNode; }
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override {}

    private:
        static uint64_t computeHash(const uint8_t* bytes, uint8_t len);
    };
    static_assert(sizeof(StringLeafNode) == 64, "StringLeafNode must be exactly one 64-byte Cell");

    // ---- StringInternalNode ---------------------------------------------------
    // 64-byte Cell. AVL internal node for the string tree.
    // Layout (64 bytes total):
    //   Cell base (vtable 8 + next_and_flags 8) = 16 bytes
    //   node_kind (1) @16 = STRING_NODE_INTERNAL, height (1) @17, _pad (2), total_chars (4) @20
    //   left (8) @24, right (8) @32
    //   left_chars (4) @40, total_bytes (4) @44
    //   subtree_hash (8) @48, _pad_tail (8) @56
    class StringInternalNode final : public Cell {
    public:
        uint8_t  node_kind;
        uint8_t  height;
        uint16_t _pad;
        uint32_t total_chars;
        const ProtoObject* left;
        const ProtoObject* right;
        uint32_t left_chars;
        uint32_t total_bytes;
        uint64_t subtree_hash;
        uint64_t _pad_tail;

        StringInternalNode(ProtoContext* ctx,
                           const ProtoObject* l, const ProtoObject* r);

        const ProtoObject* asObject() const;
        static const StringInternalNode* fromObject(const ProtoObject* obj);
        static bool isStringInternalNode(const ProtoObject* obj);

        static int      nodeHeight(const ProtoObject* n);
        static int      balance(const ProtoObject* n);
        static uint64_t subtreeHash(const ProtoObject* n);
        static uint32_t charCount(const ProtoObject* n);
        static uint32_t byteCount(const ProtoObject* n);

        CellType getType() const override { return CellType::StringInternalNode; }
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override;
    };
    static_assert(sizeof(StringInternalNode) == 64, "StringInternalNode must be exactly one 64-byte Cell");

    /** The rope root of a heap string handle (POINTER_TAG_STRING or
     *  POINTER_TAG_SYMBOL), tagged as a rope node (POINTER_TAG_STRING_LEAF_NODE
     *  or POINTER_TAG_STRING_INTERNAL_NODE); nullptr for anything else, inline
     *  strings included.  Allocates nothing. */
    inline const ProtoObject* heapStringRoot(const ProtoObject* str) {
        const uintptr_t p = reinterpret_cast<uintptr_t>(str);
        const uintptr_t tag = p & 0x3F;
        if (tag != POINTER_TAG_STRING && tag != POINTER_TAG_SYMBOL) return nullptr;
        const uintptr_t cell = p & ~static_cast<uintptr_t>(0x3F);
        const uint8_t kind =
            reinterpret_cast<const uint8_t*>(cell)[STRING_NODE_KIND_OFFSET] & STRING_NODE_KIND_MASK;
        return reinterpret_cast<const ProtoObject*>(
            cell | (kind == STRING_NODE_LEAF ? POINTER_TAG_STRING_LEAF_NODE
                                             : POINTER_TAG_STRING_INTERNAL_NODE));
    }

    /** The heap string whose rope root is `root` (a rope node, non-null), as a
     *  plain string or, with `symbol`, a symbol handle.  Allocates nothing:
     *  the root cell is the string. */
    inline const ProtoObject* heapStringFromRoot(const ProtoObject* root, bool symbol = false) {
        const uintptr_t cell = reinterpret_cast<uintptr_t>(root) & ~static_cast<uintptr_t>(0x3F);
        return reinterpret_cast<const ProtoObject*>(
            cell | (symbol ? POINTER_TAG_SYMBOL : POINTER_TAG_STRING));
    }

    /** A balanced rope over `len` bytes of well-formed UTF-8 (len > 0), built
     *  bottom-up in one pass; returns its root.  With a null context every
     *  node is perennial (the symbol table's copies).  Defined in
     *  ProtoString.cpp. */
    const ProtoObject* buildRopeFromUTF8(ProtoContext* ctx, const uint8_t* bytes, size_t len);

    /** Compute a structure-independent content hash over all leaf bytes. Defined in ProtoString.cpp. */
    uint64_t computeContentHash(const ProtoObject* node);

    class ProtoStringIteratorImplementation : public Cell {
    public:
        // Cell layout (64 bytes total):
        //   Cell base (vtable 8 + next_and_flags 8) = 16 bytes
        //   base*         8 bytes — root string ProtoObject* (inline or heap rope root)
        //   totalSize     4 bytes — cached codepoint count, enables O(1) implHasNext()
        //   charIndex     4 bytes — current codepoint position
        //   currentLeaf*  8 bytes — active StringLeafNode* (nullptr = needs descent)
        //   leafBytePos   1 byte  — byte offset within currentLeaf->utf8_payload
        //                           uint8_t is sufficient: utf8_payload is 36 bytes and
        //                           byte_count is already uint8_t, so max value is 32.
        //   _pad         15 bytes — explicit padding to reach 64 bytes
        //   Total: 16 + 8 + 4 + 4 + 8 + 1 + 15 = 56... pad to 64: remaining 8 more bytes covered by alignment
        //
        // Traversal strategy: O(1) amortized per codepoint.
        //   - Within a leaf: decode UTF-8 at leafBytePos, advance leafBytePos and charIndex. O(1).
        //   - Leaf boundary: descend AVL tree using charIndex to locate the next leaf. O(log N)
        //     but amortised over the leaf's codepoints (~9-36 chars), giving O(1) amortised overall.
        //   - implHasNext(): charIndex < totalSize — always O(1).

        const ProtoObject*       base;         // Root string (inline or heap rope root).
        uint32_t                 totalSize;    // Cached total codepoint count.
        uint32_t                 charIndex;    // Current codepoint position.
        const StringLeafNode*    currentLeaf;  // Active leaf, or nullptr when descent is needed.
        uint8_t                  leafBytePos;  // Byte offset within currentLeaf->utf8_payload (max 36).
        uint8_t                  _pad[15];     // Explicit padding — do not use.

        CellType getType() const override { return CellType::StringIterator; }

        ProtoStringIteratorImplementation(ProtoContext* context, const ProtoObject* stringObj, uint32_t i);
        ~ProtoStringIteratorImplementation() override = default;
        int implHasNext(ProtoContext* context) const;
        const ProtoObject* implNext(ProtoContext* context);
        const ProtoStringIteratorImplementation* implAdvance(ProtoContext* context) const;
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        const ProtoStringIterator* asProtoStringIterator(ProtoContext* context) const;
        void finalize(ProtoContext* context) const;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        proto_ulong getHash(ProtoContext* context) const;

    private:
        /** Descend the AVL tree rooted at avl_root to find the leaf containing
         *  codepoint at position charIndex, then set currentLeaf and leafBytePos.
         *  Called once per leaf boundary — O(log N) — amortised O(1) per codepoint.
         */
        void locateLeaf(const ProtoObject* avl_root);
    };
    static_assert(sizeof(ProtoStringIteratorImplementation) <= 64, "ProtoStringIteratorImplementation exceeds 64 bytes!");

    // String Interning Helpers
    void initStringInternMap(ProtoSpace* space);
    void freeStringInternMap(ProtoSpace* space);
}

#endif // PROTOCORE_STRING_STRINGINTERNAL_H
