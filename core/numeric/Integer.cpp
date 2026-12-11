#include "../base/BaseInternal.h"
#include "../numeric/NumericInternal.h"
#include <stdexcept>
#include <algorithm>
#include <vector>
#include <limits>
#include <string> // For std::stoll
#include <utility> // For std::move
#include <bit>

// 64x64->128 multiplication and 128/64 division come from WideArith.h, which
// uses unsigned __int128 where the compiler has it and intrinsics or portable
// half-digit code elsewhere (MSVC has no 128-bit integer type).
#include "WideArith.h"
#include <cstdint>

namespace proto
{
    //================================================================================
    // Forward Declarations & Internal Type Helpers
    //================================================================================

    /**
     * @struct TempBignum
     * @brief A temporary, mutable, sign-and-magnitude representation for integers.
     * All Proto integer objects (SmallInteger, LargeInteger) are converted into
     * this structure to perform calculations. The result is then converted back
     * to the canonical Proto representation.
     */
    struct TempBignum {
        bool is_negative = false;
        std::vector<proto_ulong> magnitude;

        // Helper to remove leading zeros
        void normalize() {
            while (magnitude.size() > 1 && magnitude.back() == 0) {
                magnitude.pop_back();
            }
            if (magnitude.empty() || (magnitude.size() == 1 && magnitude[0] == 0)) {
                is_negative = false; // Canonical form for zero
                magnitude.clear();
            }
        }
    };

    // Type checking helpers
    bool isSmallInteger(const ProtoObject* obj);
    bool isLargeInteger(const ProtoObject* obj);

    // Conversion helpers
    static TempBignum toTempBignum(const ProtoObject* obj);
    static const ProtoObject* fromTempBignum(ProtoContext* context, TempBignum& temp);

    // Internal magnitude-only arithmetic helpers
    static TempBignum internal_add_mag(const TempBignum& left, const TempBignum& right);
    static TempBignum internal_sub_mag(const TempBignum& left, const TempBignum& right);
    static TempBignum internal_multiply_mag(const TempBignum& left, const TempBignum& right);
    static int internal_compare_mag(const TempBignum& left, const TempBignum& right);
    static std::pair<TempBignum, TempBignum> internal_divmod_mag(TempBignum u, TempBignum v);


    //================================================================================
    // Integer (Static Helper Class) Implementation
    //================================================================================

    // Both operands SmallIntegers: their values, exactly (|v| <= 2^53).  The
    // operations below answer these without the TempBignum of the general
    // path, whose std::vector allocated on every call (2.14.6).  Results that
    // leave the SmallInteger range go through fromLong, which promotes them
    // to a LargeInteger exactly as the general path does.
    static inline bool smallValues(const ProtoObject* left, const ProtoObject* right,
                                   long long& l, long long& r) {
        ProtoObjectPointer lp{}, rp{};
        lp.oid = left;
        rp.oid = right;
        if (lp.op.pointer_tag != POINTER_TAG_EMBEDDED_VALUE || lp.op.embedded_type != EMBEDDED_TYPE_SMALLINT ||
            rp.op.pointer_tag != POINTER_TAG_EMBEDDED_VALUE || rp.op.embedded_type != EMBEDDED_TYPE_SMALLINT) {
            return false;
        }
        l = lp.si.smallInteger;
        r = rp.si.smallInteger;
        return true;
    }

    static inline bool smallValue(const ProtoObject* object, long long& v) {
        ProtoObjectPointer p{};
        p.oid = object;
        if (p.op.pointer_tag != POINTER_TAG_EMBEDDED_VALUE || p.op.embedded_type != EMBEDDED_TYPE_SMALLINT) {
            return false;
        }
        v = p.si.smallInteger;
        return true;
    }

    const ProtoObject* Integer::fromLong(ProtoContext* context, long long value)
    {
        // Check if the value fits in a 54-bit SmallInteger.
        // The range for a 54-bit signed integer is -(2^53) to (2^53 - 1).
        const long long min_small_int = -(1LL << 53);
        const long long max_small_int = (1LL << 53) - 1;

        if (value >= min_small_int && value <= max_small_int) {
            ProtoObjectPointer p{};
            p.si.pointer_tag = POINTER_TAG_EMBEDDED_VALUE;
            p.si.embedded_type = EMBEDDED_TYPE_SMALLINT;
            p.si.smallInteger = value;
            return p.oid;
        }

        // If it doesn't fit, convert to TempBignum and then to a LargeInteger.
        TempBignum temp;
        temp.is_negative = value < 0;
        unsigned long long mag_val = value < 0 ? 0 - static_cast<unsigned long long>(value) : value;

        // A 64-bit value will typically occupy one 64-bit digit in magnitude.
        // If it's larger than 64 bits, it would need more digits, but long long is 64-bit.
        if (mag_val > 0) {
            temp.magnitude.push_back(static_cast<proto_ulong>(mag_val));
        }
        temp.normalize(); // Ensure canonical form (no leading zeros, zero is not negative)
        return fromTempBignum(context, temp);
    }

