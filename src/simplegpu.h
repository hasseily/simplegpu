// simplegpu - a tiny "no graphics API" style GPU interface.
//
// The application sees GPU memory, pointers, shader binaries and draw calls.
// No buffer objects, no vertex layouts, no descriptor sets, no binding slots.
// Modelled on the prototype API in Sebastian Aaltonen's "No Graphics API":
// https://www.sebastianaaltonen.com/blog/no-graphics-api/#prototype-api
#pragma once

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------- handles
struct GpuPipelineImpl;
struct GpuCommandBufferImpl;
struct GpuTextureImpl;
typedef GpuPipelineImpl* GpuPipeline;
typedef GpuCommandBufferImpl* GpuCommandBuffer;
typedef GpuTextureImpl* GpuTexture;

// ---------------------------------------------------------------- enums
enum GpuMemory
{
    MEMORY_DEFAULT, // CPU-mapped, GPU-readable: write through the pointer, the GPU sees it
};

enum GpuTopology
{
    TOPOLOGY_TRIANGLE_LIST,
    TOPOLOGY_LINE_LIST,
};

enum GpuFormat
{
    FORMAT_NONE,
    FORMAT_BGRA8_UNORM, // the window backbuffer
    FORMAT_D32_FLOAT,   // the window depth buffer
    FORMAT_RGBA8_UNORM, // sampled textures
};

// Number of slots in the global texture heap that shaders index into.
const uint32_t GPU_TEXTURE_HEAP_SIZE = 64;

enum GpuCompareOp
{
    OP_ALWAYS,
    OP_LESS,
    OP_LESS_EQUAL,
};

enum GpuLoadOp
{
    LOAD_CLEAR,
    LOAD_KEEP,
};

// ---------------------------------------------------------------- descriptors
struct ByteSpan
{
    const uint8_t* data = nullptr;
    size_t size = 0;
};

struct GpuRasterDesc
{
    GpuTopology topology = TOPOLOGY_TRIANGLE_LIST;
    GpuFormat colorFormat = FORMAT_BGRA8_UNORM;
    GpuFormat depthFormat = FORMAT_D32_FLOAT;
};

struct GpuTextureDesc
{
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t mipCount = 1; // each level is half the size of the one before
    GpuFormat format = FORMAT_RGBA8_UNORM;
};

struct GpuDepthDesc
{
    bool test = false;
    bool write = false;
    GpuCompareOp compare = OP_LESS;
};

struct GpuRenderPassDesc
{
    GpuTexture color = nullptr;
    GpuTexture depth = nullptr;
    GpuLoadOp colorLoad = LOAD_CLEAR;
    GpuLoadOp depthLoad = LOAD_CLEAR;
    float clearColor[4] = {0, 0, 0, 1};
    float clearDepth = 1.0f;
};

struct GpuFrame
{
    GpuCommandBuffer commandBuffer = nullptr;
    GpuTexture color = nullptr; // window backbuffer
    GpuTexture depth = nullptr; // window depth buffer
    uint32_t width = 0;
    uint32_t height = 0;
};

// ---------------------------------------------------------------- device
// `hwnd` is a Win32 HWND. Returns false on failure; see gpuLastError().
bool gpuInit(void* hwnd);
void gpuShutdown();
const char* gpuLastError();
const char* gpuDeviceName();

// ---------------------------------------------------------------- memory
// Returns a CPU pointer to GPU-visible memory. Sub-allocate it however you like.
void* gpuMalloc(size_t bytes, GpuMemory memory = MEMORY_DEFAULT);
void gpuFree(void* ptr);

// Translates a CPU pointer inside a gpuMalloc block into the address the GPU
// uses for the same byte. Store the result in data the shaders read. The
// returned pointer must never be dereferenced on the CPU.
void* gpuHostToDevicePointer(const void* ptr);

template <typename T>
T* gpuHostToDevicePointer(T* ptr)
{
    return static_cast<T*>(gpuHostToDevicePointer(static_cast<const void*>(ptr)));
}

// ---------------------------------------------------------------- pipelines
// A pipeline is two shader binaries plus the little state the rasterizer
// needs up front. No vertex layout and no binding layout.
GpuPipeline gpuCreateGraphicsPipeline(ByteSpan vertexIR, ByteSpan pixelIR, const GpuRasterDesc& desc);
void gpuFreePipeline(GpuPipeline pipeline);

// ---------------------------------------------------------------- textures
// Textures are not bound to draws. There is one global heap of texture slots;
// a shader picks a slot with a plain 32-bit index that it reads from its data
// like any other number.
GpuTexture gpuCreateTexture(const GpuTextureDesc& desc);
void gpuFreeTexture(GpuTexture texture);
void gpuSetTextureHeapEntry(uint32_t index, GpuTexture texture); // not while a frame is being recorded

// ---------------------------------------------------------------- frame
// Returns false when there is nothing to draw to (minimised window, resize).
bool gpuBeginFrame(GpuFrame* frame);
void gpuEndFrame(); // submit + present

// ---------------------------------------------------------------- commands
// Fills a texture from tightly packed pixels in GPU memory. `pixels` is a GPU
// pointer to mip level 0, immediately followed by level 1, level 2 and so on
// for every level of the texture. Call outside a render pass.
void gpuCopyToTexture(GpuCommandBuffer cb, GpuTexture texture, const void* pixels);

void gpuBeginRenderPass(GpuCommandBuffer cb, const GpuRenderPassDesc& desc);
void gpuEndRenderPass(GpuCommandBuffer cb);
void gpuSetPipeline(GpuCommandBuffer cb, GpuPipeline pipeline);
void gpuSetDepthState(GpuCommandBuffer cb, const GpuDepthDesc& desc);

// Every argument that names data is a GPU pointer (from gpuHostToDevicePointer):
//   vertexData - handed to the vertex shader as its root pointer
//   pixelData  - handed to the pixel shader as its root pointer
//   indices    - uint32 index array
void gpuDrawIndexedInstanced(GpuCommandBuffer cb, const void* vertexData, const void* pixelData,
                             const uint32_t* indices, uint32_t indexCount, uint32_t instanceCount = 1);
