#include "hp_hid.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "hidapi.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace hp {

namespace {

uint64_t NowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::string CurrentTimestamp() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

std::string CurrentClockHHMM() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%02u:%02u", st.wHour, st.wMinute);
    return buf;
}

std::string BytesToHex(const uint8_t* data, size_t len) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (size_t i = 0; i < len; ++i) {
        if (i > 0) oss << ' ';
        oss << std::setw(2) << static_cast<unsigned>(data[i]);
    }
    return oss.str();
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

const char* ChargeStateName(ChargeState cs) {
    switch (cs) {
        case ChargeState::Charging: return "Charging";
        case ChargeState::Full:     return "Full";
        default:                    return "Discharging";
    }
}

void AppendLogLine(const std::wstring& path, const std::string& msg) {
    if (path.empty()) return;
    static std::mutex logMutex;
    std::lock_guard<std::mutex> lock(logMutex);

    WIN32_FILE_ATTRIBUTE_DATA attr{};
    bool truncate = false;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr)) {
        uint64_t sz = (static_cast<uint64_t>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
        if (sz > 512 * 1024) truncate = true;
    }
    std::ofstream file(path.c_str(), std::ios::out | (truncate ? std::ios::trunc : std::ios::app));
    if (file.is_open()) {
        file << '[' << CurrentTimestamp() << "] " << msg << '\n';
    }
}

class DebugLogger {
public:
    explicit DebugLogger(const std::wstring& path, bool enabled)
        : path_(path), enabled_(enabled) {}

    void Log(const std::string& msg) const {
        if (!enabled_) return;
        AppendLogLine(path_, msg);
    }

private:
    std::wstring path_;
    bool         enabled_ = false;
};

struct HpHeader {
    uint16_t signature       = 0;
    uint8_t  compositeDevice = 0;
    uint16_t length          = 0;
    uint8_t  sequence        = 0;

    static bool Parse(const uint8_t* data, size_t len, HpHeader& out) {
        if (len < 4) return false;
        out.signature       = static_cast<uint16_t>(data[0] | ((data[1] & 0x0F) << 8));
        out.compositeDevice = static_cast<uint8_t>((data[1] >> 4) & 0x0F);
        out.length          = static_cast<uint16_t>(data[2] | ((data[3] & 0x03) << 8));
        out.sequence        = static_cast<uint8_t>((data[3] >> 2) & 0x3F);
        return true;
    }

    std::optional<uint16_t> Kind() const {
        if (signature < kHpSignature) return std::nullopt;
        return static_cast<uint16_t>(signature - kHpSignature);
    }
};

struct ParsedEvent {
    bool        hasFirmware = false;
    std::string firmwareVersion;
    std::string deviceName;
    std::string serialNumber;

    bool                 hasBattery      = false;
    uint8_t              lowLevel        = 0;
    uint8_t              critLevel       = 0;
    uint8_t              powerOffTimeout = 0;
    uint8_t              autoReportDelay = 0;
    uint8_t              level           = 0;
    uint8_t              rawLevelByte    = 0;
    uint8_t              rawChargeByte   = 0;
    ChargeState          chargeState     = ChargeState::Discharging;
    bool                 charging        = false;
    std::vector<uint8_t> rawPayload;

    bool                 hasOtherKind    = false;
    uint16_t             otherKind       = 0;
    std::vector<uint8_t> otherPayload;
};

class HpPacketAssembler {
public:
    void Reset() {
        incoming_.clear();
        hasHeader_ = false;
    }

