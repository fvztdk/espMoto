#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include "nav_state.h"

struct ObdAdapterBinding {
    bool paired = false;
    char mac[18] = "";
    uint8_t addrType = 0;
    char name[25] = "";
    char pin[7] = "";
    bool bondRequired = false;
    char svcUuid[37] = "";
    char txUuid[37] = "";
    char rxUuid[37] = "";
    bool txWriteWithResp = false;
    bool rxUseIndicate = false;
};

struct ObdScannedDevice {
    char mac[18] = "";
    uint8_t addrType = 0;
    int8_t rssi = -127;
    bool likelyObd = false;
    char svcHint[8] = "NONE";
    char name[25] = "";
};

struct ObdPairingStatus {
    ObdLinkState state = ObdLinkState::UNPAIRED;
    char mac[18] = "";
    uint8_t addrType = 0;
    char name[25] = "";
    bool bonded = false;
    char elmVersion[25] = "";
    char voltage[10] = "";
    char protocol[8] = "";
    char lastError[33] = "";
};

struct ObdPidDiag {
    MetricId metricId = MetricId::NONE;
    char reqHex[12] = "";
    bool ok = false;
    char valueStr[16] = "--";
    uint8_t failCount = 0;
    char lastRawHex[25] = "";
    bool hasSample = false;
};

bool loadObdBindingFromNvs(ObdAdapterBinding& out);
bool saveObdBindingToNvs(const ObdAdapterBinding& in);
bool clearObdBindingFromNvs();

const char* obdLinkStateName(ObdLinkState state);
void sanitizePipeField(const char* src, char* dst, size_t dstSize);
bool normalizeMacAddress(const char* raw, char* out, size_t outSize);
std::string formatObdStatusEvent(const ObdPairingStatus& status);
std::string formatObdScanDeviceEvent(const ObdScannedDevice& dev);
std::string formatObdPidDiagEvent(const ObdPidDiag& diag);
bool parseObdPairCommand(const std::string& raw, ObdAdapterBinding& out);
