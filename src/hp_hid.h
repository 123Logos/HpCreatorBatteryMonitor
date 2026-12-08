#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace hp {

constexpr uint16_t kHpVendorId  = 0x03F0;
constexpr uint16_t kHpUsbPid    = 0x544A; // HP 930/935 Creator 2.4G Dongle
constexpr uint16_t kHpBtPid     = 0x524A; // HP 930/935 Creator Bluetooth
constexpr uint16_t kHpSignature = 0x0CF3;

enum class ConnectionState : int {
    Disconnected = 0, // Dongle not found
    Sleeping     = 1, // Dongle present, mouse did not reply (asleep or off)
    Connected    = 2, // Real battery reading received
    Demo         = 3  // User enabled demo mode
};

enum class ChargeState : int {
    Discharging = 0,
    Charging    = 1,
    Full        = 2
};

struct BatteryStatus {
    ConnectionState state         = ConnectionState::Disconnected;
    ChargeState     chargeState   = ChargeState::Discharging;
    int             percent       = -1;     // 0..100, -1 if unknown
    bool            charging      = false;
    bool            lowBattery    = false;
    bool            critBattery   = false;
    uint8_t         rawLevel      = 0;      // kind=6 payload[4]
    uint8_t         rawChargeByte = 0;      // kind=6 payload[5]
    uint8_t         lowThresh     = 0;
    uint8_t         critThresh    = 0;
    uint16_t        vid           = 0;
    uint16_t        pid           = 0;
    std::string     deviceName;
    std::string     firmwareVersion;
    std::string     serialNumber;
    std::string     activePath;
    std::string     lastSyncClock;          // Local "HH:MM" of last successful battery read
    uint64_t        lastUpdateMs  = 0;
};

struct HidDeviceEntry {
    uint16_t     vid = 0;
    uint16_t     pid = 0;
    int          interfaceNumber = -1;
    uint16_t     usagePage = 0;
    uint16_t     usage = 0;
    std::string  path;
    std::wstring manufacturer;
    std::wstring product;
};

// Enumerate all HP HID interfaces (or all HID interfaces if vidFilter == 0)
std::vector<HidDeviceEntry> EnumerateHidDevices(uint16_t vidFilter = kHpVendorId);

// Perform a synchronous single battery/firmware probe
BatteryStatus ProbeHpMouseOnce(const std::wstring& logPath, bool verboseLog = true);

// Query kind 0x00..0x0F on HP 2.4G receiver + inspect other vendor collections/feature reports,
// appending full timestamped 21-byte hex responses to logPath. Returns total captured responses.
int DumpFullHidSnapshot(const std::wstring& logPath);

// Persistent event-driven + fast-reconnect (<1s) battery monitor
class BatteryMonitor {
public:
    using Callback = std::function<void(const BatteryStatus&)>;

    BatteryMonitor();
    ~BatteryMonitor();

    BatteryMonitor(const BatteryMonitor&) = delete;
    BatteryMonitor& operator=(const BatteryMonitor&) = delete;

    void Start(int pollIntervalSec, const std::wstring& logPath, bool enableDebugLog, Callback onUpdate);
    void Stop();

    void SetPollInterval(int seconds);
    void RequestImmediateRefresh();
    void NotifyDeviceChange();

    BatteryStatus GetStatus() const;

private:
    void WorkerLoop();
    void PublishStatus(const BatteryStatus& status);

    mutable std::mutex mutex_;
    BatteryStatus      status_;
    Callback           callback_;
    std::wstring       logPath_;
    bool               enableDebugLog_ = false;
    std::atomic<int>   pollIntervalSec_{15};
    std::atomic<bool>  running_{false};
    std::atomic<bool>  refreshRequested_{false};
    std::atomic<bool>  deviceChanged_{false};
    void*              wakeEvent_ = nullptr; // Win32 HANDLE
    std::thread        worker_;
};

} // namespace hp
