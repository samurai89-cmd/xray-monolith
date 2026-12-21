#include "stdafx.h"

#include "NGXWrapper.h"
#ifdef XR_DX12_BRIDGE
#include "Dlss/DlssD3D11.h"
#include "FSR3Wrapper.h"
#include "../xrRenderDX10/D3D12PresentBridge.h"
#endif

#ifdef XR_DX12_BRIDGE
namespace {
dlss::D3D11Backend nativeDLSS;
bool nativeFailed = false;
void NativeDLSSLog(const char* stage, unsigned result) { Msg("[SSS24 native DLSS] %s (0x%08X)", stage, result); }
}
void SLWrapper::BeginBridgeFrame()
{
    if (auto* bridge = HW.PresentationBridge(); bridge && m_nativeDlss)
    {
        auto& svp = Device.m_SecondViewport;
        if (svp.IsSVPActive() && (Device.dwFrame + 1) % svp.GetSVPFrameDelay() == 0) return;
        // Reflex is required for active DLSS-G; retain the boost preference.
        unsigned mode = ps_ssfx_frame_generation == 2 ? (ps_ssfx_reflex == 2 ? 2u : 1u) : unsigned(ps_ssfx_reflex);
        bridge->BeginDlssFrame(mode);
    }
}
void SLWrapper::EndBridgeSimulation()
{
    if (auto* bridge = HW.PresentationBridge(); bridge && m_nativeDlss &&
        !Device.m_SecondViewport.IsSVPFrame() && !Device.m_SecondViewport.isCamReady)
        bridge->EndDlssSimulation();
}
#endif
SLWrapper g_SLWrapper;

#define SL_APP_ID 231313132
#define SL_Features {  sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS }
#define SL_RenderAPI sl::RenderAPI::eD3D11;
#define SL_Console false;

static sl::ViewportHandle m_viewport{ 0 };

void SLWrapper::SL_Init()
{
#ifdef XR_DX12_BRIDGE
    if (m_nativeDlss) return;
    if (auto* bridge = HW.PresentationBridge(); bridge && bridge->DlssRequested())
    {
        m_nativeDlss = true;
        m_bReflexInit = bridge->DlssReady();
        string_path cache;
        wchar_t wideCache[MAX_PATH]{};
        FS.update_path(cache, "$app_data_root$", "");
        m_bDlssInit = MultiByteToWideChar(CP_ACP, 0, cache, -1, wideCache, MAX_PATH) &&
            nativeDLSS.Initialize(HW.pDevice, wideCache, NativeDLSSLog);
        Msg("[SSS24 native DLSS] %s; no D3D11 Streamline session in DLSS-G mode", m_bDlssInit ? "Available" : "Unavailable");
        return;
    }
#endif
    if (m_SLInit)
        return;

    sl::Preferences pref{};
    pref.showConsole = SL_Console;
    pref.logLevel = sl::LogLevel::eOff;
    pref.applicationId = SL_APP_ID;
    pref.renderAPI = SL_RenderAPI;

    sl::Feature myFeatures[] = SL_Features;
    pref.featuresToLoad = myFeatures;
    pref.numFeaturesToLoad = _countof(myFeatures);
    pref.flags = sl::PreferenceFlags::eUseFrameBasedResourceTagging;

    if (SL_SUCCEEDED(res, slInit(pref)))
    {
        Msg("- NV Streamline : SDK %s Initialized", sl::Version(SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH).toStr());
    }
    else
    {
        Msg("! NV Streamline : Initialization failed [ %s ]", sl::getResultAsStr(res));
        return;
    }

    if (SL_FAILED(res, slSetD3DDevice(HW.pDevice)))
    {
        Msg("! NV Streamline : Failed to set D3DDevice [ %s ]", sl::getResultAsStr(res));
        slShutdown();
        return;
    }
    m_SLInit = true;
}