    bool FeedReport1(const uint8_t* data, size_t len, ParsedEvent& outEvent, const DebugLogger& logger) {
        HpHeader hdr{};
        if (!HpHeader::Parse(data, len, hdr)) return false;

        auto kindOpt = hdr.Kind();
        {
            std::ostringstream oss;
            oss << "  RX hdr: sig=0x" << std::hex << std::setw(4) << std::setfill('0') << hdr.signature
                << std::dec << " comp=" << static_cast<int>(hdr.compositeDevice)
                << " len=" << hdr.length << " seq=" << static_cast<int>(hdr.sequence);
            if (kindOpt) oss << " kind=" << *kindOpt;
            logger.Log(oss.str());
        }

        if (!kindOpt) return false;
        const uint16_t kind = *kindOpt;

        if (hdr.sequence == 0) {
            incoming_.clear();
            curHeader_ = hdr;
            hasHeader_ = true;
        } else {
            if (!hasHeader_) return false;
            if (hdr.signature != curHeader_.signature || hdr.sequence != curHeader_.sequence + 1) {
                incoming_.clear();
                hasHeader_ = false;
                return false;
            }
            curHeader_.sequence = hdr.sequence;
        }

        if (len > 4) {
            incoming_.insert(incoming_.end(), data + 4, data + len);
        }

        if (incoming_.size() < curHeader_.length) {
            return false;
        }

        std::vector<uint8_t> payload = std::move(incoming_);
        payload.resize(curHeader_.length);
        incoming_.clear();
        hasHeader_ = false;

        logger.Log("  Assembled kind=" + std::to_string(kind) + " payload(" +
                   std::to_string(payload.size()) + "): " + BytesToHex(payload.data(), payload.size()));

        if (kind == 1 && payload.size() >= 4) {
            uint16_t fw    = static_cast<uint16_t>(payload[0] | (payload[1] << 8));
            uint16_t major = fw / 1000;
            uint16_t minor = (fw % 1000) / 10;
            uint16_t patch = fw % 10;
            char fwBuf[32]{};
            std::snprintf(fwBuf, sizeof(fwBuf), "%u.%u.%u", major, minor, patch);
            outEvent.hasFirmware     = true;
            outEvent.firmwareVersion = fwBuf;

            std::vector<std::string> items;
            size_t i = 4;
            while (i < payload.size()) {
                size_t sz = payload[i++];
                if (sz == 0) {
                    items.emplace_back();
                    continue;
                }
                size_t avail = std::min(sz, payload.size() - i);
                std::string s(reinterpret_cast<const char*>(payload.data() + i), avail);
                while (!s.empty() && s.back() == '\0') s.pop_back();
                items.push_back(std::move(s));
                i += avail;
            }
            if (!items.empty()) outEvent.deviceName = items[0];
            if (items.size() > 1) outEvent.serialNumber = items[1];
            return true;
        }

        if (kind == 6 && payload.size() >= 5) {
            outEvent.hasBattery      = true;
            outEvent.lowLevel        = payload[0];
            outEvent.critLevel       = payload[1];
            outEvent.powerOffTimeout = payload[2];
            outEvent.autoReportDelay = payload[3];
            outEvent.rawLevelByte    = payload[4];
            outEvent.rawChargeByte   = (payload.size() >= 6) ? payload[5] : 0x00;
            outEvent.rawPayload      = payload;

            bool        isCharging = false;
            ChargeState cState     = ChargeState::Discharging;
            uint8_t     pct        = payload[4];

            if (pct > 100 && (pct & 0x80) != 0 && (pct & 0x7F) <= 100) {
                pct        = static_cast<uint8_t>(pct & 0x7F);
                isCharging = true;
                cState     = (pct >= 100) ? ChargeState::Full : ChargeState::Charging;
            }

            if (payload.size() >= 6) {
                const uint8_t cb = payload[5];
                if (cb == 0x01) {
                    isCharging = true;
                    cState     = ChargeState::Charging;
                } else if (cb == 0x02) {
                    isCharging = true;
                    cState     = ChargeState::Full;
                } else if (cb != 0x00 && cb < 0xFE) {
                    isCharging = true;
                    cState     = ((cb & 0x02) != 0 && (cb & 0x01) == 0) ? ChargeState::Full : ChargeState::Charging;
                }
            }

            outEvent.level       = pct;
            outEvent.charging    = isCharging;
            outEvent.chargeState = cState;
            return true;
        }

        outEvent.hasOtherKind = true;
        outEvent.otherKind    = kind;
        outEvent.otherPayload = std::move(payload);
        return true;
    }

private:
    HpHeader             curHeader_{};
    bool                 hasHeader_ = false;
    std::vector<uint8_t> incoming_;
};

std::vector<uint8_t> BuildReport1(uint16_t kind, const std::vector<uint8_t>& payload) {
    const uint16_t sig = static_cast<uint16_t>(kHpSignature + kind);
    std::vector<uint8_t> buf(21, 0);
    buf[0] = 0x01; // Report ID 1
    buf[1] = static_cast<uint8_t>(sig & 0xFF);
    buf[2] = static_cast<uint8_t>((sig >> 8) & 0x0F);
    buf[3] = static_cast<uint8_t>(payload.size() & 0xFF);
    buf[4] = static_cast<uint8_t>((payload.size() >> 8) & 0x03);
    const size_t copyLen = std::min<size_t>(payload.size(), 16);
    if (copyLen > 0) {
        std::memcpy(buf.data() + 5, payload.data(), copyLen);
    }
    return buf;
}

bool InitHidApiOnce() {
    static std::mutex initMutex;
    static bool initialized = false;
    std::lock_guard<std::mutex> lock(initMutex);
    if (!initialized) {
        if (hid_init() == 0) {
            initialized = true;
        }
    }
    return initialized;
}

bool IsTargetHpMouse(const HidDeviceEntry& e) {
    return e.vid == kHpVendorId && (e.pid == kHpUsbPid || e.pid == kHpBtPid);
}

