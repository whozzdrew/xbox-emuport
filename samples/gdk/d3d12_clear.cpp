// Clears a texture on the GPU, copies it back and checks the pixels. Exits with 0 if they are right.
#define INITGUID
#define WIDL_EXPLICIT_AGGREGATE_RETURNS // The return convention of the real d3d12.dll.
#include "sample.hpp"

#include <d3d12.h>

namespace {

constexpr UINT kSize = 64;

D3D12_RESOURCE_DESC describe(D3D12_RESOURCE_DIMENSION dimension, UINT64 width, UINT height) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = dimension;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    return desc;
}

ID3D12Resource* create(ID3D12Device* device, D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& desc,
                       D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = type;
    ID3D12Resource* resource = nullptr;
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                          IID_ID3D12Resource, reinterpret_cast<void**>(&resource)),
          "CreateCommittedResource");
    return resource;
}

} // namespace

extern "C" void start() {
    ID3D12Device* device = nullptr;
    check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_ID3D12Device,
                            reinterpret_cast<void**>(&device)),
          "D3D12CreateDevice");

    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    ID3D12CommandQueue* queue = nullptr;
    check(device->CreateCommandQueue(&queueDesc, IID_ID3D12CommandQueue,
                                     reinterpret_cast<void**>(&queue)),
          "CreateCommandQueue");
    ID3D12CommandAllocator* allocator = nullptr;
    check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator,
                                         reinterpret_cast<void**>(&allocator)),
          "CreateCommandAllocator");
    ID3D12GraphicsCommandList* list = nullptr;
    check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                    IID_ID3D12GraphicsCommandList, reinterpret_cast<void**>(&list)),
          "CreateCommandList");
    ID3D12Fence* fence = nullptr;
    check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence,
                              reinterpret_cast<void**>(&fence)),
          "CreateFence");

    D3D12_RESOURCE_DESC textureDesc = describe(D3D12_RESOURCE_DIMENSION_TEXTURE2D, kSize, kSize);
    textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource* texture = create(device, D3D12_HEAP_TYPE_DEFAULT, textureDesc,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
    UINT64 size = 0;
    device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &layout, nullptr, nullptr, &size);
    D3D12_RESOURCE_DESC bufferDesc = describe(D3D12_RESOURCE_DIMENSION_BUFFER, size, 1);
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* readback = create(device, D3D12_HEAP_TYPE_READBACK, bufferDesc,
                                      D3D12_RESOURCE_STATE_COPY_DEST);

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 1;
    ID3D12DescriptorHeap* heap = nullptr;
    check(device->CreateDescriptorHeap(&heapDesc, IID_ID3D12DescriptorHeap,
                                       reinterpret_cast<void**>(&heap)),
          "CreateDescriptorHeap");
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(texture, nullptr, rtv);

    const FLOAT color[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->ClearRenderTargetView(rtv, color, 0, nullptr);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from = {};
    from.pResource = texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION to = {};
    to.pResource = readback;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = layout;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    check(list->Close(), "Close");

    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    check(queue->Signal(fence, 1), "Signal");
    check(fence->SetEventOnCompletion(1, nullptr), "SetEventOnCompletion"); // Blocks
    check(device->GetDeviceRemovedReason(), "the device");

    void* mapped = nullptr;
    check(readback->Map(0, nullptr, &mapped), "Map");
    const auto* pixels = static_cast<const unsigned char*>(mapped);
    UINT wrong = 0;
    for (UINT y = 0; y < kSize; ++y) {
        for (UINT x = 0; x < kSize; ++x) {
            const unsigned char* p = pixels + y * layout.Footprint.RowPitch + x * 4;
            // 0.5 and 0.25 lie between two 8-bit values, and either rounding is allowed.
            const bool right = p[0] == 255 && (p[1] == 127 || p[1] == 128) &&
                               (p[2] == 63 || p[2] == 64) && p[3] == 255;
            wrong += right ? 0 : 1;
        }
    }
    readback->Unmap(0, nullptr);
    print("first pixel (ABGR): ");
    printHex(*static_cast<const unsigned*>(mapped));
    print(wrong == 0 ? ", all pixels correct\r\n" : ", WRONG PIXELS\r\n");

    heap->Release();
    readback->Release();
    texture->Release();
    fence->Release();
    list->Release();
    allocator->Release();
    queue->Release();
    const ULONG left = device->Release();
    ExitProcess(wrong == 0 && left == 0 ? 0 : 2);
}
