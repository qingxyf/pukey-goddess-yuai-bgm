#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shobjidl.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_dx12.h"

#include "overlay_ui.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

enum class GfxApi {
    None,
    D3D11,
    D3D12
};

struct D3D12FrameCtx {
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12Resource* backBuffer = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle{};
    UINT64 fenceValue = 0;
};

static OverlayCallbacks g_Cb;
static std::atomic<bool> g_Initialized{ false };
static std::atomic<bool> g_ShuttingDown{ false };
static std::atomic<bool> g_VisibleNow{ false };
static std::atomic<bool> g_FileDialogOpen{ false };
static std::atomic<bool> g_AnySliderActive{ false };

// Current panel bounds in client pixels (updated every frame in Present)
static std::mutex g_RectMutex;
static std::recursive_mutex g_ImGuiMutex;
static float g_PanelX = 0.0f, g_PanelY = 0.0f, g_PanelW = 0.0f, g_PanelH = 0.0f;

// Window & WndProc
static HWND g_Hwnd = nullptr;
static std::atomic<HWND> g_AtomicHwnd{ nullptr };
static WNDPROC g_OrigWndProc = nullptr;

// Graphics state
static GfxApi g_Api = GfxApi::None;
static bool g_ImGuiReady = false;
static std::vector<uint8_t> g_FontData;
static ImVector<ImWchar> g_GlyphRanges;
static ImFont* g_FontMain = nullptr;
static float g_LastFontPx = 0.0f;
static std::atomic<bool> g_FontTried{ false };

// DX11 objects
static ID3D11Device* g_D3D11Device = nullptr;
static ID3D11DeviceContext* g_D3D11Ctx = nullptr;
static ID3D11RenderTargetView* g_D3D11Rtv = nullptr;

// DX12 objects
static ID3D12Device* g_D3D12Device = nullptr;
static std::atomic<ID3D12Device*> g_SwapChainDevice12{ nullptr };
static std::atomic<ID3D12CommandQueue*> g_D3D12Queue{ nullptr };
static ID3D12DescriptorHeap* g_D3D12RtvHeap = nullptr;
static ID3D12DescriptorHeap* g_D3D12SrvHeap = nullptr;
static ID3D12GraphicsCommandList* g_D3D12CmdList = nullptr;
static ID3D12Fence* g_D3D12Fence = nullptr;
static HANDLE g_D3D12FenceEvent = nullptr;
static UINT64 g_D3D12NextFenceVal = 1;
static std::vector<D3D12FrameCtx> g_D3D12Frames;

// Hook function types & trampolines
using FnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using FnResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using FnExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

static FnPresent g_OrigPresent = nullptr;
static FnResizeBuffers g_OrigResizeBuffers = nullptr;
static FnExecuteCommandLists g_OrigExecuteCommandLists = nullptr;

static void LogOverlay(const char* msg) {
    if (g_Cb.logInfo) {
        g_Cb.logInfo(msg);
    }
}

// ============================================================================
// File Picker on Dedicated STA Thread (IFileOpenDialog + GetOpenFileNameW fallback)
// ============================================================================
static void OpenAudioFilePickerAsync(int slotIdx) {
    if (g_FileDialogOpen.exchange(true)) {
        return;
    }

    std::thread([slotIdx]() {
        std::wstring chosenPath;
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        bool comInit = SUCCEEDED(hrCom);

        bool dialogShown = false;
        IFileOpenDialog* dlg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) && dlg) {
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts))) {
                dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
            }
            const COMDLG_FILTERSPEC filters[] = {
                { L"\u5e38\u89c1\u97f3\u9891 (*.mp3;*.wav;*.flac;*.ogg;*.m4a;*.aac;*.wma;*.mp4;*.webm)", L"*.mp3;*.wav;*.flac;*.ogg;*.m4a;*.aac;*.wma;*.mp4;*.webm" },
                { L"MP3 / WAV / FLAC / OGG", L"*.mp3;*.wav;*.flac;*.ogg" },
                { L"\u6240\u6709\u6587\u4ef6 (*.*)", L"*.*" },
            };
            dlg->SetFileTypes(static_cast<UINT>(std::size(filters)), filters);
            dlg->SetFileTypeIndex(1);
            dlg->SetTitle(L"\u9009\u62e9\u672c\u5730\u97f3\u9891\u66ff\u6362 BGM");

            // Pass nullptr owner to avoid cross-thread modal deadlock / hidden window behind UE fullscreen
            HRESULT hrShow = dlg->Show(nullptr);
            dialogShown = true;
            if (SUCCEEDED(hrShow)) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                    PWSTR rawPath = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) && rawPath) {
                        chosenPath = rawPath;
                        CoTaskMemFree(rawPath);
                    }
                    item->Release();
                }
            }
            dlg->Release();
        }

        if (!dialogShown) {
            std::vector<wchar_t> fileBuf(4096, L'\0');
            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = nullptr;
            ofn.lpstrFilter =
                L"\u5e38\u89c1\u97f3\u9891 (*.mp3;*.wav;*.flac;*.ogg;*.m4a;*.aac;*.wma;*.mp4;*.webm)\0*.mp3;*.wav;*.flac;*.ogg;*.m4a;*.aac;*.wma;*.mp4;*.webm\0"
                L"\u6240\u6709\u6587\u4ef6 (*.*)\0*.*\0\0";
            ofn.lpstrFile = fileBuf.data();
            ofn.nMaxFile = static_cast<DWORD>(fileBuf.size());
            ofn.lpstrTitle = L"\u9009\u62e9\u672c\u5730\u97f3\u9891\u66ff\u6362 BGM";
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;

            if (GetOpenFileNameW(&ofn) && fileBuf[0] != L'\0') {
                chosenPath = fileBuf.data();
            }
        }

        if (!chosenPath.empty() && g_Cb.onTrackFileChanged) {
            g_Cb.onTrackFileChanged(slotIdx, chosenPath);
        }

        if (comInit) {
            CoUninitialize();
        }
        g_FileDialogOpen.store(false);
    }).detach();
}

// ============================================================================
// WndProc Hook (captures input ONLY inside our 3-row Sound Settings panel)
// ============================================================================
static bool IsPointInPanel(float x, float y) {
    std::lock_guard<std::mutex> lock(g_RectMutex);
    const float pad = 6.0f;
    return (x >= g_PanelX - pad && x <= g_PanelX + g_PanelW + pad &&
            y >= g_PanelY - pad && y <= g_PanelY + g_PanelH + pad);
}

