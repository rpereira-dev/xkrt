# Building & Configuration {#building}

> **Note**: This documentation was generated with the assistance of AI (Claude Opus 4.6 via OpenCode) and verified by the authors.

---

## Requirements

- **C/C++ compiler** with C++20 support. The only tested compiler is **LLVM/Clang >= 20.x**.
- **CMake** >= 3.17
- **hwloc** -- hardware locality library ([github.com/open-mpi/hwloc](https://github.com/open-mpi/hwloc))

## Optional Dependencies

### GPU Drivers

Device drivers are plugins, built separately against an installed XKRT (see [Drivers](#building-drivers)):

| Driver | Project | Library |
|--------|---------|---------|
| `cuda` | `drivers/cuda` | NVIDIA CUDA Driver API |
| `hip` | `drivers/hip` | AMD ROCm HIP |
| `ze` | `drivers/ze` | Intel oneAPI Level Zero |
| `sycl` | `drivers/sycl` | SYCL (e.g., Intel DPC++) |
| `cl` | `drivers/cl` | OpenCL |

### BLAS Libraries

| Library | Description |
|---------|-------------|
| CUBLAS | NVIDIA cuBLAS (auto-detected with CUDA) |
| HIPBLAS | AMD hipBLAS (auto-detected with HIP) |
| ONEAPI::MKL | Intel oneMKL (with SYCL) |

### Management / Monitoring

| Library | Description |
|---------|-------------|
| NVML | NVIDIA Management Library (GPU power/temperature) |
| RSMI | AMD ROCm SMI (GPU power/temperature) |
| Level Zero Sysman | Intel Level Zero system management |

### Other

| Library | Description |
|---------|-------------|
| AML | Argonne Memory Library ([github.com/anlsys/aml](https://github.com/anlsys/aml)) |
| Cairo | For debug visualization of memory trees |
| Protheus | JIT compilation support |
| Julia | Julia language bindings |

---

## Build Examples

### Host-Only (Development / No GPU)

```bash
mkdir build && cd build
CC=clang CXX=clang++ cmake \
    -DUSE_STATS=on \
    -DCMAKE_BUILD_TYPE=Debug \
    ..
make -j$(nproc)
```

### Optimized Release

```bash
mkdir build && cd build
CC=clang CXX=clang++ cmake \
    -DUSE_SHUT_UP=on \
    -DENABLE_HEAVY_DEBUG=off \
    -DCMAKE_BUILD_TYPE=Release \
    ..
make -j$(nproc)
```

### Drivers {#building-drivers}

Once XKRT is installed, build and install the drivers you need, each a CMake project of `drivers/<name>/`:

```bash
CC=clang CXX=clang++ cmake -S drivers/cuda -B build-cuda -DXKRT_DIR=<prefix>/lib/cmake/XKRT
cmake --build build-cuda --target install
```

A driver installs by default in XKRT's prefix, as `lib/xkrt/drivers/libxkrt_driver_<name>.so`: XKRT loads the drivers of that directory at initialization, and of the directories in `XKRT_DRIVERS_PATH`. Driver options, such as `USE_NVML` for `cuda`, are in their `CMakeLists.txt`.

---

## CMake Options Reference

| Option | Default | Description |
|--------|---------|-------------|
| `USE_STATS` | `off` | Enable runtime statistics collection |
| `USE_SHUT_UP` | `off` | Suppress informational log messages |
| `USE_JULIA` | `off` | Enable Julia bindings |
| `USE_CAIRO` | `off` | Enable Cairo debug visualization |
| `USE_PROTHEUS` | `off` | Enable JIT compilation via Protheus |
| `ENABLE_HEAVY_DEBUG` | `on` (Debug) | Enable expensive debug assertions |
| `STRICT` | `off` | Treat warnings as errors |
| `BUILD_C_API` | `on` | Build the C API wrapper (`libxkrt_c.so`) |
| `CMAKE_BUILD_TYPE` | -- | `Debug`, `Release`, `RelWithDebInfo` |

---

## Build Outputs

| Library | Description |
|---------|-------------|
| `libxkrt.so` | Core runtime library, with the host driver |
| `xkrt/drivers/libxkrt_driver_<name>.so` | Device drivers, built by their own projects |

---

## Installation

```bash
cmake --install build --prefix /your/install/path
```

This installs:
- Headers to `<prefix>/include/xkrt/`
- Libraries to `<prefix>/lib/`
- CMake config files to `<prefix>/lib/cmake/XKRT/`

### Using XKRT from CMake

After installation, use `find_package`:

```cmake
find_package(XKRT REQUIRED)
target_link_libraries(my_app PRIVATE XKRT::xkrt)
```

---

## Running Tests

Tests rely on `assert()`, so build in **Debug** (assertions are additionally
force-enabled on the test targets, but Debug is recommended):

```bash
cd build
cmake -DCMAKE_BUILD_TYPE=Debug ..
make -j$(nproc)
ctest --output-on-failure
```

Tests that require a GPU are skipped gracefully (reported as *Skipped*, with a
warning) when no GPU device is available, so the suite stays green on host-only
machines.

### Test layout & labels

Tests live in `tests/<area>/` and are registered with CTest **labels** for
selective runs:

| Label | Meaning |
|-------|---------|
| `lifecycle`, `task`, `memory`, `team`, `file`, `capi`, `data-structure` | feature area |
| `format`, `dependency`, `moldable`, `detachable`, `graph`, `allocator`, `register`, `copy` | sub-feature |
| `host` | runs anywhere |
| `gpu`  | requires a GPU (skipped otherwise) |

```bash
ctest --output-on-failure          # everything (GPU tests auto-skip if no GPU)
ctest -L host --output-on-failure  # only host-runnable tests
ctest -LE gpu                      # everything except GPU tests
ctest -L team                      # only the team tests
ctest -L gpu                       # only the GPU tests (on a GPU machine)
```

The test suite covers:
- Runtime init/deinit/synchronization
- Task formats (one-shot `create` and incremental `put`/`set`/`get`)
- Task dependencies: low-level (handle, interval, matrix) and high-level
  capture API (RAW/WAR/WAW, fan-in/out), access concurrency
  (commutative/concurrent)
- Moldable tasks (including real recursive splitting) and detachable tasks
- Task dependency graph recording/replay (host and GPU)
- Memory: device/host/unified allocators, registration (sync/async/parallel),
  touch, and host<->device async copies
- Thread teams (barrier, parallel-for + bounds, critical sections, device teams)
- File I/O (parallel async read and write)
- The `lp-tree` data structure
- C API

---

## Environment Variables

Set `XKRT_HELP=1` when running any XKRT application to display all available environment variables and their current values:

```bash
XKRT_HELP=1 ./my_app
```
