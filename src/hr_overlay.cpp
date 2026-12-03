/* HR Camera Toolkit overlay (P0 skeleton).
 *
 * Runs inside the game process (loaded by the dinput8 proxy) and provides an
 * ImGui overlay over the game's D3D11 swap chain. Game-side camera hooks are
 * added in later stages; this file only owns the presentation/UI plumbing.
 *
 * Design notes:
 *  - Swap chain methods are replaced in the (shared) vtable of the DXGI swap
 *    chain object, after a throw-away device/swap chain has been created on a
 *    hidden window. This does not patch any code page.
 *  - ImGui is initialised lazily on the first Present of the real swap chain.
 *  - This file does not write game memory at all.
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "hr_camera.h"

/* ImGui intentionally keeps this forward declaration out of the header to
 * avoid pulling <windows.h> into it; the backend documents copying this line. */
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

#ifdef HR_CAMERA_DEBUG
static void hr_log(const char *fmt, ...)
{
    char path[MAX_PATH];
    DWORD n = GetTempPathA(MAX_PATH, path);
    if (n == 0 || n + 16 >= MAX_PATH)
        return;
    lstrcatA(path, "hr_camera.log");
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}
#else
static void hr_log(const char *, ...)
{
}
#endif

typedef HRESULT(STDMETHODCALLTYPE *tPresent)(IDXGISwapChain *, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE *tPresent1)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
typedef HRESULT(STDMETHODCALLTYPE *tResizeBuffers)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);

static bool g_started = false;
static bool g_init = false;
static bool g_show = true;
static IDXGISwapChain *g_swap = nullptr;
static ID3D11Device *g_device = nullptr;
static ID3D11DeviceContext *g_context = nullptr;
static ID3D11RenderTargetView *g_rtv = nullptr;
static HWND g_hwnd = nullptr;
static WNDPROC g_wndproc = nullptr;
static tPresent g_present = nullptr;
static tPresent1 g_present1 = nullptr;
static tResizeBuffers g_resize_buffers = nullptr;

static bool key_down(int vk)
{
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static void create_rtv(void)
{
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    ID3D11Texture2D *backbuffer = nullptr;
    if (FAILED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&backbuffer)) || !backbuffer)
        return;
    g_device->CreateRenderTargetView(backbuffer, nullptr, &g_rtv);
    backbuffer->Release();
}

static void draw_ui(void)
{
    ImGui::SetNextWindowPos(ImVec2(24.0f, 24.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(500.0f, 820.0f), ImGuiCond_FirstUseEver);
    bool open = true;
    if (ImGui::Begin("HR Camera Toolkit", &open)) {
        ImGui::TextUnformatted("P1: camera hook is running.");
        ImGui::Separator();
        ImGui::TextUnformatted("Game: NFS13 1.5.0.0 (Most Wanted 2012)");
        ImGui::TextUnformatted("Toggle this window: hr_camera.ini (default F1)");
        if (ImGui::CollapsingHeader("Camera", ImGuiTreeNodeFlags_DefaultOpen))
            hr_camera_draw_ui();
    }
    ImGui::End();
    if (!open)
        g_show = false;
}

static LRESULT CALLBACK hk_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    /* Give ImGui a copy of the message, but always let the game process it
     * too: blocking game input while the overlay is open makes menus and the
     * "press any key" splash unusable. UI-only capture can be refined later. */
    if (g_show)
        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam);
    return CallWindowProcW(g_wndproc, hwnd, msg, wparam, lparam);
}

static void init_imgui(IDXGISwapChain *swap)
{
    DXGI_SWAP_CHAIN_DESC desc;
    if (FAILED(swap->GetDesc(&desc)) || !desc.OutputWindow)
        return;
    if (FAILED(swap->GetDevice(__uuidof(ID3D11Device), (void **)&g_device)) || !g_device)
        return;
    g_device->GetImmediateContext(&g_context);
    if (!g_context)
        return;

    g_swap = swap;
    g_hwnd = desc.OutputWindow;
    create_rtv();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    ImGui::StyleColorsDark();

    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    g_wndproc = (WNDPROC)SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)hk_wndproc);
    g_init = true;
    hr_log("imgui initialised on hwnd=%p swap=%p wndproc=%p", (void *)g_hwnd, (void *)g_swap, (void *)g_wndproc);
}