static LRESULT CALLBACK Hook_WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    try {
        if (g_Cb.onGameThreadSync) {
            g_Cb.onGameThreadSync();
        }
        if (g_FileDialogOpen.load()) {
            if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
                return 0;
            }
        }

        if (g_ImGuiReady && g_VisibleNow.load()) {
            // Always forward to ImGui under recursive_mutex (never held across CallWindowProcW)
            {
                std::lock_guard<std::recursive_mutex> lock(g_ImGuiMutex);
                if (g_ImGuiReady) {
                    ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
                }
            }

            if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
                float mx = static_cast<float>(GET_X_LPARAM(lParam));
                float my = static_cast<float>(GET_Y_LPARAM(lParam));

                if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
                    POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                    ScreenToClient(hWnd, &pt);
                    mx = static_cast<float>(pt.x);
                    my = static_cast<float>(pt.y);
                }

                if (g_AnySliderActive.load() || IsPointInPanel(mx, my)) {
                    // Swallow click/drag/wheel events inside our 3-row box so game UI doesn't double-react
                    if (msg != WM_MOUSEMOVE) {
                        return 0;
                    }
                }
            }
        }
    } catch (...) {
        LogOverlay("ERROR: Exception caught in Hook_WndProc");
    }

    return CallWindowProcW(g_OrigWndProc, hWnd, msg, wParam, lParam);
}

// ============================================================================
// Built-in Game Font Loader (MiSans-Demibold.ufont from mounted PAK)
// ============================================================================
static bool IsValidSfntBuffer(const uint8_t* p, size_t size) {
    if (!p || size < 64) return false;
    auto be16 = [](const uint8_t* b) -> uint16_t { return static_cast<uint16_t>((uint16_t(b[0]) << 8) | b[1]); };
    auto be32 = [](const uint8_t* b) -> uint32_t {
        return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | uint32_t(b[3]);
    };

    size_t fontOff = 0;
    if (p[0] == 't' && p[1] == 't' && p[2] == 'c' && p[3] == 'f') {
        const uint32_t ver = be32(p + 4);
        const uint32_t numFonts = be32(p + 8);
        if ((ver != 0x00010000u && ver != 0x00020000u) || numFonts == 0 || numFonts > 64) return false;
        fontOff = be32(p + 12);
        if (fontOff + 16 > size) return false;
    }

    const uint8_t* f = p + fontOff;
    const size_t rem = size - fontOff;
    const bool isSfnt =
        (f[0] == 0x00 && f[1] == 0x01 && f[2] == 0x00 && f[3] == 0x00) ||
        (f[0] == 'O'  && f[1] == 'T'  && f[2] == 'T'  && f[3] == 'O')  ||
        (f[0] == 't'  && f[1] == 'r'  && f[2] == 'u'  && f[3] == 'e')  ||
        (f[0] == '1'  && f[1] == 0x00 && f[2] == 0x00 && f[3] == 0x00);
    if (!isSfnt) return false;

    const uint16_t numTables = be16(f + 4);
    if (numTables < 4 || numTables > 128) return false;
    if (12u + static_cast<size_t>(numTables) * 16u > rem) return false;

    bool hasCmap = false, hasHead = false, hasHhea = false;
    for (uint16_t i = 0; i < numTables; ++i) {
        const uint8_t* rec = f + 12u + static_cast<size_t>(i) * 16u;
        const uint32_t tOff = be32(rec + 8);
        const uint32_t tLen = be32(rec + 12);
        if (static_cast<uint64_t>(tOff) + static_cast<uint64_t>(tLen) > size) return false;
        if (rec[0] == 'c' && rec[1] == 'm' && rec[2] == 'a' && rec[3] == 'p') hasCmap = true;
        if (rec[0] == 'h' && rec[1] == 'e' && rec[2] == 'a' && rec[3] == 'd') hasHead = true;
        if (rec[0] == 'h' && rec[1] == 'h' && rec[2] == 'e' && rec[3] == 'a') hasHhea = true;
    }
    return hasCmap && hasHead && hasHhea;
}

static bool ReadFileBytes(const char* path, std::vector<uint8_t>& out) {
    out.clear();
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f) return false;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    if (sz <= 64 || sz > 64 * 1024 * 1024) {
        std::fclose(f);
        return false;
    }
    std::fseek(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(sz));
    size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    if (got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

static void LoadBuiltInGameFont(float fontPx) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    g_FontMain = nullptr;

    if (!g_FontTried.exchange(true)) {
        std::vector<uint8_t> pakFont;
        if (g_Cb.loadBuiltInFont && g_Cb.loadBuiltInFont(pakFont) && IsValidSfntBuffer(pakFont.data(), pakFont.size())) {
            g_FontData = std::move(pakFont);
            LogOverlay("Loaded validated built-in MiSans-Demibold.ufont directly from game PAK!");
        } else {
            g_FontData.clear();
            LogOverlay("PAK font unavailable or invalid SFNT; loading validated Windows Chinese font fallback.");
        }
    }

    // Build compact, fast, crisp Chinese + UI glyph ranges (avoids massive 8K atlas hitch)
    g_GlyphRanges.clear();
    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
    builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    builder.AddText("\u670b\u53cb\u7684\u9152\u96e8\u7231\u5492\u672f\u56de\u6218\u6b7b\u706d\u56de\u6e38"
                    "\u5173\u7fbd\u4e4b\u6b4c\u6b7b\u4ea1\u65f6\u957f\u79d2"
                    "\u9608\u503c\u5f3a\u5ea6\u66f4\u6362\u9009\u66f2\u4e0a\u4f20\u8fd8\u539f"
                    "\u5de6\u952e\u53f3\u952e\u9009\u62e9\u672c\u5730\u97f3\u9891"
                    "\u6062\u590d\u5185\u7f6e\u9ed8\u8ba4\u6b4c\u66f2\uff1a\u300c\u300d\u300a\u300b"
                    "\u52a0\u8f7d\u89e3\u7801\u5931\u8d25\u4e0d\u652f\u6301\u6b64\u683c\u5f0f"
                    "\u7f51\u6613\u4e91\u9177\u72d7\u97f3\u4e50\u52a0\u5bc6\u8bf7\u5148\u8f6c\u4e3a"
                    "\u6587\u4ef6\u4e0d\u5b58\u5728\u6216\u65e0\u6cd5\u8bfb\u53d6\u4e3a\u7a7a\u635f\u574f\u8fc7\u5927\u5df2\u4f7f\u7528");
    builder.BuildRanges(&g_GlyphRanges);

    ImFontConfig cfg{};
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    cfg.PixelSnapH = true;
    cfg.FontDataOwnedByAtlas = false;

    const ImWchar* ranges = g_GlyphRanges.empty() ? io.Fonts->GetGlyphRangesDefault() : g_GlyphRanges.Data;

    if (IsValidSfntBuffer(g_FontData.data(), g_FontData.size())) {
        g_FontMain = io.Fonts->AddFontFromMemoryTTF(
            g_FontData.data(),
            static_cast<int>(g_FontData.size()),
            fontPx,
            &cfg,
            ranges
        );
    }

    if (!g_FontMain) {
        const char* fallbacks[] = {
            "C:\\Windows\\Fonts\\msyhbd.ttc",
            "C:\\Windows\\Fonts\\msyh.ttc",
            "C:\\Windows\\Fonts\\simhei.ttf"
        };
        for (const char* path : fallbacks) {
            std::vector<uint8_t> sysFont;
            if (ReadFileBytes(path, sysFont) && IsValidSfntBuffer(sysFont.data(), sysFont.size())) {
                g_FontData = std::move(sysFont);
                g_FontMain = io.Fonts->AddFontFromMemoryTTF(
                    g_FontData.data(),
                    static_cast<int>(g_FontData.size()),
                    fontPx,
                    &cfg,
                    ranges
                );
                if (g_FontMain) break;
            }
        }
    }

    if (!g_FontMain) {
        g_FontMain = io.Fonts->AddFontDefault();
    }

    g_LastFontPx = fontPx;
}

