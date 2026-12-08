// The only shader in the demo. There are no vertex attributes, no uniform
// buffers and no bindings: each stage gets one 64-bit pointer and follows it.
#include "scene.h"

struct Root
{
    VertexData* vertexData;
    PixelData* pixelData;
};

[[vk::push_constant]] ConstantBuffer<Root> root;

struct VertexOutput
{
    float4 position : SV_Position;
    float4 color : COLOR0;
};

[shader("vertex")]
VertexOutput vertexMain(uint vertexId : SV_VertexID)
{
    VertexData* data = root.vertexData;
    Vertex vertex = data.vertices[vertexId];

    VertexOutput output;
    output.position = mul(data.transform, vertex.position);
    output.color = vertex.color;
    return output;
}

[shader("fragment")]
float4 pixelMain(VertexOutput input) : SV_Target0
{
    return input.color * root.pixelData.tint;
}
