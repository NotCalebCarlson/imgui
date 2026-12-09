#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "ui.h"
#include "roboto_font.h"
#include <d3d11.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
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
static HWND                     g_hWnd = nullptr;
static constexpr UINT_PTR       kResizeTimerId = 1;
static bool                     g_imgui_ready = false;
static bool                     g_dx11_backend_initialized = false;
static bool                     g_swap_chain_occluded = false;
static bool                     g_show_demo = false;
static bool                     g_rendering_frame = false;

void RenderMainFrame();
bool RecoverDeviceD3D(HRESULT reason);

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

void WriteCrashOutput(const char *message) {
    application_log.write_crash_log(message);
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

bool ParseNonNegativeInt(const wchar_t *text, int &value) {
  if (text == nullptr || *text == L'\0')
    return false;
  wchar_t *end = nullptr;
  const long parsed = std::wcstol(text, &end, 10);
  if (end == text || *end != L'\0' || parsed < 0 || parsed > 1000)
    return false;
  value = static_cast<int>(parsed);
  return true;
}

bool ParseUiScale(const wchar_t *text, float &value) {
  if (text == nullptr || *text == L'\0')
    return false;
  wchar_t *end = nullptr;
  const float parsed = std::wcstof(text, &end);
  if (end == text || *end != L'\0' || !std::isfinite(parsed) ||
      parsed < 0.5f || parsed > 3.0f)
    return false;
  value = parsed;
  return true;
}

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
    } else if (argument == L"--mdt") {
      options.auto_update_download_install = true;
      options.auto_reboot = true;
      options.auto_activate_windows = true;
      if (index + 1 < argument_count && arguments[index + 1][0] != L'-') {
        options.auto_logon_password = arguments[++index];
        options.has_auto_logon_password = true;
      }
    } else if (argument == L"--auto-activate") {
      options.auto_activate_windows = true;
    } else if (argument == L"--auto-reboot") {
      options.auto_reboot = true;
    } else if (argument == L"--auto-resume") {
      options.auto_resume = true;
    } else if (argument == L"--auto-exit") {
      options.auto_exit = true;
    } else if (argument == L"--reboot-count") {
      if (index + 1 >= argument_count ||
          !ParseNonNegativeInt(arguments[index + 1], options.reboot_count)) {
        MessageBoxW(nullptr,
                    L"--reboot-count requires a non-negative integer value.",
                    L"Driver Installer", MB_OK | MB_ICONERROR);
        result = ArgumentParseResult::error;
        break;
      }
      ++index;
    } else if (argument == L"--max-reboots") {
      if (index + 1 >= argument_count ||
          !ParseNonNegativeInt(arguments[index + 1], options.max_reboots)) {
        MessageBoxW(nullptr,
                    L"--max-reboots requires a non-negative integer value.",
                    L"Driver Installer", MB_OK | MB_ICONERROR);
        result = ArgumentParseResult::error;
        break;
      }
      ++index;
    } else if (argument == L"--auto-logon-user") {
      if (index + 1 >= argument_count || arguments[index + 1][0] == L'\0') {
        MessageBoxW(nullptr, L"--auto-logon-user requires a username.",
                    L"Driver Installer", MB_OK | MB_ICONERROR);
        result = ArgumentParseResult::error;
        break;
      }
      options.auto_logon_user = arguments[++index];
    } else if (argument == L"--auto-logon-password") {
      if (index + 1 >= argument_count) {
        MessageBoxW(nullptr,
                    L"--auto-logon-password requires a password argument.",
                    L"Driver Installer", MB_OK | MB_ICONERROR);
        result = ArgumentParseResult::error;
        break;
      }
      options.auto_logon_password = arguments[++index];
      options.has_auto_logon_password = true;
    } else if (argument == L"--scale") {
      if (index + 1 >= argument_count ||
          !ParseUiScale(arguments[index + 1], options.ui_scale)) {
        MessageBoxW(nullptr,
                    L"--scale requires a number between 0.5 and 3.0.",
                    L"Driver Installer", MB_OK | MB_ICONERROR);
        result = ArgumentParseResult::error;
        break;
      }
      ++index;
    } else if (argument == L"--fake") {
      options.fake_mode = true;
    } else if (argument == L"--console") {
      options.show_console = true;
    } else if (argument == L"--demo") {
      options.show_demo = true;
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
        L"  --mdt [password]\n"
        L"      Shorthand for --auto-update-download-install --auto-reboot "
        L"--auto-activate, optionally setting the AutoAdminLogon password.\n"
        L"  --auto-activate\n"
        L"      Attempt automatic Windows activation if Windows is not "
        L"activated.\n"
        L"  --auto-update-download-install\n"
        L"      Check for updates and automatically download and install "
        L"them.\n"
        L"  --auto-reboot\n"
        L"      When a restart is required, register an elevated ONLOGON "
        L"Scheduled Task, enable AutoAdminLogon, and reboot automatically.\n"
        L"  --auto-resume\n"
        L"      Marks a resumed post-reboot run; cleans up AutoAdminLogon and "
        L"the Scheduled Task once no updates or restarts remain.\n"
        L"  --auto-exit\n"
        L"      Exit automatically when finished and no restart is required.\n"
        L"  --auto-logon-user <name>\n"
        L"      Account used for AutoAdminLogon (default: current user).\n"
        L"  --auto-logon-password <password>\n"
        L"      Password stored in LSA private data for AutoAdminLogon "
        L"(default: blank).\n"
        L"  --max-reboots <count>\n"
        L"      Maximum automatic reboots before stopping (default: 5).\n"
        L"  --scale <factor>\n"
        L"      Scale the UI size (0.5 to 3.0, default: 0.85).\n"
        L"  --fake\n"
        L"      Use simulated hardware and updates; no real checks, "
        L"installations, registry writes, or reboots are performed.\n"
        L"  --console\n"
        L"      Open a diagnostic console window alongside the GUI.\n"
        L"  --demo\n"
        L"      Show the Dear ImGui demo window.\n"
        L"  --help, -h\n"
        L"      Show this help.",
        L"Driver Installer", MB_OK | MB_ICONINFORMATION);
  }
  return result;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    SetUnhandledExceptionFilter(HandleUnhandledException);
    std::set_terminate(HandleTerminate);

    try {
        StartupOptions startup_options;
        const ArgumentParseResult argument_result = ParseCommandLine(startup_options);
        if (argument_result != ArgumentParseResult::success)
            return argument_result == ArgumentParseResult::help ? 0 : 2;
        g_UiScale = startup_options.ui_scale;

        if (startup_options.show_console) {
            if (!application_log.enable_console_output()) {
                application_log.append("[Startup] [Error] Could not initialize diagnostic console output.\n");
                MessageBoxW(nullptr, L"Could not initialize diagnostic console output.",
                            L"Driver Installer", MB_OK | MB_ICONERROR);
                return 1;
            }
            application_log.append("[Startup] Diagnostic console initialized.\n");
        }

        ImGui_ImplWin32_EnableDpiAwareness();
        WNDCLASSEXW wc = { sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, hInstance, nullptr, nullptr, nullptr, nullptr, L"DriverInstallerClass", nullptr };
        ::RegisterClassExW(&wc);
        const int window_width = static_cast<int>(std::lround(760.0f * g_UiScale));
        const int window_height = static_cast<int>(std::lround(820.0f * g_UiScale));
        HWND hwnd = ::CreateWindowW(wc.lpszClassName, L"Driver & Windows Updater", WS_OVERLAPPEDWINDOW, 100, 100, window_width, window_height, nullptr, nullptr, wc.hInstance, nullptr);
        g_hWnd = hwnd;

        if (!CreateDeviceD3D(hwnd)) {
            application_log.append("[Startup] [Error] Failed to create Direct3D 11 device or swap chain.\n");
            CleanupDeviceD3D();
            ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
            return 1;
        }

        ::ShowWindow(hwnd, SW_SHOWDEFAULT);
        ::UpdateWindow(hwnd);

        IMGUI_CHECKVERSION();
        CreateContext();
        StyleColorsDark();
        ApplyUITheme();

        ImGuiIO& io = GetIO();
        g_FontRegular = io.Fonts->AddFontFromMemoryCompressedTTF(RobotoFont_compressed_data, RobotoFont_compressed_size, 20.0f * g_UiScale);
        g_FontLarge = io.Fonts->AddFontFromMemoryCompressedTTF(RobotoFont_compressed_data, RobotoFont_compressed_size, 30.0f * g_UiScale);

        io.IniFilename = nullptr;

        ImGui_ImplWin32_Init(hwnd);
        g_dx11_backend_initialized = ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

        g_show_demo = startup_options.show_demo;
        g_imgui_ready = true;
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

            RenderMainFrame();
            if (ShouldQuitApplication())
                done = true;
        }

        g_imgui_ready = false;
        CleanupUI();
        if (g_dx11_backend_initialized) {
            ImGui_ImplDX11_Shutdown();
            g_dx11_backend_initialized = false;
        }
        ImGui_ImplWin32_Shutdown();
        DestroyContext();

        CleanupDeviceD3D();
        g_hWnd = nullptr;
        ::DestroyWindow(hwnd);
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 0;
    } catch (const std::exception &error) {
        g_imgui_ready = false;
        const char *description = error.what() != nullptr ? error.what() : "(no details)";
        char message[512];
        std::snprintf(message, sizeof(message), "Unhandled runtime error: %s\n", description);
        WriteCrashOutput(message);
        MessageBoxA(nullptr, message, "Driver Installer - Error", MB_OK | MB_ICONERROR);
        return 1;
    } catch (...) {
        g_imgui_ready = false;
        constexpr char message[] = "Unhandled unknown C++ exception in WinMain.\n";
        WriteCrashOutput(message);
        MessageBoxA(nullptr, message, "Driver Installer - Error", MB_OK | MB_ICONERROR);
        return 1;
    }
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

