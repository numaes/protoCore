/*
 * gc/BigCell.h
 *
 * BigCell: the union of every cell type, used for raw cell memory.  It needs
 * every family complete, so it lives apart from GcInternal.h; protoCore 4
 * phase 3 replaces it with a plain 64-byte buffer.
 */

#ifndef PROTOCORE_GC_BIGCELL_H
#define PROTOCORE_GC_BIGCELL_H

#include "../base/BaseInternal.h"
#include "GcInternal.h"
#include "../object/ObjectInternal.h"
#include "../numeric/NumericInternal.h"
#include "../external/ExternalInternal.h"
#include "../string/StringInternal.h"
#include "../list/ListInternal.h"
#include "../keyed/KeyedInternal.h"
#include "../concurrent/ConcurrentInternal.h"
#include "../space/SpaceInternal.h"
#include "../module/ModuleInternal.h"

namespace proto {

    class BigCell final {
        union {
            char byteData[64] = {};
            ProtoObjectCell objectCell;
            ProtoListIteratorImplementation listIteratorCell;
            ProtoListImplementation listCell;
            ProtoListSmallImplementation listSmallCell;
            ProtoListRrbImplementation listRrbCell;
            ProtoListRrbLeaf listRrbLeafCell;
            ProtoListRrbInner listRrbInnerCell;
            ProtoListRrbSizes listRrbSizesCell;
            ProtoSparseListIteratorImplementation sparseListIteratorCell;
            ProtoSparseListImplementation sparseListCell;
            ProtoSparseListSmallImplementation sparseListSmallCell;
            ProtoMapImplementation mapCell;
            ProtoMapSmallImplementation mapSmallCell;
            ProtoMapIteratorImplementation mapIteratorCell;
            ProtoMPSCQueueImplementation mpscQueueCell;
            ProtoMPSCQueueNodeImplementation mpscQueueNodeCell;
            ProtoMPSCQueueRetainImplementation mpscQueueRetainCell;
            ProtoLinkedListNode linkedListCell;
            ProtoTupleIteratorImplementation tupleIteratorCell;
            ProtoTupleImplementation tupleCell;
            ProtoStringIteratorImplementation stringIteratorCell;
            StringLeafNode stringLeafCell;
            StringInternalNode stringInternalCell;
            ProtoByteBufferImplementation byteBufferCell;
            ProtoMethodCell methodCell;
            ProtoExternalPointerImplementation externalPointerCell;
            ProtoExternalBufferImplementation externalBufferCell;
            ProtoThreadImplementation threadCell;
            ProtoThreadExtension threadExtensionCell;
            LargeIntegerImplementation largeIntegerCell;
            DoubleImplementation doubleCell;
            ProtoSetIteratorImplementation setIteratorCell;
            ProtoMultisetIteratorImplementation multisetIteratorCell;
        };

    public:
        // BigCell only sizes and aligns raw cell memory; no BigCell object is
        // ever constructed or destroyed.  Its union members have non-trivial
        // destructors, so the destructor is deleted either way; saying so
        // explicitly documents it (and keeps MSVC from warning C4624 that it
        // was deleted implicitly).
        ~BigCell() = delete;
    };

    static_assert(sizeof(BigCell) <= 64, "BigCell exceeds 64 bytes!!!!");
}

#endif // PROTOCORE_GC_BIGCELL_H
