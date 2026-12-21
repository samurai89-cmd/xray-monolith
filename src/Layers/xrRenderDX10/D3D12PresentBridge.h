// Presentation-only subset of the existing brodrigz/OGSR bridge.
// SSS24 continues rendering/upscaling on D3D11, with a single stock Streamline owner.
#pragma once
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vector>
#include <memory>
#include <cstdint>
class FfxApi;
class StreamlineIntegration;
struct ffxDispatchDescFrameGeneration;

struct SSS24FrameGenerationInputs
{
    float jitterX{}, jitterY{}, frameTimeDelta{}, cameraNear{}, cameraFar{}, verticalFov{};
    float viewToClip[16]{}, clipToView[16]{}, clipToPrevClip[16]{}, prevClipToClip[16]{}, aspectRatio{};
    float cameraPosition[3]{}, cameraUp[3]{}, cameraRight[3]{}, cameraForward[3]{};
    bool reset{};
};
class D3D12PresentBridge final
{
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
public:
    using Logger = void (*)(const char*);
    D3D12PresentBridge();
    ~D3D12PresentBridge();
    D3D12PresentBridge(const D3D12PresentBridge&) = delete;
    D3D12PresentBridge& operator=(const D3D12PresentBridge&) = delete;
    HRESULT Initialize(IDXGIFactory2*, IDXGIAdapter*, ID3D11Device*, ID3D11DeviceContext*, HWND,
        const DXGI_SWAP_CHAIN_DESC1&, bool, Logger, unsigned generationMode = 0);
    HRESULT AcquireFrame();
    HRESULT Present(UINT interval, UINT flags);
    HRESULT Resize(UINT width, UINT height, DXGI_FORMAT format, UINT flags);
    HRESULT WaitIdle();
    HRESULT GetRenderSurface(ID3D11Texture2D**) const;
    HRESULT GetRenderTargetView(ID3D11RenderTargetView**) const;
    // Capture the main-view render rectangle before SSS24 reuses the depth buffer
    // for full-resolution HUD. Motion is raw current-minus-previous UV (RG).
    HRESULT CaptureSceneInputs(ID3D11Resource* depth, ID3D11Resource* motion, UINT width, UINT height);
    // The current slot's resources are owned by the bridge; consumers must
    // retire them before that slot is acquired again.
    ID3D12Resource* CapturedDepth() const;
    ID3D12Resource* CapturedMotion() const;
    bool DlssRequested() const { return m_dlssRequested; }
    bool DlssReady() const;
    bool GenerationReady() const { return FsrReady() || DlssReady(); }
    void BeginDlssFrame(unsigned reflexMode);
    void EndDlssSimulation();
    void CancelCapturedFrame();
    bool FsrReady() const { return m_fsrFrameGeneration && !m_fsrFailed; }
    HRESULT CaptureFsrScene(ID3D11Resource*, ID3D11Resource*, UINT, UINT, const SSS24FrameGenerationInputs&);
    HRESULT CaptureFsrHudless();
    IDXGISwapChain3* GetSwapChain() const { return m_swapChain.Get(); }
private:
    struct Slot {
        ComPtr<ID3D12Resource> shared12, backBuffer;
        ComPtr<ID3D11Texture2D> shared11;
        ComPtr<ID3D11RenderTargetView> view11;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        UINT64 finished{};
        ComPtr<ID3D12Resource> depth12, motion12, hudless12;
        ComPtr<ID3D11Texture2D> depth11, motion11, hudless11;
        ComPtr<ID3D11UnorderedAccessView> depthUAV, motionUAV;
        UINT inputWidth{}, inputHeight{};
        bool sceneCaptured{}, hudlessCaptured{};
    };
    HRESULT Check(HRESULT, const char*);
    HRESULT CreateSharedFence(ComPtr<ID3D12Fence>&, ComPtr<ID3D11Fence>&);
    HRESULT CreateSharedTexture(UINT, UINT, DXGI_FORMAT, ComPtr<ID3D12Resource>&, ComPtr<ID3D11Texture2D>&, bool unorderedAccess = false);
    HRESULT CreateSurfaces();
    HRESULT CreateSceneInputs(Slot&, UINT, UINT);
    HRESULT ConvertSceneInputs(ID3D11Texture2D*, ID3D11Texture2D*, Slot&);
    void ReleaseCaptureState();
    HRESULT WaitFor(ID3D12Fence*, UINT64);
    HRESULT SubmitFrame();
    HRESULT CreateFsrSwapChain(IDXGIFactory2*, HWND, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC&, ComPtr<IDXGISwapChain1>&);
    HRESULT CreateFsrFrameGeneration();
    HRESULT SetFsrOff();
    void DestroyFsrFrameGeneration();
    HRESULT ConfigureFsr(bool, Slot&);
    static uint32_t FsrGenerateCallback(ffxDispatchDescFrameGeneration*, void*);
    HRESULT TagDlss(Slot&);
    std::unique_ptr<FfxApi> m_ffx;
    std::unique_ptr<StreamlineIntegration> m_streamline;
    ComPtr<ID3D12Device> m_proxyDevice;
    bool m_dlssRequested{}, m_dlssFailed{}, m_dlssSubmitted{}, m_dlssVsyncBlocked{};
    void* m_fsrSwapChainContext{};
    void* m_fsrFrameGeneration{};
    UINT64 m_fsrFrameId{};
    SSS24FrameGenerationInputs m_fsrInputs{};
    bool m_fsrFailed{}, m_fsrSubmitted{}, m_resetHistory{true};
    void Shutdown();
    HMODULE m_runtime{};
    HANDLE m_fenceEvent{};
    Logger m_logger{};
    ComPtr<ID3D11Device5> m_device11;
    ComPtr<ID3D11DeviceContext4> m_context11;
    ComPtr<ID3D12Device> m_device12;
    ComPtr<ID3D12CommandQueue> m_queue;
    ComPtr<IDXGISwapChain3> m_swapChain;
    ComPtr<ID3D12Fence> m_ready12, m_finished12;
    ComPtr<ID3D11Fence> m_ready11, m_finished11;
    // D3D11 private state isolates the capture compute pass from X-Ray's
    // render cache, notably the depth-stencil and UAV bindings.
    ComPtr<ID3DDeviceContextState> m_captureState;
    ComPtr<ID3D11ComputeShader> m_captureShader;
    ComPtr<ID3D11Texture2D> m_sourceDepth, m_depthCopy, m_sourceMotion;
    ComPtr<ID3D11ShaderResourceView> m_depthSRV, m_motionSRV;
    DXGI_SWAP_CHAIN_DESC1 m_desc{};
    std::vector<Slot> m_slots;
    UINT m_currentSlot{}, m_nextSlot{};
    UINT64 m_serial{};
    bool m_acquired{}, m_submitted{};
};
