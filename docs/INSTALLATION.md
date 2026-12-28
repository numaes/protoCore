# protoCore Installation Guide

This guide covers building protoCore from source, installing the shared library and its public header, and generating packages with CPack. protoCore is required by the runtimes built on it, such as protoJS and protoPython.

---

## Platform Support

- **Linux** with GCC or Clang is the platform these instructions are written for.
- **macOS**: CI (`cross-platform.yml`, `macos-15`, Apple clang, arm64) builds Release, runs the gating suite and installs the result. `CMakeLists.txt` also configures the TGZ and DragNDrop CPack generators for macOS, but no CI job or host here has run them (see [Platform verification status](#platform-verification-status)).
- **Windows**: native build with MSVC (Visual Studio 2022). CI (`cross-platform.yml`, Windows Server 2022, MSVC x64) builds Release and Debug at /W3 with warnings as errors, runs the gating suite, and builds, unpacks and consumes the ZIP. See [Windows (MSVC)](#windows-msvc) below.

Continuous integration runs on every push to `master` and on every pull request: `.github/workflows/ci.yml` (Linux: Release, AddressSanitizer with leak detection, ThreadSanitizer, and an informational job for the clock-dependent cases) and `.github/workflows/cross-platform.yml` (macOS and Windows). For the 3.4.0 release commit (f63adc08) ctest registered 804 cases on Linux, 803 on macOS and 802 on Windows; all but the 10 clock-dependent cases gate the build, and those 10 run serially without gating. The counts change with every fix, so read them from `ctest -N` rather than from this line.

---

## Prerequisites

- A C++ compiler with C++20 support (GCC or Clang; MSVC from Visual Studio 2022 on Windows)
- **CMake** 3.16 or later (`cmake_minimum_required` in `CMakeLists.txt`)
- A threads library (`find_package(Threads REQUIRED)`)
- Network access during the first configuration: `test/CMakeLists.txt` downloads GoogleTest 1.14.0 with `FetchContent`

---

## Building from Source

From the protoCore project root:

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

This builds the shared library, the test executable `build/test/proto_tests` and the benchmark executables. To build only the library:

```bash
cmake --build build --target protoCore
```

The library version is whatever `project(... VERSION ...)` in `CMakeLists.txt` says — `3.7.2` as of 2026-12-28 — and its ABI version is `PROTOCORE_ABI_SOVERSION`, currently `5`. Read both out of `CMakeLists.txt` rather than trusting a number repeated here; `<version>` below stands for the first and `5` for the second. On Linux the build directory contains:

| File | Role |
|------|------|
| `build/libprotoCore.so.<version>` | The shared library |
| `build/libprotoCore.so.5` | Link used by the dynamic loader (soname) |
| `build/libprotoCore.so` | Link used at link time (`-lprotoCore`) |

On macOS CMake uses the names `libprotoCore.<version>.dylib`, `libprotoCore.5.dylib` and `libprotoCore.dylib`.

### protoCore 3.7.2: cheaper mutable writes, same ABI

protoCore 3.7.2 keeps `PROTOCORE_ABI_SOVERSION` 5 and the layout of
`ProtoSpace`; `protoCore.h` changed in comments only. Writes to mutable objects
cost less when a program has thousands of them (CHANGELOG, 3.7.2). No embedder
needs a rebuild: installing the library is enough. The process uses about
256 KB more memory (the shard table and the collector's copy).

### protoCore 3.7.1: a collector-safety fix, same ABI

protoCore 3.7.1 keeps `PROTOCORE_ABI_SOVERSION` 5 and `protoCore.h` is
byte-identical to 3.7.0. It fixes `ProtoObject::setAttributes`, which could
abort a process under collection pressure (CHANGELOG, 3.7.1). No embedder
needs a rebuild; every embedder that calls `setAttributes` with groups that
take an object past 24 attributes should move to it.

### protoCore 3.7.0: family headers, same ABI

protoCore 3.7.0 keeps `PROTOCORE_ABI_SOVERSION` 5; `protoCore.h` changed in
comments only, so no embedder needs a rebuild. The internal header
`proto_internal.h` is replaced by one header per type family,
`core/<family>/<Family>Internal.h` (CHANGELOG, 3.7.0); an embedder that
included it from a source tree must include the family headers instead.

### protoCore 3.6.2: shape transitions and long-chain index, same ABI

protoCore 3.6.2 keeps `PROTOCORE_ABI_SOVERSION` 5; `protoCore.h` is unchanged
from 3.6.1, so no embedder needs a rebuild. Objects that add the same names in
the same order share one `ProtoShape` chain through a per-space transition
table, and adding a new attribute to an object that already has more than 64
is O(log N) again instead of O(N), which it had been since 3.6.1 (CHANGELOG,
3.6.2). The changes are internal (`proto_internal.h`: `ProtoShape::next` is now
`link`, walked with `nextBlock()`); an embedder that includes that header from
a source tree must be rebuilt.

### protoCore 3.6.1: shared object shapes, same ABI

protoCore 3.6.1 keeps `PROTOCORE_ABI_SOVERSION` 5 and needs no rebuild of an
embedder built against 3.4.0 or later. Object attributes are stored through a
shared `ProtoShape` and fixed-depth value trees instead of a per-object AVL
tree (CHANGELOG, 3.6.1): attribute writes allocate about half the cells and
take about half the time. `protoCore.h` only adds `ProtoObject::newClone`, a
clone that keeps the receiver's shape. The cell layouts are internal
(`proto_internal.h`); an embedder that includes that header from a source
tree must be rebuilt.

### protoCore 3.6.0: new list representation, same ABI

protoCore 3.6.0 keeps `PROTOCORE_ABI_SOVERSION` 5 and needs no rebuild of an
embedder built against 3.4.0 or later. `ProtoList` beyond five elements is an
RRB tree instead of an AVL tree (CHANGELOG, 3.6.0): random access, appends
and in-place replacement are faster, prepend, insertion, removal, slicing and
concatenation slower; every operation keeps its result and its persistence.
Lists still compare, hash and iterate as before. The adaptive heap controller
now measures the collector from narrow sweeps too, so a single stalling
mutator gets a larger soft limit where 3.5.x kept S0.

### protoCore 3.5.2: patch release, same ABI

protoCore 3.5.2 keeps `PROTOCORE_ABI_SOVERSION` 5 and needs no rebuild of an
embedder built against 3.4.0 or later. It fixes a data race: concurrent
`ProtoSpace::newThread` calls could leave `ProtoSpace::mainContext` on a
worker's root context (CHANGELOG, 3.5.2). The one addition is a non-virtual
`ProtoContext` constructor that `newThread` uses internally; no behaviour an
embedder relies on changes. A runtime that serialised `newThread` to avoid the
race can drop that lock once it requires 3.5.2.

### protoCore 3.5.1: patch release, same ABI

protoCore 3.5.1 keeps `PROTOCORE_ABI_SOVERSION` 5 and needs no rebuild of an
embedder built against 3.4.0 or 3.5.0; it adds a few non-virtual functions
(length-aware text and error APIs). Behaviours that change (CHANGELOG, 3.5.1,
"Behaviour changes"): `ProtoTuple` and `ProtoLinkedList` hash values differ
from 3.5.0; `ProtoList::getSlice` clamps an out-of-range index into
`[0, size]`; list modifiers keep `nullptr` elements and return the inline
form for results of at most 5 elements; `ProtoString::fromStdString` keeps
bytes after an embedded NUL.

### protoCore 3.5.0: same ABI, changed set semantics

protoCore 3.5.0 keeps `PROTOCORE_ABI_SOVERSION` 5: a binary built against
3.4.0 loads `libprotoCore.so.5` of 3.5.0 and needs no rebuild. What changed is
the behaviour of `ProtoSet` and `ProtoMultiset` (CHANGELOG, "Behaviour
changes"): their equality is pointer identity, so equal heap strings or boxed
doubles are distinct elements, and `ProtoMultisetIterator::next` returns the
element instead of its count. The loader cannot detect that, so:

- **Check an embedder that uses `ProtoSet` or `ProtoMultiset`** before
  upgrading it to 3.5.0.
- **Upgrade protoJS together with protoCore.** protoJS 0.3.0's `protoCore.Set`
  and `protoCore.Multiset` give different results with 3.5.0; the 3.5.0 DEB
  declares `Breaks: protojs (<< 0.3.1)`. The runtime packages released with
  3.5.0 (protoJS 0.3.1, protoPython 1.2.1, protoST 0.8.1, protoScala 0.6.4,
  protoClojure 0.0.5) are built against it and depend on `protocore (>= 3.5.0)`
  through protoCore's shlibs file; built from source they still accept 3.4.0.

### ABI version 5 (protoCore 3.4.0): rebuild every embedder

protoCore 3.4.0 raised `PROTOCORE_ABI_SOVERSION` from 4 to 5. It removed the
public field `ProtoContext::pendingRoot`, which moves every later field of
`ProtoContext` (`lock`, `criticalSectionDepth`, ...), and
`ProtoContext::CriticalSection` is inline in the header, so a binary built
against older headers would read the wrong offsets. What this means:

- **Every embedder must be rebuilt** against the 3.4.0 headers. No runtime of
  the ecosystem referenced `pendingRoot`, so the rebuild needs no source
  change. A binary built against 3.3.x does not load with
  `libprotoCore.so.5` (`protoCore-5.dll` on Windows), nor the reverse: the
  loader reports the missing `libprotoCore.so.4`, never a silent mismatch.
- **Upgrade the runtime packages together with protoCore.** The runtime
  packages released before 3.4.0 declare `protocore (>= 3.x), protocore (<< 4.0.0)`,
  which dpkg considers satisfied by 3.4.0, yet their binaries need
  `libprotoCore.so.4`. Installing the 3.4.0 DEB replaces the 3.x package and
  removes `libprotoCore.so.4`, so those runtimes stop loading until they are
  upgraded to the releases built against 3.4.0 (protoJS 0.3.0, protoPython
  1.2.0, protoST 0.8.0, protoScala 0.6.3, protoClojure 0.0.4).
- After installing, check what a binary actually loads with
  `ldd <binary> | grep protoCore`.

To run the tests after a full build:

```bash
ctest --test-dir build --output-on-failure
```

---

### Windows (MSVC)

protoCore builds natively with Visual Studio 2022 (MSVC 19.44 verified) using
the CMake and Ninja that ship with it. From an "x64 Native Tools Command
Prompt":

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -j8
cmake --install build --prefix %LOCALAPPDATA%\Programs\proto
```

The build produces `protoCore-5.dll` and its import library `protoCore.lib`.
Executables and the DLL share `build/bin/`, so the tests run in place. CI runs
the suite on Windows in Release and in Debug (MSVC's checked iterators): for
the 3.4.0 release commit, 792 gating cases of the 802 registered, all passing;
the 10 clock-dependent cases listed in `.github/workflows/ci.yml` run in a
separate, non-gating step.

What differs on Windows, and why Linux and macOS are unaffected:

- The API's 64-bit integers are `proto::proto_long` / `proto::proto_ulong`
  (literals `PROTO_L(x)` / `PROTO_UL(x)`, printf conversion `PROTO_FMT_U`).
  Windows is LLP64 (`long` is 32 bits), so there they are `long long`;
  everywhere else they ARE `long` and `unsigned long`, so the types, the C++
  mangling and the ABI are unchanged (the exported symbols of
  `libprotoCore.so` are identical to those of 2.6.2).
- **The DLL carries the ABI version in its name**: `protoCore-5.dll` as of
  3.4.0, the counterpart of `libprotoCore.so.5` (since 2.9.0; it was
  `protoCore.dll`).
  The import library keeps the plain name `protoCore.lib` and records the
  versioned DLL name, so a consumer links as before and its program loads
  exactly the ABI it was built against. `protoCoreConfig.cmake` refuses a
  prefix whose `bin/protoCore-<SOVERSION>.dll` is missing, as it refuses a
  Linux prefix without `libprotoCore.so.<SOVERSION>`. A project that copies
  the DLL next to its programs should copy `$<TARGET_FILE:protoCore::protoCore>`
  rather than a hard-coded file name.
- **The Visual C++ runtime is deployed app-local.** `cmake --install`, the ZIP
  and the NSIS installer put `vcruntime140*.dll`, `msvcp140*.dll` and
  `concrt140.dll` (CMake's `InstallRequiredSystemLibraries`) in `bin/` next
  to `protoCore-5.dll`, so they work on a machine without the Visual C++
  Redistributable. App-local rather than chaining `vc_redist.x64.exe`: a ZIP
  cannot run an installer. The Universal CRT is not shipped; it is part of
  Windows 10 and later.
- `ProtoSpace::setThreadStackBytes` is honoured: threads created by
  `newThread` get the requested stack as their reservation
  (`_beginthreadex` with `STACK_SIZE_PARAM_IS_A_RESERVATION`), instead of the
  executable's `/STACK` default (1 MiB). Since 2.9.0.
- 128-bit intermediates of the bignum code use the `_umul128` / `_udiv128`
  intrinsics (`core/numeric/WideArith.h`); GCC and Clang use `unsigned __int128`.
  Aligned allocation uses `_aligned_malloc`; `PROTO_PREFETCH` is
  `_mm_prefetch`.
- The DLL exports every symbol (`WINDOWS_EXPORT_ALL_SYMBOLS`). Static data a
  caller reads across the DLL boundary is marked `PROTOCORE_DATA`
  (`dllexport` / `dllimport`, empty elsewhere).
- protoCore's own targets build at `/W3`; configure with
  `-DPROTOCORE_MSVC_WARNINGS_AS_ERRORS=ON` to add `/WX`, as CI does. A
  project that includes protoCore with `add_subdirectory` keeps its own
  warning level.

## Installing the Built Library

The install rules belong to the `protoCore` component and are defined only when protoCore is the top-level CMake project (a project that includes protoCore with `add_subdirectory` handles its own packaging).

**Staging install** (for packaging or local use):

```bash
cmake --install build --component protoCore --prefix ./dist
```

**System install** (default prefix `/usr/local`; requires appropriate privileges):

```bash
sudo cmake --install build --component protoCore
sudo ldconfig
```

**Installed files** (Linux, paths relative to the prefix):

| File | Path |
|------|------|
| Shared library | `lib/libprotoCore.so.<version>` (`3.7.2` as of 2026-12-28), with the links `lib/libprotoCore.so.5` (the soname) and `lib/libprotoCore.so` |
| Public header | `include/protoCore.h` |
| CMake package configuration | `lib/cmake/protoCore/protoCoreConfig.cmake`, `protoCoreConfigVersion.cmake`, `protoCoreTargets.cmake` and one per-configuration targets file |
| pkg-config metadata | `lib/pkgconfig/protoCore.pc` |

The library and header directories come from `GNUInstallDirs`. With the default `/usr/local` prefix they are `lib` and `include`; with other prefixes or distributions the library directory may be `lib64` or a multiarch directory. On Windows the install rules place the DLL (`protoCore-5.dll`) and the Visual C++ runtime DLLs in `bin/` and the import library in `lib/`.

## Consuming protoCore from CMake

The install rules export a CMake package configuration, so a consumer asks for
protoCore by name and version rather than searching for files:

```cmake
find_package(protoCore 3.4 REQUIRED CONFIG)
target_link_libraries(my_target PRIVATE protoCore::protoCore)
```

`find_package` uses `CMAKE_PREFIX_PATH` to find a non-default prefix:

```bash
cmake -B build -S . -DCMAKE_PREFIX_PATH=$HOME/.local
```

The package provides:

| Name | Meaning |
|------|---------|
| `protoCore::protoCore` | The imported shared library, carrying the include directory and `Threads::Threads` |
| `protoCore_VERSION` | Full version, for example `3.4.0` |
| `protoCore_SOVERSION` | ABI version of the shared library — `PROTOCORE_ABI_SOVERSION`, `5` as of 3.4.0 (2026-10-31) |
| `protoCore_INCLUDE_DIR` | Directory holding `protoCore.h` |
| `protoCore_LIB_DIR` | Directory holding the shared library |

Version compatibility is `SameMajorVersion`: a request for `3.0` is satisfied by
any `3.x` and refused for `2.x` and `4.x`. The soname is a separate number —
`PROTOCORE_ABI_SOVERSION`, bumped only when the ABI breaks: it is `5` while the
project version is `3.7.2`, and it changed within major version 3 (4 in 3.0.0
to 3.3.x, 5 from 3.4.0) — so do not infer one from the other, and note that
`find_package(protoCore 3.0)` alone does not guarantee a binary-compatible
library: rebuild against the headers you link with. The requested minor
version is still a floor, so a consumer that needs a feature added in a minor
release asks for that release — a runtime that uses `ProtoLinkedList` asks for
`3.3`, the release that added it.

The configuration additionally checks that `libprotoCore.so.<SOVERSION>`
(`libprotoCore.<SOVERSION>.dylib` on macOS) exists beside it, so a prefix whose CMake
files outlived its library fails with a message rather than a link error.

For consumers that are not CMake projects, `lib/pkgconfig/protoCore.pc` is
installed:

```bash
pkg-config --cflags --libs protoCore
pkg-config --variable=soversion protoCore   # 5 as of 3.4.0
```

## Platform verification status

Last verified 2026-09-27 against protoCore 2.5.0 (`PROTOCORE_ABI_SOVERSION 3`). The file names in this section (`libprotoCore.so.3`, `protoCore-3.dll`) are those of that verification; as of 3.4.0 the number is 5. The 3.4.0 Linux DEB (`protoCore-3.4.0-Linux.deb`, built on Ubuntu 24.04) was not re-verified by the procedure below.

| Platform | Packaging | Status |
|----------|-----------|--------|
| Linux / Debian-Ubuntu | TGZ, DEB | **VERIFIED.** Built, then installed with `dpkg -i` as root in a throwaway `ubuntu:24.04` container (glibc 2.39, the same as the build host) and exercised there. |
| Linux / Fedora-RHEL | TGZ, RPM | **VERIFIED.** `cpack -G RPM` executed in a throwaway `fedora:41` container (glibc 2.40, `rpm` 4.20.1); the RPM was installed with `rpm -i` and exercised. This closes the gap left by decision D-I2, under which the RPM generator had been configured but never run on any host. |
| macOS | TGZ, DragNDrop | **UNVERIFIED.** Configured and reviewed only. There is no macOS host here and no cross-toolchain, so the generator has never executed. Review is not verification. |
| Windows | ZIP, NSIS (writes `HKLM\SOFTWARE\protoCore` `Version`, `Soversion`, `InstallDir`) | **VERIFIED in CI, except the NSIS install itself** (2026-10-02, `cross-platform.yml` on Windows Server 2022, MSVC x64). Every run builds the ZIP and the NSIS `.exe`, unpacks the ZIP, checks that it holds `protoCore-3.dll`, the Visual C++ runtime, `protoCore.lib`, the header and the CMake package, builds `test/package_consumer` against it alone, runs that program from a directory holding only it and the ZIP's `bin/` (with `PATH` reduced to the Windows directories), then removes `protoCore-3.dll` and checks that `find_package` refuses the prefix. The runner has the Visual C++ runtime installed system-wide, so the run proves the runtime DLLs are shipped, not that the consumer needed them. The NSIS installer is built but never executed, so the registry values, and protoJS's WiX condition that reads them, remain unobserved. Earlier (2026-10-01, Windows 11): installed with `cmake --install` and consumed by protoScala. |

### What the Linux verification actually demonstrated

Each item below was confirmed by also making it fail on purpose, so that a green
result means something:

- `find_package(protoCore 2.0 CONFIG)` accepts the installed 2.5.0 package and
  reports `protoCore_SOVERSION` as `3`. Requesting `3.0` or `1.0` is refused by
  `SameMajorVersion`.
- A consumer binary with no `RPATH` and no `LD_LIBRARY_PATH` resolves
  `libprotoCore.so.3` from the installed prefix; moving that one file away makes
  it fail to start, which is what shows the resolution was real.
- The RPM's automatically generated `Provides: libprotoCore.so.3()(64bit)` is
  what dependent runtimes match on, and a decoy protoCore providing only
  `libprotoCore.so.2` does not satisfy them.

### Known defects in the Linux packages

- **The DEB carries no `postinst` and no `ldconfig` trigger**, so `dpkg -i` does
  not refresh the shared-library cache; `ldconfig -p` does not list
  `libprotoCore.so.3` until `ldconfig` is run by hand. Installed programs still
  start, because the library lands in a directory the dynamic loader searches by
  default, but the cache is misleading and a consumer that relies on it will not
  find the library. The RPM does not have this defect: `rpm` runs `ldconfig`
  itself.
- **`protoCore.pc` is not relocatable.** `prefix=` is expanded from
  `CMAKE_INSTALL_PREFIX` at configure time, so a package configured for one
  prefix and installed under another ships a `.pc` pointing at a directory that
  does not exist on the target. Build packages with
  `-DCMAKE_INSTALL_PREFIX=/usr` so that the `.pc` matches where the DEB and RPM
  actually put the files. The CMake package config does not share this problem;
  it is relocatable through `@PACKAGE_INIT@`.
- **`cmake --install --component protoCore` produces a broken prefix.** The
  exported target set includes `protoCore::protoCoreConformance`, whose static
  library belongs to a different install component, so a component-scoped
  install writes a `protoCoreTargets.cmake` that references a missing file and
  every consumer's `find_package` then fails with a hard error. Install without
  `--component`, or use the DEB/RPM, both of which carry the whole payload.

---

## Packages (CPack)

### Configured generators

`CMakeLists.txt` selects the CPack generators at configure time, only for the current platform, so `cpack` does not fail when tools for other formats are missing:

| Platform | Generators |
|----------|------------|
| Linux | TGZ; DEB when `dpkg` is found; RPM when `rpmbuild` is found |
| macOS | TGZ, DragNDrop |
| Windows | ZIP, NSIS |

On Linux the configure output reports the extra generators, for example `CPack: DEB generator enabled (dpkg found)`.

### Building packages

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build --target protoCore
cd build
cpack            # every configured generator
cpack -G DEB     # a single generator
```

Packages are written to the directory where `cpack` runs.

Build a distributable package with the prefix it will actually be installed
under, because `protoCore.pc` bakes that prefix in at configure time:

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
```

Note that on a Debian or Ubuntu host `CMAKE_INSTALL_PREFIX=/usr` also makes
`GNUInstallDirs` select the multiarch library directory, so the payload moves
from `/usr/lib` to `/usr/lib/x86_64-linux-gnu`. That is the correct layout for
those distributions, and every runtime's install `RPATH` is
`$ORIGIN/../${CMAKE_INSTALL_LIBDIR}`, so a runtime built with the same prefix
stays consistent with it. Build protoCore and the runtimes with the same
`CMAKE_INSTALL_PREFIX`.

The package payload is the shared library, `protoCore.h`, the CMake package
configuration, `protoCore.pc`, and also the conformance test library
(`libprotoCoreConformance.a`), its three headers and the
`protocore-conformance-isolate` executable, which embedders use to run the
conformance suite against their own build.

### Package file names

The file names follow `CPACK_PACKAGE_FILE_NAME`, which is `protoCore-<version>-<system>`, where `<version>` is the project version in `CMakeLists.txt` (`3.4.0` as of 2026-10-31):

| Platform | Files |
|----------|-------|
| Linux | `protoCore-<version>-Linux.tar.gz`, `protoCore-<version>-Linux.deb`, `protoCore-<version>-Linux.rpm` |
| macOS | `protoCore-<version>-Darwin.tar.gz`, `protoCore-<version>-Darwin.dmg` |
| Windows | `protoCore-<version>-win64.zip` and an NSIS `.exe` (`win32` on 32-bit builds) |

### Installing and removing the Linux packages

`CPACK_PACKAGE_NAME` is `protoCore`. CMake's DEB and RPM generators use it in lower case, so the installed package is named `protocore`.

**.deb (Debian/Ubuntu):**

```bash
dpkg -c protoCore-<version>-Linux.deb      # list the package contents
sudo dpkg -i protoCore-<version>-Linux.deb
dpkg -L protocore                      # list the installed files
sudo dpkg -r protocore                 # or: sudo apt remove protocore
```

**.rpm (Fedora/RHEL/openSUSE):**

```bash
rpm -qlp protoCore-<version>-Linux.rpm     # list the package contents
sudo rpm -ivh protoCore-<version>-Linux.rpm
rpm -ql protocore                      # list the installed files
sudo rpm -e protocore
```

After installing, run `sudo ldconfig` if dependent programs cannot find `libprotoCore.so.<SOVERSION>` (`libprotoCore.so.5` as of 3.4.0).

### Minimal archive: `package_protocore_only`

The custom target `package_protocore_only` builds a tarball without running CPack:

```bash
cmake --build build --target protoCore
cmake --build build --target package_protocore_only
```

It writes `build/protoCore-<version>-Linux.tar.gz` with this layout:

- `protoCore-<version>-Linux/include/protoCore.h`
- `protoCore-<version>-Linux/lib/libprotoCore.so.<version>`

The target copies only the versioned library file (`$<TARGET_FILE:protoCore>`), not the `libprotoCore.so.<SOVERSION>` and `libprotoCore.so` links; create them when installing the archive by hand (as of 3.4.0: `ln -s libprotoCore.so.<version> libprotoCore.so.5` and `ln -s libprotoCore.so.5 libprotoCore.so`). The target uses `tar`, names the directory `-Linux` on every platform, and writes to the same file name as the CPack TGZ generator, so running both in the same build directory overwrites one archive with the other.

---

## Using protoCore in Another Project

- **Compile and link:** call `find_package(protoCore 2.0 REQUIRED CONFIG)` and link `protoCore::protoCore` (see "Consuming protoCore from CMake" above). Non-CMake builds use `pkg-config protoCore`.
- **Runtime:** make the shared library visible to the loader:
  - **Linux:** install to a directory known to `ldconfig`, or set `LD_LIBRARY_PATH`. A runtime installed into the same prefix as protoCore needs neither: all five runtimes set `INSTALL_RPATH` to `$ORIGIN/../lib`.
  - **macOS:** install to a standard location (for example `/usr/local/lib`), or set `DYLD_LIBRARY_PATH`. The runtimes set `@executable_path/../lib`.

- **Heap sizing:** from 2.10.0 a runtime calls `space.enableAdaptiveHeap()` once at start-up and protoCore sizes the heap itself: a soft limit that starts at 128 MiB and grows with the program's live set (2.10.1), under a hard limit of 75 % of physical memory or of the container's (cgroup) or job object's memory limit. Override the hard limit with `PROTOCORE_HEAP_LIMIT_CELLS=<cells>` (64 bytes per cell), watch the controller with `PROTOCORE_HEAP_TRACE=1`, fall back to a fixed limit with `PROTOCORE_ADAPTIVE_HEAP=0`, and measure an existing runtime under the controller with `PROTOCORE_ADAPTIVE_HEAP=1`. The README's "Runtime Configuration" table has the details.

The five runtimes (protoPython, protoJS, protoST, protoClojure, protoScala) prefer the installed CMake package. When no package is found and no prefix was named, they fall back to a sibling developer build, searching `../protoCore/build_release`, then `../protoCore/build`, then `../protoCore/build_check`; the fallback warns that it performs no version check, and `-DPROTOCORE_REQUIRE_PACKAGE=ON` turns it into an error for packaging builds.

---

## Troubleshooting

- **Library not found at runtime:** set `LD_LIBRARY_PATH` (Linux) or `DYLD_LIBRARY_PATH` (macOS) to the directory containing the shared library, or install to a standard location and run `sudo ldconfig` (Linux).
- **Header not found:** pass the include directory (`include/` under your install prefix) to your compiler (`-I`, or `target_include_directories` in CMake).
- **Configuration fails while fetching GoogleTest:** the first configuration downloads GoogleTest; check network access.
- **CPack fails:** make sure the `protoCore` target is built and that you run `cpack` from the same build directory. DEB and RPM packages need `dpkg` and `rpmbuild` to be installed before configuring.

For testing and coverage, see [TESTING.md](TESTING.md) and the [Testing User Guide](Structural%20description/guides/04_testing_user_guide.md).