int ScoreCandidate(const HidDeviceEntry& e) {
    int score = 0;
    if (e.pid == kHpUsbPid) score += 100;
    if (e.pid == kHpBtPid) score += 90;
    if (e.interfaceNumber == 1) score += 50;
    if (e.usagePage >= 0xFF00) score += 40;
    if (e.usagePage == 0xFF00) score += 15;
    if (e.usagePage == 0xFF01 || e.usagePage == 0xFFA0) score += 8;
    if (e.usagePage == 0x0001 || e.usagePage == 0x000C) score -= 30;
    return score;
}

std::mutex  gLastWorkingMutex;
std::string gLastWorkingPath;

void ApplyBatteryEventToStatus(const ParsedEvent& ev, const HidDeviceEntry& entry, BatteryStatus& outStatus) {
    outStatus.state         = ConnectionState::Connected;
    outStatus.percent       = std::clamp(static_cast<int>(ev.level), 0, 100);
    outStatus.rawLevel      = ev.rawLevelByte;
    outStatus.rawChargeByte = ev.rawChargeByte;
    outStatus.charging      = ev.charging;
    outStatus.chargeState   = ev.chargeState;
    outStatus.lowThresh     = ev.lowLevel;
    outStatus.critThresh    = ev.critLevel;
    const int lowLimit      = (ev.lowLevel > 0 && ev.lowLevel < 100) ? static_cast<int>(ev.lowLevel) : 20;
    const int critLimit     = (ev.critLevel > 0 && ev.critLevel < 100) ? static_cast<int>(ev.critLevel) : 10;
    outStatus.lowBattery    = (outStatus.percent <= lowLimit);
    outStatus.critBattery   = (outStatus.percent <= critLimit);
    outStatus.vid           = entry.vid;
    outStatus.pid           = entry.pid;
    outStatus.activePath    = entry.path;
    outStatus.lastUpdateMs  = NowMs();
    outStatus.lastSyncClock = CurrentClockHHMM();
    if (outStatus.deviceName.empty()) {
        outStatus.deviceName = !entry.product.empty() ? WideToUtf8(entry.product) : "HP Creator 930/935";
    }
}

void LogBatteryDelta(const std::wstring& logPath, const ParsedEvent& ev,
                     const uint8_t* rawFrame, size_t rawLen, const char* tag) {
    std::ostringstream oss;
    oss << "[" << tag << "] payload(" << ev.rawPayload.size() << ")="
        << BytesToHex(ev.rawPayload.data(), ev.rawPayload.size())
        << " | levelByte[4]=0x" << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(ev.rawLevelByte)
        << std::dec << "(" << static_cast<int>(ev.level) << "%)"
        << " | chargeByte[5]=0x" << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(ev.rawChargeByte)
        << " (" << ChargeStateName(ev.chargeState) << ")"
        << " | rawFrame(" << std::dec << rawLen << ")=" << BytesToHex(rawFrame, rawLen);
    AppendLogLine(logPath, oss.str());
}

std::vector<HidDeviceEntry> GetSortedCandidates() {
    auto allHp = EnumerateHidDevices(kHpVendorId);
    std::vector<HidDeviceEntry> candidates;
    for (const auto& d : allHp) {
        if (IsTargetHpMouse(d) && d.usagePage >= 0xFF00) {
            candidates.push_back(d);
        }
    }

    std::string cachedPath;
    {
        std::lock_guard<std::mutex> lock(gLastWorkingMutex);
        cachedPath = gLastWorkingPath;
    }

    std::stable_sort(candidates.begin(), candidates.end(), [&](const HidDeviceEntry& a, const HidDeviceEntry& b) {
        const bool aCached = (!cachedPath.empty() && a.path == cachedPath);
        const bool bCached = (!cachedPath.empty() && b.path == cachedPath);
        if (aCached != bCached) return aCached > bCached;
        return ScoreCandidate(a) > ScoreCandidate(b);
    });
    return candidates;
}

