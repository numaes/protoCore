/*
 * ProtoByteBuffer.cpp
 *
 *  Created on: 2020-05-23
 *      Author: gamarino
 */

#include "../base/BaseInternal.h"
#include "../external/ExternalInternal.h"

namespace proto
{
    // --- Constructor and Destructor ---
    ProtoByteBufferImplementation::ProtoByteBufferImplementation(
        ProtoContext* context,
        char* buffer,
        const proto_ulong size,
        const bool freeOnExit
    ) : Cell(context), buffer(buffer), size(size), freeOnExit(freeOnExit)
    {
        if (!buffer)
        {
            this->buffer = new char[size];
            this->freeOnExit = true;
        }
    }

    ProtoByteBufferImplementation::~ProtoByteBufferImplementation() = default;

    // --- Helper Function ---
    static bool normalizeIndex(const ProtoByteBufferImplementation* self, int& index)
    {
        if (self->size == 0) return false;
        if (index < 0) index += static_cast<int>(self->size);
        if (index < 0 || static_cast<proto_ulong>(index) >= self->size) return false;
        return true;
    }

    // --- Method Implementations ---

    char ProtoByteBufferImplementation::implGetAt(ProtoContext* context, int index) const
    {
        if (normalizeIndex(this, index))
        {
            return this->buffer[index];
        }
        return 0;
    }

    void ProtoByteBufferImplementation::implSetAt(ProtoContext* context, int index, char value)
    {
        if (normalizeIndex(this, index))
        {
            this->buffer[index] = value;
        }
    }

    void ProtoByteBufferImplementation::processReferences(
        ProtoContext* context,
        void* self,
        void (*method)(
            ProtoContext* context,
            void* self,
            const Cell* cell
        )
    ) const
    {
        // A byte buffer does not hold references to other Proto Cells.
    }

    void ProtoByteBufferImplementation::finalize(ProtoContext* context) const
    {
        if (this->buffer && this->freeOnExit) {
            delete[] this->buffer;
            // It's good practice to nullify pointers after deletion,
            // but since this is const, we need a const_cast.
            // This is an acceptable use of const_cast as it's in a "destructor-like" method.
            const_cast<ProtoByteBufferImplementation*>(this)->buffer = nullptr;
        }
    }

    const ProtoObject* ProtoByteBufferImplementation::implAsObject(ProtoContext* context) const
    {
        ProtoObjectPointer p{};
        p.byteBufferImplementation = this;
        p.op.pointer_tag = POINTER_TAG_BYTE_BUFFER;
        return p.oid;
    }

    const ProtoByteBuffer* ProtoByteBufferImplementation::asByteBuffer(ProtoContext* context) const
    {
        ProtoObjectPointer p{};
        p.byteBufferImplementation = this;
        p.op.pointer_tag = POINTER_TAG_BYTE_BUFFER;
        return p.byteBuffer;
    }

    proto_ulong ProtoByteBufferImplementation::getHash(ProtoContext* context) const
    {
        ProtoObjectPointer p{};
        p.byteBufferImplementation = this;
        return p.asHash.hash;
    }

    proto_ulong ProtoByteBufferImplementation::implGetSize(ProtoContext* context) const
    {
        return this->size;
    }

    char* ProtoByteBufferImplementation::implGetBuffer(ProtoContext* context) const
    {
        return this->buffer;
    }

} // namespace proto

namespace proto {
    //=========================================================================
    // ProtoByteBuffer API
    //=========================================================================

    proto_ulong ProtoByteBuffer::getSize(ProtoContext* context) const {
        return toImpl<const ProtoByteBufferImplementation>(this)->implGetSize(context);
    }

    char* ProtoByteBuffer::getBuffer(ProtoContext* context) const {
        return toImpl<const ProtoByteBufferImplementation>(this)->implGetBuffer(context);
    }

    char ProtoByteBuffer::getAt(ProtoContext* context, int index) const {
        return toImpl<const ProtoByteBufferImplementation>(this)->implGetAt(context, index);
    }

    void ProtoByteBuffer::setAt(ProtoContext* context, int index, char value) {
        const_cast<ProtoByteBufferImplementation*>(toImpl<const ProtoByteBufferImplementation>(this))->implSetAt(context, index, value);
    }

    const ProtoObject* ProtoByteBuffer::asObject(ProtoContext* context) const {
        return toImpl<const ProtoByteBufferImplementation>(this)->implAsObject(context);
    }

    proto_ulong ProtoByteBuffer::getHash(ProtoContext* context) const {
        return toImpl<const ProtoByteBufferImplementation>(this)->getHash(context);
    }

}