bool RecoverDeviceD3D(HRESULT reason) {
    char log_msg[128];
    std::snprintf(log_msg, sizeof(log_msg),
                  "[Graphics] Recreating Direct3D 11 device after HRESULT 0x%08lX.\n",
                  static_cast<unsigned long>(reason));
    application_log.append(log_msg);

    if (g_dx11_backend_initialized) {
        ImGui_ImplDX11_Shutdown();
        g_dx11_backend_initialized = false;
    }
    CleanupDeviceD3D();
    g_swap_chain_occluded = false;

    if (g_hWnd == nullptr || !::IsWindow(g_hWnd))
        return false;
    if (!CreateDeviceD3D(g_hWnd)) {
        CleanupDeviceD3D();
        return false;
    }
    g_dx11_backend_initialized = ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
    return g_dx11_backend_initialized;
}

void RenderMainFrame() {
    if (!g_imgui_ready || g_rendering_frame)
        return;

    if (g_pd3dDevice == nullptr || g_pSwapChain == nullptr ||
        g_mainRenderTargetView == nullptr || !g_dx11_backend_initialized) {
        if (!RecoverDeviceD3D(DXGI_ERROR_DEVICE_RESET)) {
            ::Sleep(100);
            return;
        }
    }

    if (g_swap_chain_occluded) {
        const HRESULT test_hr = g_pSwapChain->Present(0, DXGI_PRESENT_TEST);
        if (test_hr == DXGI_STATUS_OCCLUDED) {
            ::Sleep(16);
            return;
        }
        g_swap_chain_occluded = false;
        if (test_hr == DXGI_ERROR_DEVICE_REMOVED ||
            test_hr == DXGI_ERROR_DEVICE_RESET) {
            RecoverDeviceD3D(test_hr);
            return;
        }
    }

    g_rendering_frame = true;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    NewFrame();

    RenderUI();
    if (g_show_demo)
        ShowDemoWindow();

    Render();
    const float clear_color[4] = { 0.086f, 0.094f, 0.114f, 1.00f };
    g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
    g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear_color);
    ImGui_ImplDX11_RenderDrawData(GetDrawData());

    const HRESULT present_hr = g_pSwapChain->Present(1, 0);
    g_rendering_frame = false;

    if (present_hr == DXGI_STATUS_OCCLUDED) {
        g_swap_chain_occluded = true;
    } else if (present_hr == DXGI_ERROR_DEVICE_REMOVED ||
               present_hr == DXGI_ERROR_DEVICE_RESET) {
        if (!RecoverDeviceD3D(present_hr))
            ::Sleep(100);
    }
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;
    switch (msg) {
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(560.0f * g_UiScale));
            mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(460.0f * g_UiScale));
            return 0;
        }
        case WM_ENTERSIZEMOVE:
            ::SetTimer(hWnd, kResizeTimerId, 16, nullptr);
            return 0;
        case WM_EXITSIZEMOVE:
            ::KillTimer(hWnd, kResizeTimerId);
            return 0;
        case WM_TIMER:
            if (wParam == kResizeTimerId)
                RenderMainFrame();
            return 0;
        case WM_SIZE:
            if (g_pd3dDevice != nullptr && g_pSwapChain != nullptr && wParam != SIZE_MINIMIZED) {
                CleanupRenderTarget();
                const HRESULT resize_hr = g_pSwapChain->ResizeBuffers(0, (UINT)LOWORD(lParam), (UINT)HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
                if (resize_hr == DXGI_ERROR_DEVICE_REMOVED ||
                    resize_hr == DXGI_ERROR_DEVICE_RESET) {
                    RecoverDeviceD3D(resize_hr);
                } else {
                    CreateRenderTarget();
                }
            }
            return 0;
        case WM_DESTROY:
            ::KillTimer(hWnd, kResizeTimerId);
            ::PostQuitMessage(0);
            return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
