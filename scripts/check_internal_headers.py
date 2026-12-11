#!/usr/bin/env python3
"""Static rules for protoCore's internal header layout (protoCore 4, phase 1).

The internal model is split into one header per type family,
core/<family>/<Family>Internal.h, plus core/gc/BigCell.h, which needs every
family.  These rules keep that split from eroding:

  R1  headers/protoCore.h (the installed public header) includes nothing
      under core/.
  R2  headers/proto_internal.h does not exist and no file includes it.
  R3  A family header includes only the family headers it is allowed to
      (ALLOWED below).  A new inter-family dependency is a design decision:
      make it here, in the same change, with its reason.
  R4  Nothing outside core/ includes a private implementation header of a
      family (a header under core/ that is not a family header, BigCell.h or
      a header listed in SHARED_PRIVATE).  Tests, conformance cases and
      benchmarks reach the model through the family headers.

Usage: check_internal_headers.py [REPO_ROOT]    exit 0 = clean, 1 = violation.
"""
import os
import re
import sys

ROOT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else
                       os.path.join(os.path.dirname(__file__), '..'))

FAMILIES = ['base', 'gc', 'object', 'numeric', 'external', 'string', 'list',
            'keyed', 'concurrent', 'space', 'module']

def family_header(fam):
    return 'core/%s/%sInternal.h' % (fam, fam.capitalize())

# Family -> families its header may include.  Every family builds on base;
# space embeds object state (the per-thread mutable-value cache).
ALLOWED = {fam: {'base'} for fam in FAMILIES}
ALLOWED['base'] = set()
ALLOWED['space'] = {'base', 'object'}

# Private headers under core/ that code outside core/ may include anyway,
# with the reason.
SHARED_PRIVATE = {
    'core/gc/BigCell.h': 'the cell union; tests check its 64-byte bound',
    'core/module/ModuleCache.h': 'module system internals, tested directly',
    'core/module/ModuleProvider.h': 'module system internals, tested directly',
    'core/gc/AdaptiveHeap.h': 'heap controller, tested directly',
    'core/gc/Sweep.h': 'sweep engine, tested directly',
    'core/gc/MarkStack.h': 'mark stack, tested directly',
    'core/numeric/WideArith.h': 'wide arithmetic helpers, unit-tested directly',
    'core/keyed/SparseListAlgorithms.h': 'sparse-list bulk algorithms, benchmarked directly',
}

INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)
SOURCE_EXT = ('.h', '.hpp', '.cpp', '.cc', '.c')
SKIP_DIRS = {'.git', 'build', 'docs', 'node_modules'}


def walk_sources():
    for dirpath, dirnames, filenames in os.walk(ROOT):
        rel = os.path.relpath(dirpath, ROOT)
        top = rel.split(os.sep)[0]
        dirnames[:] = [d for d in dirnames
                       if d not in SKIP_DIRS and not d.startswith('build')
                       and not (rel == '.' and d == 'worktrees')]
        if top.startswith('build'):
            continue
        for f in filenames:
            if f.endswith(SOURCE_EXT):
                yield os.path.normpath(os.path.join(rel, f))


def resolve(src, inc):
    """Repository-relative path of a quoted include, or None if not in-tree."""
    for base in (os.path.dirname(src), 'headers'):
        p = os.path.normpath(os.path.join(base, inc))
        if os.path.exists(os.path.join(ROOT, p)):
            return p
    return None


def main():
    errors = []
    sources = list(walk_sources())
    family_of = {family_header(f): f for f in FAMILIES}
    for f in FAMILIES:
        if not os.path.exists(os.path.join(ROOT, family_header(f))):
            errors.append('missing family header %s' % family_header(f))

    if os.path.exists(os.path.join(ROOT, 'headers/proto_internal.h')):
        errors.append('R2: headers/proto_internal.h exists')

    for src in sources:
        with open(os.path.join(ROOT, src), encoding='utf-8', errors='replace') as fh:
            text = fh.read()
        for inc in INCLUDE.findall(text):
            target = resolve(src, inc)
            name = os.path.basename(inc)
            if name == 'proto_internal.h':
                errors.append('R2: %s includes proto_internal.h' % src)
                continue
            if target is None:
                continue
            if src == 'headers/protoCore.h' and target.startswith('core/'):
                errors.append('R1: headers/protoCore.h includes %s' % target)
            if src in family_of and target in family_of:
                fam, dep = family_of[src], family_of[target]
                if dep != fam and dep not in ALLOWED[fam]:
                    errors.append('R3: %s includes %s (family %s may include: %s)'
                                  % (src, target, fam,
                                     ', '.join(sorted(ALLOWED[fam])) or 'nothing'))
            if (not src.startswith('core/') and target.startswith('core/')
                    and target.endswith(('.h', '.hpp'))
                    and target not in family_of and target not in SHARED_PRIVATE):
                errors.append('R4: %s includes private header %s' % (src, target))

    for e in errors:
        print(e)
    print('check_internal_headers: %d file(s) scanned, %d violation(s)'
          % (len(sources), len(errors)))
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