void SLWrapper::SL_Reflex_Init()
{
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(HW.m_pAdapter->GetDesc(&desc)))
    {
        sl::AdapterInfo adapterInfo{};
        adapterInfo.deviceLUID = (uint8_t*)&desc.AdapterLuid;
        adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);
        if (SL_FAILED(res, slIsFeatureSupported(sl::kFeatureReflex, adapterInfo)))
        {
            Msg("! NV Streamline : Reflex is not supported [ %s ]", sl::getResultAsStr(res));
        }
        else
        {
            sl::ReflexState state{};
            if (SL_FAILED(res, slReflexGetState(state)))
            {
                Msg("! NV Streamline : Reflex can't get the current state [ %s ]", sl::getResultAsStr(res));
                return;
            }

            if (state.lowLatencyAvailable)
            {
                m_bReflexInit = true;
                Msg("- NV Streamline : Reflex low Latency available.");

                sl::ReflexOptions reflexOptions = {};

                switch (ps_ssfx_reflex)
                {
                case 0:
                    reflexOptions.mode = sl::eOff;
                    break;
                case 1:
                    reflexOptions.mode = sl::eLowLatency;
                    break;
                case 2:
                    reflexOptions.mode = sl::eLowLatencyWithBoost;
                    break;
                }

                reflexOptions.frameLimitUs = 0; // This is in microseconds. (1000.0f / 60.0f) - 0 disable
                reflexOptions.useMarkersToOptimize = true;
                if (SL_FAILED(res, slReflexSetOptions(reflexOptions)))
                {
                    Msg("- NV Streamline : Failed to set Reflex option [ %s ]", sl::getResultAsStr(res));
                    m_bReflexInit = false;
                }
            }
            else
                m_bReflexInit = false;
        }
    }
}


void SLWrapper::SL_DLSS_Init()
{
    if (m_bDlssInit)
        return;
    

    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(HW.m_pAdapter->GetDesc(&desc)))
    {
        sl::AdapterInfo adapterInfo{};
        adapterInfo.deviceLUID = (uint8_t*)&desc.AdapterLuid;
        adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);
        if (SL_FAILED(res, slIsFeatureSupported(sl::kFeatureDLSS, adapterInfo)))
        {
            Msg("! NV Streamline : DLSS is not supported [ %s ]", sl::getResultAsStr(res));
            return;
        }
        else
        {
            if (SL_FAILED(res, Update_DLSSOptions()))
            {
                Msg("! NV Streamline : Failed to set DLSS options [ %s ]", sl::getResultAsStr(res));
                return;
            }
            else
            {
                m_bDlssInit = true;
                Msg("- NV Streamline : DLSS is available.");
            }
        }
    }
}

sl::Result SLWrapper::Update_DLSSOptions()
{
#ifdef XR_DX12_BRIDGE
    if (m_nativeDlss)
    {
        nativeDLSS.ReleaseFeature();
        nativeFailed = false;
        return m_bDlssInit ? sl::Result::eOk : sl::Result::eErrorNotInitialized;
    }
#endif
    if (!m_SLInit)
        return sl::Result::eErrorNotInitialized;
    sl::DLSSOptions dlssOptions = {};

    // Set preferred Render Presets per Perf Quality Mode. These are typically set one time
    // and established while evaluating DLSS SR Image Quality for your Application.
    // It will be set to DSSPreset::eDefault if unspecified.
    // Please Refer to section 3.12 of the DLSS Programming Guide for details.
    dlssOptions.dlaaPreset = (sl::DLSSPreset)ps_r_dlsspreset_token;
    dlssOptions.ultraQualityPreset = (sl::DLSSPreset)ps_r_dlsspreset_token;
    dlssOptions.qualityPreset = (sl::DLSSPreset)ps_r_dlsspreset_token;
    dlssOptions.balancedPreset = (sl::DLSSPreset)ps_r_dlsspreset_token;
    dlssOptions.performancePreset = (sl::DLSSPreset)ps_r_dlsspreset_token;
    dlssOptions.ultraPerformancePreset = (sl::DLSSPreset)ps_r_dlsspreset_token;

    sl::DLSSMode Mode;

    extern u32 ps_r_upscaler_qual_token;

    switch (ps_r_upscaler_qual_token)
    {
    /*case 1:
        Mode = sl::DLSSMode::eUltraQuality;
        break;*/
    case 2:
        Mode = sl::DLSSMode::eMaxQuality;
        break;
    case 3:
        Mode = sl::DLSSMode::eBalanced;
        break;
    case 4:
        Mode = sl::DLSSMode::eMaxPerformance;
        break;
    case 5:
        Mode = sl::DLSSMode::eUltraPerformance;
        break;
    default:
        Mode = sl::DLSSMode::eDLAA;
    }
    
    dlssOptions.mode = Mode;
    dlssOptions.outputWidth = Device.Target_Width;
    dlssOptions.outputHeight = Device.Target_Height;
    dlssOptions.sharpness = 0; // SR_DEPRECATED_SHARPENING
    dlssOptions.colorBuffersHDR = RImplementation.o.dx11_hdr10 ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    dlssOptions.useAutoExposure = sl::Boolean::eTrue;
    dlssOptions.alphaUpscalingEnabled = sl::Boolean::eFalse; // experimental alpha upscaling, enable to upscale alpha channel of color texture
    
    return slDLSSSetOptions(m_viewport, dlssOptions);
}