bool QuerySingleCollection(const HidDeviceEntry& entry, BatteryStatus& outStatus,
                           const DebugLogger& logger, const std::wstring& logPath) {
    hid_device* dev = hid_open_path(entry.path.c_str());
    if (!dev) {
        logger.Log("  hid_open_path failed for " + entry.path);
        return false;
    }

    uint8_t drainBuf[64]{};
    for (int i = 0; i < 4; ++i) {
        if (hid_read_timeout(dev, drainBuf, sizeof(drainBuf), 5) <= 0) break;
    }

    const auto fwPkt  = BuildReport1(0, {});
    const auto batPkt = BuildReport1(5, {0xFF, 0xFF, 0xFF, 0x06});

    int wBat = hid_write(dev, batPkt.data(), batPkt.size());
    if (wBat < 0) {
        hid_close(dev);
        return false;
    }
    logger.Log("  TX battery(" + std::to_string(wBat) + "): " + BytesToHex(batPkt.data(), batPkt.size()));

    int wFw = hid_write(dev, fwPkt.data(), fwPkt.size());
    if (wFw > 0) {
        logger.Log("  TX firmware(" + std::to_string(wFw) + "): " + BytesToHex(fwPkt.data(), fwPkt.size()));
    }

    HpPacketAssembler    assembler;
    ParsedEvent          accum{};
    std::vector<uint8_t> lastBatFrame;

    const uint64_t deadline = NowMs() + 900;
    uint8_t rxBuf[64]{};

    while (NowMs() < deadline) {
        uint64_t now       = NowMs();
        int      remaining = static_cast<int>(deadline > now ? (deadline - now) : 0);
        int      timeout   = std::min(remaining, 180);
        int      r         = hid_read_timeout(dev, rxBuf, sizeof(rxBuf), timeout);
        if (r < 0) break;
        if (r == 0) {
            if (accum.hasBattery) break;
            continue;
        }

        logger.Log("  RX(" + std::to_string(r) + "): " + BytesToHex(rxBuf, static_cast<size_t>(r)));

        if (rxBuf[0] == 0x01 && r > 1) {
            ParsedEvent ev{};
            if (assembler.FeedReport1(rxBuf + 1, static_cast<size_t>(r - 1), ev, logger)) {
                if (ev.hasBattery) {
                    accum.hasBattery      = true;
                    accum.level           = ev.level;
                    accum.rawLevelByte    = ev.rawLevelByte;
                    accum.rawChargeByte   = ev.rawChargeByte;
                    accum.lowLevel        = ev.lowLevel;
                    accum.critLevel       = ev.critLevel;
                    accum.powerOffTimeout = ev.powerOffTimeout;
                    accum.autoReportDelay = ev.autoReportDelay;
                    accum.charging        = ev.charging;
                    accum.chargeState     = ev.chargeState;
                    accum.rawPayload      = ev.rawPayload;
                    lastBatFrame.assign(rxBuf, rxBuf + r);
                }
                if (ev.hasFirmware) {
                    accum.hasFirmware     = true;
                    accum.firmwareVersion = ev.firmwareVersion;
                    accum.deviceName      = ev.deviceName;
                    accum.serialNumber    = ev.serialNumber;
                }
                if (accum.hasBattery && accum.hasFirmware) break;
            }
        }
    }

    hid_close(dev);

    if (accum.hasBattery) {
        ApplyBatteryEventToStatus(accum, entry, outStatus);
        if (accum.hasFirmware) {
            outStatus.firmwareVersion = accum.firmwareVersion;
            outStatus.deviceName      = accum.deviceName;
            outStatus.serialNumber    = accum.serialNumber;
        }
        if (!logPath.empty()) {
            LogBatteryDelta(logPath, accum, lastBatFrame.data(), lastBatFrame.size(), "PROBE_BATTERY");
        }
        return true;
    }
    return false;
}

