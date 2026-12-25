// Opens a window with a swap chain and shows 180 frames, about three seconds, in changing colors.
// Halfway it resizes the buffers. Exits with 0 if every frame was presented.
#define INITGUID
#define WIDL_EXPLICIT_AGGREGATE_RETURNS // The return convention of the real d3d12.dll.
#include "sample.hpp"

#include <d3d12.h>
#include <dxgi1_6.h>

namespace {

constexpr UINT kBuffers = 3;
constexpr UINT kFrames = 180;
constexpr FLOAT kColors[6][4] = {{1, 0, 0, 1}, {1, 1, 0, 1}, {0, 1, 0, 1},
                                 {0, 1, 1, 1}, {0, 0, 1, 1}, {1, 0, 1, 1}};

struct Renderer {
    IDXGIFactory4* factory;
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12CommandAllocator* allocators[kBuffers];
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    ID3D12DescriptorHeap* heap;
    IDXGISwapChain3* swapChain;
    ID3D12Resource* buffers[kBuffers];
    UINT64 finished[kBuffers]; // The fence value that ends each buffer's last use.
    UINT64 fenceValue;
    HANDLE fenceEvent;
    UINT increment;
    UINT frame;
    UINT occluded;

    void create(HWND window);
    void createViews();
    void waitFor(UINT64 value);
    void resize();
    void render();
    void destroy();
};

Renderer renderer;

void Renderer::waitFor(UINT64 value) {
    if (fence->GetCompletedValue() < value) {
        check(fence->SetEventOnCompletion(value, fenceEvent), "SetEventOnCompletion");
        if (WaitForSingleObject(fenceEvent, INFINITE) != WAIT_OBJECT_0) {
            print("WaitForSingleObject failed\r\n");
            ExitProcess(1);
        }
    }
}

void Renderer::create(HWND window) {
    check(CreateDXGIFactory2(0, IID_IDXGIFactory4, reinterpret_cast<void**>(&factory)),
          "CreateDXGIFactory2");
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; device == nullptr; ++i) {
        check(factory->EnumAdapters1(i, &adapter), "finding a Direct3D 12 adapter");
        D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_ID3D12Device,
                          reinterpret_cast<void**>(&device));
        adapter->Release();
    }
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    check(device->CreateCommandQueue(&queueDesc, IID_ID3D12CommandQueue,
                                     reinterpret_cast<void**>(&queue)),
          "CreateCommandQueue");
    for (ID3D12CommandAllocator*& allocator : allocators) {
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_ID3D12CommandAllocator,
                                             reinterpret_cast<void**>(&allocator)),
              "CreateCommandAllocator");
    }
    check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0], nullptr,
                                    IID_ID3D12GraphicsCommandList, reinterpret_cast<void**>(&list)),
          "CreateCommandList");
    check(list->Close(), "Close");
    check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence,
                              reinterpret_cast<void**>(&fence)),
          "CreateFence");
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = kBuffers;
    check(device->CreateDescriptorHeap(&heapDesc, IID_ID3D12DescriptorHeap,
                                       reinterpret_cast<void**>(&heap)),
          "CreateDescriptorHeap");
    increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kBuffers;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* created = nullptr;
    check(factory->CreateSwapChainForHwnd(queue, window, &desc, nullptr, nullptr, &created),
          "CreateSwapChainForHwnd");
    check(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER), "MakeWindowAssociation");
    check(created->QueryInterface(IID_IDXGISwapChain3, reinterpret_cast<void**>(&swapChain)),
          "IDXGISwapChain3");
    created->Release();
    createViews();
}

void Renderer::createViews() {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kBuffers; ++i) {
        check(swapChain->GetBuffer(i, IID_ID3D12Resource, reinterpret_cast<void**>(&buffers[i])),
              "GetBuffer");
        device->CreateRenderTargetView(buffers[i], nullptr, rtv);
        rtv.ptr += increment;
    }
}

void Renderer::resize() {
    waitFor(fenceValue);
    for (ID3D12Resource* buffer : buffers) {
        buffer->Release();
    }
    check(swapChain->ResizeBuffers(kBuffers, 320, 180, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers");
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    check(swapChain->GetDesc1(&desc), "GetDesc1");
    if (desc.Width != 320 || desc.Height != 180 || desc.BufferCount != kBuffers) {
        print("wrong size after ResizeBuffers\r\n");
        ExitProcess(3);
    }
    createViews();
}

void Renderer::render() {
    if (frame == kFrames / 2) {
        resize();
    }
    const UINT index = swapChain->GetCurrentBackBufferIndex();
    waitFor(finished[index]);
    check(allocators[index]->Reset(), "resetting an allocator");
    check(list->Reset(allocators[index], nullptr), "resetting the list");
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = buffers[index];
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    list->ResourceBarrier(1, &barrier);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(index) * increment;
    list->ClearRenderTargetView(rtv, kColors[frame / 10 % 6], 0, nullptr);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    list->ResourceBarrier(1, &barrier);
    check(list->Close(), "Close");
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);

    const HRESULT result = swapChain->Present(1, 0);
    check(result, "Present");
    occluded += result == DXGI_STATUS_OCCLUDED ? 1 : 0;
    finished[index] = ++fenceValue;
    check(queue->Signal(fence, fenceValue), "Signal");
    ++frame;
}

void Renderer::destroy() {
    waitFor(fenceValue);
    for (ID3D12Resource* buffer : buffers) {
        buffer->Release();
    }
    swapChain->Release();
    heap->Release();
    CloseHandle(fenceEvent);
    fence->Release();
    list->Release();
    for (ID3D12CommandAllocator* allocator : allocators) {
        allocator->Release();
    }
    queue->Release();
    if (device->Release() != 0 || factory->Release() != 0) {
        print("leaked references\r\n");
        ExitProcess(4);
    }
}

// Renders whenever the window wants painting, like many samples do.
LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE:
        SetWindowLongPtrW(window, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(
                              reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams));
        return 0;
    case WM_PAINT: {
        auto* target = reinterpret_cast<Renderer*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        target->render();
        if (target->frame == kFrames) {
            ValidateRect(window, nullptr);
            PostMessageW(window, WM_CLOSE, 0, 0);
        }
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

} // namespace

extern "C" void start() {
    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = windowProcedure;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    windowClass.lpszClassName = L"DxgiWindow";
    if (RegisterClassExW(&windowClass) == 0) {
        print("RegisterClassExW failed\r\n");
        ExitProcess(1);
    }
    RECT area = {0, 0, 640, 360};
    AdjustWindowRect(&area, WS_OVERLAPPEDWINDOW, FALSE);
    const HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"MacX swap chain",
                                        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                        area.right - area.left, area.bottom - area.top, nullptr,
                                        nullptr, windowClass.hInstance, &renderer);
    if (window == nullptr) {
        print("CreateWindowExW failed\r\n");
        ExitProcess(1);
    }
    renderer.create(window);
    ShowWindow(window, SW_SHOWDEFAULT);

    MSG message = {};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    renderer.destroy();
    if (renderer.occluded != 0) {
        print("some frames were not shown: ");
        printHex(renderer.occluded);
        print("\r\n");
        ExitProcess(2);
    }
    print("presented every frame\r\n");
    ExitProcess(static_cast<UINT>(message.wParam));
}
