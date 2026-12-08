# simplegpu

A very small Windows demo of the "no graphics API" way of driving a GPU: the
application allocates GPU memory, writes plain structs into it, and hands the
shaders 64-bit pointers to those structs. It opens a window and draws two
rotating cubes (one colored per vertex, one with a numbered UV test texture),
a line and a circle.

![The demo window: a colored cube, a textured cube, a circle and a line](docs/screenshot.png)

The design follows the prototype API in Sebastian Aaltonen's
[No Graphics API](https://www.sebastianaaltonen.com/blog/no-graphics-api/#prototype-api).

## What the application code looks like

```cpp
uint8_t* memory = (uint8_t*)gpuMalloc(64 * 1024);        // GPU memory, CPU-writable
Vertex* vertices = ...;                                  // carve it up yourself
VertexData* data = ...;
data->vertices = gpuHostToDevicePointer(vertices);       // a GPU pointer, stored as data
data->transform = projection * view * model;             // per-frame update = memory write

gpuSetPipeline(cb, pipeline);                            // two shader binaries + topology
gpuDrawIndexedInstanced(cb, gpuHostToDevicePointer(data), pixelData, indices, 36);
```

and the vertex shader follows the pointer:

```slang
VertexData* data = root.vertexData;
Vertex vertex = data.vertices[vertexId];
output.position = mul(data.transform, vertex.position);
```

There are no vertex buffers, vertex layouts, uniform buffers, descriptor sets,
binding slots, render pass objects or framebuffers anywhere in the
application.

Textures are not bound either. There is one global texture heap; a draw's
data carries a 32-bit slot index and the pixel shader uses it:

```cpp
gpuSetTextureHeapEntry(0, texture);          // once, at startup
pixelData->textureIndex = 0;                 // which texture = a number in memory
```

```slang
color *= textureHeap[data.textureIndex].Sample(input.uv);
```

The test texture is generated in code directly into `gpuMalloc` memory and
copied into the texture with `gpuCopyToTexture`, which takes a GPU pointer as
its source. `src/scene.h` is included by both the C++ code and the shader, so
the data layout is declared once.

## How "direct" is it?

Not all the way, and it cannot be on Windows. A user-mode program is not
allowed to touch GPU registers or submit raw command streams: the vendor's
kernel driver owns the hardware, and its only documented entry points are the
Direct3D and Vulkan drivers. Going underneath them means undocumented,
per-vendor, per-driver-version kernel interfaces.

So simplegpu takes the thinnest documented door and hides it:

- `src/simplegpu.h` is the whole interface the application sees
  (`gpuMalloc`, `gpuHostToDevicePointer`, `gpuCreateGraphicsPipeline`,
  `gpuBeginRenderPass`, `gpuDrawIndexedInstanced`, ...).
- `src/simplegpu_vulkan.cpp` implements it by loading `vulkan-1.dll` (part of
  every GPU driver install) directly. No SDK, no loader library, no helper
  framework.
- What the article wants removed is not used: memory is persistently mapped
  and addressed by pointer (buffer device address), the root data is two
  pointers in 16 bytes of push constants, vertices are fetched by the shader,
  render passes are dynamic, and depth state is set per draw.
- The texture heap is a single descriptor array created once and never
  rebound. The article has the application write texture descriptors into
  heap memory itself; here `gpuSetTextureHeapEntry` does that write, because
  core Vulkan 1.3 does not expose descriptors as plain memory.

What is still Vulkan's and not the application's: the swapchain, image layout
transitions, texture storage (the backend allocates it), and buffer handles
for index fetch and texture upload (the backend maps the GPU pointer back to
its `gpuMalloc` block).

## Files

| File | What it is |
| --- | --- |
| `src/simplegpu.h` | The API |
| `src/simplegpu_vulkan.cpp` | The backend, the only file that talks to the driver |
| `src/main.cpp` | The demo: window, geometry, test texture, frame loop |
| `src/scene.h` | Structs shared by C++ and the shader |
| `src/scene.slang` | Vertex and pixel shader |

## Building

Requirements: Windows 10/11 x64, Visual Studio 2022 or newer with the C++
workload (it includes CMake), and a GPU whose driver supports Vulkan 1.3 with
buffer device address (NVIDIA GTX 900 series or newer, AMD RX 400 or newer,
Intel Xe or newer).

From a "Developer PowerShell for VS" prompt:

```
cmake -B build
cmake --build build --config Release
build\Release\simplegpu.exe
```

or open the folder in Visual Studio and run the `simplegpu` target.

The configure step downloads two things into `build/_deps`: the Vulkan headers
(declarations only) and a release build of the
[Slang](https://github.com/shader-slang/slang) shader compiler, which the build
runs to turn `scene.slang` into SPIR-V. If `slangc` is already on your `PATH`
that one is used instead.

## Giving it to someone

`build\Release\simplegpu.exe` is the only file needed. The compiled shaders
are embedded in it and the C++ runtime is linked statically, so the other
machine needs nothing installed beyond 64-bit Windows and a GPU driver with
Vulkan 1.3.

Escape closes the window.

## Limits

This is a demo, not a library. One frame in flight, one render pass per
frame to the window, one memory type, one sampler (linear, repeat), no
mipmaps (the textured cube shimmers on steep faces), no compute, no error
recovery beyond a message box.