// ============================================================================
// Custom Game-Matched Widgets (Stepper Arrows, Teal Slider, Vector Speaker)
// ============================================================================
static bool DrawArrowButton(ImDrawList* dl, const char* id, ImVec2 center, float size, bool rightDir, bool hoveredHighlight) {
    ImVec2 tl(center.x - size * 0.7f, center.y - size * 0.7f);
    ImGui::SetCursorScreenPos(tl);
    ImGui::InvisibleButton(id, ImVec2(size * 1.4f, size * 1.4f));
    bool hovered = ImGui::IsItemHovered();
    bool clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);

    ImU32 col = hovered ? IM_COL32(230, 30, 100, 255)
                        : (hoveredHighlight ? IM_COL32(255, 255, 255, 255) : IM_COL32(235, 235, 240, 235));

    float halfH = size * 0.44f;
    float halfW = size * 0.38f;
    if (rightDir) {
        dl->AddTriangleFilled(
            ImVec2(center.x - halfW, center.y - halfH),
            ImVec2(center.x - halfW, center.y + halfH),
            ImVec2(center.x + halfW, center.y),
            col
        );
    } else {
        dl->AddTriangleFilled(
            ImVec2(center.x + halfW, center.y - halfH),
            ImVec2(center.x + halfW, center.y + halfH),
            ImVec2(center.x - halfW, center.y),
            col
        );
    }
    return clicked;
}

static bool DrawGameStyleSlider(ImDrawList* dl, const char* id, ImVec2 pos, float width, float height, float& normVal, bool& outActive) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton(id, ImVec2(width, height));
    bool active = ImGui::IsItemActive();
    bool hovered = ImGui::IsItemHovered();
    outActive = active;

    bool changed = false;
    if (active) {
        float mouseX = ImGui::GetIO().MousePos.x;
        float n = std::clamp((mouseX - pos.x) / std::max(1.0f, width), 0.0f, 1.0f);
        if (std::fabs(n - normVal) > 0.0005f) {
            normVal = n;
            changed = true;
        }
    }

    float cy = pos.y + height * 0.5f;
    float trackH = std::max(3.0f, height * 0.16f);
    float fillW = width * std::clamp(normVal, 0.0f, 1.0f);

    // Track background (subtle grey)
    dl->AddRectFilled(
        ImVec2(pos.x, cy - trackH * 0.5f),
        ImVec2(pos.x + width, cy + trackH * 0.5f),
        IM_COL32(110, 112, 122, 190),
        trackH * 0.5f
    );
    // Filled track (crisp white, matching screenshot's white bar)
    if (fillW > 1.0f) {
        dl->AddRectFilled(
            ImVec2(pos.x, cy - trackH * 0.5f),
            ImVec2(pos.x + fillW, cy + trackH * 0.5f),
            IM_COL32(245, 245, 248, 255),
            trackH * 0.5f
        );
    }

    // Rectangular teal thumb matching game's #16A37F slider handle
    float thumbW = std::max(7.0f, height * 0.34f);
    float thumbH = std::max(12.0f, height * 0.62f);
    float tx = pos.x + fillW;
    ImU32 thumbCol = (active || hovered) ? IM_COL32(34, 212, 162, 255) : IM_COL32(22, 168, 128, 255);
    dl->AddRectFilled(
        ImVec2(tx - thumbW * 0.5f, cy - thumbH * 0.5f),
        ImVec2(tx + thumbW * 0.5f, cy + thumbH * 0.5f),
        thumbCol,
        2.0f
    );

    return changed;
}

static bool DrawSpeakerButton(ImDrawList* dl, const char* id, ImVec2 center, float boxSize, bool enabled) {
    ImVec2 tl(center.x - boxSize * 0.5f, center.y - boxSize * 0.5f);
    ImGui::SetCursorScreenPos(tl);
    ImGui::InvisibleButton(id, ImVec2(boxSize, boxSize));
    bool hovered = ImGui::IsItemHovered();
    bool clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);

    if (hovered) {
        dl->AddRectFilled(tl, ImVec2(tl.x + boxSize, tl.y + boxSize), IM_COL32(230, 30, 100, 48), 5.0f);
        dl->AddRect(tl, ImVec2(tl.x + boxSize, tl.y + boxSize), IM_COL32(230, 30, 100, 210), 5.0f, 0, 1.5f);
    }

    float r = boxSize * 0.34f;
    ImU32 iconCol = enabled ? IM_COL32(245, 245, 250, 255) : IM_COL32(130, 132, 142, 220);

    // Speaker rear box
    float bx0 = center.x - r * 0.85f;
    float bx1 = center.x - r * 0.32f;
    float by0 = center.y - r * 0.38f;
    float by1 = center.y + r * 0.38f;
    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), iconCol, 1.0f);

    // Speaker cone (quad)
    float cx1 = center.x + r * 0.22f;
    dl->AddQuadFilled(
        ImVec2(bx1, by0),
        ImVec2(cx1, center.y - r * 0.82f),
        ImVec2(cx1, center.y + r * 0.82f),
        ImVec2(bx1, by1),
        iconCol
    );

    if (enabled) {
        // Two sound wave arcs
        ImU32 waveCol = hovered ? IM_COL32(34, 212, 162, 255) : IM_COL32(22, 185, 140, 245);
        float stroke = std::max(1.8f, boxSize * 0.065f);
        dl->PathArcTo(ImVec2(cx1, center.y), r * 0.48f, -0.78f, 0.78f, 12);
        dl->PathStroke(waveCol, 0, stroke);
        dl->PathArcTo(ImVec2(cx1, center.y), r * 0.82f, -0.82f, 0.82f, 14);
        dl->PathStroke(waveCol, 0, stroke);
    } else {
        // Bold diagonal slash for muted state
        float slashR = r * 0.92f;
        float stroke = std::max(2.4f, boxSize * 0.09f);
        // Dark outline under slash for crispness
        dl->AddLine(
            ImVec2(center.x - slashR, center.y - slashR),
            ImVec2(center.x + slashR, center.y + slashR),
            IM_COL32(10, 10, 14, 220),
            stroke + 2.0f
        );
        dl->AddLine(
            ImVec2(center.x - slashR, center.y - slashR),
            ImVec2(center.x + slashR, center.y + slashR),
            IM_COL32(235, 45, 105, 255),
            stroke
        );
    }

    return clicked;
}

