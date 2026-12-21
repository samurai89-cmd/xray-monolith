// GPU sharing and presentation derived from the existing brodrigz/OGSR bridge.
// SSS24 upscales on D3D11; the optional FFX2 runtime is DX12 frame generation only.
#include "D3D12PresentBridge.h"
#include "FfxIntegration.h"
#include "StreamlineIntegration.h"
#include <iterator>
#include <algorithm>
#include <cstring>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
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
D3D12PresentBridge::D3D12PresentBridge() : m_ffx(std::make_unique<FfxApi>()), m_streamline(std::make_unique<StreamlineIntegration>()) {}
D3D12PresentBridge::~D3D12PresentBridge() { Shutdown(); }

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
    Logger logger, unsigned generationMode)
{
    if (m_device12 || m_runtime) return E_UNEXPECTED;
    m_logger = logger;
    m_dlssRequested = generationMode >= 2;
    m_dlssFailed = generationMode == 3; // native-only recovery: never reinitialize Streamline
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
    if (m_dlssRequested && !m_dlssFailed)
    {
        wchar_t executable[32768]{};
        DWORD length = GetModuleFileNameW(nullptr, executable, UINT(std::size(executable)));
        if (length && length < std::size(executable))
        {
            std::wstring directory(executable);
            directory.resize(directory.find_last_of(L"\\/"));
            directory += L"\\streamline";
            if (!m_streamline->Initialize(directory.c_str(), logger) || !m_streamline->CheckAdapter(bridgeDesc.AdapterLuid))
                m_dlssFailed = true;
        }
        else m_dlssFailed = true;
    }
    BRIDGE_CHECK(createDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device12)));
    if (m_dlssRequested && !m_dlssFailed)
    {
        if (m_streamline->SetDevice(m_device12.Get()))
        {
            m_proxyDevice = m_device12;
            auto* proxy = m_proxyDevice.Detach();
            bool upgraded = m_streamline->Upgrade(reinterpret_cast<void**>(&proxy));
            m_proxyDevice.Attach(proxy);
            if (!upgraded) { m_proxyDevice.Reset(); m_dlssFailed = true; }
        }
        else m_dlssFailed = true;
    }
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    BRIDGE_CHECK((m_proxyDevice ? m_proxyDevice.Get() : m_device12.Get())->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)));
    m_queue->SetName(L"X-Ray D3D11-D3D12 presentation bridge");
    BRIDGE_CHECK(CreateSharedFence(m_ready12, m_ready11));
    BRIDGE_CHECK(CreateSharedFence(m_finished12, m_finished11));
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent) return Check(HRESULT_FROM_WIN32(GetLastError()), "Create fence event");

    m_desc = desc;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
    fullscreen.Windowed = TRUE;
    ComPtr<IDXGISwapChain1> swapChain;
    if (generationMode == 1)
    {
        m_desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        if (!m_ffx->Load(m_logger, debug))
        {
            if (m_logger) m_logger(m_ffx->FailureStage());
            m_fsrFailed = true;
        }
        else if (FAILED(CreateFsrSwapChain(factory, window, fullscreen, swapChain)))
        {
            m_fsrFailed = true;
            if (m_fsrSwapChainContext) m_ffx->DestroyContext(&m_fsrSwapChainContext);
            m_fsrSwapChainContext = nullptr;
            swapChain.Reset();
        }
    }
    if (!swapChain)
    {
        ComPtr<IDXGIFactory2> presentationFactory = factory;
        if (m_dlssRequested && !m_dlssFailed)
        {
            m_desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            auto* proxy = presentationFactory.Detach();
            bool upgraded = m_streamline->Upgrade(reinterpret_cast<void**>(&proxy));
            presentationFactory.Attach(proxy);
            if (!upgraded) return Check(E_FAIL, "DLSS-G factory upgrade");
        }
        BRIDGE_CHECK(presentationFactory->CreateSwapChainForHwnd(m_queue.Get(), window, &m_desc, &fullscreen, nullptr, &swapChain));
    }
    if (m_dlssRequested && m_dlssFailed && m_logger)
        m_logger("! [DLSS FG] Runtime unavailable; native NGX only, no second Streamline session.");
    BRIDGE_CHECK(swapChain.As(&m_swapChain));
    if (m_fsrSwapChainContext && FAILED(CreateFsrFrameGeneration()))
    {
        m_fsrFailed = true;
        if (m_logger) m_logger("! [FSR FG] Context unavailable; presenting without generated frames.");
    }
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
HRESULT D3D12PresentBridge::CreateSharedTexture(UINT width, UINT height, DXGI_FORMAT format, ComPtr<ID3D12Resource>& texture12, ComPtr<ID3D11Texture2D>& texture11, bool unorderedAccess)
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
    if (unorderedAccess) resource.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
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
    // Prepare uses the same D3D12 list, after the queue waits for native DX11.
    const bool generate = FsrReady() && slot.sceneCaptured && slot.hudlessCaptured;
    m_fsrSubmitted = false;
    bool fsrPrepareFailed = false;
    if (m_fsrFrameGeneration && !m_fsrFailed)
    {
        fsrPrepareFailed = FAILED(ConfigureFsr(generate, slot));
        m_fsrSubmitted = generate && !fsrPrepareFailed;
    }
    m_dlssSubmitted = false;
    bool dlssPrepareFailed = false;
    if (DlssReady())
    {
        const bool use = !m_dlssVsyncBlocked && slot.sceneCaptured && slot.hudlessCaptured &&
            m_streamline->HasFrame() && m_streamline->CanGenerate(m_desc.Width, m_desc.Height);
        if (m_streamline->SetEnabled(use) && (use ? SUCCEEDED(TagDlss(slot)) : m_streamline->ClearTags()))
            m_dlssSubmitted = use;
        else
        {
            dlssPrepareFailed = true;
        }
    }
    BRIDGE_CHECK(slot.commands->Close());
    ID3D12CommandList* lists[]{slot.commands.Get()};
    m_queue->ExecuteCommandLists(1, lists);
    BRIDGE_CHECK(m_queue->Signal(m_finished12.Get(), serial));
    slot.finished = serial;
    m_submitted = true;
    if (dlssPrepareFailed)
    {
        BRIDGE_CHECK(WaitIdle());
        if (!m_streamline->DisableAfterFailure()) return Check(E_FAIL, "Disable failed DLSS-G runtime");
        m_dlssFailed = true;
    }
    if (fsrPrepareFailed)
    {
        BRIDGE_CHECK(WaitIdle());
        BRIDGE_CHECK(SetFsrOff());
        m_fsrFailed = true;
        if (m_logger) m_logger("! [FSR FG] Configure/prepare failed; generation disabled.");
    }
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
    m_slots[m_currentSlot].sceneCaptured = m_slots[m_currentSlot].hudlessCaptured = false;
    m_acquired = true;
    return S_OK;
}

