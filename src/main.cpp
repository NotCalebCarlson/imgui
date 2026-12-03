#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "ui.h"
#include "roboto_font.h"
#include <d3d11.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <shellapi.h>
#include <tchar.h>
#include <string_view>

#include "log.h"

using namespace ImGui;

static ID3D11Device*            g_pd3dDevice = nullptr;
static ID3D11DeviceContext*     g_pd3dDeviceContext = nullptr;
static IDXGISwapChain*          g_pSwapChain = nullptr;
static ID3D11RenderTargetView*  g_mainRenderTargetView = nullptr;

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

void WriteCrashOutput(const char *message) {
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (output == nullptr || output == INVALID_HANDLE_VALUE) {
        OutputDebugStringA(message);
        return;
    }

    DWORD written = 0;
    WriteConsoleA(output, message, static_cast<DWORD>(std::strlen(message)), &written, nullptr);
}

void WaitForCrashAcknowledgement() {
    WriteCrashOutput("\nThe application has crashed. Press Enter to close this window.\n");
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (input == nullptr || input == INVALID_HANDLE_VALUE)
        return;

    char buffer[8];
    DWORD read = 0;
    ReadConsoleA(input, buffer, sizeof(buffer), &read, nullptr);
}

LONG WINAPI HandleUnhandledException(EXCEPTION_POINTERS *exception_info) {
    if (exception_info != nullptr && exception_info->ExceptionRecord != nullptr) {
        const auto *record = exception_info->ExceptionRecord;
        char message[128];
        std::snprintf(message, sizeof(message),
                      "Unhandled Windows exception 0x%08lX at address %p.\n",
                      static_cast<unsigned long>(record->ExceptionCode),
                      record->ExceptionAddress);
        WriteCrashOutput(message);
    } else {
        WriteCrashOutput("Unhandled Windows exception (no exception details).\n");
    }
    WaitForCrashAcknowledgement();
    return EXCEPTION_EXECUTE_HANDLER;
}

[[noreturn]] void HandleTerminate() {
    WriteCrashOutput("The C++ runtime is terminating the application.\n");
    const std::exception_ptr exception = std::current_exception();
    if (exception != nullptr) {
        try {
            std::rethrow_exception(exception);
        } catch (const std::exception &error) {
            char message[512];
            const char *description = error.what();
            std::snprintf(message, sizeof(message), "Unhandled exception: %s\n",
                          description != nullptr ? description : "(no details)");
            WriteCrashOutput(message);
        } catch (...) {
            WriteCrashOutput("Unhandled non-standard C++ exception.\n");
        }
    }
    WaitForCrashAcknowledgement();
    std::_Exit(EXIT_FAILURE);
}

enum class ArgumentParseResult { success, help, error };

ArgumentParseResult ParseCommandLine(StartupOptions &options) {
  int argument_count = 0;
  LPWSTR *arguments = CommandLineToArgvW(GetCommandLineW(), &argument_count);
  if (arguments == nullptr) {
    MessageBoxW(nullptr, L"Could not read the command-line arguments.",
                L"Driver Installer", MB_OK | MB_ICONERROR);
    return ArgumentParseResult::error;
  }

  ArgumentParseResult result = ArgumentParseResult::success;
  for (int index = 1; index < argument_count; ++index) {
    const std::wstring_view argument(arguments[index]);
    if (argument == L"--auto-update-download-install") {
      options.auto_update_download_install = true;
    } else if (argument == L"--fake") {
      options.fake_mode = true;
    } else if (argument == L"--help" || argument == L"-h") {
      result = ArgumentParseResult::help;
      break;
    } else {
      MessageBoxW(
          nullptr,
          L"Unknown command-line option. Use --help to see available options.",
          L"Driver Installer", MB_OK | MB_ICONERROR);
      result = ArgumentParseResult::error;
      break;
    }
  }

  LocalFree(arguments);
  if (result == ArgumentParseResult::help) {
    MessageBoxW(
        nullptr,
        L"Available options:\n"
        L"  --auto-update-download-install\n"
        L"      Check for updates and automatically download and install "
        L"them.\n"
        L"  --fake\n"
        L"      Use simulated hardware and updates; no real checks or "
        L"installations are performed.\n"
        L"  --help, -h\n"
        L"      Show this help.",
        L"Driver Installer", MB_OK | MB_ICONINFORMATION);
  }
  return result;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    if (!application_log.enable_console_output()) {
        MessageBoxW(nullptr, L"Could not initialize diagnostic console output.",
                    L"Driver Installer", MB_OK | MB_ICONERROR);
        return 1;
    }
    SetUnhandledExceptionFilter(HandleUnhandledException);
    std::set_terminate(HandleTerminate);
    application_log.append("[Startup] Diagnostic console initialized.\n");

    StartupOptions startup_options;
    const ArgumentParseResult argument_result = ParseCommandLine(startup_options);
    if (argument_result != ArgumentParseResult::success)
        return argument_result == ArgumentParseResult::help ? 0 : 2;

    ImGui_ImplWin32_EnableDpiAwareness();
    WNDCLASSEXW wc = { sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, hInstance, nullptr, nullptr, nullptr, nullptr, L"DriverInstallerClass", nullptr };
    ::RegisterClassExW(&wc);
    HWND hwnd = ::CreateWindowW(wc.lpszClassName, L"Driver Installer", WS_OVERLAPPEDWINDOW, 100, 100, 700, 800, nullptr, nullptr, wc.hInstance, nullptr);

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ::ShowWindow(hwnd, SW_SHOWDEFAULT);
    ::UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    CreateContext();
    StyleColorsDark();

    ImGuiIO& io = GetIO();
    g_FontRegular = io.Fonts->AddFontFromMemoryCompressedTTF(RobotoFont_compressed_data, RobotoFont_compressed_size, 20.0f);
    g_FontLarge = io.Fonts->AddFontFromMemoryCompressedTTF(RobotoFont_compressed_data, RobotoFont_compressed_size, 30.0f);

    io.IniFilename = nullptr;

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    StartAutomaticTasks(startup_options);

    bool done = false;
    while (!done) {
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done) break;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        NewFrame();

        RenderUI();
        ShowDemoWindow();

        Render();
        const float clear_color[4] = { 0.10f, 0.10f, 0.12f, 1.00f };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear_color);
        ImGui_ImplDX11_RenderDrawData(GetDrawData());

        g_pSwapChain->Present(1, 0);
    }

    CleanupUI();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    DestroyContext();

    CleanupDeviceD3D();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    HRESULT res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res == DXGI_ERROR_UNSUPPORTED)
        res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res != S_OK)
        return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
    if (pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) { g_mainRenderTargetView->Release(); g_mainRenderTargetView = nullptr; }
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;
    switch (msg) {
        case WM_SIZE:
            if (g_pd3dDevice != nullptr && wParam != SIZE_MINIMIZED) {
                CleanupRenderTarget();
                g_pSwapChain->ResizeBuffers(0, (UINT)LOWORD(lParam), (UINT)HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
                CreateRenderTarget();
            }
            return 0;
        case WM_DESTROY:
            ::PostQuitMessage(0);
            return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