// ============================================================================
// Render the 3 Custom BGM Rows Inside the Sound Settings Panel
// ============================================================================
static float ComputeTargetFontPx(HWND hwnd, UINT fallbackH) {
    RECT rc{};
    float h = static_cast<float>(fallbackH);
    if (hwnd && GetClientRect(hwnd, &rc) && (rc.bottom - rc.top) > 100) {
        h = static_cast<float>(rc.bottom - rc.top);
    }
    // Crisp native-proportioned font size for 4 rows fitting cleanly between 背景音乐 and 确定
    return std::clamp(h * 0.0265f, 16.0f, 46.0f);
}

static bool DrawActionPillButton(ImDrawList* dl, const char* id, ImVec2 pos, ImVec2 size, const char* label, bool accent, float scale) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton(id, size);
    bool hovered = ImGui::IsItemHovered();
    bool clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);

    ImU32 fillCol = hovered
        ? IM_COL32(230, 30, 100, 210)
        : (accent ? IM_COL32(26, 78, 68, 225) : IM_COL32(36, 38, 48, 225));
    ImU32 borderCol = hovered
        ? IM_COL32(255, 110, 160, 255)
        : (accent ? IM_COL32(34, 185, 145, 220) : IM_COL32(100, 104, 120, 190));
    ImU32 textCol = hovered ? IM_COL32(255, 255, 255, 255) : IM_COL32(238, 240, 246, 255);

    const float rounding = 4.0f * scale;
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), fillCol, rounding);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), borderCol, rounding, 0, std::max(1.0f, 1.2f * scale));

    ImVec2 tSz = ImGui::CalcTextSize(label);
    ImVec2 tPos(pos.x + (size.x - tSz.x) * 0.5f, pos.y + (size.y - tSz.y) * 0.5f);
    dl->AddText(tPos, textCol, label);
    return clicked;
}

