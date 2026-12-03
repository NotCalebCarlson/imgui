#pragma once

enum class BluetoothDetectionResult {
    found,
    none_found,
    unavailable,
};

bool EnsureWlanAutoConfigRunning();
BluetoothDetectionResult DetectBluetoothRadios();