void SLWrapper::SL_DLSS_Evaluate()
{
#ifdef XR_DX12_BRIDGE
    if (m_nativeDlss)
    {
        CRenderTarget* target = RImplementation.Target;
        if (!nativeFailed && m_bDlssInit)
        {
            auto quality = ps_r_upscaler_qual_token >= 2 && ps_r_upscaler_qual_token <= 5 ?
                static_cast<dlss::Quality>(ps_r_upscaler_qual_token) : dlss::Quality::DLAA;
            auto preset = static_cast<dlss::Preset>(ps_r_dlsspreset_token);
            if (!dlss::ValidPreset(preset)) preset = dlss::Preset::Default;
            const dlss::Size render{Device.Real_Width,Device.Real_Height}, display{Device.Target_Width,Device.Target_Height};
            D3D11_TEXTURE2D_DESC output{};
            target->rt_sceneAA->pSurface->GetDesc(&output);
            if (!nativeDLSS.Ready() || nativeDLSS.RenderSize() != render || nativeDLSS.DisplaySize() != display)
                nativeFailed = !nativeDLSS.Create(quality, render, display, RImplementation.o.dx11_hdr10, preset, output.Format);
            if (!nativeFailed)
            {
                dlss::D3D11Backend::Frame frame{};
                frame.color = target->rt_Generic_0->pSurface;
                frame.depth = target->rt_tempzb->pSurface;
                frame.motion = target->rt_ssfx_motion_vectors->pSurface;
                const auto jitter = Device.HaltonJittering[Device.dwFrame % 72];
                frame.jitter = {jitter.x,-jitter.y};
                frame.frame = Device.dwFrame;
                frame.deltaMilliseconds = Device.fTimeDelta * 1000.f;
                // Scope views have independent camera histories. Reset when switching.
                static bool lastScope = false;
                static Fvector lastPosition{}, lastDirection{};
                static float lastFov = 0.f;
                static u32 lastFrame = 0;
                const bool scope = Device.m_SecondViewport.IsSVPFrame();
                frame.cameraCut = scope != lastScope || !lastFrame || Device.dwFrame <= lastFrame ||
                    lastPosition.distance_to_sqr(Device.vCameraPosition) > 64.f ||
                    lastDirection.dotproduct(Device.vCameraDirection) < .25f ||
                    _abs(lastFov - Device.fFOV) > 10.f;
                lastScope = scope;
                lastPosition = Device.vCameraPosition;
                lastDirection = Device.vCameraDirection;
                lastFov = Device.fFOV;
                lastFrame = Device.dwFrame;
                nativeFailed = !nativeDLSS.Evaluate(frame);
                if (!nativeFailed)
                {
                    nativeDLSS.CopyOutput(target->rt_sceneAA->pSurface);
                    return;
                }
            }
        }
        if (!nativeFailed) nativeFailed = true;
        // Never generate interpolated frames from a failed temporal input.
        if (auto* bridge = HW.PresentationBridge()) bridge->CancelCapturedFrame();
        // Preserve a current-frame scene rather than reuse stale DLSS output.
        if (g_FSR3Wrapper.IsAvailable()) g_FSR3Wrapper.DispatchUpscale();
        else
        {
            const FLOAT black[4]{};
            if (target->rt_sceneAA->pRT) HW.pContext->ClearRenderTargetView(target->rt_sceneAA->pRT, black);
        }
        return;
    }
#endif
    if (!m_bDlssInit || !Device.PCL_currentFrame)
    {
        Msg("! NV Streamline : SL_DLSS_Evaluate() failed due an incorrect initialization.");
        return;
    }

    sl::Constants consts = {};

    consts.mvecScale = { -1, -1 }; // Values in eMotionVectors are in pixel space
    consts.jitterOffset = { Device.HaltonJittering[Device.dwFrame % 72].x, -Device.HaltonJittering[Device.dwFrame % 72].y };

    consts.cameraNear = VIEWPORT_NEAR;
    consts.cameraFar = g_pGamePersistent->Environment().CurrentEnv->far_plane;
    consts.cameraFOV = deg2rad(Device.fFOV);
    
    // consts.cameraViewToClip
    // consts.clipToCameraView
    // consts.clipToPrevClip
    // consts.prevClipToClip
    //consts.cameraPinholeOffset = { 0.f, 0.f };
    //consts.cameraPos = { Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z };
    //consts.cameraUp = { Device.vCameraTop.x, Device.vCameraTop.y, Device.vCameraTop.z };
    //consts.cameraRight = { Device.vCameraRight.x, Device.vCameraRight.y, Device.vCameraRight.z };
    //consts.cameraFwd = { Device.vCameraDirection.x, Device.vCameraDirection.y, Device.vCameraDirection.z };
    consts.cameraMotionIncluded = sl::Boolean::eTrue;
    
    consts.cameraAspectRatio = float(Device.Real_Width) / float(Device.Real_Height);
    consts.motionVectorsInvalidValue = FLT_MIN;
    consts.depthInverted = sl::Boolean::eFalse;
    consts.motionVectors3D = sl::Boolean::eFalse;
    consts.reset = sl::Boolean::eFalse;
    //consts.motionVectorsJittered = sl::Boolean::eTrue;
    //consts.motionVectorsDilated = sl::Boolean::eTrue;
    
    consts.minRelativeLinearDepthObjectSeparation = 40;

    if (SL_FAILED(result, slSetConstants(consts, *Device.PCL_currentFrame, m_viewport)))
    {
        // Handle error, check logs
    }

    CRenderTarget* pTarget = RImplementation.Target;

    sl::Resource colorIn = { sl::ResourceType::eTex2d, pTarget->rt_Generic_0->pSurface, 0 };
    sl::Resource colorOut = { sl::ResourceType::eTex2d, pTarget->rt_sceneAA->pSurface, 0 };
    sl::Resource depth = { sl::ResourceType::eTex2d, pTarget->rt_tempzb->pSurface, 0 };
    sl::Resource mvec = { sl::ResourceType::eTex2d, pTarget->rt_ssfx_motion_vectors->pSurface, 0 };
    //sl::Resource mask = { sl::ResourceType::eTex2d, pTarget->rt_upscaled_test->pSurface, 0 };
    

    sl::Extent renderExtent{ 0, 0, Device.Real_Width, Device.Real_Height };
    sl::Extent fullExtent{ 0, 0, Device.Target_Width, Device.Target_Height };

    sl::ResourceTag colorInTag = { &colorIn, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent };
    sl::ResourceTag colorOutTag = { &colorOut, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilPresent, &fullExtent };
    sl::ResourceTag depthTag = { &depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent };
    sl::ResourceTag mvecTag = { &mvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent };

    //sl::ResourceTag maskTag = { &mask, sl::kBufferTypeDisocclusionMask, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent };
    // kBufferTypeInvalidDepthMotionHint
    // kBufferTypeAnimatedTextureHint

    // Tag
    sl::ResourceTag inputs[] = { colorInTag, colorOutTag, depthTag, mvecTag }; // maskTag
    slSetTagForFrame(*Device.PCL_currentFrame, m_viewport, inputs, _countof(inputs), HW.pContext);
    
    // Inform SL that DLSS should be injected at this point for the specific viewport
    const sl::BaseStructure* dlssinputs[] = { &m_viewport };
    if (SL_FAILED(result, slEvaluateFeature(sl::kFeatureDLSS, *Device.PCL_currentFrame, dlssinputs, _countof(dlssinputs), HW.pContext)))
    {
        Msg("! NV Streamline : Failed the DLSS evaluation [ %s ]", sl::getResultAsStr(result));
        return;
    }
}

void SLWrapper::SL_Shutdown()
{
#ifdef XR_DX12_BRIDGE
    if (m_nativeDlss)
    {
        nativeDLSS.Shutdown();
        nativeFailed = false;
        m_nativeDlss = m_bDlssInit = m_bReflexInit = false;
        return;
    }
#endif
    if (!m_SLInit)
        return;
 

    if (SL_FAILED(result, slShutdown()))
    {
        Msg("! NV Streamline : Failed to shutdown [ %s ]", sl::getResultAsStr(result));
    }
    else
    {
        Msg("- NV Streamline : Successful shutdown");
    }

    m_SLInit = false;
    m_bDlssInit = false;
    m_bReflexInit = false;
}

SLWrapper::~SLWrapper()
{
    SL_Shutdown();
}