static void RenderSoundSettingsRows(float drawW, float drawH) {
    // Align directly to Unreal Engine's Sound Settings panel (4 rows: 3 threshold BGM + 1 death BGM):
    //   Left edge matches 总音量/背景音乐 (0.079), Right edge matches 音效/语音 (0.921)
    //   Top starts cleanly below 背景音乐 (0.553), Bottom stays cleanly above 确定 (0.7375)
    const float panelX = drawW * 0.079f;
    const float panelW = drawW * 0.842f;
    const float panelY = drawH * 0.563f;
    const float panelH = drawH * 0.165f;
    const float scale  = drawH / 1080.0f;

    {
        std::lock_guard<std::mutex> lock(g_RectMutex);
        g_PanelX = panelX;
        g_PanelY = panelY;
        g_PanelW = panelW;
        g_PanelH = panelH;
    }

    ImGui::SetNextWindowPos(ImVec2(panelX, panelY), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(panelW, panelH), ImGuiCond_Always);

    ImGuiWindowFlags winFlags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoSavedSettings;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    if (g_FontMain) ImGui::PushFont(g_FontMain);

    bool anySliderNow = false;
    if (ImGui::Begin("##YuaiSoundRows", nullptr, winFlags)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ModSettings cur = g_Cb.getSettings ? g_Cb.getSettings() : ModSettings{};

        const float rowGap = std::max(4.0f, panelH * 0.036f);
        const float rowH   = (panelH - rowGap * static_cast<float>(kTrackCount - 1)) / static_cast<float>(kTrackCount);
        const float padX   = 14.0f * scale;
        const float fontH  = ImGui::GetTextLineHeight();

        // Column widths proportional to panelW
        const float colNameW   = panelW * 0.360f;
        const float colThreshW = panelW * 0.285f;
        const float colDbW     = panelW * 0.290f;
        const float colSpkW    = panelW - colNameW - colThreshW - colDbW;

        const float maxPctW = ImGui::CalcTextSize("100%").x;
        const float maxDbW  = ImGui::CalcTextSize("-24dB").x;

        const ImVec2 mousePos = ImGui::GetIO().MousePos;

        for (int i = 0; i < kTrackCount; ++i) {
            const TrackSlotConfig& tr = cur.tracks[i];
            const float rx = panelX;
            const float ry = panelY + i * (rowH + rowGap);
            const ImVec2 rMin(rx, ry);
            const ImVec2 rMax(rx + panelW, ry + rowH);

            const bool rowHovered = (mousePos.x >= rMin.x && mousePos.x <= rMax.x &&
                                     mousePos.y >= rMin.y && mousePos.y <= rMax.y);

            // Row pill background matching game's native volume rows
            ImU32 bgCol = tr.enabled ? IM_COL32(8, 8, 12, 232) : IM_COL32(8, 8, 12, 165);
            dl->AddRectFilled(rMin, rMax, bgCol, 5.0f * scale);
            ImU32 borderCol = rowHovered ? IM_COL32(230, 30, 100, 255) : IM_COL32(62, 62, 74, 145);
            float borderThick = rowHovered ? std::max(2.0f, 2.2f * scale) : std::max(1.0f, 1.0f * scale);
            dl->AddRect(rMin, rMax, borderCol, 5.0f * scale, 0, borderThick);

            const float textY   = ry + (rowH - fontH) * 0.5f;
            const ImU32 textCol = tr.enabled ? IM_COL32(248, 248, 252, 255) : IM_COL32(145, 145, 155, 220);
            const ImU32 labelCol = tr.enabled ? IM_COL32(212, 214, 224, 245) : IM_COL32(130, 132, 142, 200);

            // ---- Column 1: Song Name + Visible Local Audio Upload / Reset Buttons ----
            {
                const bool hasCustom = !tr.customFilePath.empty();
                const char* pickLabel  = "\u9009\u66f2"; // 选曲
                const char* resetLabel = "\u8fd8\u539f"; // 还原

                const float btnH = std::max(fontH + 4.0f * scale, rowH * 0.72f);
                const float btnY = ry + (rowH - btnH) * 0.5f;
                const float pickW  = ImGui::CalcTextSize(pickLabel).x + 18.0f * scale;
                const float resetW = hasCustom ? (ImGui::CalcTextSize(resetLabel).x + 14.0f * scale) : 0.0f;
                const float gapBtn = 6.0f * scale;

                float rightEdge = rx + colNameW - padX * 0.8f;
                float resetX = rightEdge - resetW;
                float pickX  = hasCustom ? (resetX - gapBtn - pickW) : (rightEdge - pickW);

                // Clickable song name region (also opens file picker; right-click resets)
                const float nameX = rx + padX * 0.85f;
                const float nameW = std::max(36.0f, pickX - gapBtn - nameX);

                char nameId[32]{};
                std::snprintf(nameId, sizeof(nameId), "##SongName_%d", i);
                ImGui::SetCursorScreenPos(ImVec2(nameX, ry + 2.0f * scale));
                ImGui::InvisibleButton(nameId, ImVec2(nameW, rowH - 4.0f * scale));
                bool nameHovered = ImGui::IsItemHovered();
                if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                    OpenAudioFilePickerAsync(i);
                } else if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                    if (g_Cb.onTrackFileChanged) {
                        g_Cb.onTrackFileChanged(i, L"");
                    }
                }

                std::string dispUtf8 = WideToUtf8(GetDisplayNameForTrack(tr));
                const bool hasErr = !tr.loadErrorUtf8.empty();
                std::string shownText = hasErr ? ("[\u5931\u8d25] " + tr.loadErrorUtf8) : dispUtf8;
                ImU32 nameCol = hasErr
                    ? IM_COL32(255, 118, 98, 255)
                    : (nameHovered ? IM_COL32(255, 165, 195, 255) : textCol);
                dl->PushClipRect(ImVec2(nameX, ry), ImVec2(nameX + nameW, ry + rowH), true);
                dl->AddText(ImVec2(nameX, textY), nameCol, shownText.c_str());
                dl->PopClipRect();

                if (nameHovered) {
                    ImGui::BeginTooltip();
                    ImGui::TextUnformatted(dispUtf8.c_str());
                    if (hasErr) {
                        ImGui::TextColored(ImVec4(1.0f, 0.48f, 0.38f, 1.0f), "\u52a0\u8f7d\u5931\u8d25\uff1a%s", tr.loadErrorUtf8.c_str());
                    }
                    ImGui::TextUnformatted("\u5de6\u952e\uff1a\u9009\u62e9\u672c\u5730\u97f3\u9891 (mp3 / wav / flac / ogg / m4a / mp4)");
                    ImGui::TextUnformatted("\u53f3\u952e\uff1a\u6062\u590d\u5185\u7f6e\u9ed8\u8ba4\u6b4c\u66f2");
                    ImGui::EndTooltip();
                }

                // Always-visible "选曲" button
                char pickId[32]{};
                std::snprintf(pickId, sizeof(pickId), "##PickBtn_%d", i);
                if (DrawActionPillButton(dl, pickId, ImVec2(pickX, btnY), ImVec2(pickW, btnH), pickLabel, true, scale)) {
                    OpenAudioFilePickerAsync(i);
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::TextUnformatted("\u4ece\u7535\u8111\u9009\u62e9\u672c\u5730\u97f3\u9891\u66ff\u6362 (mp3 / wav / flac / m4a / ogg)");
                    ImGui::EndTooltip();
                }

                // Compact "还原" button when custom audio file is active
                if (hasCustom) {
                    char resetId[32]{};
                    std::snprintf(resetId, sizeof(resetId), "##ResetBtn_%d", i);
                    if (DrawActionPillButton(dl, resetId, ImVec2(resetX, btnY), ImVec2(resetW, btnH), resetLabel, false, scale)) {
                        if (g_Cb.onTrackFileChanged) {
                            g_Cb.onTrackFileChanged(i, L"");
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::TextUnformatted("\u6062\u590d\u5185\u7f6e\u9ed8\u8ba4\u6b4c\u66f2");
                        ImGui::EndTooltip();
                    }
                }
            }

            // Subtle vertical divider
            dl->AddLine(
                ImVec2(rx + colNameW, ry + rowH * 0.20f),
                ImVec2(rx + colNameW, ry + rowH * 0.80f),
                IM_COL32(90, 92, 104, 120),
                1.0f
            );

            // ---- Column 2: Threshold Percent (5% .. 100%) OR Death Duration (5s .. 60s) ----
            {
                const bool isDeathRow = (i == kDeathTrackIndex);
                const float cx = rx + colNameW + padX * 0.75f;
                const char* lbl = isDeathRow ? "\u6b7b\u4ea1" : "\u9608\u503c"; // 死亡 / 阈值
                dl->AddText(ImVec2(cx, textY), isDeathRow ? IM_COL32(255, 130, 165, 250) : labelCol, lbl);
                const float lblW = ImGui::CalcTextSize(lbl).x;

                char valBuf[32]{};
                if (isDeathRow) {
                    std::snprintf(valBuf, sizeof(valBuf), "%ds", tr.thresholdPercent);
                } else {
                    std::snprintf(valBuf, sizeof(valBuf), "%d%%", tr.thresholdPercent);
                }
                const float valX = cx + lblW + 8.0f * scale;
                dl->AddText(ImVec2(valX, textY), textCol, valBuf);

                const float arrowSz    = std::max(11.0f, rowH * 0.44f);
                const float leftArrowX = valX + maxPctW + 10.0f * scale + arrowSz * 0.5f;
                const float rightArrowX = rx + colNameW + colThreshW - padX * 0.75f - arrowSz * 0.5f;
                const float sliderX    = leftArrowX + arrowSz * 0.85f;
                const float sliderW    = std::max(36.0f, rightArrowX - arrowSz * 0.85f - sliderX);
                const float midY       = ry + rowH * 0.5f;

                char idL[32]{}, idR[32]{}, idS[32]{};
                std::snprintf(idL, sizeof(idL), "##ThL_%d", i);
                std::snprintf(idR, sizeof(idR), "##ThR_%d", i);
                std::snprintf(idS, sizeof(idS), "##ThS_%d", i);

                const int minVal = 5;
                const int maxVal = isDeathRow ? 60 : 100;
                const int step   = isDeathRow ? 1 : 5;

                int newVal = tr.thresholdPercent;
                bool changed = false;

                if (DrawArrowButton(dl, idL, ImVec2(leftArrowX, midY), arrowSz, false, rowHovered)) {
                    newVal = std::clamp(newVal - step, minVal, maxVal);
                    changed = (newVal != tr.thresholdPercent);
                }

                float norm = static_cast<float>(tr.thresholdPercent - minVal) / static_cast<float>(maxVal - minVal);
                bool slActive = false;
                if (DrawGameStyleSlider(dl, idS, ImVec2(sliderX, ry + rowH * 0.16f), sliderW, rowH * 0.68f, norm, slActive)) {
                    newVal = std::clamp(static_cast<int>(std::lround(static_cast<float>(minVal) + norm * static_cast<float>(maxVal - minVal))), minVal, maxVal);
                    changed = (newVal != tr.thresholdPercent);
                }
                if (slActive) anySliderNow = true;

                if (DrawArrowButton(dl, idR, ImVec2(rightArrowX, midY), arrowSz, true, rowHovered)) {
                    newVal = std::clamp(newVal + step, minVal, maxVal);
                    changed = (newVal != tr.thresholdPercent);
                }

                if (changed && g_Cb.onTrackThresholdChanged) {
                    g_Cb.onTrackThresholdChanged(i, newVal);
                }
            }

            // ---- Column 3: Strength / Volume in dB (-24 .. +6 dB) ----
            {
                const float colStart = rx + colNameW + colThreshW;
                dl->AddLine(
                    ImVec2(colStart, ry + rowH * 0.20f),
                    ImVec2(colStart, ry + rowH * 0.80f),
                    IM_COL32(90, 92, 104, 120),
                    1.0f
                );

                const float cx = colStart + padX * 0.75f;
                const char* lbl = "\u5f3a\u5ea6"; // 强度
                dl->AddText(ImVec2(cx, textY), labelCol, lbl);
                const float lblW = ImGui::CalcTextSize(lbl).x;

                int dbInt = static_cast<int>(std::lround(tr.volumeDb));
                char valBuf[32]{};
                std::snprintf(valBuf, sizeof(valBuf), "%+ddB", dbInt);
                if (dbInt == 0) std::snprintf(valBuf, sizeof(valBuf), "0dB");

                const float valX = cx + lblW + 8.0f * scale;
                dl->AddText(ImVec2(valX, textY), textCol, valBuf);

                const float arrowSz    = std::max(12.0f, rowH * 0.44f);
                const float leftArrowX = valX + maxDbW + 10.0f * scale + arrowSz * 0.5f;
                const float rightArrowX = colStart + colDbW - padX * 0.75f - arrowSz * 0.5f;
                const float sliderX    = leftArrowX + arrowSz * 0.85f;
                const float sliderW    = std::max(36.0f, rightArrowX - arrowSz * 0.85f - sliderX);
                const float midY       = ry + rowH * 0.5f;

                char idL[32]{}, idR[32]{}, idS[32]{};
                std::snprintf(idL, sizeof(idL), "##DbL_%d", i);
                std::snprintf(idR, sizeof(idR), "##DbR_%d", i);
                std::snprintf(idS, sizeof(idS), "##DbS_%d", i);

                float newDb = tr.volumeDb;
                bool changed = false;

                if (DrawArrowButton(dl, idL, ImVec2(leftArrowX, midY), arrowSz, false, rowHovered)) {
                    newDb = std::clamp(std::round(newDb) - 1.0f, -24.0f, 6.0f);
                    changed = (std::fabs(newDb - tr.volumeDb) > 0.01f);
                }

                float norm = (tr.volumeDb + 24.0f) / 30.0f;
                bool slActive = false;
                if (DrawGameStyleSlider(dl, idS, ImVec2(sliderX, ry + rowH * 0.16f), sliderW, rowH * 0.68f, norm, slActive)) {
                    newDb = std::clamp(std::round(-24.0f + norm * 30.0f), -24.0f, 6.0f);
                    changed = (std::fabs(newDb - tr.volumeDb) > 0.01f);
                }
                if (slActive) anySliderNow = true;

                if (DrawArrowButton(dl, idR, ImVec2(rightArrowX, midY), arrowSz, true, rowHovered)) {
                    newDb = std::clamp(std::round(newDb) + 1.0f, -24.0f, 6.0f);
                    changed = (std::fabs(newDb - tr.volumeDb) > 0.01f);
                }

                if (changed && g_Cb.onTrackVolumeDbChanged) {
                    g_Cb.onTrackVolumeDbChanged(i, newDb);
                }
            }

            // ---- Column 4: Speaker Toggle Icon ----
            {
                const float colStart   = rx + colNameW + colThreshW + colDbW;
                const float spkCenterX = colStart + colSpkW * 0.5f;
                const float spkCenterY = ry + rowH * 0.5f;
                const float spkBox     = std::min(rowH * 0.84f, colSpkW * 0.74f);

                char idSpk[32]{};
                std::snprintf(idSpk, sizeof(idSpk), "##Spk_%d", i);
                if (DrawSpeakerButton(dl, idSpk, ImVec2(spkCenterX, spkCenterY), spkBox, tr.enabled)) {
                    if (g_Cb.onTrackEnabledChanged) {
                        g_Cb.onTrackEnabledChanged(i, !tr.enabled);
                    }
                }
            }
        }
    }
    ImGui::End();

    if (g_FontMain) ImGui::PopFont();
    ImGui::PopStyleVar(2);
    g_AnySliderActive.store(anySliderNow);
}