    const ProtoObject* Integer::fromString(ProtoContext* context, const char* str, int base)
    {
        if (str == nullptr || *str == '\0') {
            context->raiseError(ProtoErrorKind::InvalidArgument, "Empty string for Integer::fromString.");
        }
        if (base < 2 || base > 36) {
            context->raiseError(ProtoErrorKind::InvalidArgument, "Invalid base for Integer::fromString (must be 2-36).");
        }

        try {
            long long val = std::stoll(str, nullptr, base);
            return fromLong(context, val);
        } catch (const std::out_of_range&) {
            // Fall through to big-integer parsing below.
        } catch (const std::invalid_argument&) {
            context->raiseError(ProtoErrorKind::InvalidArgument, "Invalid argument for Integer::fromString.");
        }

        // Big-integer path: parse digit-by-digit using Horner's method,
        // `result = result * base + digit`, promoting to a LargeInteger as
        // soon as the running value overflows int64.  Skip an optional
        // leading '+' or '-' sign and ignore digit-group underscores.
        const char* p = str;
        bool is_negative = false;
        if (*p == '+') { ++p; }
        else if (*p == '-') { is_negative = true; ++p; }
        if (*p == '\0') context->raiseError(ProtoErrorKind::InvalidArgument, "Invalid argument for Integer::fromString.");

        // GC critical section: `result` and `baseObj` are LargeInteger
        // chains held in C++ locals across multiple multiply/add calls;
        // each such call may allocate (via fromTempBignum, also wrapped),
        // and a sweep landing on the chain mid-loop without a guard at
        // this level would observe `result` between iterations as
        // unrooted.
        ProtoContext::CriticalSection cs(context);
        const ProtoObject* result = fromLong(context, 0);
        const ProtoObject* baseObj = fromLong(context, base);
        for (; *p != '\0'; ++p) {
            char c = *p;
            if (c == '_') continue;
            int digit;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'z') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'Z') digit = c - 'A' + 10;
            else context->raiseError(ProtoErrorKind::InvalidArgument, "Invalid argument for Integer::fromString.");
            if (digit >= base) {
                context->raiseError(ProtoErrorKind::InvalidArgument, "Invalid argument for Integer::fromString.");
            }
            result = Integer::multiply(context, result, baseObj);
            const ProtoObject* digObj = fromLong(context, digit);
            result = Integer::add(context, result, digObj);
        }
        if (is_negative) {
            const ProtoObject* zero = fromLong(context, 0);
            result = Integer::subtract(context, zero, result);
        }
        return result;
    }

    long long Integer::asLong(ProtoContext* context, const ProtoObject* object)
    {
        if (object == nullptr) return 0;
        {
            ProtoObjectPointer p{};
            p.oid = object;
            if (p.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && p.op.embedded_type == EMBEDDED_TYPE_SMALLINT)
                return p.si.smallInteger;   // the common case, without the calls below
        }
        if (!isInteger(object)) {
           ProtoObjectPointer p; p.oid = object;
           if (p.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && p.op.embedded_type == EMBEDDED_TYPE_UNICODE_CHAR) {
               return p.unicodeChar.unicodeValue;
           }
           context->raiseError(ProtoErrorKind::TypeMismatch, "Object is not an integer type.");
        }

        if (isSmallInteger(object)) {
            ProtoObjectPointer p; p.oid = object;
            return p.si.smallInteger; // The bitfield should handle sign extension automatically
        }

        const auto* li = toImpl<const LargeIntegerImplementation>(object);

        // A LargeInteger that chains (next != nullptr) or uses any digit above
        // digits[0] is outside the long long range.  Every digit above the
        // first must be checked, not just digits[1]: a chunk holds DIGIT_COUNT
        // digits, so a value such as 2^128 ([0, 0, 1, 0]) or 2^192
        // ([0, 0, 0, 1]) has digits[1] == 0 and used to be returned silently as
        // digits[0], i.e. 0.
        if (li->next != nullptr) {
            context->raiseError(ProtoErrorKind::Overflow, "LargeInteger value exceeds long long range.");
        }
        for (int i = 1; i < LargeIntegerImplementation::DIGIT_COUNT; ++i) {
            if (li->digits[i] != 0) {
                context->raiseError(ProtoErrorKind::Overflow, "LargeInteger value exceeds long long range.");
            }
        }

        unsigned long long magnitude = li->digits[0];
        if (li->is_negative) {
            // Check if -magnitude would overflow a long long.
            if (magnitude > static_cast<unsigned long long>(LLONG_MAX) + 1) {
                context->raiseError(ProtoErrorKind::Overflow, "LargeInteger value exceeds long long range.");
            }
            return -static_cast<long long>(magnitude);
        } else {
            if (magnitude > static_cast<unsigned long long>(LLONG_MAX)) {
                context->raiseError(ProtoErrorKind::Overflow, "LargeInteger value exceeds long long range.");
            }
            return static_cast<long long>(magnitude);
        }
    }

    const ProtoObject* Integer::negate(ProtoContext* context, const ProtoObject* object)
    {
        long long v;
        if (smallValue(object, v)) return fromLong(context, -v);  // -(-2^53) promotes
        if (!isInteger(object)) context->raiseError(ProtoErrorKind::TypeMismatch, "Object is not an integer type.");
        TempBignum temp = toTempBignum(object);
        temp.is_negative = !temp.is_negative;
        temp.normalize();
        return fromTempBignum(context, temp);
    }

    const ProtoObject* Integer::abs(ProtoContext* context, const ProtoObject* object)
    {
        long long v;
        if (smallValue(object, v)) return v < 0 ? fromLong(context, -v) : object;
        if (!isInteger(object)) context->raiseError(ProtoErrorKind::TypeMismatch, "Object is not an integer type.");
        TempBignum temp = toTempBignum(object);
        temp.is_negative = false;
        temp.normalize();
        return fromTempBignum(context, temp);
    }

    int Integer::sign(ProtoContext* context, const ProtoObject* object)
    {
        long long v;
        if (smallValue(object, v)) return (v > 0) - (v < 0);
        if (!isInteger(object)) context->raiseError(ProtoErrorKind::TypeMismatch, "Object is not an integer type.");
        TempBignum temp = toTempBignum(object);
        if (temp.magnitude.empty()) return 0; // Zero
        return temp.is_negative ? -1 : 1;
    }

    int Integer::compare(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        long long sl, sr;
        if (smallValues(left, right, sl, sr)) return (sl > sr) - (sl < sr);
        // A SmallInteger against a LargeInteger.  A LargeInteger is always
        // outside the SmallInteger range: fromTempBignum, its only
        // constructor, returns a SmallInteger whenever the value fits.  So
        // the LargeInteger's sign decides, with no temporary.
        if (smallValue(left, sl) && isLargeInteger(right)) {
            return toImpl<const LargeIntegerImplementation>(right)->is_negative ? 1 : -1;
        }
        if (smallValue(right, sr) && isLargeInteger(left)) {
            return toImpl<const LargeIntegerImplementation>(left)->is_negative ? -1 : 1;
        }
        if (!isInteger(left) || !isInteger(right)) context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for comparison.");

        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);

        if (l.is_negative != r.is_negative) {
            return l.is_negative ? -1 : 1; // Negative is always less than positive
        }

        int mag_cmp = internal_compare_mag(l, r);

        // If both are negative, the one with the larger magnitude is smaller.
        return l.is_negative ? -mag_cmp : mag_cmp;
    }

    const ProtoObject* Integer::add(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        ProtoObjectPointer lp{}, rp{};
        lp.oid = left; rp.oid = right;

        // --- FASTEST PATH: SmallInt + SmallInt ---
        if (lp.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && lp.op.embedded_type == EMBEDDED_TYPE_SMALLINT &&
            rp.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && rp.op.embedded_type == EMBEDDED_TYPE_SMALLINT)
        {
            // Both operands are below 2^53 in magnitude, so the exact result fits in
            // 64 bits with room to spare.
            const long long exact = static_cast<long long>(lp.si.smallInteger) + static_cast<long long>(rp.si.smallInteger);
            const long long min_small_int = -(1LL << 53);
            const long long max_small_int = (1LL << 53) - 1;

            if (exact >= min_small_int && exact <= max_small_int) {
                ProtoObjectPointer res{};
                res.si.pointer_tag = POINTER_TAG_EMBEDDED_VALUE;
                res.si.embedded_type = EMBEDDED_TYPE_SMALLINT;
                res.si.smallInteger = (long long)exact;
                return res.oid;
            }
        }

        // --- DOUBLE PATH ---
        if (lp.op.pointer_tag == POINTER_TAG_DOUBLE || rp.op.pointer_tag == POINTER_TAG_DOUBLE) {
            return context->fromDouble(left->asDouble(context) + right->asDouble(context));
        }

        if (!isInteger(left) || !isInteger(right)) {
            context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for addition.");
        }

        // --- SLOW PATH (Generic Case for LargeIntegers) ---
        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);
        TempBignum result;

        if (l.is_negative == r.is_negative) {
            result = internal_add_mag(l, r);
            result.is_negative = l.is_negative;
        } else {
            if (internal_compare_mag(l, r) >= 0) {
                result = internal_sub_mag(l, r);
                result.is_negative = l.is_negative;
            } else {
                result = internal_sub_mag(r, l);
                result.is_negative = r.is_negative;
            }
        }
        result.normalize();
        return fromTempBignum(context, result);
    }

    const ProtoObject* Integer::subtract(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        ProtoObjectPointer lp{}, rp{};
        lp.oid = left; rp.oid = right;

        // --- FASTEST PATH: SmallInt - SmallInt ---
        if (lp.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && lp.op.embedded_type == EMBEDDED_TYPE_SMALLINT &&
            rp.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && rp.op.embedded_type == EMBEDDED_TYPE_SMALLINT)
        {
            // Both operands are below 2^53 in magnitude, so the exact result fits in
            // 64 bits with room to spare.
            const long long exact = static_cast<long long>(lp.si.smallInteger) - static_cast<long long>(rp.si.smallInteger);
            const long long min_small_int = -(1LL << 53);
            const long long max_small_int = (1LL << 53) - 1;

            if (exact >= min_small_int && exact <= max_small_int) {
                ProtoObjectPointer res{};
                res.si.pointer_tag = POINTER_TAG_EMBEDDED_VALUE;
                res.si.embedded_type = EMBEDDED_TYPE_SMALLINT;
                res.si.smallInteger = (long long)exact;
                return res.oid;
            }
        }

        // --- DOUBLE PATH ---
        if (lp.op.pointer_tag == POINTER_TAG_DOUBLE || rp.op.pointer_tag == POINTER_TAG_DOUBLE) {
            return context->fromDouble(left->asDouble(context) - right->asDouble(context));
        }

        if (!isInteger(left) || !isInteger(right)) {
            context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for subtraction.");
        }

        // --- SLOW PATH (Generic Case) ---
        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);

        // Subtracting is equivalent to adding the negative of the right operand
        if (!r.magnitude.empty()) { // Don't negate zero
            r.is_negative = !r.is_negative;
        }

        TempBignum result;
        if (l.is_negative == r.is_negative) {
            result = internal_add_mag(l, r);
            result.is_negative = l.is_negative;
        } else {
            if (internal_compare_mag(l, r) >= 0) {
                result = internal_sub_mag(l, r);
                result.is_negative = l.is_negative;
            } else {
                result = internal_sub_mag(r, l);
                result.is_negative = r.is_negative;
            }
        }
        result.normalize();
        return fromTempBignum(context, result);
    }

    const ProtoObject* Integer::multiply(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        ProtoObjectPointer lp{}, rp{};
        lp.oid = left; rp.oid = right;

        // --- FASTEST PATH: SmallInt * SmallInt ---
        if (lp.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && lp.op.embedded_type == EMBEDDED_TYPE_SMALLINT &&
            rp.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && rp.op.embedded_type == EMBEDDED_TYPE_SMALLINT)
        {
            // The exact product of two magnitudes below 2^53 needs up to 106
            // bits: form it as (hi, lo) and keep it only when it is a
            // SmallInteger, that is |product| <= 2^53 - 1, or exactly -2^53.
            const long long a = lp.si.smallInteger;
            const long long b = rp.si.smallInteger;
            const bool negative = (a < 0) != (b < 0);
            const std::uint64_t ma = a < 0 ? 0 - static_cast<std::uint64_t>(a) : static_cast<std::uint64_t>(a);
            const std::uint64_t mb = b < 0 ? 0 - static_cast<std::uint64_t>(b) : static_cast<std::uint64_t>(b);
            std::uint64_t hi = 0;
            const std::uint64_t lo = wide::mul64x64(ma, mb, &hi);
            const std::uint64_t limit = negative ? (std::uint64_t{1} << 53) : (std::uint64_t{1} << 53) - 1;

            if (hi == 0 && lo <= limit) {
                ProtoObjectPointer res{};
                res.si.pointer_tag = POINTER_TAG_EMBEDDED_VALUE;
                res.si.embedded_type = EMBEDDED_TYPE_SMALLINT;
                res.si.smallInteger = negative ? -static_cast<long long>(lo) : static_cast<long long>(lo);
                return res.oid;
            }
        }

        // --- DOUBLE PATH ---
        if (lp.op.pointer_tag == POINTER_TAG_DOUBLE || rp.op.pointer_tag == POINTER_TAG_DOUBLE) {
            return context->fromDouble(left->asDouble(context) * right->asDouble(context));
        }

        if (!isInteger(left) || !isInteger(right)) {
            context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for multiplication.");
        }

        // --- SLOW PATH (Generic Case) ---
        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);

        if (l.magnitude.empty() || r.magnitude.empty()) { // If either is zero
            return context->fromInteger(0);
        }

        TempBignum result = internal_multiply_mag(l, r);
        result.is_negative = l.is_negative != r.is_negative;

        result.normalize();
        return fromTempBignum(context, result);
    }

    const ProtoObject* Integer::divide(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        long long sl, sr;
        if (smallValues(left, right, sl, sr)) {
            if (sr == 0) context->raiseError(ProtoErrorKind::DivisionByZero, "Division by zero.");
            // Truncating, as the general path; -2^53 / -1 promotes.
            return fromLong(context, sl / sr);
        }
        if (left->isDouble(context) || right->isDouble(context)) {
            // If either operand is a double, convert both to double and perform double division
            return context->fromDouble(left->asDouble(context) / right->asDouble(context));
        }
        if (!isInteger(left) || !isInteger(right)) {
            context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for division.");
        }
        if (sign(context, right) == 0) {
            context->raiseError(ProtoErrorKind::DivisionByZero, "Division by zero.");
        }

        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);

        auto divmod_res = internal_divmod_mag(l, r);
        divmod_res.first.is_negative = l.is_negative != r.is_negative;
        divmod_res.first.normalize();

        return fromTempBignum(context, divmod_res.first);
    }

    const ProtoObject* Integer::modulo(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        long long sl, sr;
        if (smallValues(left, right, sl, sr)) {
            if (sr == 0) context->raiseError(ProtoErrorKind::DivisionByZero, "Division by zero.");
            // The remainder takes the dividend's sign, as the general path.
            return fromLong(context, sl % sr);
        }
        if (left->isDouble(context) || right->isDouble(context)) {
            // Modulo is typically not defined for doubles in the same way as integers.
            // For now, we'll throw an error if mixed types are passed to modulo.
            context->raiseError(ProtoErrorKind::TypeMismatch, "Modulo operation not defined for mixed integer/double types.");
        }
        if (!isInteger(left) || !isInteger(right)) {
            context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for modulo.");
        }
        if (sign(context, right) == 0) {
            context->raiseError(ProtoErrorKind::DivisionByZero, "Division by zero.");
        }

        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);

        auto divmod_res = internal_divmod_mag(l, r);
        // Remainder's sign follows the sign of the dividend.
        divmod_res.second.is_negative = l.is_negative;
        divmod_res.second.normalize();

        return fromTempBignum(context, divmod_res.second);
    }

    const ProtoString* Integer::toString(ProtoContext* context, const ProtoObject* object, int base)
    {
        if (!isInteger(object)) context->raiseError(ProtoErrorKind::TypeMismatch, "Object is not an integer type.");
        if (base < 2 || base > 36) {
            context->raiseError(ProtoErrorKind::InvalidArgument, "Invalid base for toString (must be 2-36).");
        }

        TempBignum temp = toTempBignum(object);
        if (temp.magnitude.empty()) {
            return context->fromUTF8String("0")->asString(context);
        }

        // GC critical section: the divmod loop allocates a fresh
        // LargeIntegerImplementation chain for every digit (via
        // fromTempBignum) and the final fromUTF8String builds a rope.
        // None of those temporaries are reachable from a GC root until
        // they are consumed by the next iteration; the guard keeps STW
        // from observing them as candidate-but-unreachable.
        ProtoContext::CriticalSection cs(context);
        std::string s = "";
        TempBignum base_bignum;
        base_bignum.magnitude.push_back(base);
        base_bignum.normalize();

        TempBignum current = temp;
        current.is_negative = false; // Work with absolute value for conversion

        while(!current.magnitude.empty()) {
            auto pair = internal_divmod_mag(current, base_bignum);
            // The remainder is guaranteed to be a small integer (less than base)
            s += "0123456789abcdefghijklmnopqrstuvwxyz"[static_cast<size_t>(Integer::asLong(context, fromTempBignum(context, pair.second)))];
            current = pair.first;
            current.normalize();
        }

        if (temp.is_negative) {
            s += "-";
        }
        std::reverse(s.begin(), s.end());
        return context->fromUTF8String(s.c_str())->asString(context);
    }

    const ProtoObject* Integer::bitwiseNot(ProtoContext* context, const ProtoObject* object)
    {
        if (!isInteger(object)) context->raiseError(ProtoErrorKind::TypeMismatch, "Object is not an integer type for bitwiseNot.");
        // The identity ~x = -x - 1 is used for arbitrary-precision integers.
        return subtract(context, context->fromLong(-1), object);
    }

    // Two's-complement helpers for bignum bitwise ops.
    //
    // Python bitwise ops treat negative integers as if they had infinite
    // leading 1s (two's complement).  To compute them on a sign-and-magnitude
    // representation we:
    //   1. Convert each operand into a vector of `unsigned long` words
    //      representing its two's-complement form, extended to the wider
    //      of the two operands.
    //   2. Apply the operation word-by-word.
    //   3. If the top (sign) word of the result has its high bit set, the
    //      result is negative — re-interpret back to sign-magnitude.
    //
    // This gives correct results for arbitrary positive or negative bignums,
    // matching CPython's semantics.
    namespace {
        // Convert a TempBignum to a two's-complement word vector of `nwords`
        // words.  `nwords` must be >= the natural magnitude size + 1 so the
        // sign word is available for both operands.
        static std::vector<proto_ulong> toTwosComplement(const TempBignum& n, size_t nwords) {
            // The magnitude is zero-extended first; negating the whole
            // vector then produces the sign extension (the high words of
            // -m are all ones).  Pre-filling them with ones would turn them
            // into zeros under the inversion below.
            std::vector<proto_ulong> out(nwords, PROTO_UL(0));
            for (size_t i = 0; i < n.magnitude.size() && i < nwords; ++i) {
                out[i] = n.magnitude[i];
            }
            if (n.is_negative) {
                // two's complement: invert all then add 1.  Track overflow
                // via the post-addition compare (works regardless of the
                // native word width of unsigned long).
                for (auto& w : out) w = ~w;
                bool carry = true;
                for (auto& w : out) {
                    if (!carry) break;
                    proto_ulong prev = w;
                    w = prev + PROTO_UL(1);
                    carry = (w < prev);  // overflow if sum wrapped
                }
            }
            return out;
        }

        // Interpret a two's-complement word vector back into a TempBignum.
        static TempBignum fromTwosComplement(std::vector<proto_ulong> words) {
            TempBignum out;
            if (words.empty()) return out;
            proto_ulong signBitMask = PROTO_UL(1) << (sizeof(proto_ulong) * 8 - 1);
            bool neg = (words.back() & signBitMask) != 0;
            if (neg) {
                // invert + add 1 to get magnitude
                for (auto& w : words) w = ~w;
                bool carry = true;
                for (auto& w : words) {
                    if (!carry) break;
                    proto_ulong prev = w;
                    w = prev + PROTO_UL(1);
                    carry = (w < prev);
                }
            }
            out.is_negative = neg;
            out.magnitude = std::move(words);
            out.normalize();
            return out;
        }
    }

    const ProtoObject* Integer::bitwiseAnd(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        if (!isInteger(left) || !isInteger(right)) context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for bitwiseAnd.");
        if (isSmallInteger(left) && isSmallInteger(right)) {
            long long val_l = asLong(context, left);
            long long val_r = asLong(context, right);
            return fromLong(context, val_l & val_r);
        }
        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);
        size_t n = std::max(l.magnitude.size(), r.magnitude.size()) + 1;
        auto lw = toTwosComplement(l, n);
        auto rw = toTwosComplement(r, n);
        std::vector<proto_ulong> out(n);
        for (size_t i = 0; i < n; ++i) out[i] = lw[i] & rw[i];
        TempBignum res = fromTwosComplement(std::move(out));
        return fromTempBignum(context, res);
    }

    const ProtoObject* Integer::bitwiseOr(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        if (!isInteger(left) || !isInteger(right)) context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for bitwiseOr.");
        if (isSmallInteger(left) && isSmallInteger(right)) {
            long long val_l = asLong(context, left);
            long long val_r = asLong(context, right);
            return fromLong(context, val_l | val_r);
        }
        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);
        size_t n = std::max(l.magnitude.size(), r.magnitude.size()) + 1;
        auto lw = toTwosComplement(l, n);
        auto rw = toTwosComplement(r, n);
        std::vector<proto_ulong> out(n);
        for (size_t i = 0; i < n; ++i) out[i] = lw[i] | rw[i];
        TempBignum res = fromTwosComplement(std::move(out));
        return fromTempBignum(context, res);
    }

    const ProtoObject* Integer::bitwiseXor(ProtoContext* context, const ProtoObject* left, const ProtoObject* right)
    {
        if (!isInteger(left) || !isInteger(right)) context->raiseError(ProtoErrorKind::TypeMismatch, "Objects are not integer types for bitwiseXor.");
        if (isSmallInteger(left) && isSmallInteger(right)) {
            long long val_l = asLong(context, left);
            long long val_r = asLong(context, right);
            return fromLong(context, val_l ^ val_r);
        }
        TempBignum l = toTempBignum(left);
        TempBignum r = toTempBignum(right);
        size_t n = std::max(l.magnitude.size(), r.magnitude.size()) + 1;
        auto lw = toTwosComplement(l, n);
        auto rw = toTwosComplement(r, n);
        std::vector<proto_ulong> out(n);
        for (size_t i = 0; i < n; ++i) out[i] = lw[i] ^ rw[i];
        TempBignum res = fromTwosComplement(std::move(out));
        return fromTempBignum(context, res);
    }

    const ProtoObject* Integer::shiftLeft(ProtoContext* context, const ProtoObject* object, int amount)
    {
        if (!isInteger(object)) context->raiseError(ProtoErrorKind::TypeMismatch, "Object is not an integer type for shiftLeft.");
        if (amount < 0) context->raiseError(ProtoErrorKind::InvalidArgument, "Shift amount cannot be negative.");
        if (amount == 0) return const_cast<ProtoObject*>(object);

        // SmallInteger fast path — but only when the result still fits.
        if (isSmallInteger(object)) {
            long long val = asLong(context, object);
            if (val == 0) return fromLong(context, 0);
            // |val| < 2^53.  When |val| << amount stays below 2^63 the shift
            // is exact in a long long, and fromLong promotes it when it
            // leaves the SmallInteger range; otherwise the bignum path below
            // computes it.
            const std::uint64_t mag = val < 0 ? 0 - static_cast<std::uint64_t>(val) : static_cast<std::uint64_t>(val);
            if (amount < 64 && static_cast<int>(std::bit_width(mag)) + amount <= 63) {
                const long long shifted = static_cast<long long>(mag << amount);
                return fromLong(context, val < 0 ? -shifted : shifted);
            }
            // Promote to bignum and use the magnitude-shift path below.
        }

        // Bignum path: shift the magnitude vector by `amount` bits.
        TempBignum t = toTempBignum(object);
        if (t.magnitude.empty()) return fromLong(context, 0);
        const size_t wbits = sizeof(proto_ulong) * 8;
        size_t wholeWords = static_cast<size_t>(amount) / wbits;
        size_t bits = static_cast<size_t>(amount) % wbits;
        std::vector<proto_ulong> out(t.magnitude.size() + wholeWords + 1, PROTO_UL(0));
        proto_ulong carry = 0;
        for (size_t i = 0; i < t.magnitude.size(); ++i) {
            proto_ulong v = t.magnitude[i];
            out[i + wholeWords] = (bits == 0 ? v : (v << bits)) | carry;
            carry = (bits == 0) ? PROTO_UL(0) : (v >> (wbits - bits));
        }
        out[t.magnitude.size() + wholeWords] = carry;
        TempBignum r;
        r.is_negative = t.is_negative;
        r.magnitude = std::move(out);
        r.normalize();
        return fromTempBignum(context, r);
    }

    const ProtoObject* Integer::shiftRight(ProtoContext* context, const ProtoObject* object, int amount)
    {
        if (!isInteger(object)) context->raiseError(ProtoErrorKind::TypeMismatch, "Object is not an integer type for shiftRight.");
        if (amount < 0) context->raiseError(ProtoErrorKind::InvalidArgument, "Shift amount cannot be negative.");
        if (amount == 0) return const_cast<ProtoObject*>(object);

        if (isSmallInteger(object)) {
            long long val = asLong(context, object);
            // Python: arithmetic shift right (preserves sign), floor toward -inf.
            // C++ `>>` on signed is implementation-defined pre-C++20 but g++
            // gives arithmetic shift in practice; clamp to width to avoid UB.
            if (amount >= 64) {
                return fromLong(context, val < 0 ? -1 : 0);
            }
            return fromLong(context, val >> amount);
        }

        // Bignum path: shift magnitude right.  For Python's floor-toward-
        // -inf semantics on negatives: -|n| >> k = -((|n| + (2^k - 1)) >> k)
        TempBignum t = toTempBignum(object);
        if (t.magnitude.empty()) return fromLong(context, 0);
        bool wasNeg = t.is_negative;
        if (wasNeg) {
            // Compute |n| - 1 first; we'll add 1 back to the result.
            // Equivalent: shift_right_arith(n, k) = -((|n| - 1) >> k) - 1
            // We simulate this via: r = -((|n| + 0xff...f) >> k) where we
            // mask off the low k bits then negate.  Simpler: do the truncated
            // right-shift then add 1 if the low k bits of |n| were nonzero.
        }
        const size_t wbits = sizeof(proto_ulong) * 8;
        size_t wholeWords = static_cast<size_t>(amount) / wbits;
        size_t bits = static_cast<size_t>(amount) % wbits;
        bool hadLowBits = false;
        if (wholeWords >= t.magnitude.size()) {
            // Shifted past the whole magnitude.
            for (auto w : t.magnitude) if (w) { hadLowBits = true; break; }
            if (wasNeg && hadLowBits) return fromLong(context, -1);
            return fromLong(context, 0);
        }
        // Detect dropped low bits (used for the negative-floor adjustment).
        for (size_t i = 0; i < wholeWords; ++i) {
            if (t.magnitude[i]) { hadLowBits = true; break; }
        }
        if (bits != 0 && !hadLowBits) {
            proto_ulong mask = (PROTO_UL(1) << bits) - PROTO_UL(1);
            if ((t.magnitude[wholeWords] & mask) != 0) hadLowBits = true;
        }
        std::vector<proto_ulong> out(t.magnitude.size() - wholeWords, PROTO_UL(0));
        for (size_t i = 0; i < out.size(); ++i) {
            proto_ulong lo = (bits == 0) ? t.magnitude[i + wholeWords] : (t.magnitude[i + wholeWords] >> bits);
            proto_ulong hi = PROTO_UL(0);
            if (bits != 0 && (i + wholeWords + 1) < t.magnitude.size()) {
                hi = t.magnitude[i + wholeWords + 1] << (wbits - bits);
            }
            out[i] = lo | hi;
        }
        TempBignum r;
        r.is_negative = t.is_negative;
        r.magnitude = std::move(out);
        r.normalize();
        if (wasNeg && hadLowBits) {
            // Floor adjust: subtract 1 in absolute value (= add 1 to mag, keep sign).
            const ProtoObject* tmp = fromTempBignum(context, r);
            return subtract(context, tmp, fromLong(context, 1));
        }
        return fromTempBignum(context, r);
    }


    //================================================================================
    // Internal Helper Implementations
    //================================================================================

    // The integer kind predicates are ProtoObject members (protoCore.h) and tag checks in core/base/BaseInternal.h
    // toTempBignum, fromTempBignum, internal_add_mag, internal_sub_mag, internal_compare_mag, internal_divmod_mag
    // are static helpers, their implementations are below.

    static TempBignum toTempBignum(const ProtoObject* obj) {
        TempBignum temp;
        if (isSmallInteger(obj)) {
            ProtoObjectPointer p; p.oid = obj;
            long long value = p.si.smallInteger; // Correctly sign-extend
            if (value != 0) {
                temp.is_negative = value < 0;
                temp.magnitude.push_back(value < 0 ? 0 - static_cast<unsigned long long>(value) : value);
            }
        } else if (isLargeInteger(obj)) {
            const auto* li = toImpl<const LargeIntegerImplementation>(obj);
            temp.is_negative = li->is_negative;
            const auto* current = li;
            std::vector<proto_ulong> temp_mag;
            while (current) {
                for (int i = 0; i < LargeIntegerImplementation::DIGIT_COUNT; ++i) {
                    temp_mag.push_back(current->digits[i]);
                }
                current = current->next;
            }
            temp.magnitude = temp_mag;
        }
        temp.normalize();
        return temp;
    }

    static const ProtoObject* fromTempBignum(ProtoContext* context, TempBignum& temp) {
        temp.normalize();
        if (temp.magnitude.empty()) { return context->fromInteger(0); }

        if (temp.magnitude.size() == 1) {
            unsigned long long mag = temp.magnitude[0];
            const long long min_small_int = -(1LL << 53);
            const long long max_small_int = (1LL << 53) - 1;

            if (!temp.is_negative) {
                if (mag <= max_small_int) return Integer::fromLong(context, static_cast<long long>(mag));
            } else {
                // Check if -mag fits into min_small_int
                if (mag <= static_cast<unsigned long long>(-min_small_int)) return Integer::fromLong(context, -static_cast<long long>(mag));
            }
        }

        // GC critical section: builds a chain of LargeIntegerImplementation
        // cells linked via `next`.  `head` is reachable only via this C++
        // local until the final implAsObject call returns, and every
        // intermediate `new_chunk` cell is reachable only through the
        // (still-being-built) chain.
        ProtoContext::CriticalSection cs(context);
        const LargeIntegerImplementation* head = nullptr;
        LargeIntegerImplementation* current = nullptr;
        size_t digits_processed = 0;
        const size_t num_digits = temp.magnitude.size();
        while (digits_processed < num_digits) {
            auto* new_chunk = new(context) LargeIntegerImplementation(context);
            new_chunk->is_negative = temp.is_negative;
            const size_t digits_to_copy = std::min(num_digits - digits_processed,
                                                   static_cast<size_t>(LargeIntegerImplementation::DIGIT_COUNT));
            for (size_t i = 0; i < digits_to_copy; ++i) { new_chunk->digits[i] = temp.magnitude[digits_processed + i]; }
            if (head == nullptr) { head = new_chunk; } else { current->next = new_chunk; }
            current = new_chunk;
            digits_processed += digits_to_copy;
        }
        return head->implAsObject(context);
    }

    static int internal_compare_mag(const TempBignum& left, const TempBignum& right) {
        if (left.magnitude.size() != right.magnitude.size()) return left.magnitude.size() < right.magnitude.size() ? -1 : 1;
        for (size_t i = left.magnitude.size(); i-- > 0;) {
            if (left.magnitude[i] != right.magnitude[i]) return left.magnitude[i] < right.magnitude[i] ? -1 : 1;
        }
        return 0;
    }

    static TempBignum internal_add_mag(const TempBignum& left, const TempBignum& right) {
        TempBignum result;
        std::uint64_t carry = 0;
        size_t max_size = std::max(left.magnitude.size(), right.magnitude.size());
        result.magnitude.resize(max_size);
        for (size_t i = 0; i < max_size; ++i) {
            const std::uint64_t l = i < left.magnitude.size() ? left.magnitude[i] : 0;
            const std::uint64_t r = i < right.magnitude.size() ? right.magnitude[i] : 0;
            result.magnitude[i] = static_cast<proto_ulong>(wide::addCarry(l, r, carry, &carry));
        }
        if (carry > 0) result.magnitude.push_back(static_cast<proto_ulong>(carry));
        result.normalize();
        return result;
    }

    // Precondition: |left| >= |right|.
    static TempBignum internal_sub_mag(const TempBignum& left, const TempBignum& right) {
        TempBignum result;
        std::uint64_t borrow = 0;
        size_t max_size = left.magnitude.size();
        result.magnitude.resize(max_size);
        for (size_t i = 0; i < max_size; ++i) {
            const std::uint64_t r = i < right.magnitude.size() ? right.magnitude[i] : 0;
            result.magnitude[i] = static_cast<proto_ulong>(wide::subBorrow(left.magnitude[i], r, borrow, &borrow));
        }
        result.normalize();
        return result;
    }

    static TempBignum internal_multiply_mag(const TempBignum& left, const TempBignum& right) {
        TempBignum result;
        if (left.magnitude.empty() || right.magnitude.empty()) return result;

        result.magnitude.resize(left.magnitude.size() + right.magnitude.size(), 0);

        for (size_t i = 0; i < left.magnitude.size(); ++i) {
            std::uint64_t carry = 0;
            for (size_t j = 0; j < right.magnitude.size(); ++j) {
                // left[i] * right[j] + result[i + j] + carry is at most
                // (2^64 - 1)^2 + 2 * (2^64 - 1) = 2^128 - 1, so adding the two
                // digits to the product never overflows its high digit.
                std::uint64_t hi = 0;
                std::uint64_t lo = wide::mul64x64(left.magnitude[i], right.magnitude[j], &hi);
                std::uint64_t c = 0;
                lo = wide::addCarry(lo, result.magnitude[i + j], 0, &c);
                hi += c;
                lo = wide::addCarry(lo, carry, 0, &c);
                hi += c;
                result.magnitude[i + j] = static_cast<proto_ulong>(lo);
                carry = hi;
            }
            if (carry > 0) {
                result.magnitude[i + right.magnitude.size()] = static_cast<proto_ulong>(carry);
            }
        }
        result.normalize();
        return result;
    }

    static std::pair<TempBignum, TempBignum> internal_divmod_mag(TempBignum u, TempBignum v) {
        u.normalize();
        v.normalize();

        if (v.magnitude.empty()) {
            throw std::logic_error("Internal division by zero.");
        }
        if (u.magnitude.empty()) { // 0 / x = 0 rem 0
            return {TempBignum(), TempBignum()};
        }
        if (internal_compare_mag(u, v) < 0) { // u < v => q=0, r=u
            return {TempBignum(), std::move(u)};
        }
        if (internal_compare_mag(u, v) == 0) { // u == v => q=1, r=0
            TempBignum one; one.magnitude.push_back(1); one.normalize();
            return {std::move(one), TempBignum()};
        }

        // Single digit divisor optimization
        if (v.magnitude.size() == 1) {
            TempBignum q;
            std::uint64_t rem = 0;
            const std::uint64_t d = v.magnitude[0];
            q.magnitude.resize(u.magnitude.size());
            for (size_t i = u.magnitude.size(); i-- > 0;) {
                // rem < d, so (rem, u[i]) / d fits in one digit.
                q.magnitude[i] = static_cast<proto_ulong>(wide::div128by64(rem, u.magnitude[i], d, &rem));
            }
            TempBignum r;
            if (rem > 0) r.magnitude.push_back(static_cast<proto_ulong>(rem));
            q.normalize();
            r.normalize();
            return {std::move(q), std::move(r)};
        }

        // Multi-digit divisor: Knuth, TAOCP vol. 2, 4.3.1, Algorithm D, on
        // 64-bit digits, with the double-digit steps done by WideArith.h.
        // Works on the magnitude vectors only; nothing is allocated on the
        // heap of the space.  test/WideArithTests.cpp drives the rare steps
        // (a trial quotient of 2^64, rhat overflow, and the D6 add-back) with
        // known operands.
        using u64 = std::uint64_t;
        const size_t n = v.magnitude.size();
        const size_t m = u.magnitude.size() - n;

        // D1: normalize so the divisor's top digit has its high bit set.
        const int shift = std::countl_zero(static_cast<u64>(v.magnitude[n - 1]));
        std::vector<u64> vn(n), un(u.magnitude.size() + 1);
        for (size_t i = n - 1; i > 0; --i)
            vn[i] = (v.magnitude[i] << shift) | (shift ? v.magnitude[i - 1] >> (64 - shift) : 0);
        vn[0] = v.magnitude[0] << shift;
        un[u.magnitude.size()] = shift ? u.magnitude.back() >> (64 - shift) : 0;
        for (size_t i = u.magnitude.size() - 1; i > 0; --i)
            un[i] = (u.magnitude[i] << shift) | (shift ? u.magnitude[i - 1] >> (64 - shift) : 0);
        un[0] = u.magnitude[0] << shift;

        TempBignum quotient;
        quotient.magnitude.assign(m + 1, 0);
        const u64 v1 = vn[n - 1];
        const u64 v2 = vn[n - 2];
        for (size_t jj = m + 1; jj-- > 0;) {
            const size_t j = jj;
            // D3: estimate the quotient digit from the top two digits.  The
            // running remainder is below the divisor, so un[j + n] <= v1.  When
            // they are equal, (un[j+n], un[j+n-1]) / v1 is 2^64 or more; it is
            // capped at 2^64 - 1, which leaves
            // rhat = (un[j+n], un[j+n-1]) - (2^64 - 1) * v1 = un[j+n-1] + v1.
            u64 qhat, rhat;
            bool rhatOverflow = false;
            if (un[j + n] >= v1) {
                qhat = ~u64{0};
                u64 c = 0;
                rhat = wide::addCarry(un[j + n - 1], v1, 0, &c);
                rhatOverflow = c != 0;
            } else {
                qhat = wide::div128by64(un[j + n], un[j + n - 1], v1, &rhat);
            }
            // While qhat * v2 > (rhat, un[j+n-2]), qhat is too large.  Once
            // rhat reaches 2^64 that test can no longer succeed.
            while (!rhatOverflow) {
                u64 phi = 0;
                const u64 plo = wide::mul64x64(qhat, v2, &phi);
                if (phi < rhat || (phi == rhat && plo <= un[j + n - 2])) break;
                --qhat;
                u64 c = 0;
                rhat = wide::addCarry(rhat, v1, 0, &c);
                rhatOverflow = c != 0;
            }
            // D4: multiply and subtract qhat * vn from un[j .. j+n].
            u64 carry = 0;
            u64 borrow = 0;
            for (size_t i = 0; i < n; ++i) {
                u64 phi = 0;
                u64 plo = wide::mul64x64(qhat, vn[i], &phi);
                u64 c = 0;
                plo = wide::addCarry(plo, carry, 0, &c);
                carry = phi + c;  // no overflow: qhat * vn[i] + carry < 2^128
                un[i + j] = wide::subBorrow(un[i + j], plo, borrow, &borrow);
            }
            un[j + n] = wide::subBorrow(un[j + n], carry, borrow, &borrow);
            // D5/D6: a final borrow means the estimate was one too large and
            // the partial remainder went negative; add the divisor back.
            if (borrow) {
                --qhat;
                u64 c = 0;
                for (size_t i = 0; i < n; ++i)
                    un[i + j] = wide::addCarry(un[i + j], vn[i], c, &c);
                un[j + n] += c;  // wraps back to the true, non-negative value
            }
            quotient.magnitude[j] = static_cast<proto_ulong>(qhat);
        }

        // D8: the remainder is the low n digits of un, shifted back.
        TempBignum remainder;
        remainder.magnitude.resize(n);
        for (size_t i = 0; i < n; ++i)
            remainder.magnitude[i] = (un[i] >> shift) | (shift ? un[i + 1] << (64 - shift) : 0);
        quotient.normalize();
        remainder.normalize();
        return {std::move(quotient), std::move(remainder)};
    }

} // namespace proto