HRESULT D3D12PresentBridge::Present(UINT interval, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST) return m_swapChain->Present(interval, flags);
    m_dlssVsyncBlocked = DlssReady() && interval && !m_streamline->SupportsVSync();
    BRIDGE_CHECK(SubmitFrame());
    if (DlssReady())
    {
        m_streamline->Marker(sl_fg::PCLMarker::eRenderSubmitEnd);
        m_streamline->Marker(sl_fg::PCLMarker::ePresentStart);
    }
    const HRESULT result = m_swapChain->Present(interval, flags);
    if (DlssReady()) m_streamline->Marker(sl_fg::PCLMarker::ePresentEnd);
    HRESULT retired = S_OK;
    if (m_fsrSwapChainContext)
    {
        // Synchronous interpolation work is queued during Present. Retire this
        // slot after that work, not merely after the original color copy.
        auto& slot = m_slots[m_currentSlot];
        const UINT64 serial = ++m_serial;
        retired = m_queue->Signal(m_finished12.Get(), serial);
        if (SUCCEEDED(retired)) slot.finished = serial;
        ++m_fsrFrameId;
        m_resetHistory = !m_fsrSubmitted || FAILED(result);
        m_fsrSubmitted = false;
    }
    if (DlssReady())
    {
        // The explicit SDK fence protects FG inputs. CPU wait avoids blocking
        // the presenting queue on a fence that may itself depend on that queue.
        ComPtr<ID3D12Fence> fence;
        UINT64 value{};
        bool healthy = m_streamline->AfterPresent(&fence, value);
        m_streamline->EndFrame();
        if (fence && value) BRIDGE_CHECK(WaitFor(fence.Get(), value));
        const UINT64 serial = ++m_serial;
        retired = m_queue->Signal(m_finished12.Get(), serial);
        if (SUCCEEDED(retired)) m_slots[m_currentSlot].finished = serial;
        if (!healthy)
        {
            BRIDGE_CHECK(WaitIdle());
            if (!m_streamline->DisableAfterFailure()) return Check(E_FAIL, "Disable failed DLSS-G runtime");
            m_dlssFailed = true;
        }
        m_resetHistory = !m_dlssSubmitted || FAILED(result) || !healthy;
        m_dlssSubmitted = false;
    }
    // Release slot ownership even if a display transition fails; reset drains the GPU.
    m_acquired = m_submitted = false;
    m_nextSlot = (m_currentSlot + 1) % UINT(m_slots.size());
    return Check(FAILED(retired) ? retired : result, "Present");
}

