# Native vkd3d backend — first integration

This replaces the SDL/CPU geometry renderer with real native D3D12 rendering through upstream libvkd3d and libvkd3d-utils. It is an incremental translation backend, not a complete implementation of Xbox D3D12.

## Build and isolate the GPU backend first

From the patches directory, with Arch's `vkd3d` package (including `vkd3d-compiler`) and your normal compiler/Python installed:

```sh
pkg-config --modversion libvkd3d libvkd3d-utils
make gpu-smoke && ./build/gpu-smoke
```

This test does not need the loader, SDL, game, or its assets. It creates a native D3D12 device, uploads vertices, renders a solid red triangle, reads its center pixel, then renders a green sampled texture using indexed geometry and the replacement vertex transform. Both checks should print PASS. The HLSL is built as SM5 DXBC with the vkd3d compiler, so no DXC or Xbox shader blobs are needed.

Then use your existing loader checkout (the patches Makefile still expects `../loader/include`) and rebuild the changed modules:

```sh
make -j"$(nproc)" d3d12_xs.so window.so
```

If you prefer, `make -j"$(nproc)"` rebuilds all patch modules with your existing dependencies. Start the loader normally. Keep `LOADER_D3D12_SKIP_FAILED_OPS` unset for the first run, to test the queue fix without faking a signal. Native backend logs go directly to stderr even when the loader's log macros are disabled. `VKD3D_DEBUG=warn` can enable native library diagnostic output.

## What changed

- `src/gpu_backend.c` owns a real D3D12 device, graphics command queue, allocator, command list, fence, root signature, PSOs, RTV and shader-visible SRV heaps. It allocates native render targets and upload/readback buffers, uploads texture data, records barriers and texture copies, binds GPU resources and issues real DrawInstanced/DrawIndexedInstanced calls. Indexed UI packets preserve original index topology, with per-draw compaction and remapping. The recognized indexed UI position transforms are executed in the vertex shader.
- `shaders/replacement.hlsl` is our SM5 vertex/pixel shader. It handles recognized solid/vector UI, sampled RGBA, SDF alpha-atlas text with derivative-based antialiasing and outline, sRGB/modulation, calibration and captured Bink YUV conversion. It uses the decoded inputs and original observed blend modes; the original Xbox machine code is not executed. The exact font threshold and outline are tunable approximations.
- `src/window.c` no longer rasterizes or composes geometry. SDL handles input, window management and display of the GPU's RGBA output. The frame is copied from a native D3D12 target into a readback buffer and uploaded as an SDL display texture. This is intentionally a first presentation path, not a zero-copy Vulkan swapchain.
- `src/d3d12_xs.c` now starts an independent FIFO worker for each guest command queue. ExecuteCommandListsX snapshots deferred writes, draw packets and YUV records, then returns; waits block only that queue's worker. Queue fence signals and PresentX publication are also ordered jobs. The old 5-second host memory wait timeout and failure policy remain. This is intended to address the observed compute consumer submitted before its direct producer; it is not proven on the real title yet. SDL present notifications are nonblocking/coalesced, so the queue workers don't block on the presentation thread.
- The previous `ui_sw_raster.h` CPU rasterizer is removed. `ui_debug_frame.h` remains as the decoded draw-packet format, not a software rendering implementation.

## Boundaries of this revision

- Native graphics replay consumes the already recognized UI draw packets. Guest device/resource/descriptor objects are still the existing Xbox-compatible wrappers and unified host-memory model. Native resources are created for translated draws rather than mapping every guest resource to a native resource. Texture decoding and descriptor interpretation still take place on the CPU. Raw arbitrary guest PSOs, depth passes, 3D geometry, compute, indirect dispatch and ray tracing are not translated yet.
- The native renderer is currently a single host graphics queue. The guest Direct/Compute/Copy queue workers independently execute the emulated memory operations and signal guest fence values. These are not yet one-to-one native GPU queues. Guest page-mapping updates remain immediate, and the lifetime of source guest allocations still relies on the title respecting its fences. The actual GPU replay runs at presentation, after snapshots are collected. This does not claim cycle-accurate or general GPU synchronization.
- Native render targets are recreated for each captured frame and downscaled to the window viewport; texture uploads and final GPU readback happen each frame. Missing or unsupported resource bindings are skipped and counted. Persistent native resource caching, cross-frame targets, zero-copy presentation and the general Xbox-to-D3D12 command translator are next steps.
- This environment lacks `libvkd3d`, its development headers/compiler, SDL3 development headers, the adjacent loader include directory and a GPU ICD. The modified guest D3D12 C file passed a syntax-only check using temporary ABI declaration stubs, and the standalone smoke test C source passed syntax checking. The real native library build, HLSL compilation, GPU test, queue behavior, and game execution have **not** been verified here. Run the smoke test before the title, and retain your current working checkout.