// ============================================================================
// D3D12 Helpers
// ============================================================================
static void WaitD3D12GpuIdle() {
    ID3D12CommandQueue* q = g_D3D12Queue.load();
    if (!q || !g_D3D12Fence || !g_D3D12FenceEvent) return;
    UINT64 val = g_D3D12NextFenceVal++;
    if (SUCCEEDED(q->Signal(g_D3D12Fence, val))) {
        if (g_D3D12Fence->GetCompletedValue() < val) {
            g_D3D12Fence->SetEventOnCompletion(val, g_D3D12FenceEvent);
            WaitForSingleObject(g_D3D12FenceEvent, 2000);
        }
    }
}

static void ReleaseD3D12BackBuffers() {
    WaitD3D12GpuIdle();
    for (auto& f : g_D3D12Frames) {
        if (f.backBuffer) {
            f.backBuffer->Release();
            f.backBuffer = nullptr;
        }
    }
}

static bool CreateD3D12BackBuffers(IDXGISwapChain* swapChain) {
    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || sd.BufferCount == 0) return false;

    const UINT count = sd.BufferCount;
    if (g_D3D12Frames.size() != count) {
        for (auto& f : g_D3D12Frames) {
            if (f.backBuffer) f.backBuffer->Release();
            if (f.allocator) f.allocator->Release();
        }
        g_D3D12Frames.clear();
        g_D3D12Frames.resize(count);

        if (g_D3D12RtvHeap) { g_D3D12RtvHeap->Release(); g_D3D12RtvHeap = nullptr; }
        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = count;
        rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(g_D3D12Device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&g_D3D12RtvHeap)))) {
            return false;
        }
    }

    const UINT rtvStep = g_D3D12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvStart = g_D3D12RtvHeap->GetCPUDescriptorHandleForHeapStart();

    for (UINT i = 0; i < count; ++i) {
        if (!g_D3D12Frames[i].allocator) {
            if (FAILED(g_D3D12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_D3D12Frames[i].allocator)))) {
                return false;
            }
        }
        ID3D12Resource* bb = nullptr;
        if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&bb)))) {
            return false;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE handle = rtvStart;
        handle.ptr += static_cast<SIZE_T>(i) * rtvStep;
        g_D3D12Device->CreateRenderTargetView(bb, nullptr, handle);
        g_D3D12Frames[i].backBuffer = bb;
        g_D3D12Frames[i].rtvHandle = handle;
    }
    return true;
}

