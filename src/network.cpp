#include <format>

#include <windows.h>

#include <bluetoothapis.h>
#include <winsvc.h>
#include <wlanapi.h>

#include "log.h"
#include "network.h"

static bool EnsureWlanAutoConfigRunning() {
    SC_HANDLE service_manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (service_manager == nullptr) {
        const DWORD error = GetLastError();
        application_log.append(std::format("[Hardware] [Warning] Could not connect to the Service "
                                           "Control Manager (error code {})\n",
                                           error));
        return false;
    }

    SC_HANDLE service =
        OpenServiceW(service_manager, L"WlanSvc", SERVICE_QUERY_STATUS | SERVICE_START);
    if (service == nullptr) {
        const DWORD error = GetLastError();
        CloseServiceHandle(service_manager);
        application_log.append(std::format(
            "[Hardware] [Warning] Could not open WLAN AutoConfig service (error code {})\n",
            error));
        return false;
    }

    SERVICE_STATUS_PROCESS status{};
    DWORD bytes_needed = 0;
    if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&status),
                              sizeof(status), &bytes_needed)) {
        const DWORD error = GetLastError();
        CloseServiceHandle(service);
        CloseServiceHandle(service_manager);
        application_log.append(std::format(
            "[Hardware] [Warning] Could not query WLAN AutoConfig service status (error code {})\n",
            error));
        return false;
    }

    if (status.dwCurrentState == SERVICE_STOPPED) {
        if (!StartServiceW(service, 0, nullptr)) {
            const DWORD error = GetLastError();
            if (error != ERROR_SERVICE_ALREADY_RUNNING) {
                CloseServiceHandle(service);
                CloseServiceHandle(service_manager);
                application_log.append(std::format("[Hardware] [Warning] Could not start WLAN "
                                                   "AutoConfig service (error code {})\n",
                                                   error));
                return false;
            }
        } else {
            application_log.append("[Hardware] Starting WLAN AutoConfig service\n");
        }
    } else if (status.dwCurrentState == SERVICE_RUNNING) {
        application_log.append("[Hardware] WLAN AutoConfig service is already running\n");
        CloseServiceHandle(service);
        CloseServiceHandle(service_manager);
        return true;
    } else if (status.dwCurrentState != SERVICE_START_PENDING) {
        const DWORD state = status.dwCurrentState;
        CloseServiceHandle(service);
        CloseServiceHandle(service_manager);
        application_log.append(std::format("[Hardware] [Warning] WLAN AutoConfig service is not "
                                           "startable in its current state ({})\n",
                                           state));
        return false;
    }

    const ULONGLONG deadline = GetTickCount64() + 15000;
    do {
        Sleep(250);
        if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                                  reinterpret_cast<LPBYTE>(&status), sizeof(status),
                                  &bytes_needed)) {
            const DWORD error = GetLastError();
            CloseServiceHandle(service);
            CloseServiceHandle(service_manager);
            application_log.append(std::format("[Hardware] [Warning] Could not query WLAN "
                                               "AutoConfig service status (error code {})\n",
                                               error));
            return false;
        }
        if (status.dwCurrentState == SERVICE_RUNNING) {
            CloseServiceHandle(service);
            CloseServiceHandle(service_manager);
            application_log.append("[Hardware] WLAN AutoConfig service is running\n");
            return true;
        }
        if (status.dwCurrentState != SERVICE_START_PENDING)
            break;
    } while (GetTickCount64() < deadline);

    const DWORD state = status.dwCurrentState;
    CloseServiceHandle(service);
    CloseServiceHandle(service_manager);
    application_log.append(std::format("[Hardware] [Warning] WLAN AutoConfig service did not reach "
                                       "the running state (current state: {})\n",
                                       state));
    return false;
}

WifiDetectionResult DetectWifiInterfaces() {
    if (!EnsureWlanAutoConfigRunning()) {
        return WifiDetectionResult::unavailable;
    }

    HANDLE client = nullptr;
    DWORD version = 0;
    const DWORD open_status = WlanOpenHandle(2, nullptr, &version, &client);
    if (open_status != ERROR_SUCCESS) {
        application_log.append(std::format(
            "[Hardware] [Warning] Could not open a WLAN client handle (error code {})\n",
            open_status));
        return WifiDetectionResult::unavailable;
    }

    PWLAN_INTERFACE_INFO_LIST interfaces = nullptr;
    const DWORD enum_status = WlanEnumInterfaces(client, nullptr, &interfaces);
    if (enum_status != ERROR_SUCCESS) {
        if (interfaces != nullptr)
            WlanFreeMemory(interfaces);
        WlanCloseHandle(client, nullptr);
        application_log.append(std::format(
            "[Hardware] [Warning] Could not enumerate WLAN interfaces (error code {})\n",
            enum_status));
        return WifiDetectionResult::unavailable;
    }
    if (interfaces == nullptr) {
        WlanCloseHandle(client, nullptr);
        application_log.append(
            "[Hardware] [Warning] WLAN interface enumeration returned no interface list\n");
        return WifiDetectionResult::unavailable;
    }

    const DWORD interface_count = interfaces->dwNumberOfItems;
    WlanFreeMemory(interfaces);
    WlanCloseHandle(client, nullptr);

    if (interface_count == 0) {
        application_log.append("[Hardware] No WLAN interfaces were enumerated\n");
        return WifiDetectionResult::none_found;
    }

    application_log.append(
        std::format("[Hardware] Enumerated {} WLAN interface(s)\n", interface_count));
    return WifiDetectionResult::interfaces_found;
}

BluetoothDetectionResult DetectBluetoothRadios() {
    BLUETOOTH_FIND_RADIO_PARAMS params{};
    params.dwSize = sizeof(params);
    HANDLE radio = nullptr;
    HBLUETOOTH_RADIO_FIND find = BluetoothFindFirstRadio(&params, &radio);
    if (find == nullptr) {
        const DWORD error = GetLastError();
        if (error == ERROR_NO_MORE_ITEMS) {
            application_log.append("[Hardware] No Bluetooth radios were found\n");
            return BluetoothDetectionResult::none_found;
        }
        application_log.append(std::format(
            "[Hardware] [Warning] Could not enumerate Bluetooth radios (error code {})\n", error));
        return BluetoothDetectionResult::unavailable;
    }

    DWORD radio_count = 0;
    do {
        ++radio_count;
        CloseHandle(radio);
        radio = nullptr;
    } while (BluetoothFindNextRadio(find, &radio));

    const DWORD error = GetLastError();
    BluetoothFindRadioClose(find);
    if (radio_count == 0) {
        application_log.append(std::format(
            "[Hardware] [Warning] Bluetooth radio enumeration failed (error code {})\n", error));
        return BluetoothDetectionResult::unavailable;
    }

    if (error != ERROR_NO_MORE_ITEMS) {
        application_log.append(std::format("[Hardware] [Warning] Bluetooth radio enumeration "
                                           "stopped after {} radio(s) (error code {})\n",
                                           radio_count, error));
    } else {
        application_log.append(
            std::format("[Hardware] Found {} Bluetooth radio(s)\n", radio_count));
    }
    return BluetoothDetectionResult::found;
}