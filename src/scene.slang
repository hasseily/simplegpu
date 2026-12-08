// The only shader in the demo. There are no vertex attributes, no uniform
// buffers and no per-draw bindings: each stage gets one 64-bit pointer and
// follows it. Textures live in one global heap and are picked by index.
#include "scene.h"

struct Root
{
    VertexData* vertexData;
    PixelData* pixelData;
};

[[vk::push_constant]] ConstantBuffer<Root> root;
[[vk::binding(0, 0)]] Sampler2D textureHeap[64];

struct VertexOutput
{
    float4 position : SV_Position;
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
};

[shader("vertex")]
VertexOutput vertexMain(uint vertexId : SV_VertexID)
{
    VertexData* data = root.vertexData;
    Vertex vertex = data.vertices[vertexId];

    VertexOutput output;
    output.position = mul(data.transform, vertex.position);
    output.color = vertex.color;
    output.uv = vertex.uv.xy;
    return output;
}

[shader("fragment")]
float4 pixelMain(VertexOutput input) : SV_Target0
{
    PixelData* data = root.pixelData;
    float4 color = input.color * data.tint;
    if (data.textureIndex != NO_TEXTURE)
        color *= textureHeap[data.textureIndex].Sample(input.uv);
    return color;
}