int RunSnapshotOnOpenHandle(hid_device* existingDev, const HidDeviceEntry* existingEntry,
                            const std::wstring& logPath) {
    AppendLogLine(logPath, "================ HID SNAPSHOT BEGIN ================");
    auto candidates = GetSortedCandidates();

    if (candidates.empty()) {
        AppendLogLine(logPath, "  [SNAPSHOT] No HP 930/935 vendor HID collections found.");
        AppendLogLine(logPath, "================ HID SNAPSHOT END (0 responses) ================");
        return 0;
    }

    int totalResponses = 0;

    for (const auto& cand : candidates) {
        std::ostringstream hdr;
        hdr << "  [COLLECTION] VID=0x" << std::hex << std::setw(4) << std::setfill('0') << cand.vid
            << " PID=0x" << std::setw(4) << cand.pid
            << " MI=" << std::dec << cand.interfaceNumber
            << " UP=0x" << std::hex << std::setw(4) << cand.usagePage
            << " U=0x" << std::setw(4) << cand.usage
            << " path=" << cand.path;
        AppendLogLine(logPath, hdr.str());

        bool        borrowed = (existingDev != nullptr && existingEntry != nullptr && existingEntry->path == cand.path);
        hid_device* dev      = borrowed ? existingDev : hid_open_path(cand.path.c_str());
        if (!dev) {
            AppendLogLine(logPath, "    open failed");
            continue;
        }

        // Drain stale input queue
        uint8_t rxBuf[64]{};
        for (int d = 0; d < 6; ++d) {
            int r = hid_read_timeout(dev, rxBuf, sizeof(rxBuf), 5);
            if (r <= 0) break;
            AppendLogLine(logPath, "    [DRAIN] RX(" + std::to_string(r) + "): " + BytesToHex(rxBuf, static_cast<size_t>(r)));
        }

        // Probe read-only Feature Reports (Report IDs 0..4) on every vendor collection
        for (uint8_t rid = 0; rid <= 4; ++rid) {
            uint8_t feat[64]{};
            feat[0] = rid;
            int fr = hid_get_feature_report(dev, feat, sizeof(feat));
            if (fr > 0) {
                totalResponses++;
                AppendLogLine(logPath, "    [FEATURE rid=" + std::to_string(rid) + "] (" +
                                       std::to_string(fr) + "): " + BytesToHex(feat, static_cast<size_t>(fr)));
            }
        }

        // On primary command collection (UP=0xFF00), query kind = 0x00 .. 0x0F (read-only queries!)
        if (cand.usagePage == 0xFF00) {
            for (uint16_t kind = 0x00; kind <= 0x0F; ++kind) {
                std::vector<uint8_t> payload;
                if (kind == 5) {
                    payload = {0xFF, 0xFF, 0xFF, 0x06}; // Safe query_battery (do not overwrite thresholds)
                } else if (kind == 13) {
                    payload = {0x00, 0x00};             // Safe query_button status
                }
                const auto tx = BuildReport1(kind, payload);
                int w = hid_write(dev, tx.data(), tx.size());
                if (w < 0) {
                    AppendLogLine(logPath, "    [kind=0x" + BytesToHex(reinterpret_cast<const uint8_t*>(&kind), 1) +
                                           "] TX failed");
                    continue;
                }

                // Read all response frames for up to 110ms per kind
                const uint64_t deadline = NowMs() + 110;
                int            kindRx   = 0;
                while (NowMs() < deadline) {
                    int rem = static_cast<int>(deadline - NowMs());
                    int r   = hid_read_timeout(dev, rxBuf, sizeof(rxBuf), std::min(rem, 45));
                    if (r <= 0) break;
                    kindRx++;
                    totalResponses++;

                    std::ostringstream line;
                    line << "    [kind=0x" << std::hex << std::setw(2) << std::setfill('0') << kind
                         << " sig=0x" << std::setw(4) << (kHpSignature + kind) << std::dec
                         << "] RX(" << r << "): " << BytesToHex(rxBuf, static_cast<size_t>(r));
                    AppendLogLine(logPath, line.str());
                }
                if (kindRx == 0) {
                    std::ostringstream line;
                    line << "    [kind=0x" << std::hex << std::setw(2) << std::setfill('0') << kind
                         << " sig=0x" << std::setw(4) << (kHpSignature + kind) << "] (no reply)";
                    AppendLogLine(logPath, line.str());
                }
            }
        } else {
            // Secondary vendor collections (0xFF01 / 0xFF02): listen briefly & test safe Report ID 1/2 read
            int r = hid_read_timeout(dev, rxBuf, sizeof(rxBuf), 30);
            if (r > 0) {
                totalResponses++;
                AppendLogLine(logPath, "    [INPUT] RX(" + std::to_string(r) + "): " + BytesToHex(rxBuf, static_cast<size_t>(r)));
            }
        }

        if (!borrowed) {
            hid_close(dev);
        }
    }

    AppendLogLine(logPath, "================ HID SNAPSHOT END (" + std::to_string(totalResponses) +
                           " responses) ================");
    return totalResponses;
}

} // namespace

std::vector<HidDeviceEntry> EnumerateHidDevices(uint16_t vidFilter) {
    std::vector<HidDeviceEntry> result;
    if (!InitHidApiOnce()) return result;

    hid_device_info* devs = hid_enumerate(vidFilter, 0x0000);
    for (hid_device_info* cur = devs; cur != nullptr; cur = cur->next) {
        HidDeviceEntry e;
        e.vid             = cur->vendor_id;
        e.pid             = cur->product_id;
        e.interfaceNumber = cur->interface_number;
        e.usagePage       = cur->usage_page;
        e.usage           = cur->usage;
        if (cur->path) e.path = cur->path;
        if (cur->manufacturer_string) e.manufacturer = cur->manufacturer_string;
        if (cur->product_string) e.product = cur->product_string;
        result.push_back(std::move(e));
    }
    if (devs) hid_free_enumeration(devs);
    return result;
}

BatteryStatus ProbeHpMouseOnce(const std::wstring& logPath, bool verboseLog) {
    DebugLogger logger(logPath, verboseLog);
    BatteryStatus status;
    status.state        = ConnectionState::Disconnected;
    status.lastUpdateMs = NowMs();

    auto allHp = EnumerateHidDevices(kHpVendorId);
    if (verboseLog) {
        logger.Log("=== ProbeHpMouseOnce: found " + std::to_string(allHp.size()) + " HP (0x03F0) HID entries ===");
        for (const auto& d : allHp) {
            std::ostringstream oss;
            oss << "  Entry VID=0x" << std::hex << std::setw(4) << std::setfill('0') << d.vid
                << " PID=0x" << std::setw(4) << d.pid
                << " MI=" << std::dec << d.interfaceNumber
                << " UP=0x" << std::hex << std::setw(4) << d.usagePage
                << " U=0x" << std::setw(4) << d.usage
                << " prod=\"" << WideToUtf8(d.product) << "\""
                << " path=" << d.path;
            logger.Log(oss.str());
        }
    }

    auto candidates = GetSortedCandidates();
    if (candidates.empty()) {
        logger.Log("No HP 930/935 (PID 0x544A / 0x524A) receiver found.");
        return status;
    }

    status.state      = ConnectionState::Sleeping;
    status.vid        = candidates[0].vid;
    status.pid        = candidates[0].pid;
    status.deviceName = !candidates[0].product.empty() ? WideToUtf8(candidates[0].product) : "HP Creator 930/935";

    for (const auto& cand : candidates) {
        if (QuerySingleCollection(cand, status, logger, logPath)) {
            {
                std::lock_guard<std::mutex> lock(gLastWorkingMutex);
                gLastWorkingPath = cand.path;
            }
            return status;
        }
    }
    return status;
}

