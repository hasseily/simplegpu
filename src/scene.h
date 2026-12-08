// Data layout shared by the C++ application and the Slang shaders.
// Both sides include this file, so there is one declaration of what a draw
// call's data looks like. Everything is 16-byte aligned so C layout and
// shader layout agree without any rules to remember.
#pragma once

#ifdef __cplusplus
#include <stdint.h>
struct float4
{
    float x, y, z, w;
};
struct float4x4
{
    float m[4][4]; // row-major, column vectors: clip = m * position
};
#endif

#define NO_TEXTURE 0xFFFFFFFFu

struct Vertex
{
    float4 position;
    float4 color;
    float4 uv; // only x and y are used
};

// Root data of the vertex shader.
struct VertexData
{
    float4x4 transform;
    Vertex* vertices; // GPU pointer: the shader indexes it with the vertex id
    uint64_t padding;
};

// Root data of the pixel shader.
struct PixelData
{
    float4 tint;
    uint32_t textureIndex; // slot in the global texture heap, or NO_TEXTURE
    uint32_t padding[3];
};