static bool InitImGuiForSwapChain(IDXGISwapChain* swapChain) {
    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || !sd.OutputWindow) return false;

    // Try D3D12 first (UE5 default on Windows)
    ID3D12Device* dev12 = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&dev12))) && dev12) {
        if (!g_D3D12Queue.load()) {
            dev12->Release();
            return false; // Wait until ExecuteCommandLists captures the Direct command queue
        }

        g_D3D12Device = dev12;
        g_Api = GfxApi::D3D12;
        g_Hwnd = sd.OutputWindow;

        D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
        srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvDesc.NumDescriptors = 4;
        srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_D3D12Device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&g_D3D12SrvHeap)))) {
            return false;
        }

        if (!CreateD3D12BackBuffers(swapChain)) {
            return false;
        }

        if (FAILED(g_D3D12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_D3D12Frames[0].allocator, nullptr, IID_PPV_ARGS(&g_D3D12CmdList)))) {
            return false;
        }
        g_D3D12CmdList->Close();

        if (FAILED(g_D3D12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_D3D12Fence)))) {
            return false;
        }
        g_D3D12FenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

        float fontPx = ComputeTargetFontPx(g_Hwnd, sd.BufferDesc.Height);
        LoadBuiltInGameFont(fontPx);

        ImGui_ImplWin32_Init(g_Hwnd);
        ImGui_ImplDX12_InitInfo initInfo{};
        initInfo.Device = g_D3D12Device;
        initInfo.CommandQueue = g_D3D12Queue.load();
        initInfo.NumFramesInFlight = static_cast<int>(sd.BufferCount);
        initInfo.RTVFormat = sd.BufferDesc.Format;
        initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
        initInfo.SrvDescriptorHeap = g_D3D12SrvHeap;
        initInfo.LegacySingleSrvCpuDescriptor = g_D3D12SrvHeap->GetCPUDescriptorHandleForHeapStart();
        initInfo.LegacySingleSrvGpuDescriptor = g_D3D12SrvHeap->GetGPUDescriptorHandleForHeapStart();
        if (!ImGui_ImplDX12_Init(&initInfo)) {
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext();
            return false;
        }

        g_OrigWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_Hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(Hook_WndProc)));
        g_AtomicHwnd.store(g_Hwnd);
        g_ImGuiReady = true;
        LogOverlay("OverlayUI initialized on Direct3D 12!");
        return true;
    }

    // Fallback: D3D11 (-dx11 launch option)
    ID3D11Device* dev11 = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&dev11))) && dev11) {
        g_D3D11Device = dev11;
        g_D3D11Device->GetImmediateContext(&g_D3D11Ctx);
        g_Api = GfxApi::D3D11;
        g_Hwnd = sd.OutputWindow;

        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0, IID_PPV_ARGS(&bb))) && bb) {
            g_D3D11Device->CreateRenderTargetView(bb, nullptr, &g_D3D11Rtv);
            bb->Release();
        }

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

        float fontPx = ComputeTargetFontPx(g_Hwnd, sd.BufferDesc.Height);
        LoadBuiltInGameFont(fontPx);

        ImGui_ImplWin32_Init(g_Hwnd);
        ImGui_ImplDX11_Init(g_D3D11Device, g_D3D11Ctx);

        g_OrigWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_Hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(Hook_WndProc)));
        g_AtomicHwnd.store(g_Hwnd);
        g_ImGuiReady = true;
        LogOverlay("OverlayUI initialized on Direct3D 11!");
        return true;
    }

    return false;
}

// ============================================================================
// DXGI & D3D12 Hooks
// ============================================================================
static void STDMETHODCALLTYPE Hook_ExecuteCommandLists(ID3D12CommandQueue* queue, UINT numCmdLists, ID3D12CommandList* const* ppCmdLists) {
    if (!g_D3D12Queue.load() && queue) {
        ID3D12Device* targetDev = g_SwapChainDevice12.load();
        if (targetDev) {
            D3D12_COMMAND_QUEUE_DESC desc = queue->GetDesc();
            if (desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                ID3D12Device* qDev = nullptr;
                if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&qDev))) && qDev) {
                    if (qDev == targetDev) {
                        g_D3D12Queue.store(queue);
                    }
                    qDev->Release();
                }
            }
        }
    }
    g_OrigExecuteCommandLists(queue, numCmdLists, ppCmdLists);
}

static HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers(IDXGISwapChain* swapChain, UINT bufferCount, UINT width, UINT height, DXGI_FORMAT newFormat, UINT flags) {
    try {
        std::lock_guard<std::recursive_mutex> lock(g_ImGuiMutex);
        if (g_ImGuiReady) {
            if (g_Api == GfxApi::D3D12) {
                ReleaseD3D12BackBuffers();
            } else if (g_Api == GfxApi::D3D11) {
                if (g_D3D11Rtv) {
                    g_D3D11Rtv->Release();
                    g_D3D11Rtv = nullptr;
                }
            }
        }
    } catch (...) {
        LogOverlay("ERROR: Exception caught in Hook_ResizeBuffers");
    }
    return g_OrigResizeBuffers(swapChain, bufferCount, width, height, newFormat, flags);
}

static HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags) {
    if (g_ShuttingDown.load()) {
        return g_OrigPresent(swapChain, syncInterval, flags);
    }

    try {
        // Record swapchain's D3D12 device early so ExecuteCommandLists captures the exact matching Direct queue
        if (!g_SwapChainDevice12.load() && !g_ImGuiReady) {
            ID3D12Device* d12 = nullptr;
            if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
                g_SwapChainDevice12.store(d12);
                d12->Release();
            }
        }

        const bool visible = g_Cb.isSoundTabVisible ? g_Cb.isSoundTabVisible() : false;
        g_VisibleNow.store(visible);

        if (visible) {
            // IMPORTANT: Always unlock g_ImGuiMutex BEFORE calling g_OrigPresent!
            std::lock_guard<std::recursive_mutex> imguiLock(g_ImGuiMutex);

            bool ready = g_ImGuiReady;
            if (!ready) {
                ready = InitImGuiForSwapChain(swapChain);
            }

            DXGI_SWAP_CHAIN_DESC sd{};
            if (ready && SUCCEEDED(swapChain->GetDesc(&sd))) {
                const float fbW = static_cast<float>(sd.BufferDesc.Width);
                const float fbH = static_cast<float>(sd.BufferDesc.Height);

                if (g_Api == GfxApi::D3D12) {
                    ID3D12CommandQueue* queue = g_D3D12Queue.load();
                    IDXGISwapChain3* sc3 = nullptr;
                    if (queue && SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
                        bool bbOk = true;
                        if (g_D3D12Frames.empty() || g_D3D12Frames[0].backBuffer == nullptr) {
                            bbOk = CreateD3D12BackBuffers(swapChain);
                        }
                        UINT idx = bbOk ? sc3->GetCurrentBackBufferIndex() : UINT_MAX;
                        sc3->Release();

                        if (bbOk && idx < g_D3D12Frames.size() && g_D3D12Frames[idx].backBuffer) {
                            D3D12FrameCtx& frame = g_D3D12Frames[idx];
                            if (frame.fenceValue != 0 && g_D3D12Fence->GetCompletedValue() < frame.fenceValue) {
                                g_D3D12Fence->SetEventOnCompletion(frame.fenceValue, g_D3D12FenceEvent);
                                WaitForSingleObject(g_D3D12FenceEvent, 1000);
                            }

                            ImGui_ImplDX12_NewFrame();
                            ImGui_ImplWin32_NewFrame();
                            ImGui::NewFrame();

                            ImGuiIO& io = ImGui::GetIO();
                            const float drawW = (io.DisplaySize.x > 1.0f) ? io.DisplaySize.x : fbW;
                            const float drawH = (io.DisplaySize.y > 1.0f) ? io.DisplaySize.y : fbH;
                            RenderSoundSettingsRows(drawW, drawH);

                            ImGui::Render();

                            frame.allocator->Reset();
                            g_D3D12CmdList->Reset(frame.allocator, nullptr);

                            D3D12_RESOURCE_BARRIER barrier{};
                            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barrier.Transition.pResource = frame.backBuffer;
                            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                            g_D3D12CmdList->ResourceBarrier(1, &barrier);

                            g_D3D12CmdList->OMSetRenderTargets(1, &frame.rtvHandle, FALSE, nullptr);
                            ID3D12DescriptorHeap* heaps[] = { g_D3D12SrvHeap };
                            g_D3D12CmdList->SetDescriptorHeaps(1, heaps);
                            ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_D3D12CmdList);

                            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                            g_D3D12CmdList->ResourceBarrier(1, &barrier);
                            g_D3D12CmdList->Close();

                            ID3D12CommandList* cmdLists[] = { g_D3D12CmdList };
                            g_OrigExecuteCommandLists(queue, 1, cmdLists);

                            frame.fenceValue = g_D3D12NextFenceVal++;
                            queue->Signal(g_D3D12Fence, frame.fenceValue);
                        }
                    }
                } else if (g_Api == GfxApi::D3D11) {
                    if (!g_D3D11Rtv) {
                        ID3D11Texture2D* bb = nullptr;
                        if (SUCCEEDED(swapChain->GetBuffer(0, IID_PPV_ARGS(&bb))) && bb) {
                            g_D3D11Device->CreateRenderTargetView(bb, nullptr, &g_D3D11Rtv);
                            bb->Release();
                        }
                    }
                    if (g_D3D11Rtv) {
                        ImGui_ImplDX11_NewFrame();
                        ImGui_ImplWin32_NewFrame();
                        ImGui::NewFrame();

                        ImGuiIO& io = ImGui::GetIO();
                        const float drawW = (io.DisplaySize.x > 1.0f) ? io.DisplaySize.x : fbW;
                        const float drawH = (io.DisplaySize.y > 1.0f) ? io.DisplaySize.y : fbH;
                        RenderSoundSettingsRows(drawW, drawH);

                        ImGui::Render();

                        ID3D11RenderTargetView* prevRtv = nullptr;
                        ID3D11DepthStencilView* prevDsv = nullptr;
                        g_D3D11Ctx->OMGetRenderTargets(1, &prevRtv, &prevDsv);
                        g_D3D11Ctx->OMSetRenderTargets(1, &g_D3D11Rtv, nullptr);
                        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                        g_D3D11Ctx->OMSetRenderTargets(1, &prevRtv, prevDsv);
                        if (prevRtv) prevRtv->Release();
                        if (prevDsv) prevDsv->Release();
                    }
                }
            }
        } else {
            g_AnySliderActive.store(false);
        }
    } catch (...) {
        LogOverlay("ERROR: Exception caught in Hook_Present");
    }

    return g_OrigPresent(swapChain, syncInterval, flags);
}

// ============================================================================
// Dummy Device Creation to Obtain DXGI SwapChain & D3D12 Queue VTable Pointers
// ============================================================================
static bool InstallGraphicsHooks() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"YuaiDummyDxgiClass";
    RegisterClassExW(&wc);

    HWND dummyHwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummyHwnd) {
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    void* fnPresent = nullptr;
    void* fnResizeBuffers = nullptr;
    void* fnExecCmdLists = nullptr;

    // 1. Get IDXGISwapChain::Present (8) and ResizeBuffers (13) via lightweight D3D11 dummy swapchain
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummyHwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    ID3D11Device* d11 = nullptr;
    ID3D11DeviceContext* c11 = nullptr;
    IDXGISwapChain* sc = nullptr;
    D3D_FEATURE_LEVEL fl{};
    if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &d11, &fl, &c11)) && sc) {
        void** vtbl = *reinterpret_cast<void***>(sc);
        fnPresent = vtbl[8];
        fnResizeBuffers = vtbl[13];
        sc->Release();
        if (c11) c11->Release();
        if (d11) d11->Release();
    }

    // 2. Get ID3D12CommandQueue::ExecuteCommandLists (10) via lightweight D3D12 dummy device/queue
    ID3D12Device* d12 = nullptr;
    if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12))) && d12) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* q = nullptr;
        if (SUCCEEDED(d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) && q) {
            void** qvtbl = *reinterpret_cast<void***>(q);
            fnExecCmdLists = qvtbl[10];
            q->Release();
        }
        d12->Release();
    }

    DestroyWindow(dummyHwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    if (!fnPresent || !fnResizeBuffers) {
        LogOverlay("ERROR: Could not resolve DXGI SwapChain vtable.");
        return false;
    }

    if (MH_CreateHook(fnPresent, &Hook_Present, reinterpret_cast<void**>(&g_OrigPresent)) != MH_OK) {
        return false;
    }
    if (MH_CreateHook(fnResizeBuffers, &Hook_ResizeBuffers, reinterpret_cast<void**>(&g_OrigResizeBuffers)) != MH_OK) {
        return false;
    }
    if (fnExecCmdLists) {
        MH_CreateHook(fnExecCmdLists, &Hook_ExecuteCommandLists, reinterpret_cast<void**>(&g_OrigExecuteCommandLists));
    }

    MH_EnableHook(fnPresent);
    MH_EnableHook(fnResizeBuffers);
    if (fnExecCmdLists) {
        MH_EnableHook(fnExecCmdLists);
    }

    LogOverlay("DXGI Present / ResizeBuffers / D3D12 ExecuteCommandLists hooks installed!");
    return true;
}

} // anonymous namespace

namespace OverlayUI {

bool Initialize(const OverlayCallbacks& callbacks) {
    if (g_Initialized.exchange(true)) {
        return true;
    }
    g_Cb = callbacks;
    return InstallGraphicsHooks();
}

void WakeGameThread() {
    if (g_ShuttingDown.load()) return;
    HWND hwnd = g_AtomicHwnd.load();
    if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_NULL, 0, 0);
    }
}

void Shutdown() {
    g_ShuttingDown.store(true);
    g_AtomicHwnd.store(nullptr);
    std::lock_guard<std::recursive_mutex> imguiLock(g_ImGuiMutex);
    if (g_Hwnd && g_OrigWndProc) {
        SetWindowLongPtrW(g_Hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_OrigWndProc));
        g_OrigWndProc = nullptr;
    }
    if (g_ImGuiReady) {
        if (g_Api == GfxApi::D3D12) {
            ReleaseD3D12BackBuffers();
            ImGui_ImplDX12_Shutdown();
        } else if (g_Api == GfxApi::D3D11) {
            if (g_D3D11Rtv) { g_D3D11Rtv->Release(); g_D3D11Rtv = nullptr; }
            ImGui_ImplDX11_Shutdown();
        }
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        g_ImGuiReady = false;
    }
}

} // namespace OverlayUI
