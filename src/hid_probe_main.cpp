#include "hp_hid.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);

    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path logPath = std::filesystem::path(exePath).parent_path() / L"hid_debug.log";

    if (argc > 1 && std::strcmp(argv[1], "--dump-hid") == 0) {
        std::cout << "Running full HID snapshot (kind 0x00..0x0F) -> " << logPath.string() << "\n";
        int cnt = hp::DumpFullHidSnapshot(logPath.wstring());
        std::cout << "Snapshot complete: captured " << cnt << " response(s).\n";
        return 0;
    }

    std::cout << "=== HP Creator 930/935 2.4G HID Probe ===\n";
    std::cout << "Log file: " << logPath.string() << "\n\n";

    auto devs = hp::EnumerateHidDevices(hp::kHpVendorId);
    std::cout << "Found " << devs.size() << " HP (VID 0x03F0) HID collection(s):\n";
    for (const auto& d : devs) {
        std::printf("  VID=0x%04X PID=0x%04X MI=%d UsagePage=0x%04X Usage=0x%04X\n    Path: %s\n",
                    d.vid, d.pid, d.interfaceNumber, d.usagePage, d.usage, d.path.c_str());
    }
    std::cout << "\nProbing HP Creator 930/935 protocol...\n";

    auto st = hp::ProbeHpMouseOnce(logPath.wstring(), true);
    switch (st.state) {
        case hp::ConnectionState::Connected:
            std::printf("\n[CONNECTED] Device: %s | FW: %s | Serial: %s\n",
                        st.deviceName.c_str(), st.firmwareVersion.c_str(), st.serialNumber.c_str());
            std::printf("  Battery : %d%% (levelByte[4]=0x%02X, chargeByte[5]=0x%02X, charging=%s, lowThresh=%u, critThresh=%u)\n",
                        st.percent, st.rawLevel, st.rawChargeByte, st.charging ? "YES" : "NO", st.lowThresh, st.critThresh);
            std::printf("  HID Path: %s\n", st.activePath.c_str());
            return 0;
        case hp::ConnectionState::Sleeping:
            std::printf("\n[SLEEPING] Dongle found (VID=0x%04X PID=0x%04X), no battery reply yet.\n",
                        st.vid, st.pid);
            std::printf("  Check hid_debug.log for raw TX/RX frames.\n");
            return 0;
        default:
            std::printf("\n[DISCONNECTED] HP Creator 2.4G dongle (VID 0x03F0 / PID 0x544A) not detected.\n");
            return 0;
    }
}
