#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <d3d11.h>
#include <tchar.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include "../../shared/protocol.h"
#include "../core/stream_client.h"
#include "../core/usbmux_client.h"
#include "../core/vcam_writer.h"
#include "../core/video_decoder.h"
#include "../core/wifi_discovery.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

ID3D11Device*           g_pd3dDevice = nullptr;
ID3D11DeviceContext*    g_pd3dDeviceContext = nullptr;
IDXGISwapChain*         g_pSwapChain = nullptr;
bool                    g_SwapChainOccluded = false;
UINT                    g_ResizeWidth = 0, g_ResizeHeight = 0;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
    if (pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags,
        featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain,
        &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res == DXGI_ERROR_UNSUPPORTED) {
        res = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, createDeviceFlags,
            featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain,
            &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (res != S_OK) return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg) {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) return 0;
        g_ResizeWidth = (UINT)LOWORD(lParam);
        g_ResizeHeight = (UINT)HIWORD(lParam);
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

struct PreviewState {
    std::mutex mu;
    std::vector<uint8_t> bgra;
    int width = 0;
    int height = 0;
    bool dirty = false;

    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    int texW = 0;
    int texH = 0;

    void releaseGpu() {
        if (srv) { srv->Release(); srv = nullptr; }
        if (tex) { tex->Release(); tex = nullptr; }
        texW = 0;
        texH = 0;
    }

    void updateTextureIfNeeded() {
        std::vector<uint8_t> local;
        int w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!dirty || width <= 0 || height <= 0) return;
            w = width;
            h = height;
            local = bgra;
            dirty = false;
        }

        if (!tex || texW != w || texH != h) {
            releaseGpu();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = w;
            desc.Height = h;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

            if (SUCCEEDED(g_pd3dDevice->CreateTexture2D(&desc, nullptr, &tex)) && tex) {
                D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                srvDesc.Format = desc.Format;
                srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvDesc.Texture2D.MipLevels = 1;
                if (SUCCEEDED(g_pd3dDevice->CreateShaderResourceView(tex, &srvDesc, &srv))) {
                    texW = w;
                    texH = h;
                } else {
                    releaseGpu();
                }
            }
        }

        if (tex && srv) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(g_pd3dDeviceContext->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                const int srcStride = w * 4;
                if (mapped.RowPitch == static_cast<UINT>(srcStride)) {
                    std::memcpy(mapped.pData, local.data(), static_cast<size_t>(srcStride) * h);
                } else {
                    uint8_t* dst = reinterpret_cast<uint8_t*>(mapped.pData);
                    for (int y = 0; y < h; ++y) {
                        std::memcpy(dst + static_cast<size_t>(y) * mapped.RowPitch,
                                    local.data() + static_cast<size_t>(y) * srcStride,
                                    srcStride);
                    }
                }
                g_pd3dDeviceContext->Unmap(tex, 0);
            }
        }
    }
};

bool isVirtualCamRegistered() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"CLSID\\{7F3C2B10-9E4A-4C61-B2D8-54434843414D}\\InprocServer32", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        RegCloseKey(hKey);
        return true;
    }
    return false;
}

void registerVirtualCamElevated(bool unregister = false) {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    auto slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir = dir.substr(0, slash + 1);
    std::wstring axPath = dir + L"TchVirtualCam.ax";
    std::wstring args = unregister ? (L"/u /s \"" + axPath + L"\"") : (L"/s \"" + axPath + L"\"");
    ShellExecuteW(nullptr, L"runas", L"regsvr32.exe", args.c_str(), nullptr, SW_HIDE);
}

