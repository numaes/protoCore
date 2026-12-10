/*
 * proto_internal.h
 *
 * Transition umbrella (protoCore 4, phase 1).  The internal declarations now
 * live in one header per family under core/<family>/; this header includes
 * them all so that existing translation units keep compiling while they move
 * to the family headers they actually need.  It is deleted at the end of
 * phase 1, when nothing includes it.  Not installed.
 */

#ifndef PROTO_INTERNAL_H
#define PROTO_INTERNAL_H

#include "../core/base/BaseInternal.h"
#include "../core/gc/GcInternal.h"
#include "../core/object/ObjectInternal.h"
#include "../core/numeric/NumericInternal.h"
#include "../core/external/ExternalInternal.h"
#include "../core/string/StringInternal.h"
#include "../core/list/ListInternal.h"
#include "../core/keyed/KeyedInternal.h"
#include "../core/module/ModuleInternal.h"
#include "../core/concurrent/ConcurrentInternal.h"
#include "../core/space/SpaceInternal.h"
#include "../core/gc/BigCell.h"

#endif //PROTO_INTERNAL_H
