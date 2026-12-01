# Direct native vkd3d backend

This revision removes the old debug-frame renderer. It translates recognized Xbox graphics pipelines at the guest's command-recording calls and submits the native D3D12 command lists through upstream vkd3d. SDL3 creates a Vulkan surface; presentation uses a Vulkan swapchain on vkd3d's own device, without framebuffer readback, SDL rendering, or CPU rasterization.

## Install / build

Extract this archive into the existing patches checkout (there is no enclosing directory). If overlaying an older revision, explicitly remove the old files because tar extraction does not delete them:

```sh
rm -f src/gpu_backend.c src/gpu_backend.h src/ui_debug_frame.h src/ui_sw_raster.h
rm -f gpu_backend.so
make clean
pkg-config --modversion libvkd3d libvkd3d-utils vulkan sdl3
make gpu-smoke && ./build/gpu-smoke
make -j"$(nproc)" d3d12_xs.so window.so
```

The full patches tree is included. Build other modules as usual if necessary (`make -j"$(nproc)"`). On Arch the additional dependencies are `vulkan-headers` and `vulkan-icd-loader` (plus your installed RADV driver), alongside the existing `vkd3d`, `vkd3d-compiler`, and SDL3 setup. The standalone smoke test needs no loader headers. It builds the same raw-stream replacement shaders as the game path and renders a red triangle and an indexed green textured triangle. Its test-only pixel readback is guarded by `NG_TEST` and is not compiled into the game module.

Run the title normally with the previously working arguments; leave `LOADER_D3D12_SKIP_FAILED_OPS` unset unless deliberately diagnosing a failed synchronization operation. `VKD3D_DEBUG=warn` is useful when debugging native device and pipeline creation. `LOADER_DUMP_SHADERS=1` and `LOADER_DUMP_SHADER_DRAWS=1` remain supported for discovering additional replacement shaders.

## Architecture

- `src/native_gpu.c`: native device, per-guest-queue D3D12 queues/fences, native command allocators/lists, upload-buffer pool, shader-visible descriptor-page pool, persistent render-target images, content-checked native texture cache, PSO cache and Vulkan WSI. A command record owns its allocations until the native fence retires. The guest thread never rasterizes or composes an image.
- `src/native_xbox.inc`: the guest resource address registry, Xbox image/buffer descriptor decoding, replacement shader classification/binding, and actual native command recording from DrawInstanced, DrawIndexedInstanced, ClearRenderTargetView, ClearDepthStencilView and supported image CopyResource. The original guest-facing ABI and entry points remain in `d3d12_xs.c`. Native objects never use Xbox VAs as native GPU VAs.
- `shaders/replacement.hlsl`: replacement shaders operate on unmodified binary vertex streams via ByteAddressBuffer and use SV_VertexID; indexed draws use the guest index buffer and original index count/start/base. Matrix transforms, interpolation, texture sampling, SDF coverage and YUV conversion execute on the GPU. Xbox three-corner rectangle topology is converted to a four-vertex triangle strip by the vertex shader. Existing hash-based classification is retained as the extension point for new shader replacements. The shader code is SM5 DXBC compiled locally by vkd3d-compiler.
- `src/d3d12_xs.c`: guest draw calls record native D3D12 commands during recording, not on PresentX. Native list segments are split where emulated Xbox memory operations occur; submissions retain those closed native lists rather than reconstructing draw packets. A FIFO worker per guest queue submits native work, emulates unsupported host-memory operations in order, and signals guest fences only after earlier native work completes. The guest CPU can submit work to other queues while one queue is blocked on an Xbox wait.
- `src/window.c`: SDL Vulkan extension discovery and surface creation on the host main thread. The presenting queue selects the actual PresentX resource and samples it directly into a wrapped Vulkan swapchain image on the GPU. No largest-target heuristic, RGBA readback, SDL texture upload or software frame composition. On vkd3d versions exporting `vkd3d_queue_signal_on_cpu`, presentation waits for submission ordering rather than rendering completion and uses a native binary semaphore for vkQueuePresentKHR. Older versions use a conservative native fence wait.

## Implemented and still incomplete

This is a direct command backend for the recognized graphics profiles, **not complete Xbox D3D12 support**. The first translated profiles are the hash-identified vector UI, RGBA and alpha/SDF text, approximated dither UI, modulate/sRGB blits, tint, clear/calibration, and Bink YUV shaders. The exact SDF threshold, calibration, blending, dither and YUV color conversion are still approximations. The smoke test does not cover these title-specific bindings or WSI.

Render-target resources are persistent and lazily allocated; sampled CPU-backed textures are cached by content. Guest VAs and unified CPU backing remain intact. Raw vertex/index/constant bytes are copied into pooled mapped native upload resources per command segment, not expanded or interpreted on the CPU. Linear dynamic video data is uploaded at submission, while recognized tiled texture profiles are detiled to their native format at recording time (BC blocks are preserved, not decompressed). This is still a CPU-to-GPU transfer path, not zero-copy aliasing/import of all guest allocations. The resource cache is bounded; title-specific aliasing, residency, mip/array views and dirty tracking still need work. Unsupported layouts and views are rejected rather than fabricated. Native descriptor tables and root signatures are those of the replacements, not a general one-to-one translation of every original guest heap/root signature.

Unknown PSO hashes, arbitrary 3D vertex formats/materials, multiple render targets, fully translated depth/stencil and blend state, compute, indirect draws/dispatches, ray tracing and general resource barriers are not implemented. Recognized UI draws use a single color target and disabled depth testing; native depth clear is implemented for supported views. GPU-only image copies are limited to compatible native 2D resources on direct lists; buffer copies and Xbox memory waits/signals still use the host backing. Command-list resubmission without a guest Reset is explicitly rejected. Native present currently supports one direct presenting queue, one full-size color plane and FIFO WSI; source/destination rectangle, multiple planes, HDR and advanced present behavior are not translated. Conservative host synchronization around emulated memory operations and remaining uploads may still cost performance.

The archive contains no game assets or original Xbox shader code. Source-only checks in the authoring environment: the modified guest D3D12 translation unit passed a syntax-only compile against temporary loader/vkd3d ABI declarations, and the standalone smoke-test source passed a C syntax-only compile. The actual native translation unit, shader compilation, SDL/Vulkan WSI, runtime GPU results and title execution could not be built/tested there: native development headers/libraries, the shader compiler, the adjacent real loader headers and a usable Vulkan ICD were unavailable. Run the new smoke test first; do not treat the earlier frame-replay backend's passing smoke tests as validation of this revision.
