// GPU sharing and presentation derived from the existing brodrigz/OGSR bridge.
// This stage does not introduce any additional Streamline or FSR runtime.
#include "D3D12PresentBridge.h"
#include <d3d12sdklayers.h>
#include <limits>
#include <cstdio>
namespace {
struct SharedHandle { HANDLE value{}; ~SharedHandle() { if (value) CloseHandle(value); } };
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}
}
HRESULT D3D12PresentBridge::Check(HRESULT result, const char* stage)
{
    if (FAILED(result) && m_logger) {
        char msg[256]{};
        snprintf(msg, sizeof(msg), "[DX12 bridge] %s failed (0x%08lX)", stage, static_cast<unsigned long>(result));
        m_logger(msg);
    }
    return result;
}
#define BRIDGE_CHECK(expression) do { const HRESULT r = Check((expression), #expression); if (FAILED(r)) return r; } while (false)
HRESULT D3D12PresentBridge::Initialize(IDXGIFactory2* factory, IDXGIAdapter* adapter, ID3D11Device* device11,
    ID3D11DeviceContext* context11, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, bool debug,
    Logger logger)
{
    if (m_device12 || m_runtime) return E_UNEXPECTED;
    m_logger = logger;
    if (!factory || !adapter || !device11 || !context11 || !window || desc.BufferCount < 2 || !desc.Width || !desc.Height || desc.SampleDesc.Count != 1 || desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD)
        return Check(E_INVALIDARG, "Initialize arguments");
    if (context11->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return Check(E_INVALIDARG, "Immediate D3D11 context required");
    // Verify identity, rather than silently attempting cross-adapter sharing.
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> renderAdapter;
    BRIDGE_CHECK(device11->QueryInterface(IID_PPV_ARGS(&dxgiDevice)));
    BRIDGE_CHECK(dxgiDevice->GetAdapter(&renderAdapter));
    DXGI_ADAPTER_DESC renderDesc{}, bridgeDesc{};
    BRIDGE_CHECK(renderAdapter->GetDesc(&renderDesc));
    BRIDGE_CHECK(adapter->GetDesc(&bridgeDesc));
    if (renderDesc.AdapterLuid.LowPart != bridgeDesc.AdapterLuid.LowPart || renderDesc.AdapterLuid.HighPart != bridgeDesc.AdapterLuid.HighPart)
        return Check(E_INVALIDARG, "D3D11/D3D12 adapter LUID mismatch");

    BRIDGE_CHECK(device11->QueryInterface(IID_PPV_ARGS(&m_device11)));
    BRIDGE_CHECK(context11->QueryInterface(IID_PPV_ARGS(&m_context11)));
    // No D3D12 import dependency for users staying on the legacy presentation path.
    m_runtime = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m_runtime) return Check(HRESULT_FROM_WIN32(GetLastError()), "Load system d3d12.dll");
    const auto createDevice = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(m_runtime, "D3D12CreateDevice"));
    if (!createDevice) return Check(E_NOINTERFACE, "D3D12CreateDevice export");
    if (debug)
    {
        const auto getDebug = reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(GetProcAddress(m_runtime, "D3D12GetDebugInterface"));
        if (!getDebug) return Check(E_NOINTERFACE, "D3D12GetDebugInterface export");
        ComPtr<ID3D12Debug> layer;
        BRIDGE_CHECK(getDebug(IID_PPV_ARGS(&layer)));
        layer->EnableDebugLayer();
    }
    BRIDGE_CHECK(createDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device12)));
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    BRIDGE_CHECK(m_device12->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)));
    m_queue->SetName(L"X-Ray D3D11-D3D12 presentation bridge");
    BRIDGE_CHECK(CreateSharedFence(m_ready12, m_ready11));
    BRIDGE_CHECK(CreateSharedFence(m_finished12, m_finished11));
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent) return Check(HRESULT_FROM_WIN32(GetLastError()), "Create fence event");

    m_desc = desc;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
    fullscreen.Windowed = TRUE;
    ComPtr<IDXGISwapChain1> swapChain;
    BRIDGE_CHECK(factory->CreateSwapChainForHwnd(m_queue.Get(), window, &m_desc, &fullscreen, nullptr, &swapChain));
    BRIDGE_CHECK(swapChain.As(&m_swapChain));
    BRIDGE_CHECK(CreateSurfaces());
    return S_OK;
}
HRESULT D3D12PresentBridge::CreateSharedFence(ComPtr<ID3D12Fence>& fence12, ComPtr<ID3D11Fence>& fence11)
{
    BRIDGE_CHECK(m_device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12)));
    SharedHandle handle;
    BRIDGE_CHECK(m_device12->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr, &handle.value));
    BRIDGE_CHECK(m_device11->OpenSharedFence(handle.value, IID_PPV_ARGS(&fence11)));
    return S_OK;
}
HRESULT D3D12PresentBridge::CreateSharedTexture(UINT width, UINT height, DXGI_FORMAT format, ComPtr<ID3D12Resource>& texture12, ComPtr<ID3D11Texture2D>& texture11)
{
    texture11.Reset();
    texture12.Reset();
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC resource{};
    resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resource.Width = width;
    resource.Height = height;
    resource.DepthOrArraySize = resource.MipLevels = 1;
    resource.SampleDesc.Count = 1;
    resource.Format = format;
    // Keep the render-target capability even for copy/UAV-only textures: native
    // DX11 OpenSharedResource1 rejects these DX12 textures without it on the
    // supported interop path (E_INVALIDARG on RTX 4070).
    resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    BRIDGE_CHECK(m_device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &resource,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture12)));
    SharedHandle handle;
    BRIDGE_CHECK(m_device12->CreateSharedHandle(texture12.Get(), nullptr, GENERIC_ALL, nullptr, &handle.value));
    BRIDGE_CHECK(m_device11->OpenSharedResource1(handle.value, IID_PPV_ARGS(&texture11)));
    texture11->SetEvictionPriority(DXGI_RESOURCE_PRIORITY_HIGH);
    return S_OK;
}
HRESULT D3D12PresentBridge::CreateSurfaces()
{
    m_slots.resize(m_desc.BufferCount);
    for (UINT i = 0; i < m_desc.BufferCount; ++i)
    {
        auto& slot = m_slots[i];
        BRIDGE_CHECK(CreateSharedTexture(m_desc.Width, m_desc.Height, m_desc.Format, slot.shared12, slot.shared11));
        BRIDGE_CHECK(m_device11->CreateRenderTargetView(slot.shared11.Get(), nullptr, &slot.view11));
        BRIDGE_CHECK(m_device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator)));
        BRIDGE_CHECK(m_device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.commands)));
        BRIDGE_CHECK(slot.commands->Close());
    }
    return S_OK;
}
HRESULT D3D12PresentBridge::SubmitFrame()
{
    if (!m_acquired || m_submitted) return Check(E_UNEXPECTED, "Acquire/render/submit/present order");
    const UINT index = m_swapChain->GetCurrentBackBufferIndex();
    if (index >= m_slots.size()) return Check(E_UNEXPECTED, "Invalid D3D12 backbuffer index");
    auto& slot = m_slots[m_currentSlot];
    BRIDGE_CHECK(WaitFor(m_finished12.Get(), slot.finished));
    slot.backBuffer.Reset();
    BRIDGE_CHECK(m_swapChain->GetBuffer(index, IID_PPV_ARGS(&slot.backBuffer)));
    BRIDGE_CHECK(slot.allocator->Reset());
    BRIDGE_CHECK(slot.commands->Reset(slot.allocator.Get(), nullptr));
    const UINT64 serial = ++m_serial;
    BRIDGE_CHECK(m_context11->Signal(m_ready11.Get(), serial));
    m_context11->Flush();
    BRIDGE_CHECK(m_queue->Wait(m_ready12.Get(), serial));
    D3D12_RESOURCE_BARRIER barriers[]{
        Transition(slot.shared12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(slot.backBuffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
    slot.commands->ResourceBarrier(2, barriers);
    slot.commands->CopyResource(slot.backBuffer.Get(), slot.shared12.Get());
    barriers[0] = Transition(slot.shared12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    barriers[1] = Transition(slot.backBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    slot.commands->ResourceBarrier(2, barriers);
    BRIDGE_CHECK(slot.commands->Close());
    ID3D12CommandList* lists[]{slot.commands.Get()};
    m_queue->ExecuteCommandLists(1, lists);
    BRIDGE_CHECK(m_queue->Signal(m_finished12.Get(), serial));
    slot.finished = serial;
    m_submitted = true;
    return S_OK;
}
HRESULT D3D12PresentBridge::WaitIdle()
{
    if (!m_queue || !m_finished12 || !m_fenceEvent) return S_OK;
    const UINT64 serial = ++m_serial;
    // Include pending native DX11 work (e.g. captures before a resize), not only
    // frames which have already reached SubmitFrame.
    if (m_context11 && m_ready11 && m_ready12)
    {
        BRIDGE_CHECK(m_context11->Signal(m_ready11.Get(), serial));
        m_context11->Flush();
        BRIDGE_CHECK(m_queue->Wait(m_ready12.Get(), serial));
    }
    BRIDGE_CHECK(m_queue->Signal(m_finished12.Get(), serial));
    return WaitFor(m_finished12.Get(), serial);
}
HRESULT D3D12PresentBridge::WaitFor(ID3D12Fence* fence, UINT64 value)
{
    if (!value) return S_OK;
    const auto completed = fence->GetCompletedValue();
    if (completed == (std::numeric_limits<UINT64>::max)()) return Check(DXGI_ERROR_DEVICE_REMOVED, "Fence device removed");
    if (completed >= value) return S_OK;
    ResetEvent(m_fenceEvent);
    BRIDGE_CHECK(fence->SetEventOnCompletion(value, m_fenceEvent));
    const DWORD wait = WaitForSingleObject(m_fenceEvent, 5000);
    if (wait != WAIT_OBJECT_0)
        return Check(wait == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : HRESULT_FROM_WIN32(GetLastError()), "Fence wait");
    const auto after = fence->GetCompletedValue();
    if (after == (std::numeric_limits<UINT64>::max)())
        return Check(DXGI_ERROR_DEVICE_REMOVED, "Fence device removed after wait");
    return after >= value ? S_OK : Check(HRESULT_FROM_WIN32(WAIT_TIMEOUT), "Fence signaled before requested value");
}

HRESULT D3D12PresentBridge::AcquireFrame()
{
    if (m_acquired) return m_submitted ? Check(E_UNEXPECTED, "Present required before next acquire") : S_OK;
    if (m_slots.empty()) return Check(E_UNEXPECTED, "Bridge not initialized");
    m_currentSlot = m_nextSlot;
    const auto value = m_slots[m_currentSlot].finished;
    const auto complete = m_finished12->GetCompletedValue();
    if (complete == (std::numeric_limits<UINT64>::max)()) return Check(DXGI_ERROR_DEVICE_REMOVED, "Acquire device removed");
    if (complete < value) BRIDGE_CHECK(m_context11->Wait(m_finished11.Get(), value));
    m_acquired = true;
    return S_OK;
}

HRESULT D3D12PresentBridge::Present(UINT interval, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST) return m_swapChain->Present(interval, flags);
    BRIDGE_CHECK(SubmitFrame());
    const HRESULT result = m_swapChain->Present(interval, flags);
    // Release slot ownership even if a display transition fails; reset drains the GPU.
    m_acquired = m_submitted = false;
    m_nextSlot = (m_currentSlot + 1) % UINT(m_slots.size());
    return Check(result, "Present");
}

HRESULT D3D12PresentBridge::Resize(UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    if (!width || !height) return Check(E_INVALIDARG, "Zero-sized bridge resize");
    BRIDGE_CHECK(WaitIdle());
    m_slots.clear();
    m_acquired = m_submitted = false;
    m_currentSlot = m_nextSlot = 0;
    BRIDGE_CHECK(m_swapChain->ResizeBuffers(m_desc.BufferCount, width, height, format, flags));
    m_desc.Width = width; m_desc.Height = height; m_desc.Format = format; m_desc.Flags = flags;
    return CreateSurfaces();
}

HRESULT D3D12PresentBridge::GetRenderSurface(ID3D11Texture2D** surface) const
{
    if (!surface) return E_POINTER;
    *surface = nullptr;
    return m_currentSlot < m_slots.size() ? m_slots[m_currentSlot].shared11.CopyTo(surface) : E_UNEXPECTED;
}

HRESULT D3D12PresentBridge::GetRenderTargetView(ID3D11RenderTargetView** view) const
{
    if (!view) return E_POINTER;
    *view = nullptr;
    return m_currentSlot < m_slots.size() ? m_slots[m_currentSlot].view11.CopyTo(view) : E_UNEXPECTED;
}

void D3D12PresentBridge::Shutdown()
{
    WaitIdle();
    m_slots.clear();
    m_swapChain.Reset();
    m_ready11.Reset(); m_finished11.Reset();
    m_context11.Reset(); m_device11.Reset();
    m_ready12.Reset(); m_finished12.Reset();
    m_queue.Reset(); m_device12.Reset();
    if (m_fenceEvent) CloseHandle(m_fenceEvent);
    if (m_runtime) FreeLibrary(m_runtime);
    m_fenceEvent = nullptr; m_runtime = nullptr;
}
#undef BRIDGE_CHECK