static void handle_frame(IDXGISwapChain *swap)
{
    static bool f1_down = false;
    int ui_key = hr_camera_key_toggle_ui();
    bool f1 = ui_key > 0 && key_down(ui_key);
    if (f1 && !f1_down) {
        g_show = !g_show;
        hr_log("ui visible=%d", (int)g_show);
    }
    f1_down = f1;

    hr_camera_tick();

    if (!g_init && swap)
        init_imgui(swap);

    if (!g_init || !g_show || !g_context || !g_rtv || swap != g_swap)
        return;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    draw_ui();
    ImGui::Render();
    g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

static HRESULT STDMETHODCALLTYPE hk_present(IDXGISwapChain *swap, UINT sync, UINT flags)
{
    handle_frame(swap);
    return g_present(swap, sync, flags);
}

static HRESULT STDMETHODCALLTYPE hk_present1(IDXGISwapChain1 *swap, UINT sync, UINT flags,
                                             const DXGI_PRESENT_PARAMETERS *params)
{
    handle_frame(swap);
    return g_present1(swap, sync, flags, params);
}

static HRESULT STDMETHODCALLTYPE hk_resize_buffers(IDXGISwapChain *swap, UINT buffer_count,
                                                   UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    bool mine = (swap == g_swap);
    if (mine && g_init) {
        if (g_rtv) {
            g_rtv->Release();
            g_rtv = nullptr;
        }
        ImGui_ImplDX11_InvalidateDeviceObjects();
    }

    HRESULT hr = g_resize_buffers(swap, buffer_count, width, height, format, flags);

    if (mine && g_init && SUCCEEDED(hr)) {
        create_rtv();
        ImGui_ImplDX11_CreateDeviceObjects();
    }
    return hr;
}

static bool patch_entry(void **vtable, int index, void *replacement, void **original)
{
    DWORD old_protect = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void *), PAGE_EXECUTE_READWRITE, &old_protect))
        return false;
    if (original)
        *original = vtable[index];
    vtable[index] = replacement;
    VirtualProtect(&vtable[index], sizeof(void *), old_protect, &old_protect);
    return true;
}

static LRESULT CALLBACK dummy_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static bool hook_swapchain(void)
{
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = dummy_wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HRCameraDummyWindow";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;

    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                  0, 0, 8, 8, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window)
        return false;

    DXGI_SWAP_CHAIN_DESC desc;
    ZeroMemory(&desc, sizeof(desc));
    desc.BufferCount = 1;
    desc.BufferDesc.Width = 8;
    desc.BufferDesc.Height = 8;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = window;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain *swap = nullptr;
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                               nullptr, 0, D3D11_SDK_VERSION, &desc, &swap,
                                               &device, &level, &context);
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                           nullptr, 0, D3D11_SDK_VERSION, &desc, &swap,
                                           &device, &level, &context);
    }
    if (FAILED(hr) || !swap || !device || !context) {
        if (context)
            context->Release();
        if (device)
            device->Release();
        if (swap)
            swap->Release();
        DestroyWindow(window);
        return false;
    }

    void **vtable = *reinterpret_cast<void ***>(swap);
    bool ok_present = patch_entry(vtable, 8, (void *)hk_present, (void **)&g_present);
    bool ok_resize = patch_entry(vtable, 13, (void *)hk_resize_buffers, (void **)&g_resize_buffers);

    /* Present1 only exists on DXGI 1.2+ objects. */
    IDXGISwapChain1 *swap1 = nullptr;
    if (SUCCEEDED(swap->QueryInterface(__uuidof(IDXGISwapChain1), (void **)&swap1)) && swap1) {
        patch_entry(vtable, 22, (void *)hk_present1, (void **)&g_present1);
        swap1->Release();
    }

    hr_log("vtable=%p present=%d resize=%d present1=%p", (void *)vtable, (int)ok_present, (int)ok_resize,
           (void *)g_present1);

    context->Release();
    device->Release();
    swap->Release();
    DestroyWindow(window);
    return ok_present && ok_resize;
}

extern "C" void hr_overlay_start(void)
{
    if (g_started)
        return;
    g_started = true;
    hr_log("overlay start");
    if (!hook_swapchain())
        hr_log("overlay hook failed");
    hr_camera_start();
}