HRESULT D3D12PresentBridge::Resize(UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    if (!width || !height) return Check(E_INVALIDARG, "Zero-sized bridge resize");
    if (DlssReady() && (!m_streamline->SetEnabled(false) || !m_streamline->ClearTags()))
        return Check(E_FAIL, "Suspend DLSS-G for resize");
    if (m_fsrFrameGeneration) BRIDGE_CHECK(SetFsrOff());
    BRIDGE_CHECK(WaitIdle());
    DestroyFsrFrameGeneration();
    m_resetHistory = true;
    ReleaseCaptureState();
    m_slots.clear();
    m_acquired = m_submitted = false;
    m_currentSlot = m_nextSlot = 0;
    BRIDGE_CHECK(m_swapChain->ResizeBuffers(m_desc.BufferCount, width, height, format, flags));
    m_desc.Width = width; m_desc.Height = height; m_desc.Format = format; m_desc.Flags = flags;
    if (m_fsrSwapChainContext && !m_fsrFailed && FAILED(CreateFsrFrameGeneration()))
        m_fsrFailed = true;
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


// Adapted from the previous engine's capture conversion. Unlike SSS23, SSS24
// uses a display-sized depth texture and render-sized velocity texture. Only
// the top-left render rectangle is valid at the upscaling boundary.
HRESULT D3D12PresentBridge::CreateSceneInputs(Slot& slot, UINT width, UINT height)
{
    if (slot.depthUAV && slot.motionUAV && slot.inputWidth == width && slot.inputHeight == height)
        return S_OK;
    BRIDGE_CHECK(WaitFor(m_finished12.Get(), slot.finished));
    slot.sceneCaptured = false;
    slot.depthUAV.Reset();
    slot.motionUAV.Reset();
    BRIDGE_CHECK(CreateSharedTexture(width, height, DXGI_FORMAT_R32_FLOAT, slot.depth12, slot.depth11, true));
    BRIDGE_CHECK(CreateSharedTexture(width, height, DXGI_FORMAT_R16G16_FLOAT, slot.motion12, slot.motion11, true));
    BRIDGE_CHECK(m_device11->CreateUnorderedAccessView(slot.depth11.Get(), nullptr, &slot.depthUAV));
    BRIDGE_CHECK(m_device11->CreateUnorderedAccessView(slot.motion11.Get(), nullptr, &slot.motionUAV));
    slot.inputWidth = width;
    slot.inputHeight = height;
    return S_OK;
}

HRESULT D3D12PresentBridge::ConvertSceneInputs(ID3D11Texture2D* depth, ID3D11Texture2D* motion, Slot& slot)
{
    if (!m_captureState)
    {
        const D3D_FEATURE_LEVEL level = m_device11->GetFeatureLevel();
        D3D_FEATURE_LEVEL selected{};
        BRIDGE_CHECK(m_device11->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION,
            __uuidof(ID3D11Device), &selected, &m_captureState));
    }
    struct RestoreState
    {
        ID3D11DeviceContext1* context;
        ComPtr<ID3DDeviceContextState> previous;
        ~RestoreState()
        {
            context->ClearState();
            context->SwapDeviceContextState(previous.Get(), nullptr);
        }
    } restore{m_context11.Get()};
    m_context11->SwapDeviceContextState(m_captureState.Get(), &restore.previous);
    m_context11->ClearState();

    if (!m_captureShader)
    {
        // Preserve raw RG: SSS24 stores (currentUV - previousUV), before jitter.
        // Streamline uses a -1 normalization, FSR/NGX use -render dimensions.
        static constexpr char source[] = R"(
Texture2D<float> sceneDepth : register(t0);
Texture2D<float4> sceneMotion : register(t1);
RWTexture2D<float> outDepth : register(u0);
RWTexture2D<float2> outMotion : register(u1);
[numthreads(8,8,1)] void main(uint3 p : SV_DispatchThreadID)
{
    uint w, h; outDepth.GetDimensions(w,h);
    if (p.x < w && p.y < h) {
        outDepth[p.xy] = sceneDepth.Load(int3(p.xy,0));
        outMotion[p.xy] = sceneMotion.Load(int3(p.xy,0)).xy;
    }
})";
        ComPtr<ID3DBlob> shader, errors;
        const HRESULT hr = D3DCompile(source, sizeof(source)-1, "SSS24 FG input capture", nullptr, nullptr,
            "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &errors);
        if (FAILED(hr) && errors && m_logger)
            m_logger(static_cast<const char*>(errors->GetBufferPointer()));
        BRIDGE_CHECK(hr);
        BRIDGE_CHECK(m_device11->CreateComputeShader(shader->GetBufferPointer(), shader->GetBufferSize(), nullptr, &m_captureShader));
    }

    if (m_sourceDepth.Get() != depth || !m_depthSRV)
    {
        m_depthSRV.Reset(); m_sourceDepth.Reset(); m_depthCopy.Reset();
        D3D11_TEXTURE2D_DESC d{};
        depth->GetDesc(&d);
        const bool copy = !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) || d.Format == DXGI_FORMAT_D24_UNORM_S8_UINT;
        if (copy)
        {
            if (d.Format == DXGI_FORMAT_D24_UNORM_S8_UINT) d.Format = DXGI_FORMAT_R24G8_TYPELESS;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            d.MiscFlags = d.CPUAccessFlags = 0;
            d.Usage = D3D11_USAGE_DEFAULT;
            BRIDGE_CHECK(m_device11->CreateTexture2D(&d, nullptr, &m_depthCopy));
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        view.Format = d.Format == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : DXGI_FORMAT_R32_FLOAT;
        BRIDGE_CHECK(m_device11->CreateShaderResourceView(copy ? m_depthCopy.Get() : depth, &view, &m_depthSRV));
        m_sourceDepth = depth;
    }
    if (m_depthCopy) m_context11->CopyResource(m_depthCopy.Get(), depth);
    if (m_sourceMotion.Get() != motion || !m_motionSRV)
    {
        m_motionSRV.Reset(); m_sourceMotion.Reset();
        BRIDGE_CHECK(m_device11->CreateShaderResourceView(motion, nullptr, &m_motionSRV));
        m_sourceMotion = motion;
    }

    ID3D11ShaderResourceView* srvs[]{m_depthSRV.Get(), m_motionSRV.Get()};
    ID3D11UnorderedAccessView* uavs[]{slot.depthUAV.Get(), slot.motionUAV.Get()};
    m_context11->CSSetShader(m_captureShader.Get(), nullptr, 0);
    m_context11->CSSetShaderResources(0, 2, srvs);
    m_context11->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    m_context11->Dispatch((slot.inputWidth + 7) / 8, (slot.inputHeight + 7) / 8, 1);
    return S_OK;
}