int DumpFullHidSnapshot(const std::wstring& logPath) {
    return RunSnapshotOnOpenHandle(nullptr, nullptr, logPath);
}

BatteryMonitor::BatteryMonitor() {
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

BatteryMonitor::~BatteryMonitor() {
    Stop();
    if (wakeEvent_) {
        CloseHandle(static_cast<HANDLE>(wakeEvent_));
        wakeEvent_ = nullptr;
    }
}

void BatteryMonitor::Start(int pollIntervalSec, const std::wstring& logPath, bool enableDebugLog, Callback onUpdate) {
    Stop();
    pollIntervalSec_.store(std::clamp(pollIntervalSec, 5, 600));
    enableDebugLog_ = enableDebugLog;
    logPath_        = enableDebugLog ? logPath : std::wstring{};
    callback_       = std::move(onUpdate);
    running_.store(true);
    worker_ = std::thread(&BatteryMonitor::WorkerLoop, this);
}

void BatteryMonitor::Stop() {
    if (!running_.exchange(false)) return;
    if (wakeEvent_) SetEvent(static_cast<HANDLE>(wakeEvent_));
    if (worker_.joinable()) worker_.join();
}

void BatteryMonitor::SetPollInterval(int seconds) {
    pollIntervalSec_.store(std::clamp(seconds, 5, 600));
    if (wakeEvent_) SetEvent(static_cast<HANDLE>(wakeEvent_));
}

void BatteryMonitor::RequestImmediateRefresh() {
    refreshRequested_.store(true);
    if (wakeEvent_) SetEvent(static_cast<HANDLE>(wakeEvent_));
}

void BatteryMonitor::NotifyDeviceChange() {
    deviceChanged_.store(true);
    {
        std::lock_guard<std::mutex> lock(gLastWorkingMutex);
        gLastWorkingPath.clear();
    }
    RequestImmediateRefresh();
}

BatteryStatus BatteryMonitor::GetStatus() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void BatteryMonitor::PublishStatus(const BatteryStatus& newStatus) {
    Callback cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        BatteryStatus merged = newStatus;
        if (merged.state == ConnectionState::Sleeping &&
            status_.state == ConnectionState::Connected &&
            status_.percent >= 0 && merged.percent < 0) {
            merged.percent         = status_.percent;
            merged.charging        = status_.charging;
            merged.chargeState     = status_.chargeState;
            merged.rawLevel        = status_.rawLevel;
            merged.rawChargeByte   = status_.rawChargeByte;
            merged.lowBattery      = status_.lowBattery;
            merged.critBattery     = status_.critBattery;
            merged.firmwareVersion = status_.firmwareVersion;
            merged.serialNumber    = status_.serialNumber;
            merged.lastSyncClock   = status_.lastSyncClock;
            if (merged.deviceName.empty()) merged.deviceName = status_.deviceName;
        }
        status_ = merged;
        cb      = callback_;
    }
    if (cb) cb(GetStatus());
}

