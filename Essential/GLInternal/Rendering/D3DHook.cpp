#include "D3DHook.hpp"
#include "Menu.hpp"
#include "Drawing.hpp"
#include "../Logger.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mutex>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

#include "imgui/imgui.h"
#include "imgui/imgui_impl_dx11.h"
#include "imgui/imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

typedef HRESULT(__stdcall* tPresent)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(__stdcall* tResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

static tPresent        oPresent        = nullptr;
static tResizeBuffers  oResizeBuffers  = nullptr;

// Protects every global below: HookedPresent/HookedResizeBuffers run on the
// render thread while TryInit/Shutdown can be called from the scheduler or
// watchdog thread, so all of this state is touched from more than one thread.
static std::mutex               g_StateMutex;

static ID3D11Device*            g_Device  = nullptr;
static ID3D11DeviceContext*     g_Context = nullptr;
static ID3D11RenderTargetView*  g_RTV     = nullptr;
static HWND                     g_hWnd    = nullptr;
static WNDPROC                  g_oProc   = nullptr;
static bool                     g_init    = false;
static bool                     g_hooked  = false;

// vtable slot 8/13 we patched, so Shutdown() can restore the original
// pointers instead of leaving the process-wide IDXGISwapChain vtable
// pointing into this module after it is unloaded.
static void**                   g_vtable  = nullptr;

static void RecreateRTV_NoLock(IDXGISwapChain* sc)
{
    if (g_RTV) { g_RTV->Release(); g_RTV = nullptr; }
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))))
    {
        g_Device->CreateRenderTargetView(bb, nullptr, &g_RTV);
        bb->Release();
    }
}

static LRESULT CALLBACK HookedWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // Right Shift toggles the menu (left Shift is sprint in most Roblox games).
    if (msg == WM_KEYDOWN && wParam == VK_RSHIFT)
        Menu::g_open = !Menu::g_open;

    if (Menu::g_open)
    {
        ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);

        // Block mouse input from reaching Roblox while menu is open.
        // Keyboard input still passes through so the game doesn't freeze.
        switch (msg)
        {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_MOUSEWHEEL:  case WM_MOUSEMOVE:
            if (ImGui::GetIO().WantCaptureMouse)
                return 0;
            break;
        default:
            break;
        }
    }

    return CallWindowProcW(g_oProc, hWnd, msg, wParam, lParam);
}

static HRESULT __stdcall HookedResizeBuffers(
    IDXGISwapChain* sc, UINT bc, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    {
        std::lock_guard<std::mutex> lock(g_StateMutex);
        // Release RTV before resize; it will be recreated in the next HookedPresent call.
        if (g_RTV) { g_RTV->Release(); g_RTV = nullptr; }
        if (g_init)
            ImGui_ImplDX11_InvalidateDeviceObjects();
    }
    return oResizeBuffers(sc, bc, w, h, fmt, flags);
}

static HRESULT __stdcall HookedPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    {
        std::lock_guard<std::mutex> lock(g_StateMutex);

        // Shutdown() may have run between the previous frame and this one
        // (it clears g_hooked); don't touch D3D/ImGui state once torn down.
        if (!g_hooked)
            return oPresent(sc, sync, flags);

        if (!g_init)
        {
            if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_Device))))
            {
                g_Device->GetImmediateContext(&g_Context);

                DXGI_SWAP_CHAIN_DESC desc{};
                sc->GetDesc(&desc);
                g_hWnd = desc.OutputWindow;

                RecreateRTV_NoLock(sc);

                g_oProc = reinterpret_cast<WNDPROC>(
                    SetWindowLongPtrW(g_hWnd, GWLP_WNDPROC,
                        reinterpret_cast<LONG_PTR>(HookedWndProc)));

                ImGui::CreateContext();
                ImGuiIO& io = ImGui::GetIO();
                io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
                io.IniFilename = nullptr; // don't write imgui.ini to disk

                // Dark style with slight customisation
                ImGui::StyleColorsDark();
                ImGuiStyle& style = ImGui::GetStyle();
                style.WindowRounding  = 8.0f;
                style.FrameRounding   = 4.0f;
                style.ScrollbarRounding = 4.0f;
                style.WindowTitleAlign = { 0.5f, 0.5f };
                style.Colors[ImGuiCol_WindowBg]       = { 0.08f, 0.08f, 0.10f, 0.92f };
                style.Colors[ImGuiCol_TitleBg]        = { 0.10f, 0.10f, 0.14f, 1.00f };
                style.Colors[ImGuiCol_TitleBgActive]  = { 0.14f, 0.14f, 0.20f, 1.00f };
                style.Colors[ImGuiCol_Button]         = { 0.20f, 0.40f, 0.90f, 0.80f };
                style.Colors[ImGuiCol_ButtonHovered]  = { 0.30f, 0.55f, 1.00f, 1.00f };
                style.Colors[ImGuiCol_ButtonActive]   = { 0.15f, 0.30f, 0.75f, 1.00f };
                style.Colors[ImGuiCol_FrameBg]        = { 0.12f, 0.12f, 0.16f, 1.00f };
                style.Colors[ImGuiCol_FrameBgHovered] = { 0.18f, 0.18f, 0.24f, 1.00f };

                ImGui_ImplWin32_Init(g_hWnd);
                ImGui_ImplDX11_Init(g_Device, g_Context);

                g_init = true;
                GLLog::Write("[D3DHook] ImGui initialized. Toggle menu: Right Shift.");
            }
        }

        // Recreate RTV if it was lost (e.g. after ResizeBuffers)
        if (!g_RTV)
            RecreateRTV_NoLock(sc);

        // Runs every frame regardless of Menu::g_open -- Drawing objects
        // (Drawing.new(...)) are meant to render as an overlay (ESP, etc.)
        // whether or not the script menu itself happens to be open.
        if (g_init && g_RTV)
        {
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();

            Drawing::RenderAll();

            if (Menu::g_open)
                Menu::Render();

            ImGui::Render();
            g_Context->OMSetRenderTargets(1, &g_RTV, nullptr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
    }

    return oPresent(sc, sync, flags);
}