HRESULT D3D12PresentBridge::CaptureSceneInputs(ID3D11Resource* depth, ID3D11Resource* motion, UINT width, UINT height)
{
    if (!m_acquired || m_submitted || !width || !height || !depth || !motion)
        return Check(E_INVALIDARG, "Invalid SSS24 scene capture");
    auto& slot = m_slots[m_currentSlot];
    // Do not accidentally hand consumers data from a failed capture.
    slot.sceneCaptured = false;
    ComPtr<ID3D11Texture2D> d, m;
    BRIDGE_CHECK(depth->QueryInterface(IID_PPV_ARGS(&d)));
    BRIDGE_CHECK(motion->QueryInterface(IID_PPV_ARGS(&m)));
    D3D11_TEXTURE2D_DESC dd{}, mm{};
    d->GetDesc(&dd); m->GetDesc(&mm);
    if (dd.Width < width || dd.Height < height || mm.Width != width || mm.Height != height ||
        dd.SampleDesc.Count != 1 || mm.SampleDesc.Count != 1 || dd.ArraySize != 1 || mm.ArraySize != 1 ||
        dd.MipLevels != 1 || mm.MipLevels != 1 ||
        !(mm.BindFlags & D3D11_BIND_SHADER_RESOURCE) || mm.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        (dd.Format != DXGI_FORMAT_D24_UNORM_S8_UINT && dd.Format != DXGI_FORMAT_R24G8_TYPELESS &&
         dd.Format != DXGI_FORMAT_R32_TYPELESS && dd.Format != DXGI_FORMAT_R32_FLOAT))
        return Check(E_INVALIDARG, "Incompatible SSS24 scene input dimensions or format");
    BRIDGE_CHECK(CreateSceneInputs(slot, width, height));
    BRIDGE_CHECK(ConvertSceneInputs(d.Get(), m.Get(), slot));
    slot.sceneCaptured = true;
    return S_OK;
}

