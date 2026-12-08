// simplegpu demo: a rotating colored cube, a line and a circle.
//
// Note what is absent: no vertex buffers, no index buffer objects, no vertex
// layouts, no uniform buffers, no descriptor sets. There is one block of GPU
// memory, plain structs written into it through a CPU pointer, and draw calls
// that receive GPU pointers to those structs.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "scene.h"
#include "simplegpu.h"

// ---------------------------------------------------------------- math
static float4x4 multiply(const float4x4& a, const float4x4& b)
{
    float4x4 r = {};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            for (int k = 0; k < 4; k++)
                r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}

static float4x4 scale(float x, float y, float z)
{
    return {{{x, 0, 0, 0}, {0, y, 0, 0}, {0, 0, z, 0}, {0, 0, 0, 1}}};
}

static float4x4 translate(float x, float y, float z)
{
    return {{{1, 0, 0, x}, {0, 1, 0, y}, {0, 0, 1, z}, {0, 0, 0, 1}}};
}

static float4x4 rotateX(float a)
{
    float c = cosf(a), s = sinf(a);
    return {{{1, 0, 0, 0}, {0, c, -s, 0}, {0, s, c, 0}, {0, 0, 0, 1}}};
}

static float4x4 rotateY(float a)
{
    float c = cosf(a), s = sinf(a);
    return {{{c, 0, s, 0}, {0, 1, 0, 0}, {-s, 0, c, 0}, {0, 0, 0, 1}}};
}

// Right-handed view space looking down -Z, clip space with Y down and depth 0..1.
static float4x4 perspective(float fovY, float aspect, float zNear, float zFar)
{
    float f = 1.0f / tanf(fovY * 0.5f);
    return {{{f / aspect, 0, 0, 0},
             {0, -f, 0, 0},
             {0, 0, zFar / (zNear - zFar), zNear * zFar / (zNear - zFar)},
             {0, 0, -1, 0}}};
}

// ---------------------------------------------------------------- bump allocator
// One gpuMalloc for the whole demo; everything else is pointer arithmetic.
struct GpuArena
{
    uint8_t* base = nullptr;
    size_t size = 0;
    size_t used = 0;

    template <typename T>
    T* allocate(size_t count = 1)
    {
        size_t offset = (used + 15) & ~size_t(15);
        if (offset + sizeof(T) * count > size)
            return nullptr;
        used = offset + sizeof(T) * count;
        return reinterpret_cast<T*>(base + offset);
    }
};

// ---------------------------------------------------------------- helpers
static std::vector<uint8_t> loadFile(const char* name)
{
    char path[MAX_PATH];
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string full(path);
    full = full.substr(0, full.find_last_of("\\/") + 1) + name;

    std::vector<uint8_t> bytes;
    FILE* file = nullptr;
    if (fopen_s(&file, full.c_str(), "rb") == 0 && file)
    {
        fseek(file, 0, SEEK_END);
        bytes.resize(ftell(file));
        fseek(file, 0, SEEK_SET);
        fread(bytes.data(), 1, bytes.size(), file);
        fclose(file);
    }
    return bytes;
}

static int fail(const char* what)
{
    MessageBoxA(nullptr, what, "simplegpu", MB_OK | MB_ICONERROR);
    return 1;
}

static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_DESTROY)
    {
        PostQuitMessage(0);
        return 0;
    }
    if (message == WM_KEYDOWN && wparam == VK_ESCAPE)
    {
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcA(hwnd, message, wparam, lparam);
}