void applyModernTheme() {
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.FrameRounding = 6.0f;
    style.GrabRounding = 6.0f;
    style.ScrollbarRounding = 6.0f;
    style.FramePadding = ImVec2(10, 6);
    style.ItemSpacing = ImVec2(8, 8);

    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.08f, 0.09f, 0.11f, 1.00f);
    c[ImGuiCol_ChildBg]          = ImVec4(0.11f, 0.12f, 0.15f, 1.00f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.16f, 0.18f, 0.22f, 1.00f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.22f, 0.25f, 0.30f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.18f, 0.44f, 0.85f, 1.00f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.25f, 0.52f, 0.94f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.14f, 0.36f, 0.72f, 1.00f);
    c[ImGuiCol_Header]           = ImVec4(0.20f, 0.44f, 0.80f, 0.65f);
    c[ImGuiCol_SliderGrab]       = ImVec4(0.28f, 0.58f, 0.98f, 1.00f);
    c[ImGuiCol_CheckMark]        = ImVec4(0.32f, 0.76f, 0.98f, 1.00f);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    WNDCLASSEXW wc = { sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, hInstance, nullptr, nullptr, nullptr, nullptr, L"TchIosCamWnd", nullptr };
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"TCH iOS Cam - iPhone to PC Camera", WS_OVERLAPPEDWINDOW,
                              100, 100, 1280, 780, nullptr, nullptr, wc.hInstance, nullptr);

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        WSACleanup();
        return 1;
    }

    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    applyModernTheme();

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    tch::VcamWriter vcamWriter;
    vcamWriter.open();

    tch::VideoDecoder decoder;
    decoder.setVcamWriter(&vcamWriter);

    PreviewState preview;
    decoder.setPreviewCallback([&preview](const uint8_t* bgra, int w, int h, int stride) {
        std::lock_guard<std::mutex> lock(preview.mu);
        size_t need = static_cast<size_t>(w * 4) * h;
        preview.bgra.resize(need);
        if (stride == w * 4) {
            std::memcpy(preview.bgra.data(), bgra, need);
        } else {
            for (int y = 0; y < h; ++y) {
                std::memcpy(preview.bgra.data() + static_cast<size_t>(y) * (w * 4),
                            bgra + static_cast<size_t>(y) * stride,
                            w * 4);
            }
        }
        preview.width = w;
        preview.height = h;
        preview.dirty = true;
    });

    tch::StreamClient client(decoder);
    tch::WifiDiscovery wifiDiscovery;
    wifiDiscovery.start();

    // UI State
    int uiCodecIdx = 0; // 0=H264, 1=HEVC
    int uiResIdx = 1;   // 0=720p, 1=1080p, 2=4K
    int uiFpsIdx = 1;   // 0=30, 1=60
    int uiLensIdx = 0;  // 0=Wide, 1=UltraWide, 2=Tele, 3=Front
    int uiOrientIdx = 0;// 0=LandR, 1=LandL, 2=Portrait
    int uiBitrateMbps = 25;
    float uiZoom = 1.0f;
    bool uiTorch = false;
    bool uiMirror = false;
    char manualIp[64] = "192.168.1.";
    std::string statusBanner;

    auto sendConfigToPhone = [&]() {
        tch::CmdSetConfigPayload cfg{};
        cfg.codec = (uiCodecIdx == 1) ? static_cast<uint8_t>(tch::VideoCodec::HEVC) : static_cast<uint8_t>(tch::VideoCodec::H264);
        cfg.res_preset = static_cast<uint8_t>(uiResIdx);
        cfg.fps = (uiFpsIdx == 1) ? 60 : 30;
        cfg.lens = static_cast<uint8_t>(uiLensIdx);
        cfg.bitrate_kbps = static_cast<uint32_t>(uiBitrateMbps) * 1000;
        client.sendSetConfig(cfg);
    };

    auto sendControlToPhone = [&](bool refocus) {
        tch::CmdControlPayload ctrl{};
        ctrl.torch = uiTorch ? 1 : 0;
        ctrl.mirror = uiMirror ? 1 : 0;
        ctrl.orientation = static_cast<uint8_t>(uiOrientIdx);
        ctrl.auto_focus_trigger = refocus ? 1 : 0;
        ctrl.zoom_factor = uiZoom;
        client.sendControl(ctrl);
    };

    bool vcamRegistered = isVirtualCamRegistered();
    bool usbSvcOk = tch::UsbmuxClient::isServiceAvailable();
    std::vector<tch::UsbIosDevice> usbDevices;
    std::vector<tch::WifiIosDevice> wifiDevices;
    auto lastPoll = std::chrono::steady_clock::now() - std::chrono::seconds(5);
    bool wasConnected = false;

    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        if (g_SwapChainOccluded && g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED) {
            Sleep(10);
            continue;
        }
        g_SwapChainOccluded = false;

        if (g_ResizeWidth != 0 && g_ResizeHeight != 0) {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_ResizeWidth = g_ResizeHeight = 0;
            CreateRenderTarget();
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastPoll).count() > 2000) {
            lastPoll = now;
            vcamRegistered = isVirtualCamRegistered();
            usbSvcOk = tch::UsbmuxClient::isServiceAvailable();
            usbDevices = usbSvcOk ? tch::UsbmuxClient::listUsbDevices() : std::vector<tch::UsbIosDevice>{};
            wifiDevices = wifiDiscovery.getDevices();
        }

        tch::StreamStats stats = client.getStats();
        if (stats.connected && !wasConnected) {
            sendConfigToPhone();
            sendControlToPhone(false);
        }
        wasConnected = stats.connected;

        preview.updateTextureIfNeeded();

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("MainRoot", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);

        // Left Sidebar
        ImGui::BeginChild("Sidebar", ImVec2(320, 0), true);
        ImGui::TextColored(ImVec4(0.35f, 0.72f, 1.0f, 1.0f), "TCH iOS CAM");
        ImGui::SameLine();
        ImGui::TextDisabled("v1.0");
        ImGui::Separator();

        // Virtual Camera Status
        if (vcamRegistered) {
            ImGui::TextColored(ImVec4(0.25f, 0.88f, 0.45f, 1.0f), "Virtual Camera: READY (TCH iOS Cam)");
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "Virtual Camera: Not Registered");
            if (ImGui::Button("Register Virtual Cam (Admin)", ImVec2(-1, 0))) {
                registerVirtualCamElevated(false);
            }
        }
        ImGui::Spacing();

        // Connection Controls
        if (stats.connected) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.78f, 0.22f, 0.22f, 1.0f));
            if (ImGui::Button("Disconnect Stream", ImVec2(-1, 34))) {
                client.disconnect();
                statusBanner.clear();
            }
            ImGui::PopStyleColor();
        } else {
            ImGui::Text("USB Cable (Zero-Latency)");
            if (!usbSvcOk) {
                ImGui::TextWrapped("Apple Mobile Device Service not found. Install Apple Devices or iTunes for USB.");
            } else if (usbDevices.empty()) {
                ImGui::TextDisabled("Plug iPhone via USB & open TCH iOS Cam...");
            } else {
                for (size_t i = 0; i < usbDevices.size(); ++i) {
                    const auto& d = usbDevices[i];
                    std::string btnLabel = "Connect USB (#" + std::to_string(d.device_id) + ")##usb" + std::to_string(i);
                    if (ImGui::Button(btnLabel.c_str(), ImVec2(-1, 32))) {
                        if (!client.connectUsb(d.device_id, "USB #" + std::to_string(d.device_id))) {
                            statusBanner = "USB connect failed. Make sure TCH iOS Cam is open on iPhone.";
                        } else {
                            statusBanner.clear();
                        }
                    }
                }
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::Text("Wi-Fi (Same Network)");
            if (wifiDevices.empty()) {
                ImGui::TextDisabled("Scanning Bonjour (_tchioscam._tcp)...");
            } else {
                for (size_t i = 0; i < wifiDevices.size(); ++i) {
                    const auto& d = wifiDevices[i];
                    std::string btnLabel = "Connect " + d.name + " (" + d.ip + ")##wifi" + std::to_string(i);
                    if (ImGui::Button(btnLabel.c_str(), ImVec2(-1, 32))) {
                        if (!client.connectWifi(d.ip, d.port)) {
                            statusBanner = "Wi-Fi connect failed to " + d.ip;
                        } else {
                            statusBanner.clear();
                        }
                    }
                }
            }

            ImGui::SetNextItemWidth(195);
            ImGui::InputText("##ManualIp", manualIp, sizeof(manualIp));
            ImGui::SameLine();
            if (ImGui::Button("Connect IP", ImVec2(-1, 0))) {
                if (!client.connectWifi(manualIp, tch::DEFAULT_PORT)) {
                    statusBanner = std::string("Could not connect to ") + manualIp;
                } else {
                    statusBanner.clear();
                }
            }
        }

        if (!statusBanner.empty()) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.25f, 1.0f), "%s", statusBanner.c_str());
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        // Quality & Camera Settings
        ImGui::Text("Stream Quality");
        bool cfgChanged = false;
        const char* resItems[] = { "720p (HD)", "1080p (Full HD)", "4K (2160p)" };
        if (ImGui::Combo("Resolution", &uiResIdx, resItems, 3)) cfgChanged = true;

        const char* fpsItems[] = { "30 FPS", "60 FPS" };
        if (ImGui::Combo("Frame Rate", &uiFpsIdx, fpsItems, 2)) cfgChanged = true;

        const char* codecItems[] = { "H.264 (Universal)", "HEVC (H.265)" };
        if (ImGui::Combo("Codec", &uiCodecIdx, codecItems, 2)) cfgChanged = true;

        if (ImGui::SliderInt("Bitrate (Mbps)", &uiBitrateMbps, 5, 60)) cfgChanged = true;

        ImGui::Spacing();
        ImGui::Text("iPhone Camera");
        const char* lensItems[] = { "1x Wide (Main)", "0.5x Ultra-Wide", "Telephoto", "Front Selfie" };
        if (ImGui::Combo("Lens", &uiLensIdx, lensItems, 4)) cfgChanged = true;

        if (cfgChanged && stats.connected) {
            sendConfigToPhone();
        }

        bool ctrlChanged = false;
        const char* orientItems[] = { "Landscape Right", "Landscape Left", "Portrait" };
        if (ImGui::Combo("Orientation", &uiOrientIdx, orientItems, 3)) ctrlChanged = true;
        if (ImGui::SliderFloat("Zoom", &uiZoom, 1.0f, 5.0f, "%.1fx")) ctrlChanged = true;
        if (ImGui::Checkbox("Torch (Flash)", &uiTorch)) ctrlChanged = true;
        ImGui::SameLine();
        if (ImGui::Checkbox("Mirror", &uiMirror)) ctrlChanged = true;

        bool refocus = ImGui::Button("Auto-Focus Center", ImVec2(-1, 0));
        if ((ctrlChanged || refocus) && stats.connected) {
            sendControlToPhone(refocus);
        }

        ImGui::EndChild();

        ImGui::SameLine();

        // Right Preview Area
        ImGui::BeginChild("PreviewPane", ImVec2(0, 0), true);
        if (stats.connected) {
            const char* modeStr = (stats.mode == tch::ConnectionMode::Usb) ? "USB CABLE" : "WI-FI";
            ImGui::TextColored(ImVec4(0.30f, 0.90f, 0.45f, 1.0f), "[%s]", modeStr);
            ImGui::SameLine();
            ImGui::Text("%s | %dx%d | %.1f fps | %.1f Mbps | RTT %.1f ms | %s | Bat %d%%",
                        stats.device_name.empty() ? "iPhone" : stats.device_name.c_str(),
                        stats.width, stats.height, stats.measured_fps, stats.mbps, stats.rtt_ms,
                        stats.hw_decode ? "GPU (D3D11VA)" : "CPU",
                        stats.battery_pct);
        } else {
            ImGui::TextDisabled("Disconnected - Open TCH iOS Cam on iPhone and connect via USB or Wi-Fi.");
        }
        ImGui::Separator();

        ImVec2 avail = ImGui::GetContentRegionAvail();
        if (stats.connected && preview.srv && preview.texW > 0 && preview.texH > 0) {
            float texAspect = static_cast<float>(preview.texW) / static_cast<float>(preview.texH);
            float boxAspect = avail.x / std::max(1.0f, avail.y);
            ImVec2 drawSize = avail;
            if (boxAspect > texAspect) {
                drawSize.x = avail.y * texAspect;
            } else {
                drawSize.y = avail.x / texAspect;
            }
            ImVec2 curPos = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(curPos.x + (avail.x - drawSize.x) * 0.5f,
                                       curPos.y + (avail.y - drawSize.y) * 0.5f));
            ImGui::Image(reinterpret_cast<ImTextureID>(preview.srv), drawSize);
        } else {
            ImVec2 curPos = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(curPos.x + avail.x * 0.32f, curPos.y + avail.y * 0.46f));
            ImGui::TextDisabled("Waiting for video stream...");
        }
        ImGui::EndChild();

        ImGui::End();

        ImGui::Render();
        const float clearColor[4] = { 0.08f, 0.09f, 0.11f, 1.00f };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        HRESULT hr = g_pSwapChain->Present(1, 0);
        g_SwapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);
    }

    client.disconnect();
    wifiDiscovery.stop();
    vcamWriter.close();
    preview.releaseGpu();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    WSACleanup();
    return 0;
}