ID3D12Resource* D3D12PresentBridge::CapturedDepth() const
{
    return m_currentSlot < m_slots.size() && m_slots[m_currentSlot].sceneCaptured ? m_slots[m_currentSlot].depth12.Get() : nullptr;
}

ID3D12Resource* D3D12PresentBridge::CapturedMotion() const
{
    return m_currentSlot < m_slots.size() && m_slots[m_currentSlot].sceneCaptured ? m_slots[m_currentSlot].motion12.Get() : nullptr;
}

void D3D12PresentBridge::ReleaseCaptureState()
{
    m_depthSRV.Reset(); m_motionSRV.Reset();
    m_sourceDepth.Reset(); m_sourceMotion.Reset(); m_depthCopy.Reset();
    m_captureShader.Reset(); m_captureState.Reset();
}

HRESULT D3D12PresentBridge::CreateFsrSwapChain(IDXGIFactory2* factory, HWND window,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen, ComPtr<IDXGISwapChain1>& swapChain)
{
    ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
    version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc = fullscreen;
    IDXGISwapChain4* created{};
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    create.header.pNext = &version.header;
    create.swapchain = &created;
    create.hwnd = window;
    create.desc = &m_desc;
    create.fullscreenDesc = &fullscreenDesc;
    create.dxgiFactory = factory;
    create.gameQueue = m_queue.Get();
    const auto result = m_ffx->CreateContext(&m_fsrSwapChainContext, &create.header);
    if (result != FFX_API_RETURN_OK || !created)
    {
        if (m_fsrSwapChainContext) m_ffx->DestroyContext(&m_fsrSwapChainContext);
        if (created) created->Release();
        m_fsrSwapChainContext = nullptr;
        char message[160]{};
        snprintf(message, sizeof(message), "! [FSR FG] Swapchain creation failed (FFX return %u).", unsigned(result));
        if (m_logger) m_logger(message);
        return Check(E_FAIL, "Create AMD FSR frame-generation swapchain");
    }
    swapChain.Attach(created);
    return S_OK;
}

