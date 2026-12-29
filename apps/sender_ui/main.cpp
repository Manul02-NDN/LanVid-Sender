// LanVid Sender — Native Cross-Platform Desktop UI (Windows D3D11 ALLOW_TEARING / macOS Metal / Linux)

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#if defined(_WIN32)
#include <d3d11.h>
#include <dxgi1_5.h>
#include <imgui_impl_dx11.h>
#ifdef small
#undef small
#endif
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "app/sender_app.hpp"
#include "lanvid/lv_diag_flight_recorder.h"

namespace {

#if defined(_WIN32)
struct Win32D3d11Host {
    ID3D11Device*           dev           = nullptr;
    ID3D11DeviceContext*    ctx           = nullptr;
    IDXGISwapChain1*        swap_chain    = nullptr;
    ID3D11RenderTargetView* rtv           = nullptr;
    bool                    allow_tearing = false;

    bool create_rtv() {
        if (rtv) { rtv->Release(); rtv = nullptr; }
        ID3D11Texture2D* bb = nullptr;
        if (FAILED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) || !bb) {
            return false;
        }
        const HRESULT hr = dev->CreateRenderTargetView(bb, nullptr, &rtv);
        bb->Release();
        return SUCCEEDED(hr) && rtv != nullptr;
    }

    bool init(HWND hwnd, int w, int h) {
        if (!hwnd) return false;
        IDXGIFactory2* fac2 = nullptr;
        if (FAILED(::CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&fac2))) || !fac2) {
            return false;
        }
        IDXGIFactory5* fac5 = nullptr;
        if (SUCCEEDED(fac2->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&fac5))) && fac5) {
            BOOL tear = FALSE;
            if (SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear)))) {
                allow_tearing = (tear == TRUE);
            }
            fac5->Release();
        }

        const D3D_FEATURE_LEVEL fl_req = D3D_FEATURE_LEVEL_11_0;
        D3D_FEATURE_LEVEL fl_out       = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                       &fl_req, 1, D3D11_SDK_VERSION, &dev, &fl_out, &ctx))) {
            fac2->Release();
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width            = UINT(std::max(64, w));
        sd.Height           = UINT(std::max(64, h));
        sd.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount      = 2;
        sd.Scaling          = DXGI_SCALING_STRETCH;
        sd.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode        = DXGI_ALPHA_MODE_IGNORE;
        sd.Flags            = allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

        HRESULT hr = fac2->CreateSwapChainForHwnd(dev, hwnd, &sd, nullptr, nullptr, &swap_chain);
        if (FAILED(hr) && allow_tearing) {
            allow_tearing = false;
            sd.Flags      = 0u;
            hr            = fac2->CreateSwapChainForHwnd(dev, hwnd, &sd, nullptr, nullptr, &swap_chain);
        }
        if (SUCCEEDED(hr)) {
            (void)fac2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        }
        fac2->Release();
        if (FAILED(hr) || !swap_chain) {
            shutdown();
            return false;
        }
        return create_rtv();
    }

    void resize(int w, int h) {
        if (!swap_chain || w <= 0 || h <= 0) return;
        if (rtv) { rtv->Release(); rtv = nullptr; }
        (void)swap_chain->ResizeBuffers(2, UINT(w), UINT(h), DXGI_FORMAT_B8G8R8A8_UNORM,
                                        allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
        (void)create_rtv();
    }

    void present() {
        if (!swap_chain) return;
        if (allow_tearing) {
            (void)swap_chain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        } else {
            (void)swap_chain->Present(1, 0);
        }
    }

    void shutdown() {
        if (rtv) { rtv->Release(); rtv = nullptr; }
        if (swap_chain) { swap_chain->Release(); swap_chain = nullptr; }
        if (ctx) { ctx->Release(); ctx = nullptr; }
        if (dev) { dev->Release(); dev = nullptr; }
    }
};
#endif

}  // namespace