void BatteryMonitor::WorkerLoop() {
    constexpr uint64_t kChargeRiseTimeoutMs = 12ULL * 60ULL * 1000ULL; // 12 minutes without rise -> exit charging

    const bool           logEnabled = enableDebugLog_ && !logPath_.empty();
    DebugLogger          silentLogger(logPath_, false);
    hid_device*          openDev = nullptr;
    HidDeviceEntry       activeEntry{};
    BatteryStatus        liveStatus{};
    HpPacketAssembler    assembler;
    std::vector<uint8_t> lastLoggedPayload;
    std::vector<uint8_t> lastLoggedOtherPayload;
    uint16_t             lastLoggedOtherKind = 0xFFFF;
    uint64_t             lastPollMs          = 0;
    uint64_t             lastReplyMs         = 0;
    bool                 queriedFirmware     = false;
    int                  fastRetryRemaining  = 0;

    // Smart battery-rise charging inference state (for 2.4G firmware without hardware charging flag)
    int                  lastValidPercent    = -1;
    bool                 inferredCharging    = false;
    uint64_t             lastRiseMs          = 0;

    const auto fwPkt  = BuildReport1(0, {});
    const auto batPkt = BuildReport1(5, {0xFF, 0xFF, 0xFF, 0x06});

    auto resetChargingInference = [&]() {
        lastValidPercent = -1;
        inferredCharging = false;
        lastRiseMs       = 0;
    };

    auto closeOpenDev = [&]() {
        if (openDev) {
            hid_close(openDev);
            openDev = nullptr;
        }
        assembler.Reset();
        queriedFirmware = false;
    };

    while (running_.load()) {
        // Handle WM_DEVICECHANGE hotplug event immediately (<1s reconnect!)
        if (deviceChanged_.exchange(false)) {
            closeOpenDev();
            resetChargingInference();
            lastLoggedPayload.clear();
            fastRetryRemaining = 4; // Rapid burst probes right after USB hotplug
        }

        // Step 1: Acquire persistent handle to HP vendor HID collection
        if (!openDev) {
            auto candidates = GetSortedCandidates();
            if (candidates.empty()) {
                resetChargingInference();
                if (liveStatus.state != ConnectionState::Disconnected) {
                    liveStatus              = BatteryStatus{};
                    liveStatus.state        = ConnectionState::Disconnected;
                    liveStatus.lastUpdateMs = NowMs();
                    PublishStatus(liveStatus);
                }
                // Pure Windows Event wait (zero Sleep! Wakes instantly when WM_DEVICECHANGE fires SetEvent!)
                const DWORD waitMs = (fastRetryRemaining > 0) ? 250U : 5000U;
                if (fastRetryRemaining > 0) --fastRetryRemaining;
                WaitForSingleObject(static_cast<HANDLE>(wakeEvent_), waitMs);
                continue;
            }

            for (const auto& cand : candidates) {
                hid_device* h = hid_open_path(cand.path.c_str());
                if (!h) continue;
                int w = hid_write(h, batPkt.data(), batPkt.size());
                if (w >= 0) {
                    openDev            = h;
                    activeEntry        = cand;
                    lastPollMs         = NowMs();
                    fastRetryRemaining = 4; // Fast-connect burst while 2.4G RF finishes syncing!
                    liveStatus.vid     = cand.vid;
                    liveStatus.pid     = cand.pid;
                    if (liveStatus.state == ConnectionState::Disconnected) {
                        liveStatus.state = ConnectionState::Sleeping;
                        PublishStatus(liveStatus);
                    }
                    {
                        std::lock_guard<std::mutex> lock(gLastWorkingMutex);
                        gLastWorkingPath = cand.path;
                    }
                    break;
                }
                hid_close(h);
            }

            if (!openDev) {
                WaitForSingleObject(static_cast<HANDLE>(wakeEvent_), 500);
                continue;
            }
        }

        // Step 2: Send battery query (fast burst right after hotplug for <1s reconnect, calm 15s once connected)
        const uint64_t now        = NowMs();
        const bool     connected  = (liveStatus.state == ConnectionState::Connected);
        const bool     needNow    = refreshRequested_.exchange(false);
        uint64_t       intervalMs = static_cast<uint64_t>(std::min(pollIntervalSec_.load(), 15)) * 1000ULL;
        if (!connected && fastRetryRemaining > 0) {
            intervalMs = 280ULL; // Rapid RF sync retry until first battery frame arrives!
        }

        if (needNow || (now - lastPollMs) >= intervalMs) {
            int w = hid_write(openDev, batPkt.data(), batPkt.size());
            if (w < 0) {
                closeOpenDev();
                resetChargingInference();
                continue;
            }
            if (!queriedFirmware) {
                hid_write(openDev, fwPkt.data(), fwPkt.size());
                queriedFirmware = true;
            }
            lastPollMs = now;
            if (!connected && fastRetryRemaining > 0) --fastRetryRemaining;
        }

        // Step 3: Kernel-blocked read (short 140ms slice during fast-connect/hotplug, 400ms steady-state; 0% CPU!)
        uint8_t   rxBuf[64]{};
        const int readTimeoutMs = (!connected && fastRetryRemaining > 0) ? 140 : 400;
        int       r             = hid_read_timeout(openDev, rxBuf, sizeof(rxBuf), readTimeoutMs);
        if (!running_.load()) break;

        if (r < 0) {
            closeOpenDev();
            resetChargingInference();
            liveStatus              = BatteryStatus{};
            liveStatus.state        = ConnectionState::Disconnected;
            liveStatus.lastUpdateMs = NowMs();
            PublishStatus(liveStatus);
            continue;
        }

        if (r == 0) {
            const uint64_t tickNow = NowMs();
            // Promptly exit inferred charging after 12 minutes without a battery rise
            if (inferredCharging && lastRiseMs > 0 && (tickNow - lastRiseMs) >= kChargeRiseTimeoutMs) {
                inferredCharging = false;
                lastRiseMs       = 0;
                const bool hwCharging = (liveStatus.rawChargeByte != 0x00 && liveStatus.rawChargeByte < 0xFE);
                if (!hwCharging && liveStatus.charging) {
                    liveStatus.charging    = false;
                    liveStatus.chargeState = ChargeState::Discharging;
                    if (logEnabled) {
                        AppendLogLine(logPath_, "[CHARGE_INFER] 12-minute timeout reached -> Discharging");
                    }
                    PublishStatus(liveStatus);
                }
            }
            if (liveStatus.state == ConnectionState::Connected &&
                lastReplyMs > 0 && (tickNow - lastReplyMs) > 90000ULL) {
                liveStatus.state = ConnectionState::Sleeping;
                PublishStatus(liveStatus);
            }
            continue;
        }

        // Received an HID packet!
        if (rxBuf[0] == 0x01 && r > 1) {
            ParsedEvent ev{};
            if (assembler.FeedReport1(rxBuf + 1, static_cast<size_t>(r - 1), ev, silentLogger)) {
                if (ev.hasFirmware) {
                    liveStatus.firmwareVersion = ev.firmwareVersion;
                    liveStatus.deviceName      = ev.deviceName;
                    liveStatus.serialNumber    = ev.serialNumber;
                    if (liveStatus.state == ConnectionState::Connected) {
                        PublishStatus(liveStatus);
                    }
                }
                if (ev.hasBattery) {
                    const uint64_t tickNow = NowMs();
                    lastReplyMs            = tickNow;
                    fastRetryRemaining     = 0;

                    const int newPct = std::clamp(static_cast<int>(ev.level), 0, 100);
                    if (lastValidPercent >= 0) {
                        if (newPct > lastValidPercent) {
                            inferredCharging = true;
                            lastRiseMs       = tickNow;
                            if (logEnabled) {
                                AppendLogLine(logPath_,
                                              "[CHARGE_INFER] Battery rose " + std::to_string(lastValidPercent) +
                                              "% -> " + std::to_string(newPct) + "% => Charging");
                            }
                        } else if (newPct < lastValidPercent) {
                            if (inferredCharging && logEnabled) {
                                AppendLogLine(logPath_,
                                              "[CHARGE_INFER] Battery dropped " + std::to_string(lastValidPercent) +
                                              "% -> " + std::to_string(newPct) + "% => Discharging");
                            }
                            inferredCharging = false;
                            lastRiseMs       = 0;
                        }
                    }
                    lastValidPercent = newPct;

                    if (inferredCharging && lastRiseMs > 0 && (tickNow - lastRiseMs) >= kChargeRiseTimeoutMs) {
                        inferredCharging = false;
                        lastRiseMs       = 0;
                        if (logEnabled) {
                            AppendLogLine(logPath_, "[CHARGE_INFER] 12-minute timeout reached -> Discharging");
                        }
                    }

                    // Merge inferred battery-rise state with hardware chargeByte[5] fallback
                    const bool effectiveCharging = ev.charging || inferredCharging;
                    ChargeState effectiveChargeState = ChargeState::Discharging;
                    if (ev.charging) {
                        effectiveChargeState = ev.chargeState;
                    } else if (inferredCharging) {
                        effectiveChargeState = (newPct >= 100) ? ChargeState::Full : ChargeState::Charging;
                    }
                    ev.charging    = effectiveCharging;
                    ev.chargeState = effectiveChargeState;

                    // Only write hid_debug.log when launched with --debug-hid, and compare clean protocol payload[0..5]
                    if (logEnabled && ev.rawPayload != lastLoggedPayload) {
                        lastLoggedPayload = ev.rawPayload;
                        LogBatteryDelta(logPath_, ev, rxBuf, static_cast<size_t>(r), "BATTERY_CHANGE");
                    }

                    const bool uiChanged =
                        (liveStatus.state != ConnectionState::Connected) ||
                        (liveStatus.percent != newPct) ||
                        (liveStatus.charging != ev.charging) ||
                        (liveStatus.chargeState != ev.chargeState) ||
                        (liveStatus.lastSyncClock != CurrentClockHHMM());

                    ApplyBatteryEventToStatus(ev, activeEntry, liveStatus);
                    if (uiChanged) {
                        PublishStatus(liveStatus);
                    }
                }
                if (ev.hasOtherKind && logEnabled) {
                    if (ev.otherKind != lastLoggedOtherKind || ev.otherPayload != lastLoggedOtherPayload) {
                        lastLoggedOtherKind    = ev.otherKind;
                        lastLoggedOtherPayload = ev.otherPayload;
                        AppendLogLine(logPath_,
                                      "[OTHER_HID_EVENT] kind=" + std::to_string(ev.otherKind) +
                                      " payload(" + std::to_string(ev.otherPayload.size()) + ")=" +
                                      BytesToHex(ev.otherPayload.data(), ev.otherPayload.size()));
                    }
                }
            }
        }
    }

    closeOpenDev();
}

} // namespace hp