HRESULT D3D12PresentBridge::CreateFsrFrameGeneration()
{
    DestroyFsrFrameGeneration();
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = m_device12.Get();
    ffxCreateContextDescFrameGenerationVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    version.header.pNext = &backend.header;
    version.version = FFX_FRAMEGENERATION_VERSION;
    ffxCreateContextDescFrameGeneration create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    create.header.pNext = &version.header;
    // HDR10 output is PQ-encoded R10G10B10A2; SDR output is R8G8B8A8.
    create.flags = m_desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0;
    create.displaySize = {m_desc.Width, m_desc.Height};
    create.maxRenderSize = {m_desc.Width, m_desc.Height};
    create.backBufferFormat = ffxApiGetSurfaceFormatDX12(m_desc.Format);
    const auto result = m_ffx->CreateContext(&m_fsrFrameGeneration, &create.header);
    if (result != FFX_API_RETURN_OK)
    {
        if (m_fsrFrameGeneration) m_ffx->DestroyContext(&m_fsrFrameGeneration);
        m_fsrFrameGeneration = nullptr;
        char message[160]{};
        snprintf(message, sizeof(message), "! [FSR FG] Frame generation context failed (FFX return %u).", unsigned(result));
        if (m_logger) m_logger(message);
        return Check(E_FAIL, "Create AMD FSR frame-generation context");
    }
    const std::string version_name = m_ffx->ProviderVersion(&m_fsrFrameGeneration);
    if (m_logger)
    {
        char message[256]{};
        snprintf(message, sizeof(message), "[FSR FG] Frame generation provider %s at %ux%u (4.x requires Windows 11 and Radeon RX 9000; other systems use the 3.1 runtime).",
            version_name.c_str(), m_desc.Width, m_desc.Height);
        m_logger(message);
    }
    m_resetHistory = true;
    return S_OK;
}

void D3D12PresentBridge::DestroyFsrFrameGeneration()
{
    if (!m_fsrFrameGeneration) return;
    // Disabling waits for the proxy swapchain's interpolation/UI work that references
    // the context's resources. Required before destruction.
    ffxConfigureDescFrameGeneration off{};
    off.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    off.swapChain = m_swapChain.Get();
    off.frameGenerationEnabled = false;
    off.frameID = m_fsrFrameId;
    m_ffx->Configure(&m_fsrFrameGeneration, &off.header);
    m_ffx->DestroyContext(&m_fsrFrameGeneration);
    m_fsrFrameGeneration = nullptr;
}

uint32_t D3D12PresentBridge::FsrGenerateCallback(ffxDispatchDescFrameGeneration* params, void* user)
{
    auto* bridge = static_cast<D3D12PresentBridge*>(user);
    return bridge->m_ffx->Dispatch(&bridge->m_fsrFrameGeneration, &params->header);
}

