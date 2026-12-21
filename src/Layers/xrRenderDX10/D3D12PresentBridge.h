// Presentation-only subset of the existing brodrigz/OGSR bridge.
// SSS24 continues rendering/upscaling on D3D11, with a single stock Streamline owner.
#pragma once
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vector>
class D3D12PresentBridge final
{
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
public:
    using Logger = void (*)(const char*);
    D3D12PresentBridge() = default;
    ~D3D12PresentBridge() { Shutdown(); }
    D3D12PresentBridge(const D3D12PresentBridge&) = delete;
    D3D12PresentBridge& operator=(const D3D12PresentBridge&) = delete;
    HRESULT Initialize(IDXGIFactory2*, IDXGIAdapter*, ID3D11Device*, ID3D11DeviceContext*, HWND,
        const DXGI_SWAP_CHAIN_DESC1&, bool, Logger);
    HRESULT AcquireFrame();
    HRESULT Present(UINT interval, UINT flags);
    HRESULT Resize(UINT width, UINT height, DXGI_FORMAT format, UINT flags);
    HRESULT WaitIdle();
    HRESULT GetRenderSurface(ID3D11Texture2D**) const;
    HRESULT GetRenderTargetView(ID3D11RenderTargetView**) const;
    IDXGISwapChain3* GetSwapChain() const { return m_swapChain.Get(); }
private:
    struct Slot {
        ComPtr<ID3D12Resource> shared12, backBuffer;
        ComPtr<ID3D11Texture2D> shared11;
        ComPtr<ID3D11RenderTargetView> view11;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        UINT64 finished{};
    };
    HRESULT Check(HRESULT, const char*);
    HRESULT CreateSharedFence(ComPtr<ID3D12Fence>&, ComPtr<ID3D11Fence>&);
    HRESULT CreateSharedTexture(UINT, UINT, DXGI_FORMAT, ComPtr<ID3D12Resource>&, ComPtr<ID3D11Texture2D>&);
    HRESULT CreateSurfaces();
    HRESULT WaitFor(ID3D12Fence*, UINT64);
    HRESULT SubmitFrame();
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
    DXGI_SWAP_CHAIN_DESC1 m_desc{};
    std::vector<Slot> m_slots;
    UINT m_currentSlot{}, m_nextSlot{};
    UINT64 m_serial{};
    bool m_acquired{}, m_submitted{};
};