// ---------------------------------------------------------------- main
int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int show)
{
    WNDCLASSA windowClass = {};
    windowClass.lpfnWndProc = windowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
    windowClass.lpszClassName = "simplegpu";
    RegisterClassA(&windowClass);

    RECT rect = {0, 0, 960, 720};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowA("simplegpu", "simplegpu", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                              rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, instance, nullptr);

    if (!gpuInit(hwnd))
        return fail(gpuLastError());

    std::string title = std::string("simplegpu - ") + gpuDeviceName();
    SetWindowTextA(hwnd, title.c_str());

    // ---- pipelines: shader binaries + topology, nothing else
    std::vector<uint8_t> vertexIR = loadFile("scene.vertex.spv");
    std::vector<uint8_t> pixelIR = loadFile("scene.pixel.spv");
    if (vertexIR.empty() || pixelIR.empty())
        return fail("Could not load scene.vertex.spv / scene.pixel.spv next to the executable.");

    ByteSpan vertexSpan = {vertexIR.data(), vertexIR.size()};
    ByteSpan pixelSpan = {pixelIR.data(), pixelIR.size()};
    GpuRasterDesc triangleDesc;
    GpuRasterDesc lineDesc;
    lineDesc.topology = TOPOLOGY_LINE_LIST;
    GpuPipeline trianglePipeline = gpuCreateGraphicsPipeline(vertexSpan, pixelSpan, triangleDesc);
    GpuPipeline linePipeline = gpuCreateGraphicsPipeline(vertexSpan, pixelSpan, lineDesc);
    if (!trianglePipeline || !linePipeline)
        return fail(gpuLastError());

    // ---- GPU memory: one block, written directly from the CPU
    GpuArena arena;
    arena.size = 64 * 1024;
    arena.base = static_cast<uint8_t*>(gpuMalloc(arena.size));
    if (!arena.base)
        return fail(gpuLastError());

    // Cube: 8 corners, each colored by its position (the classic RGB cube).
    Vertex* cubeVertices = arena.allocate<Vertex>(8);
    for (int i = 0; i < 8; i++)
    {
        float x = float(i & 1), y = float((i >> 1) & 1), z = float((i >> 2) & 1);
        cubeVertices[i].position = {x * 2 - 1, y * 2 - 1, z * 2 - 1, 1};
        cubeVertices[i].color = {x, y, z, 1};
    }
    static const uint32_t cubeIndexData[36] = {
        0, 2, 1, 1, 2, 3, // z = -1
        4, 5, 6, 5, 7, 6, // z = +1
        0, 1, 4, 1, 5, 4, // y = -1
        2, 6, 3, 3, 6, 7, // y = +1
        0, 4, 2, 2, 4, 6, // x = -1
        1, 3, 5, 3, 7, 5, // x = +1
    };
    uint32_t* cubeIndices = arena.allocate<uint32_t>(36);
    memcpy(cubeIndices, cubeIndexData, sizeof(cubeIndexData));

    // Line: two vertices with a yellow-to-magenta gradient.
    Vertex* lineVertices = arena.allocate<Vertex>(2);
    lineVertices[0] = {{0.45f, 0.75f, 0, 1}, {1, 1, 0, 1}};
    lineVertices[1] = {{1.15f, 0.35f, 0, 1}, {1, 0, 1, 1}};
    uint32_t* lineIndices = arena.allocate<uint32_t>(2);
    lineIndices[0] = 0;
    lineIndices[1] = 1;

    // Circle: a ring of vertices joined by line segments.
    const int circleSegments = 96;
    Vertex* circleVertices = arena.allocate<Vertex>(circleSegments);
    uint32_t* circleIndices = arena.allocate<uint32_t>(circleSegments * 2);
    for (int i = 0; i < circleSegments; i++)
    {
        float a = float(i) / circleSegments * 6.2831853f;
        circleVertices[i].position = {-0.85f + 0.3f * cosf(a), -0.55f + 0.3f * sinf(a), 0, 1};
        circleVertices[i].color = {0.5f + 0.5f * cosf(a), 0.5f + 0.5f * cosf(a + 2.094f), 0.5f + 0.5f * cosf(a + 4.189f), 1};
        circleIndices[i * 2 + 0] = i;
        circleIndices[i * 2 + 1] = (i + 1) % circleSegments;
    }

    // Per-draw root data. The structs hold GPU pointers to the vertex arrays.
    VertexData* cubeData = arena.allocate<VertexData>();
    VertexData* lineData = arena.allocate<VertexData>();
    VertexData* circleData = arena.allocate<VertexData>();
    PixelData* pixelData = arena.allocate<PixelData>();
    cubeData->vertices = gpuHostToDevicePointer(cubeVertices);
    lineData->vertices = gpuHostToDevicePointer(lineVertices);
    circleData->vertices = gpuHostToDevicePointer(circleVertices);
    pixelData->tint = {1, 1, 1, 1};

    ShowWindow(hwnd, show);

    LARGE_INTEGER frequency, start;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    for (bool running = true; running;)
    {
        MSG message;
        while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
                running = false;
            TranslateMessage(&message);
            DispatchMessageA(&message);
        }
        if (!running)
            break;

        GpuFrame frame;
        if (!gpuBeginFrame(&frame))
        {
            Sleep(10);
            continue;
        }

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        float time = float(double(now.QuadPart - start.QuadPart) / double(frequency.QuadPart));
        float aspect = float(frame.width) / float(frame.height);

        // Updating a transform is a plain memory write.
        float4x4 model = multiply(rotateY(time * 0.9f), rotateX(time * 0.6f));
        float4x4 view = translate(0, 0, -5);
        cubeData->transform = multiply(perspective(0.9f, aspect, 0.1f, 100.0f), multiply(view, model));
        float4x4 overlay = scale(1.0f / aspect, 1, 1); // keeps the circle round
        lineData->transform = overlay;
        circleData->transform = overlay;

        GpuCommandBuffer cb = frame.commandBuffer;
        GpuRenderPassDesc pass;
        pass.color = frame.color;
        pass.depth = frame.depth;
        pass.clearColor[0] = 0.06f;
        pass.clearColor[1] = 0.07f;
        pass.clearColor[2] = 0.10f;
        gpuBeginRenderPass(cb, pass);

        GpuDepthDesc depthOn;
        depthOn.test = true;
        depthOn.write = true;
        gpuSetPipeline(cb, trianglePipeline);
        gpuSetDepthState(cb, depthOn);
        gpuDrawIndexedInstanced(cb, gpuHostToDevicePointer(cubeData), gpuHostToDevicePointer(pixelData),
                                gpuHostToDevicePointer(cubeIndices), 36);

        gpuSetPipeline(cb, linePipeline);
        gpuSetDepthState(cb, GpuDepthDesc());
        gpuDrawIndexedInstanced(cb, gpuHostToDevicePointer(lineData), gpuHostToDevicePointer(pixelData),
                                gpuHostToDevicePointer(lineIndices), 2);
        gpuDrawIndexedInstanced(cb, gpuHostToDevicePointer(circleData), gpuHostToDevicePointer(pixelData),
                                gpuHostToDevicePointer(circleIndices), circleSegments * 2);

        gpuEndRenderPass(cb);
        gpuEndFrame();
    }

    gpuFreePipeline(linePipeline);
    gpuFreePipeline(trianglePipeline);
    gpuFree(arena.base);
    gpuShutdown();
    return 0;
}
