#pragma once

enum class WifiDetectionResult {
    interfaces_found,
    none_found,
    unavailable,
};

enum class BluetoothDetectionResult {
    found,
    none_found,
    unavailable,
};

WifiDetectionResult DetectWifiInterfaces();
BluetoothDetectionResult DetectBluetoothRadios();