int main(int argc, char** argv) {
    (void)lv_diag_init("LanVid-Sender", "3.1.0");
    lv_diag_install_crash_handler();

    lvs::ui::LaunchOptions opts{};
    int run_seconds = 0;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--demo-9cam") opts.demo_9cam = true;
        else if (a == "--ephemeral") opts.ephemeral_cfg = true;
        else if (a == "--run-seconds" && i + 1 < argc) run_seconds = std::max(1, std::atoi(argv[++i]));
        else if (a == "--theme" && i + 1 < argc) {
            const std::string t = argv[++i];
            opts.theme = (t == "light") ? lvs::ui::UiThemeMode::Light : lvs::ui::UiThemeMode::Dark;
        } else if (a == "--lang" && i + 1 < argc) {
            const std::string l = argv[++i];
            opts.lang = (l == "en") ? lvs::ui::UiLang::En : lvs::ui::UiLang::Uk;
        }
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    const int init_w = 1360;
    const int init_h = 820;
    SDL_Window* win  = SDL_CreateWindow("LanVid Sender — 9-Camera Studio Transmitter",
                                        init_w, init_h,
                                        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!win) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_SetWindowMinimumSize(win, 980, 620);

    SDL_Renderer* sdl_renderer = nullptr;
    bool use_d3d11             = false;
#if defined(_WIN32)
    Win32D3d11Host d3d;
    const SDL_PropertiesID props = SDL_GetWindowProperties(win);
    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (hwnd) {
        HINSTANCE hi = GetModuleHandleW(nullptr);
        if (HICON hb = static_cast<HICON>(LoadImageW(hi, L"IDI_ICON1", IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR)))
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hb));
        if (HICON hs = static_cast<HICON>(LoadImageW(hi, L"IDI_ICON1", IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR)))
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hs));
    }
    if (hwnd && d3d.init(hwnd, init_w, init_h)) {
        use_d3d11 = true;
    }
#endif
    if (!use_d3d11) {
        sdl_renderer = SDL_CreateRenderer(win, nullptr);
        if (!sdl_renderer) {
            SDL_DestroyWindow(win);
            SDL_Quit();
            return 1;
        }
        SDL_SetRenderVSync(sdl_renderer, 1);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io    = ImGui::GetIO();
    io.IniFilename = nullptr;

    const float density      = SDL_GetWindowPixelDensity(win);
    const auto fonts         = lvs::ui::load_studio_fonts(density);

#if defined(_WIN32)
    if (use_d3d11) {
        ImGui_ImplSDL3_InitForD3D(win);
        ImGui_ImplDX11_Init(d3d.dev, d3d.ctx);
    } else
#endif
    {
        ImGui_ImplSDL3_InitForSDLRenderer(win, sdl_renderer);
        ImGui_ImplSDLRenderer3_Init(sdl_renderer);
    }

    lvs::ui::SenderApp app;
    app.set_fonts(fonts);
#if defined(_WIN32)
    if (use_d3d11) {
        app.set_d3d11_context(d3d.dev, d3d.ctx);
    }
#endif
    if (!app.init(win, sdl_renderer, opts)) {
        std::fprintf(stderr, "SenderApp::init failed\n");
    }

    const uint64_t t_start_ms = SDL_GetTicks();
    bool running              = true;
    while (running) {
        const uint64_t now_ms = SDL_GetTicks();
        if (run_seconds > 0 && now_ms >= t_start_ms + uint64_t(run_seconds) * 1000ull) {
            break;
        }

        SDL_Event ev{};
        while (SDL_PollEvent(&ev)) {
            ImGui_ImplSDL3_ProcessEvent(&ev);
            if (ev.type == SDL_EVENT_QUIT ||
                (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(win))) {
                running = false;
            }
#if defined(_WIN32)
            if (use_d3d11 && (ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || ev.type == SDL_EVENT_WINDOW_RESIZED)) {
                int pw = 0, ph = 0;
                SDL_GetWindowSizeInPixels(win, &pw, &ph);
                d3d.resize(pw, ph);
            }
#endif
            app.handle_sdl_event(ev, now_ms);
        }

#if defined(_WIN32)
        if (use_d3d11) {
            ImGui_ImplDX11_NewFrame();
        } else
#endif
        {
            ImGui_ImplSDLRenderer3_NewFrame();
        }
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        app.tick_and_render(now_ms);
        ImGui::Render();

#if defined(_WIN32)
        if (use_d3d11) {
            const float clr[4] = {0.10f, 0.10f, 0.11f, 1.0f};
            d3d.ctx->OMSetRenderTargets(1, &d3d.rtv, nullptr);
            d3d.ctx->ClearRenderTargetView(d3d.rtv, clr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            d3d.present();
            SDL_Delay(4);
        } else
#endif
        {
            SDL_SetRenderDrawColor(sdl_renderer, 25, 25, 28, 255);
            SDL_RenderClear(sdl_renderer);
            ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), sdl_renderer);
            SDL_RenderPresent(sdl_renderer);
        }
    }

    app.shutdown();
#if defined(_WIN32)
    if (use_d3d11) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        d3d.shutdown();
    } else
#endif
    {
        ImGui_ImplSDLRenderer3_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        if (sdl_renderer) SDL_DestroyRenderer(sdl_renderer);
    }
    SDL_DestroyWindow(win);
    SDL_Quit();
    lv_diag_shutdown();
    return 0;
}
