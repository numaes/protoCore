/*
 * numeric/NumericInternal.h
 *
 * Numbers: Double, LargeInteger, the Integer helpers and the range iterator.
 */

#ifndef PROTOCORE_NUMERIC_NUMERICINTERNAL_H
#define PROTOCORE_NUMERIC_NUMERICINTERNAL_H

#include "../base/BaseInternal.h"

namespace proto {

    class ProtoRangeIteratorImplementation final : public Cell {
    public:
        long long current;
        long long stop;
        long long step;

        CellType getType() const override { return CellType::RangeIterator; }

        ProtoRangeIteratorImplementation(ProtoContext* context, long long start, long long stop, long long step)
            : Cell(context), current(start), stop(stop), step(step) {}

        const ProtoObject* implAsObject(ProtoContext* context) const override {
            ProtoObjectPointer p{};
            p.rangeIteratorImplementation = this;
            p.op.pointer_tag = POINTER_TAG_RANGE_ITERATOR;
            return p.oid;
        }

        const ProtoObject* implNext(ProtoContext* context) {
            bool done = (step > 0 && current >= stop) || (step < 0 && current <= stop);
            if (done) return nullptr;
            long long val = current;
            current += step;
            return context->fromInteger(val);
        }
    };

    class DoubleImplementation : public Cell {
    public:
        double doubleValue;

        CellType getType() const override { return CellType::Double; }

        DoubleImplementation(ProtoContext *context, double val);

        ~DoubleImplementation() override = default;

        proto_ulong getHash(ProtoContext *context) const override;

        void finalize(ProtoContext *context) const;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *context, void *self, const Cell *cell)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;
    };

    class LargeIntegerImplementation : public Cell {
    public:
        static const int DIGIT_COUNT = 4;
        bool is_negative;
        unsigned long long digits[DIGIT_COUNT];
        LargeIntegerImplementation *next;

        CellType getType() const override { return CellType::LargeInteger; }

        LargeIntegerImplementation(ProtoContext *context);

        ~LargeIntegerImplementation() override = default;

        proto_ulong getHash(ProtoContext *context) const override;

        void finalize(ProtoContext *context) const;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;
    };

    class Integer {
    public:
        static const ProtoObject *fromLong(ProtoContext *context, long long value);

        static const ProtoObject *fromString(ProtoContext *context, const char *str, int base);

        static long long asLong(ProtoContext *context, const ProtoObject *object);

        static const ProtoObject *negate(ProtoContext *context, const ProtoObject *object);

        static const ProtoObject *abs(ProtoContext *context, const ProtoObject *object);

        static int sign(ProtoContext *context, const ProtoObject *object);

        static int compare(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoObject *add(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoObject *subtract(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoObject *multiply(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoObject *divide(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoObject *modulo(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoString *toString(ProtoContext *context, const ProtoObject *object, int base);

        static const ProtoObject *bitwiseNot(ProtoContext *context, const ProtoObject *object);

        static const ProtoObject *
        bitwiseAnd(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoObject *bitwiseOr(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoObject *bitwiseXor(ProtoContext *context, const ProtoObject *left, const ProtoObject *right);

        static const ProtoObject *shiftLeft(ProtoContext *context, const ProtoObject *object, int amount);

        static const ProtoObject *shiftRight(ProtoContext *context, const ProtoObject *object, int amount);
    };
    static_assert(sizeof(LargeIntegerImplementation) <= 64, "LargeIntegerImplementation exceeds 64 bytes!");
    static_assert(sizeof(DoubleImplementation) <= 64, "DoubleImplementation exceeds 64 bytes!");
}

#endif // PROTOCORE_NUMERIC_NUMERICINTERNAL_H