HRESULT D3D12PresentBridge::ConfigureFsr(bool generate, Slot& slot)
{
    // Required call order: configure, prepare, then generation from Present.
    ffxConfigureDescFrameGeneration config{};
    config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    config.swapChain = m_swapChain.Get();
    config.frameGenerationCallback = &D3D12PresentBridge::FsrGenerateCallback;
    config.frameGenerationCallbackUserContext = this;
    config.frameGenerationEnabled = generate;
    // Synchronous generation on the presentation queue: the existing retirement
    // signal after Present then also covers the HUD-less and prepare inputs.
    config.allowAsyncWorkloads = false;
    if (generate) config.HUDLessColor = ffxApiGetResourceDX12(slot.hudless12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    config.generationRect = {0, 0, int32_t(m_desc.Width), int32_t(m_desc.Height)};
    config.frameID = m_fsrFrameId;
    if (m_ffx->Configure(&m_fsrFrameGeneration, &config.header) != FFX_API_RETURN_OK) return E_FAIL;
    if (!generate) return S_OK;

    ffxDispatchDescFrameGenerationPrepareV2 prepare{};
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prepare.frameID = m_fsrFrameId;
    prepare.commandList = slot.commands.Get();
    prepare.renderSize = {slot.inputWidth, slot.inputHeight};
    prepare.jitterOffset = {m_fsrInputs.jitterX, m_fsrInputs.jitterY};
    // FSR wants current->previous pixels; inputs describe the UV conversion.
    prepare.motionVectorScale = {-float(slot.inputWidth), -float(slot.inputHeight)};
    prepare.frameTimeDelta = (std::max)(m_fsrInputs.frameTimeDelta, 0.1f);
    prepare.reset = m_fsrInputs.reset || m_resetHistory;
    prepare.cameraNear = m_fsrInputs.cameraNear;
    prepare.cameraFar = m_fsrInputs.cameraFar;
    prepare.cameraFovAngleVertical = m_fsrInputs.verticalFov;
    prepare.viewSpaceToMetersFactor = 1.0f;
    prepare.depth = ffxApiGetResourceDX12(slot.depth12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    prepare.motionVectors = ffxApiGetResourceDX12(slot.motion12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    memcpy(prepare.cameraPosition, m_fsrInputs.cameraPosition, sizeof(prepare.cameraPosition));
    memcpy(prepare.cameraUp, m_fsrInputs.cameraUp, sizeof(prepare.cameraUp));
    memcpy(prepare.cameraRight, m_fsrInputs.cameraRight, sizeof(prepare.cameraRight));
    memcpy(prepare.cameraForward, m_fsrInputs.cameraForward, sizeof(prepare.cameraForward));
    return m_ffx->Dispatch(&m_fsrFrameGeneration, &prepare.header) == FFX_API_RETURN_OK ? S_OK : E_FAIL;
}


HRESULT D3D12PresentBridge::SetFsrOff()
{
    if (!m_fsrFrameGeneration) return S_OK;
    ffxConfigureDescFrameGeneration off{};
    off.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    off.swapChain = m_swapChain.Get();
    off.frameID = m_fsrFrameId;
    off.frameGenerationEnabled = false;
    return Check(m_ffx->Configure(&m_fsrFrameGeneration, &off.header) == FFX_API_RETURN_OK ? S_OK : E_FAIL, "Disable FSR frame generation");
}

HRESULT D3D12PresentBridge::CaptureFsrScene(ID3D11Resource* depth, ID3D11Resource* motion, UINT width, UINT height, const SSS24FrameGenerationInputs& inputs)
{
    if (!GenerationReady()) return S_FALSE;
    const HRESULT hr = CaptureSceneInputs(depth, motion, width, height);
    if (FAILED(hr)) { m_resetHistory = true; return hr; }
    m_fsrInputs = inputs;
    return S_OK;
}

HRESULT D3D12PresentBridge::CaptureFsrHudless()
{
    if (!GenerationReady() || !m_acquired || m_submitted) return S_FALSE;
    auto& slot = m_slots[m_currentSlot];
    slot.hudlessCaptured = false;
    if (!slot.sceneCaptured) return S_FALSE;
    if (!slot.hudless11)
        BRIDGE_CHECK(CreateSharedTexture(m_desc.Width, m_desc.Height, m_desc.Format, slot.hudless12, slot.hudless11));
    // Unbind the presentation surface before copying. Restore the engine cache.
    ComPtr<ID3DDeviceContextState> previous;
    m_context11->SwapDeviceContextState(m_captureState.Get(), &previous);
    m_context11->ClearState();
    m_context11->CopyResource(slot.hudless11.Get(), slot.shared11.Get());
    m_context11->SwapDeviceContextState(previous.Get(), nullptr);
    slot.hudlessCaptured = true;
    return S_OK;
}

void D3D12PresentBridge::Shutdown()
{
    if (m_fsrFrameGeneration) SetFsrOff();
    WaitIdle();
    if (m_streamline) m_streamline->Shutdown();
    DestroyFsrFrameGeneration();
    if (m_fsrSwapChainContext)
    {
        m_ffx->DestroyContext(&m_fsrSwapChainContext);
        m_fsrSwapChainContext = nullptr;
    }
    ReleaseCaptureState();
    m_slots.clear();
    m_swapChain.Reset();
    m_ready11.Reset(); m_finished11.Reset();
    m_context11.Reset(); m_device11.Reset();
    m_ready12.Reset(); m_finished12.Reset();
    m_queue.Reset(); m_proxyDevice.Reset(); m_device12.Reset();
    if (m_streamline) m_streamline->Unload();
    if (m_ffx) m_ffx->Unload();
    if (m_fenceEvent) CloseHandle(m_fenceEvent);
    if (m_runtime) FreeLibrary(m_runtime);
    m_fenceEvent = nullptr; m_runtime = nullptr;
}
bool D3D12PresentBridge::DlssReady() const
{
    return m_dlssRequested && !m_dlssFailed && m_streamline && m_streamline->IsReady();
}
void D3D12PresentBridge::BeginDlssFrame(unsigned reflexMode)
{
    if (DlssReady() && !m_streamline->BeginFrame(0, reflexMode))
        m_resetHistory = true;
}
void D3D12PresentBridge::CancelCapturedFrame()
{
    if (m_acquired && m_currentSlot < m_slots.size())
        m_slots[m_currentSlot].sceneCaptured = m_slots[m_currentSlot].hudlessCaptured = false;
    m_resetHistory = true;
}
void D3D12PresentBridge::EndDlssSimulation()
{
    if (!DlssReady()) return;
    m_streamline->Marker(sl_fg::PCLMarker::eSimulationEnd);
    m_streamline->Marker(sl_fg::PCLMarker::eRenderSubmitStart);
}
HRESULT D3D12PresentBridge::TagDlss(Slot& slot)
{
    sl_fg::Constants c{};
    static const float identity[16]{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    memcpy(&c.cameraViewToClip, m_fsrInputs.viewToClip, sizeof(identity));
    memcpy(&c.clipToCameraView, m_fsrInputs.clipToView, sizeof(identity));
    memcpy(&c.clipToPrevClip, m_fsrInputs.clipToPrevClip, sizeof(identity));
    memcpy(&c.prevClipToClip, m_fsrInputs.prevClipToClip, sizeof(identity));
    memcpy(&c.clipToLensClip, identity, sizeof(identity));
    c.jitterOffset = {m_fsrInputs.jitterX,m_fsrInputs.jitterY};
    c.mvecScale = {-1.f,-1.f};
    c.cameraPinholeOffset = {0,0};
    c.cameraPos = {m_fsrInputs.cameraPosition[0],m_fsrInputs.cameraPosition[1],m_fsrInputs.cameraPosition[2]};
    c.cameraUp = {m_fsrInputs.cameraUp[0],m_fsrInputs.cameraUp[1],m_fsrInputs.cameraUp[2]};
    c.cameraRight = {m_fsrInputs.cameraRight[0],m_fsrInputs.cameraRight[1],m_fsrInputs.cameraRight[2]};
    c.cameraFwd = {m_fsrInputs.cameraForward[0],m_fsrInputs.cameraForward[1],m_fsrInputs.cameraForward[2]};
    c.cameraNear = m_fsrInputs.cameraNear;
    c.cameraFar = m_fsrInputs.cameraFar;
    c.cameraFOV = m_fsrInputs.verticalFov;
    c.cameraAspectRatio = m_fsrInputs.aspectRatio;
    c.depthInverted = sl_fg::eFalse;
    c.cameraMotionIncluded = sl_fg::eTrue;
    c.motionVectors3D = c.motionVectorsJittered = sl_fg::eFalse;
    c.reset = (m_fsrInputs.reset || m_resetHistory) ? sl_fg::eTrue : sl_fg::eFalse;
    return m_streamline->Tag(c, slot.depth12.Get(), slot.motion12.Get(), slot.hudless12.Get()) ? S_OK : E_FAIL;
}
#undef BRIDGE_CHECK
