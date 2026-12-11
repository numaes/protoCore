/*
 * external/ExternalInternal.h
 *
 * External data: byte buffers, external pointers and external buffers.
 */

#ifndef PROTOCORE_EXTERNAL_EXTERNALINTERNAL_H
#define PROTOCORE_EXTERNAL_EXTERNALINTERNAL_H

#include "../base/BaseInternal.h"

namespace proto {

    class ProtoByteBufferImplementation : public Cell {
    public:
        char *buffer;
        proto_ulong size;
        bool freeOnExit;

        CellType getType() const override { return CellType::ByteBuffer; }

        ProtoByteBufferImplementation(ProtoContext *context, char *buffer, proto_ulong size, bool freeOnExit);

        ~ProtoByteBufferImplementation() override;

        char implGetAt(ProtoContext *context, int index) const;

        void implSetAt(ProtoContext *context, int index, char value);

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        void finalize(ProtoContext *context) const;

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        const ProtoByteBuffer *asByteBuffer(ProtoContext *context) const;

        proto_ulong getHash(ProtoContext *context) const override;

        proto_ulong implGetSize(ProtoContext *context) const;

        char *implGetBuffer(ProtoContext *context) const;
    };

    class ProtoExternalPointerImplementation : public Cell {
    public:
        void* pointer;
        void (*finalizer)(void*);

        CellType getType() const override { return CellType::ExternalPointer; }

        ProtoExternalPointerImplementation(ProtoContext* context, void* p, void (*f)(void*));
        ~ProtoExternalPointerImplementation() override;
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void* implGetPointer(ProtoContext* context) const;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        void finalize(ProtoContext* context) const;
        proto_ulong getHash(ProtoContext* context) const override;
    };

    /** 64-byte header cell; segment allocated with aligned_alloc. Shadow GC: finalize() frees segment when cell is collected. */
    class ProtoExternalBufferImplementation : public Cell {
    public:
        mutable void* segment;
        proto_ulong size;

        CellType getType() const override { return CellType::ExternalBuffer; }

        ProtoExternalBufferImplementation(ProtoContext* context, proto_ulong bufferSize);
        ~ProtoExternalBufferImplementation() override;
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void* implGetRawPointer(ProtoContext* context) const;
        proto_ulong implGetSize(ProtoContext* context) const;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        void finalize(ProtoContext* context) const override;
        proto_ulong getHash(ProtoContext* context) const override;
    };
    static_assert(sizeof(ProtoByteBufferImplementation) <= 64, "ProtoByteBufferImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoExternalPointerImplementation) <= 64, "ProtoExternalPointerImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoExternalBufferImplementation) <= 64, "ProtoExternalBufferImplementation exceeds 64 bytes!");
}

#endif // PROTOCORE_EXTERNAL_EXTERNALINTERNAL_H
