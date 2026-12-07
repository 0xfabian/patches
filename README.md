# PE Loader Patch Modules

Native Linux implementations of Windows and Xbox APIs for the PE loader.
Each module provides IAT replacements through the loader's public patch
interface.

## Build

Place this project alongside the `loader/` directory and run:

```bash
make -j
```

The resulting shared objects are collected in `lib/`.

Additional Makefile targets are available:

```bash
make debug        # Build with debugging information and verbose logging
make clean        # Remove all build artifacts
make format       # Format source and header files
make format-check # Check formatting without modifying files
```

Individual modules can also be built independently:

```bash
make -C core/synch -j
make -C core/synch install
```

Module dependencies are built automatically. The `install` target copies
the resulting shared object into `lib/`.

### Dependencies

- GCC and GNU Make
- SDL3
- Vulkan
- glslang
- Python 3
- zlib
- librempeg

The loader header path can be overridden using `LOADER_INCLUDE`.
The librempeg directory can be specified using `LIBREMPEG_DIR`, which
defaults to `$HOME/librempeg`.

## Usage

From the loader directory, run:

```bash
./loader program.exe --patch-dir=../patches/lib
```

## Project structure

- `core/`: Windows core API-set implementations.
- `crt/`: C runtime API-set implementations.
- `include/`: Shared types, constants, utilities and interfaces.
- `lib/`: Generated shared objects.
- `common.mk`: Shared module build rules.
- `dependencies.mk`: Dependencies between modules.

Standalone DLL implementations reside in their own top-level directories.

Each module maintains its own source files, private headers, Makefile
and intermediate build artifacts. Different versions of the same API
set are grouped into a single module.

## Patch modules

Modules implement guest-facing functions using the Microsoft x64 ABI
and expose them through the loader's `iat_patch.h` interface.
Internal helper functions use the native System V ABI.

Shared runtime state is maintained by its owning module and accessed
through shared interfaces.

## Logging

All modules use the loader's `log.h` interface. Log messages are
automatically prefixed with the corresponding module name.

Informational and debug logging are enabled through `make debug`.
Warnings, errors and stop messages remain enabled in release builds.
