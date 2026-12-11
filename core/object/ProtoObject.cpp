/*
 * ProtoObject.cpp
 *
 *  Created on: Aug 6, 2017
 *      Author: gamarino
 *
 *  The ProtoObject external API that dispatches on the value's type: method
 *  calls, type predicates and conversions, arithmetic, comparison and hash.
 *  Attribute storage lives in ObjectAttributes.cpp and inheritance in
 *  ObjectInheritance.cpp (split in protoCore 4, phase 1).
 */

#include "../base/BaseInternal.h"
#include "../object/ObjectInternal.h"
#include "../numeric/NumericInternal.h"
#include "../external/ExternalInternal.h"
#include "../string/StringInternal.h"
#include "../list/ListInternal.h"
#include "../keyed/KeyedInternal.h"
#include "../space/SpaceInternal.h"
#include "../keyed/SparseListAlgorithms.h"
#include "../gc/Sweep.h"
#include <algorithm>
#include <cmath>
#include <compare>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace proto
{

    namespace {
        // Every call form ends here: one lookup, one method, the arguments
        // as descriptors (either may be null).
        const ProtoObject* dispatchCall(const ProtoObject* receiver, ProtoContext* context,
                                        const ParentLink* nextParent, const ProtoString* method,
                                        const ProtoObject* self, const ProtoArguments* positional,
                                        const ProtoKeywordArguments* keywords) {
            const auto* result = receiver->getAttribute(context, const_cast<ProtoString*>(method));
            if (result && result->isMethod(context)) {
                return toImpl<const ProtoMethodCell>(result)->method(context, self, nextParent, positional, keywords);
            }
            if (context->space->nonMethodCallback) {
                return (*context->space->nonMethodCallback)(context, nextParent, method, self, positional, keywords);
            }
            return PROTO_NONE;
        }
    }

    const ProtoObject* ProtoObject::call(ProtoContext* context, const ParentLink* nextParent, const ProtoString* method, const ProtoObject* self, const ProtoList* positionalParameters, const ProtoSparseList* keywordParametersDict) const
    {
        // The lists' values are read in place (a small list) or copied into
        // local arrays of this frame; only a call with more arguments than
        // the arrays hold goes through the heap-backed bridges.  The lists
        // keep the values reachable.
        constexpr unsigned kLocalPositional = 16;
        constexpr unsigned kLocalKeywords = 8;
        const ProtoObject* localValues[kLocalPositional];
        ProtoKeywordArgument localPairs[kLocalKeywords];

        const unsigned n = positionalParameters ? static_cast<unsigned>(positionalParameters->getSize(context)) : 0;
        const unsigned kn = keywordParametersDict ? static_cast<unsigned>(keywordParametersDict->getSize(context)) : 0;
        if (n > kLocalPositional || kn > kLocalKeywords) {
            const ProtoListArguments positional(context, positionalParameters);
            const ProtoSparseListKeywordArguments keywords(context, keywordParametersDict);
            return dispatchCall(this, context, nextParent, method, self, &positional,
                                keywordParametersDict ? &keywords : nullptr);
        }

        const ProtoObject* const* values = localValues;
        ProtoObjectPointer pa{};
        pa.oid = reinterpret_cast<const ProtoObject*>(positionalParameters);
        if (n && pa.op.pointer_tag == POINTER_TAG_LIST_SMALL) {
            values = toImpl<const ProtoListSmallImplementation>(positionalParameters)->slots;
        } else {
            for (unsigned i = 0; i < n; ++i) localValues[i] = positionalParameters->getAt(context, static_cast<int>(i));
        }
        const ProtoArguments positional(values, n, positionalParameters);
        if (!keywordParametersDict) {
            return dispatchCall(this, context, nextParent, method, self, &positional, nullptr);
        }
        struct Fill {
            ProtoKeywordArgument* pairs;
            unsigned at;
            static void add(void* self, proto_ulong key, const ProtoObject* value) {
                auto* f = static_cast<Fill*>(self);
                f->pairs[f->at++] = {reinterpret_cast<const ProtoString*>(key), value};
            }
        } fill{localPairs, 0};
        if (kn) walkSparseListNoPark(keywordParametersDict, &fill, &Fill::add);
        const ProtoKeywordArguments keywords(localPairs, fill.at, keywordParametersDict);
        return dispatchCall(this, context, nextParent, method, self, &positional, &keywords);
    }

    const ProtoObject* ProtoObject::call(ProtoContext* context, const ParentLink* nextParent, const ProtoString* method,
                                         const ProtoObject* self, const ProtoObject* const* positional,
                                         unsigned positionalCount, const ProtoKeywordArgument* keywords,
                                         unsigned keywordCount) const
    {
        const ProtoArguments positionalArgs(positional, positionalCount);
        const ProtoKeywordArguments keywordArgs(keywords, keywordCount);
        return dispatchCall(this, context, nextParent, method, self, &positionalArgs,
                            keywordCount ? &keywordArgs : nullptr);
    }

    const ProtoObject* ProtoObject::call(ProtoContext* context, const ParentLink* nextParent, const ProtoString* method,
                                         const ProtoObject* self, const ProtoArguments& positional,
                                         const ProtoKeywordArguments* keywords) const
    {
        return dispatchCall(this, context, nextParent, method, self, &positional, keywords);
    }

    int ProtoObject::isCell(ProtoContext* context) const {
        return ProtoObject::isCellPointer(this);
    }

    const Cell* ProtoObject::asCell(ProtoContext* context) const {
        return ProtoObject::asCellPointer(this);
    }

    bool ProtoObject::isCellPointer(const ProtoObject* obj) {
        return isCellPointerFast(obj);
    }

    const Cell* ProtoObject::asCellPointer(const ProtoObject* obj) {
        return asCellPointerFast(obj);
    }

    const ProtoString* ProtoObject::asString(ProtoContext* context) const {
        if (!this) return nullptr;
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_STRING || pa.op.pointer_tag == POINTER_TAG_SYMBOL) return reinterpret_cast<const ProtoString*>(this);
        if (pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && pa.op.embedded_type == EMBEDDED_TYPE_INLINE_STRING) return reinterpret_cast<const ProtoString*>(this);
        
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->asString(context);
        }
        return nullptr;
    }

    ProtoMethod ProtoObject::asMethod(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        return pa.op.pointer_tag == POINTER_TAG_METHOD ? toImpl<const ProtoMethodCell>(this)->method : nullptr;
    }

    const ProtoObject* ProtoObject::asMethodSelf(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        return pa.op.pointer_tag == POINTER_TAG_METHOD ? toImpl<const ProtoMethodCell>(this)->implGetSelf(context) : nullptr;
    }

    bool ProtoObject::isNone(ProtoContext* context) const { return this == PROTO_NONE; }
    bool ProtoObject::isBoolean(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && pa.op.embedded_type == EMBEDDED_TYPE_BOOLEAN; }
    // SmallInteger first, in this function: the common case costs one tag test
    // and no further call.
    bool ProtoObject::isInteger(ProtoContext* context) const {
        ProtoObjectPointer p{};
        p.oid = this;
        if (p.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && p.op.embedded_type == EMBEDDED_TYPE_SMALLINT)
            return true;
        return proto::isInteger(this);
    }
    bool ProtoObject::isByte(ProtoContext* context) const {
        // protoCore has no distinct byte type: fromByte(char) is
        // fromInteger(char), and asByte reads byteValue.byteData, an 8-bit
        // field sitting after the same 6-bit tag and 4-bit embedded type as
        // si.smallInteger — i.e. the low byte of a SmallInteger.  So this
        // answers "is this a SmallInteger whose value fits in one byte",
        // over the range that survives the byte round trip: every char
        // fromByte can encode (-128..127) plus the unsigned 0..255 reading.
        if (!this) return false;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_EMBEDDED_VALUE) return false;
        if (pa.op.embedded_type != EMBEDDED_TYPE_SMALLINT) return false;
        const proto_long value = pa.si.smallInteger;
        return value >= -128 && value <= 255;
    }
    bool ProtoObject::isString(ProtoContext* context) const {
        if (!this) return false;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_STRING || pa.op.pointer_tag == POINTER_TAG_SYMBOL || (pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && pa.op.embedded_type == EMBEDDED_TYPE_INLINE_STRING)) return true;
        
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->isString(context);
        }
        return false;
    }
    bool ProtoObject::isMethod(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_METHOD; }
    bool ProtoObject::isTuple(ProtoContext* context) const {
        if (!this) return false;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_TUPLE) return true;
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->isTuple(context);
        }
        return false;
    }
    bool ProtoObject::isSet(ProtoContext* context) const {
        if (!this) return false;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_SET) return true;
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->isSet(context);
        }
        return false;
    }
    bool ProtoObject::isMultiset(ProtoContext* context) const {
        if (!this) return false;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_MULTISET) return true;
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->isMultiset(context);
        }
        return false;
    }

    bool ProtoObject::isByteBuffer(ProtoContext* context) const {
        ProtoObjectPointer pa{}; pa.oid = this;
        return pa.op.pointer_tag == POINTER_TAG_BYTE_BUFFER;
    }

    bool ProtoObject::isNativeRangeIterator(ProtoContext* context) const {
        ProtoObjectPointer pa{}; pa.oid = this;
        return pa.op.pointer_tag == POINTER_TAG_RANGE_ITERATOR;
    }

    const ProtoByteBuffer* ProtoObject::asByteBuffer(ProtoContext* context) const {
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_BYTE_BUFFER) return nullptr;
        return toImpl<const ProtoByteBufferImplementation>(this)->asByteBuffer(context);
    }

    const ProtoObject* ProtoObject::nextInNativeRange(ProtoContext* context) const {
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_RANGE_ITERATOR) return nullptr;
        pa.op.pointer_tag = 0;  // clear tag bits before pointer dereference (mirrors toImpl)
        auto* impl = const_cast<ProtoRangeIteratorImplementation*>(pa.rangeIteratorImplementation);
        return impl->implNext(context);
    }

    char* ProtoObject::getDataIfByteBuffer(ProtoContext* context) const {
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_BYTE_BUFFER) return nullptr;
        return toImpl<const ProtoByteBufferImplementation>(this)->implGetBuffer(context);
    }

    proto_ulong ProtoObject::getHash(ProtoContext* context) const {
        if (!this) return 0;

        ProtoObjectPointer pa{}; pa.oid = this;
        // If it's a wrapper object, we must extract the underlying value to hash it correctly.
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            if (isString(context)) {
                const ProtoString* s = asString(context);
                if (s) {
                    const ProtoObject* so = s->asObject(context);
                    if (so != this) return so->getHash(context);
                }
            }
            if (isTuple(context)) {
                const ProtoTuple* t = asTuple(context);
                if (t) {
                    const ProtoObject* to = t->asObject(context);
                    if (to != this) return to->getHash(context);
                }
            }
        }

        // Strings hash by content, whatever their representation: an inline
        // string, or a heap string whose cell is its rope root (a node whose
        // own Cell::getHash would be its address).
        if (isStringTagFast(this)) return getProtoStringHash(context, this);

        if (isCell(context)) return asCell(context)->getHash(context);
        return reinterpret_cast<uintptr_t>(this);
    }

    const ProtoTuple* ProtoObject::asTuple(ProtoContext* context) const {
        if (!this) return nullptr;
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_TUPLE) return reinterpret_cast<const ProtoTuple*>(this);
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->asTuple(context);
        }
        return nullptr;
    }
    const ProtoSet* ProtoObject::asSet(ProtoContext* context) const {
        if (!this) return nullptr;
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_SET) return reinterpret_cast<const ProtoSet*>(this);
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->asSet(context);
        }
        return nullptr;
    }
    const ProtoSetIterator* ProtoObject::asSetIterator(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_SET_ITERATOR ? reinterpret_cast<const ProtoSetIterator*>(this) : nullptr; }
    const ProtoMultiset* ProtoObject::asMultiset(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_MULTISET ? reinterpret_cast<const ProtoMultiset*>(this) : nullptr; }
    const ProtoMultisetIterator* ProtoObject::asMultisetIterator(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_MULTISET_ITERATOR ? reinterpret_cast<const ProtoMultisetIterator*>(this) : nullptr; }
    const ProtoThread* ProtoObject::asThread(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_THREAD ? reinterpret_cast<const ProtoThread*>(this) : nullptr; }
    const ProtoListIterator* ProtoObject::asListIterator(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_LIST_ITERATOR ? reinterpret_cast<const ProtoListIterator*>(this) : nullptr; }
    const ProtoTupleIterator* ProtoObject::asTupleIterator(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_TUPLE_ITERATOR ? reinterpret_cast<const ProtoTupleIterator*>(this) : nullptr; }
    const ProtoStringIterator* ProtoObject::asStringIterator(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_STRING_ITERATOR ? reinterpret_cast<const ProtoStringIterator*>(this) : nullptr; }
    const ProtoSparseList* ProtoObject::asSparseList(ProtoContext* context) const {
        if (!this) return nullptr;
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_SPARSE_LIST ||
            pa.op.pointer_tag == POINTER_TAG_SPARSE_LIST_SMALL) {
            return reinterpret_cast<const ProtoSparseList*>(this);
        }
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->asSparseList(context);
        }
        return nullptr;
    }
    bool ProtoObject::isMap(ProtoContext* context) const {
        if (!this) return false;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_MAP) return true;
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->isMap(context);
        }
        return false;
    }

    const ProtoMap* ProtoObject::asMap(ProtoContext* context) const {
        if (!this) return nullptr;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_MAP)
            return reinterpret_cast<const ProtoMap*>(this);
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->asMap(context);
        }
        return nullptr;
    }
    bool ProtoObject::isMPSCQueue(ProtoContext* context) const {
        if (!this) return false;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_MPSC_QUEUE) return true;
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->isMPSCQueue(context);
        }
        return false;
    }

    const ProtoMPSCQueue* ProtoObject::asMPSCQueue(ProtoContext* context) const {
        if (!this) return nullptr;
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_MPSC_QUEUE)
            return reinterpret_cast<const ProtoMPSCQueue*>(this);
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->asMPSCQueue(context);
        }
        return nullptr;
    }

    const ProtoExternalPointer* ProtoObject::asExternalPointer(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_EXTERNAL_POINTER ? reinterpret_cast<const ProtoExternalPointer*>(this) : nullptr; }
    const ProtoExternalBuffer* ProtoObject::asExternalBuffer(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_EXTERNAL_BUFFER ? reinterpret_cast<const ProtoExternalBuffer*>(this) : nullptr; }
    void* ProtoObject::getRawPointerIfExternalBuffer(ProtoContext* context) const {
        const ProtoExternalBuffer* buf = asExternalBuffer(context);
        return buf ? reinterpret_cast<const ProtoExternalBuffer*>(buf)->getRawPointer(context) : nullptr;
    }
    const ProtoSparseListIterator* ProtoObject::asSparseListIterator(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_SPARSE_LIST_ITERATOR ? reinterpret_cast<const ProtoSparseListIterator*>(this) : nullptr; }
    const ProtoList* ProtoObject::asList(ProtoContext* context) const {
        if (!this) return nullptr;
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_LIST) return reinterpret_cast<const ProtoList*>(this);
        if (pa.op.pointer_tag == POINTER_TAG_LIST_SMALL) return reinterpret_cast<const ProtoList*>(this);
        if (pa.op.pointer_tag == POINTER_TAG_STRING) return reinterpret_cast<const ProtoString*>(this)->asList(context);
        if (pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && pa.op.embedded_type == EMBEDDED_TYPE_INLINE_STRING) return reinterpret_cast<const ProtoString*>(this)->asList(context);
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            const proto::ProtoString* dataName = context->space->literalData;
            const proto::ProtoObject* data = this->getAttribute(context, dataName, false);
            if (data && data != this) return data->asList(context);
        }
        return nullptr;
    }

    long long ProtoObject::asLong(ProtoContext* context) const {
        ProtoObjectPointer p{};
        p.oid = this;
        if (p.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && p.op.embedded_type == EMBEDDED_TYPE_SMALLINT)
            return p.si.smallInteger;
        return Integer::asLong(context, this);
    }
    int ProtoObject::integerSign(ProtoContext* context) const { return Integer::sign(context, this); }
    const ProtoString* ProtoObject::asIntegerString(ProtoContext* context, int base) const { return Integer::toString(context, this, base); }
    bool ProtoObject::asBoolean(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && pa.op.embedded_type == EMBEDDED_TYPE_BOOLEAN) {
            return pa.booleanValue.booleanValue;
        }
        // If it's not a boolean, perhaps throw an error or return a default.
        // For now, let's assume it's only called on actual booleans.
        return false; // Should not be reached if isBoolean() is checked first.
    }
    char ProtoObject::asByte(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.byteValue.byteData; }
    double ProtoObject::asDouble(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_DOUBLE) {
            return toImpl<const DoubleImplementation>(this)->doubleValue;
        } else if (isInteger(context)) {
            if (pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE) return static_cast<double>(asLong(context));
            // A LargeInteger may not fit a long long (asLong throws), so
            // convert through its decimal digits; out of range becomes ±inf.
            std::string digits;
            Integer::toString(context, this, 10)->toUTF8String(context, digits);
            return std::strtod(digits.c_str(), nullptr);
        }
        // If it's not a double or an integer, throw an error.
        if (context->space && context->space->invalidConversionCallback)
            (context->space->invalidConversionCallback)(context);
        return 0.0;
    }
    bool ProtoObject::isDouble(ProtoContext* context) const { ProtoObjectPointer pa{}; pa.oid = this; return pa.op.pointer_tag == POINTER_TAG_DOUBLE; }

    const ProtoObject* ProtoObject::add(ProtoContext* context, const ProtoObject* other) const { return Integer::add(context, this, other); }
    const ProtoObject* ProtoObject::subtract(ProtoContext* context, const ProtoObject* other) const { return Integer::subtract(context, this, other); }
    const ProtoObject* ProtoObject::multiply(ProtoContext* context, const ProtoObject* other) const {
        const ProtoString* s1 = this->asString(context);
        if (s1) {
            const ProtoString* res = s1->multiply(context, other);
            return res ? res->asObject(context) : Integer::multiply(context, this, other);
        }
        const ProtoString* s2 = other->asString(context);
        if (s2) {
            const ProtoString* res = s2->multiply(context, this);
            return res ? res->asObject(context) : Integer::multiply(context, this, other);
        }

        const ProtoList* l1 = this->asList(context);
        if (l1) {
            const ProtoList* res = l1->multiply(context, other);
            if (res) {
                ProtoObject* wrapper = const_cast<ProtoObject*>(context->newObject(true));
                if (context->space->listPrototype) {
                    wrapper = const_cast<ProtoObject*>(wrapper->addParent(context, context->space->listPrototype));
                }
                const ProtoString* dataName = context->space->literalData;
                return wrapper->setAttribute(context, dataName, res->asObject(context));
            }
            return Integer::multiply(context, this, other);
        }
        const ProtoList* l2 = other->asList(context);
        if (l2) {
            const ProtoList* res = l2->multiply(context, this);
            if (res) {
                ProtoObject* wrapper = const_cast<ProtoObject*>(context->newObject(true));
                if (context->space->listPrototype) {
                    wrapper = const_cast<ProtoObject*>(wrapper->addParent(context, context->space->listPrototype));
                }
                const ProtoString* dataName = context->space->literalData;
                return wrapper->setAttribute(context, dataName, res->asObject(context));
            }
            return Integer::multiply(context, this, other);
        }

        return Integer::multiply(context, this, other);
    }
    const ProtoObject* ProtoObject::divide(ProtoContext* context, const ProtoObject* other) const { return Integer::divide(context, this, other); }
    const ProtoObject* ProtoObject::modulo(ProtoContext* context, const ProtoObject* other) const {
        const ProtoString* s = this->asString(context);
        if (s) {
            return s->modulo(context, other);
        }
        return Integer::modulo(context, this, other);
    }
    namespace {
        // Integer vs double, compared exactly: converting the integer to
        // double rounds above 2^53 (2**70 + 1 compared equal to 2.0**70) and
        // threw for integers beyond long long, so the integer is compared
        // with floor(d) as integers instead.  NaN is unordered; +/-infinity
        // lies beyond every integer.  Returns the order of `integer` relative
        // to `d`.
        std::partial_ordering compareIntegerWithDouble(ProtoContext* context,
                                                       const ProtoObject* integer, double d) {
            if (std::isnan(d)) return std::partial_ordering::unordered;
            if (std::isinf(d)) return d > 0 ? std::partial_ordering::less : std::partial_ordering::greater;
            const double floored = std::floor(d);
            const ProtoObject* flooredInt;
            if (floored >= -9.2e18 && floored <= 9.2e18) {
                flooredInt = Integer::fromLong(context, static_cast<long long>(floored));
            } else {
                char digits[400];
                std::snprintf(digits, sizeof(digits), "%.0f", floored);
                flooredInt = Integer::fromString(context, digits, 10);
            }
            const int c = Integer::compare(context, integer, flooredInt);
            if (c == 0 && d > floored) return std::partial_ordering::less;
            return c <=> 0;
        }
    }

    std::partial_ordering ProtoObject::partialCompare(ProtoContext* context, const ProtoObject* other) const {
        {
            // Two SmallIntegers: compared by value, before any type probe.
            ProtoObjectPointer a{}, b{};
            a.oid = this;
            b.oid = other;
            if (a.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && a.op.embedded_type == EMBEDDED_TYPE_SMALLINT &&
                b.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && b.op.embedded_type == EMBEDDED_TYPE_SMALLINT) {
                return static_cast<long long>(a.si.smallInteger) <=> static_cast<long long>(b.si.smallInteger);
            }
        }
        if (this->isString(context) && other->isString(context)) {
            return this->asString(context)->cmp_to_string(context, other->asString(context)) <=> 0;
        }
        const bool thisIsDouble = this->isDouble(context);
        const bool otherIsDouble = other->isDouble(context);
        if ((thisIsDouble || this->isInteger(context)) && (otherIsDouble || other->isInteger(context))) {
            if (thisIsDouble && otherIsDouble) {
                return this->asDouble(context) <=> other->asDouble(context);
            }
            if (thisIsDouble) {
                return 0 <=> compareIntegerWithDouble(context, other, this->asDouble(context));
            }
            if (otherIsDouble) {
                return compareIntegerWithDouble(context, this, other->asDouble(context));
            }
            return Integer::compare(context, this, other) <=> 0;
        }
        return this == other ? std::partial_ordering::equivalent : std::partial_ordering::unordered;
    }

    int ProtoObject::compare(ProtoContext* context, const ProtoObject* other) const {
        {
            // Two SmallIntegers: compared by value, before any type probe.
            ProtoObjectPointer a{}, b{};
            a.oid = this;
            b.oid = other;
            if (a.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && a.op.embedded_type == EMBEDDED_TYPE_SMALLINT &&
                b.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && b.op.embedded_type == EMBEDDED_TYPE_SMALLINT) {
                const long long x = a.si.smallInteger;
                const long long y = b.si.smallInteger;
                return (x > y) - (x < y);
            }
        }
        if (this->isString(context) && other->isString(context)) {
            return this->asString(context)->cmp_to_string(context, other->asString(context));
        }
        const bool thisIsNum = this->isDouble(context) || this->isInteger(context);
        const bool otherIsNum = other->isDouble(context) || other->isInteger(context);
        if (thisIsNum && otherIsNum) {
            const std::partial_ordering o = this->partialCompare(context, other);
            if (o < 0) return -1;
            if (o > 0) return 1;
            // Equivalent, or unordered because a NaN is involved: a NaN
            // compares as 0 with every number, as it always has.
            return 0;
        }
        return (this < other) ? -1 : (this > other) ? 1 : 0;
    }
    const ProtoObject* ProtoObject::bitwiseNot(ProtoContext* context) const { return Integer::bitwiseNot(context, this); }
    const ProtoObject* ProtoObject::bitwiseAnd(ProtoContext* context, const ProtoObject* other) const { return Integer::bitwiseAnd(context, this, other); }
    const ProtoObject* ProtoObject::bitwiseOr(ProtoContext* context, const ProtoObject* other) const { return Integer::bitwiseOr(context, this, other); }
    const ProtoObject* ProtoObject::shiftLeft(ProtoContext* context, int amount) const { return Integer::shiftLeft(context, this, amount); }
    const ProtoObject* ProtoObject::shiftRight(ProtoContext* context, int amount) const { return Integer::shiftRight(context, this, amount); }
    
    const ProtoObject* ProtoObject::divmod(ProtoContext* context, const ProtoObject* other) const {
        const ProtoList* result = context->newList();
        result = result->appendLast(context, divide(context, other));
        result = result->appendLast(context, modulo(context, other));
        return context->newTupleFromList(result)->asObject(context);
    }
    
    bool ProtoObject::isFloat(ProtoContext* context) const {
        return isDouble(context); // Float and Double are the same in protoCore
    }
    
    bool ProtoObject::isDate(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        return pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && pa.op.embedded_type == 4; // Date type
    }
    
    bool ProtoObject::isTimestamp(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        return pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && pa.timestampValue.timestamp != 0;
    }
    
    bool ProtoObject::isTimeDelta(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        return pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE && pa.timedeltaValue.timedelta != 0;
    }
    
    void ProtoObject::asDate(ProtoContext* context, unsigned int& year, unsigned& month, unsigned& day) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE) {
            year = pa.date.year;
            month = pa.date.month;
            day = pa.date.day;
        } else {
            year = month = day = 0;
        }
    }
    
    proto_ulong ProtoObject::asTimestamp(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE) {
            return pa.timestampValue.timestamp;
        }
        return 0;
    }
    
    proto_long ProtoObject::asTimeDelta(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_EMBEDDED_VALUE) {
            return pa.timedeltaValue.timedelta;
        }
        return 0;
    }
    
    const ProtoObject* ProtoObject::negate(ProtoContext* context) const {
        if (isInteger(context)) return Integer::negate(context, this);
        if (isDouble(context)) return context->fromDouble(-asDouble(context));
        return this;
    }
    
    const ProtoObject* ProtoObject::abs(ProtoContext* context) const {
        if (isInteger(context)) return Integer::abs(context, this);
        if (isDouble(context)) {
            double val = asDouble(context);
            return context->fromDouble(val < 0 ? -val : val);
        }
        return this;
    }
    
    const ProtoObject* ProtoObject::bitwiseXor(ProtoContext* context, const ProtoObject* other) const {
        return Integer::bitwiseXor(context, this, other);
    }


} // namespace proto