bool D3DHook::TryInit()
{
    if (g_hooked)
        return true;

    // Create a hidden dummy window so the swap chain creation doesn't
    // interfere with Roblox's own window.
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GL_D3DDummy";
    RegisterClassExW(&wc);

    HWND dummyHwnd = CreateWindowExW(
        0, L"GL_D3DDummy", L"", WS_OVERLAPPED,
        0, 0, 8, 8, nullptr, nullptr, wc.hInstance, nullptr);

    if (!dummyHwnd)
    {
        GLLog::Write("[D3DHook] CreateWindow(dummy) failed: %lu", GetLastError());
        return false;
    }

    DXGI_SWAP_CHAIN_DESC scDesc{};
    scDesc.BufferCount        = 1;
    scDesc.BufferDesc.Format  = DXGI_FORMAT_R8G8B8A8_UNORM;
    scDesc.BufferDesc.Width   = 8;
    scDesc.BufferDesc.Height  = 8;
    scDesc.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.OutputWindow       = dummyHwnd;
    scDesc.SampleDesc.Count   = 1;
    scDesc.Windowed           = TRUE;
    scDesc.SwapEffect         = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain*      pSC  = nullptr;
    ID3D11Device*        pDev = nullptr;
    ID3D11DeviceContext* pCtx = nullptr;
    D3D_FEATURE_LEVEL    fl{};

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION,
        &scDesc, &pSC, &pDev, &fl, &pCtx);

    if (FAILED(hr))
    {
        GLLog::Write("[D3DHook] D3D11CreateDeviceAndSwapChain failed: 0x%08X", hr);
        DestroyWindow(dummyHwnd);
        return false;
    }

    // IDXGISwapChain vtable layout:
    //   [0]  QueryInterface   [1]  AddRef      [2]  Release
    //   [3]  SetPrivateData   [4]  SetPrivateDataInterface
    //   [5]  GetPrivateData   [6]  GetParent   [7]  GetDevice
    //   [8]  Present          [9]  GetBuffer   [10] SetFullscreenState
    //   [11] GetFullscreenState [12] GetDesc   [13] ResizeBuffers
    void** vtable = *reinterpret_cast<void***>(pSC);

    if (!IsBadReadPtr(vtable, 14 * sizeof(void*)))
    {
        std::lock_guard<std::mutex> lock(g_StateMutex);

        g_vtable       = vtable;
        oPresent       = reinterpret_cast<tPresent>(vtable[8]);
        oResizeBuffers = reinterpret_cast<tResizeBuffers>(vtable[13]);

        // Patch the vtable (shared across all IDXGISwapChain objects in this process).
        DWORD old;
        VirtualProtect(vtable + 8,  sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
        vtable[8]  = reinterpret_cast<void*>(HookedPresent);
        VirtualProtect(vtable + 8,  sizeof(void*), old, &old);

        VirtualProtect(vtable + 13, sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
        vtable[13] = reinterpret_cast<void*>(HookedResizeBuffers);
        VirtualProtect(vtable + 13, sizeof(void*), old, &old);

        g_hooked = true;
    }
    else
    {
        GLLog::Write("[D3DHook] Unexpected IDXGISwapChain vtable layout, aborting hook.");
    }

    pCtx->Release();
    pDev->Release();
    pSC->Release();
    DestroyWindow(dummyHwnd);

    if (!g_hooked)
        return false;

    GLLog::Write("[D3DHook] Present + ResizeBuffers hooked. Waiting for first frame...");
    return true;
}

void D3DHook::Shutdown()
{
    std::lock_guard<std::mutex> lock(g_StateMutex);

    if (!g_hooked)
        return;

    // Un-patch the swap chain vtable first so a concurrent Present() on the
    // render thread that is already inside HookedPresent (blocked on this
    // same mutex) falls through to the real driver code once it resumes,
    // and any *new* Present call bypasses our hook entirely. This must
    // happen before the module can be unloaded, otherwise the process-wide
    // vtable keeps pointing into freed module memory.
    if (g_vtable)
    {
        DWORD old;
        if (oPresent)
        {
            VirtualProtect(g_vtable + 8, sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
            g_vtable[8] = reinterpret_cast<void*>(oPresent);
            VirtualProtect(g_vtable + 8, sizeof(void*), old, &old);
        }
        if (oResizeBuffers)
        {
            VirtualProtect(g_vtable + 13, sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
            g_vtable[13] = reinterpret_cast<void*>(oResizeBuffers);
            VirtualProtect(g_vtable + 13, sizeof(void*), old, &old);
        }
        g_vtable = nullptr;
    }

    if (g_init)
    {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        g_init = false;
    }

    if (g_oProc && g_hWnd)
    {
        SetWindowLongPtrW(g_hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_oProc));
        g_oProc = nullptr;
    }

    if (g_RTV)     { g_RTV->Release();     g_RTV     = nullptr; }
    if (g_Context) { g_Context->Release(); g_Context = nullptr; }
    if (g_Device)  { g_Device->Release();  g_Device  = nullptr; }

    oPresent       = nullptr;
    oResizeBuffers = nullptr;
    g_hooked       = false;
}
