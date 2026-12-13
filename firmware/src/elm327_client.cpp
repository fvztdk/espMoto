#include "elm327_client.h"

#include <NimBLEDevice.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Known BLE ELM327 / UART GATT Service & Characteristic UUIDs
const NimBLEUUID UUID_SVC_FFF0("0000fff0-0000-1000-8000-00805f9b34fb");
const NimBLEUUID UUID_CHR_FFF1("0000fff1-0000-1000-8000-00805f9b34fb"); // RX
const NimBLEUUID UUID_CHR_FFF2("0000fff2-0000-1000-8000-00805f9b34fb"); // TX

const NimBLEUUID UUID_SVC_18F0("000018f0-0000-1000-8000-00805f9b34fb");
const NimBLEUUID UUID_CHR_2AF0("00002af0-0000-1000-8000-00805f9b34fb"); // RX
const NimBLEUUID UUID_CHR_2AF1("00002af1-0000-1000-8000-00805f9b34fb"); // TX

const NimBLEUUID UUID_SVC_FFE0("0000ffe0-0000-1000-8000-00805f9b34fb");
const NimBLEUUID UUID_CHR_FFE1("0000ffe1-0000-1000-8000-00805f9b34fb"); // RX / fallback TX
const NimBLEUUID UUID_CHR_FFE2("0000ffe2-0000-1000-8000-00805f9b34fb"); // TX

const NimBLEUUID UUID_SVC_NUS("6e400001-b5a3-f393-e0a9-e50e24dcca9e");
const NimBLEUUID UUID_CHR_NUS_TX("6e400002-b5a3-f393-e0a9-e50e24dcca9e");
const NimBLEUUID UUID_CHR_NUS_RX("6e400003-b5a3-f393-e0a9-e50e24dcca9e");

const NimBLEUUID UUID_SVC_ISSC("49535343-fe7d-4ae5-8fa9-9fafd205e455");
const NimBLEUUID UUID_CHR_ISSC_RX("49535343-1e4d-4bd9-ba61-23c647249616");
const NimBLEUUID UUID_CHR_ISSC_TX("49535343-8841-43f4-a8d4-ecbe34729bb3");

const NimBLEUUID UUID_SVC_E781("e7810a71-73ae-499d-8c15-faa9aef0c3f2");
const NimBLEUUID UUID_CHR_E781_TRX("bef8d6c9-9c21-4c9e-b632-bd58c1009f9f");

const NimBLEUUID UUID_SVC_GAP(static_cast<uint16_t>(0x1800));
const NimBLEUUID UUID_SVC_GATT(static_cast<uint16_t>(0x1801));
const NimBLEUUID UUID_SVC_DEVINFO(static_cast<uint16_t>(0x180A));
const NimBLEUUID UUID_SVC_BATTERY(static_cast<uint16_t>(0x180F));

constexpr const char* OBD_NAME_KEYWORDS[] = {
    "OBD", "ELM", "V-LINK", "VLINK", "IOS-V", "VGATE",
    "VEEPEAK", "CARISTA", "UNICAR", "KONNWEI", "BAFX", "VIECAR", "STN"
};

Elm327Client* g_instance = nullptr;
NimBLEClient* g_bleClient = nullptr;
NimBLERemoteCharacteristic* g_txChar = nullptr;
NimBLERemoteCharacteristic* g_rxChar = nullptr;
volatile bool g_clientConnected = false;

bool isDeviceConnectable(const NimBLEAdvertisedDevice* dev) {
    if (!dev) return false;
#if CONFIG_BT_NIMBLE_EXT_ADV
    return dev->isConnectable();
#else
    // NimBLE-Arduino 2.1.0 isConnectable() checks bitmasks on legacy event_type (where ADV_IND == 0)
    const uint8_t advType = dev->getAdvType();
    return advType == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
           advType == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND;
#endif
}

const char* detectKnownSvcHint(const NimBLEAdvertisedDevice* dev) {
    if (!dev) return "NONE";
    if (dev->isAdvertisingService(UUID_SVC_FFF0)) return "FFF0";
    if (dev->isAdvertisingService(UUID_SVC_18F0)) return "18F0";
    if (dev->isAdvertisingService(UUID_SVC_FFE0)) return "FFE0";
    if (dev->isAdvertisingService(UUID_SVC_NUS))  return "NUS";
    if (dev->isAdvertisingService(UUID_SVC_ISSC)) return "ISSC";
    if (dev->isAdvertisingService(UUID_SVC_E781)) return "E781";
    return "NONE";
}

bool isObdNameMatch(const std::string& rawName) {
    if (rawName.empty()) return false;
    std::string upper;
    upper.reserve(rawName.size());
    for (unsigned char c : rawName) {
        upper.push_back(static_cast<char>(std::toupper(c)));
    }
    for (const char* kw : OBD_NAME_KEYWORDS) {
        if (upper.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void onElmNotify(NimBLERemoteCharacteristic* /*chr*/, uint8_t* data, size_t len, bool /*isNotify*/) {
    if (g_instance && data && len > 0) {
        g_instance->handleRxBytes(data, len);
    }
}

class ElmScanCallbacks : public NimBLEScanCallbacks {
    void onResult(const NimBLEAdvertisedDevice* advertisedDevice) override {
        if (!g_instance || !advertisedDevice) return;
        if (!isDeviceConnectable(advertisedDevice)) return;

        char macUpper[18] = "";
        if (!normalizeMacAddress(advertisedDevice->getAddress().toString().c_str(), macUpper, sizeof(macUpper))) {
            return;
        }
        const uint8_t addrType = advertisedDevice->getAddressType() & 1U;

        g_instance->handleTargetedScanResult(macUpper, addrType);

        ObdScannedDevice dev;
        std::memcpy(dev.mac, macUpper, sizeof(dev.mac));
        dev.addrType = addrType;
        dev.rssi = advertisedDevice->getRSSI();

        const char* hint = detectKnownSvcHint(advertisedDevice);
        std::strncpy(dev.svcHint, hint, sizeof(dev.svcHint) - 1);
        dev.svcHint[sizeof(dev.svcHint) - 1] = '\0';

        const std::string rawName = advertisedDevice->getName();
        sanitizePipeField(rawName.c_str(), dev.name, sizeof(dev.name));
        dev.likelyObd = (std::strcmp(hint, "NONE") != 0) || isObdNameMatch(rawName);

        g_instance->handleScanDiscovered(dev);
    }

    void onScanEnd(const NimBLEScanResults& /*scanResults*/, int reason) override {
        if (g_instance) {
            g_instance->handleScanEnded(reason);
        }
    }
};

class ElmClientCallbacks : public NimBLEClientCallbacks {
    void onDisconnect(NimBLEClient* /*pClient*/, int reason) override {
        g_clientConnected = false;
        if (g_instance) {
            g_instance->handleClientDisconnect(reason);
        }
    }

    bool onConnParamsUpdateRequest(NimBLEClient* /*pClient*/, const ble_gap_upd_params* params) override {
        // Reject peripheral power-saving intervals > 30 ms or non-zero slave latency
        if (params && (params->itvl_max > 24 || params->latency > 0)) {
            return false;
        }
        return true;
    }

    void onPassKeyEntry(NimBLEConnInfo& connInfo) override {
        uint32_t pin = 0;
        if (g_instance && g_instance->getActivePasskey(pin)) {
            NimBLEDevice::injectPassKey(connInfo, pin);
        } else {
            NimBLEDevice::injectPassKey(connInfo, 0);
        }
    }

    void onConfirmPasskey(NimBLEConnInfo& connInfo, uint32_t /*pin*/) override {
        NimBLEDevice::injectConfirmPasskey(connInfo, true);
    }

    void onAuthenticationComplete(NimBLEConnInfo& connInfo) override {
        if (g_instance) {
            g_instance->handleAuthComplete(connInfo.isEncrypted(), connInfo.isBonded());
        }
    }
};

ElmScanCallbacks g_scanCallbacks;
ElmClientCallbacks g_clientCallbacks;

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    return -1;
}

bool isFastMetric(MetricId id) {
    return id == MetricId::RPM || id == MetricId::SPEED ||
           id == MetricId::GEAR || id == MetricId::THROTTLE;
}

bool isMetricDisplayed(const ObdDisplayConfig& disp, MetricId id) {
    return id == MetricId::RPM ||
           id == disp.centerSlot ||
           id == disp.bottomLeftSlot ||
           id == disp.bottomRightSlot ||
           id == disp.bottomCenterSlot;
}

struct ElmReplyFlags {
    bool elmRebooted = false;
    bool busLost = false;
    bool badCmd = false;
    bool noData = false;
};

ElmReplyFlags classifyElmReply(const std::string& resp) {
    ElmReplyFlags flags;
    std::string compact;
    compact.reserve(resp.size());
    for (char c : resp) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isspace(uc) && c != '>') {
            compact.push_back(static_cast<char>(std::toupper(uc)));
        }
    }
    if (compact.find("ELM327") != std::string::npos) {
        flags.elmRebooted = true;
    }
    if (compact.find("UNABLETOCONNECT") != std::string::npos ||
        compact.find("BUSINIT") != std::string::npos ||
        compact.find("BUSERROR") != std::string::npos ||
        compact.find("CANERROR") != std::string::npos ||
        compact.find("STOPPED") != std::string::npos ||
        compact.find("FBERROR") != std::string::npos ||
        compact.find("DATAERROR") != std::string::npos ||
        compact.find("ACTALERT") != std::string::npos ||
        compact.find("LPALERT") != std::string::npos) {
        flags.busLost = true;
    }
    if (compact.find('?') != std::string::npos) {
        flags.badCmd = true;
    }
    if (compact.find("NODATA") != std::string::npos) {
        flags.noData = true;
    }
    return flags;
}

std::string trimLine(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n' || s[start] == '>')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n' || s[end - 1] == '>')) {
        --end;
    }
    return s.substr(start, end - start);
}

bool equalsIgnoreCase(const std::string& a, const char* b) {
    if (!b) return false;
    size_t blen = std::strlen(b);
    if (a.size() != blen) return false;
    for (size_t i = 0; i < blen; ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string extractLastCleanLine(const std::string& resp, const char* echoCmd) {
    std::string lastGood;
    size_t pos = 0;
    while (pos <= resp.size()) {
        size_t nl = resp.find('\n', pos);
        std::string line = (nl == std::string::npos) ? resp.substr(pos) : resp.substr(pos, nl - pos);
        line = trimLine(line);
        if (!line.empty() &&
            (!echoCmd || !equalsIgnoreCase(line, echoCmd)) &&
            !equalsIgnoreCase(line, "OK") &&
            line != "?") {
            lastGood = line;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return lastGood;
}

bool charHasTx(const NimBLERemoteCharacteristic* c) {
    return c && (c->canWrite() || c->canWriteNoResponse());
}

bool charHasRx(const NimBLERemoteCharacteristic* c) {
    return c && (c->canNotify() || c->canIndicate());
}

void copyStatusFromBinding(ObdPairingStatus& status, const ObdAdapterBinding& binding) {
    std::strncpy(status.mac, binding.mac, sizeof(status.mac) - 1);
    status.mac[sizeof(status.mac) - 1] = '\0';
    status.addrType = binding.addrType;
    std::strncpy(status.name, binding.name, sizeof(status.name) - 1);
    status.name[sizeof(status.name) - 1] = '\0';
}

bool bindingDiscoveryChanged(const ObdAdapterBinding& a, const ObdAdapterBinding& b) {
    return std::strcmp(a.svcUuid, b.svcUuid) != 0 ||
           std::strcmp(a.txUuid, b.txUuid) != 0 ||
           std::strcmp(a.rxUuid, b.rxUuid) != 0 ||
           a.txWriteWithResp != b.txWriteWithResp ||
           a.rxUseIndicate != b.rxUseIndicate;
}

void extractCompactRawReply(const std::string& resp, char* out, size_t outSize) {
    if (!out || outSize == 0) return;

    std::string lastLine;
    size_t pos = 0;
    while (pos <= resp.size()) {
        size_t nl = resp.find('\n', pos);
        std::string line = (nl == std::string::npos) ? resp.substr(pos) : resp.substr(pos, nl - pos);
        line = trimLine(line);
        if (!line.empty() && !equalsIgnoreCase(line, "OK")) {
            lastLine = line;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    std::string compact;
    compact.reserve(lastLine.size());
    for (char c : lastLine) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isspace(uc) && c != '\r' && c != '\n' && c != '>') {
            compact.push_back(static_cast<char>(std::toupper(uc)));
        }
    }

    if (compact.empty()) {
        compact = "EMPTY";
    }
    sanitizePipeField(compact.c_str(), out, outSize);
}

void formatMetricValueForDiag(const ObdParamConfig& p, float val, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    switch (p.id) {
        case MetricId::RPM: {
            int v = (val < 0.0f) ? 0 : static_cast<int>(val + 0.5f);
            std::snprintf(out, outSize, "%d", v);
            break;
        }
        case MetricId::SPEED: {
            int v = (val < 0.0f) ? 0 : static_cast<int>(val + 0.5f);
            std::snprintf(out, outSize, "%d km/h", v);
            break;
        }
        case MetricId::COOLANT_TEMP:
        case MetricId::INTAKE_TEMP: {
            int v = static_cast<int>(val >= 0.0f ? val + 0.5f : val - 0.5f);
            std::snprintf(out, outSize, "%d\xC2\xB0" "C", v);
            break;
        }
        case MetricId::VOLTAGE:
            std::snprintf(out, outSize, "%.1fV", val);
            break;
        case MetricId::THROTTLE: {
            int v = (val < 0.0f) ? 0 : (val > 100.0f ? 100 : static_cast<int>(val + 0.5f));
            std::snprintf(out, outSize, "%d%%", v);
            break;
        }
        case MetricId::GEAR:
            if (val <= 0.0f) {
                std::snprintf(out, outSize, "N");
            } else {
                std::snprintf(out, outSize, "%d", static_cast<int>(val + 0.5f));
            }
            break;
        case MetricId::OIL_PRESSURE:
            std::snprintf(out, outSize, "%.1f bar", val);
            break;
        case MetricId::LEAN_ANGLE: {
            int v = static_cast<int>(val >= 0.0f ? val + 0.5f : val - 0.5f);
            std::snprintf(out, outSize, "%d\xC2\xB0", v);
            break;
        }
        case MetricId::CLUTCH_KICKSTAND:
        case MetricId::ABS_TC: {
            int v = static_cast<int>(val >= 0.0f ? val + 0.5f : val - 0.5f);
            std::snprintf(out, outSize, "%d", v);
            break;
        }
        default:
            std::snprintf(out, outSize, "%.1f", val);
            break;
    }
}

void setPidDiag(ObdPidDiag& diag,
                MetricId id,
                const char* reqHex,
                bool ok,
                const char* valueStr,
                uint8_t failCount,
                const char* lastRawHex) {
    diag.metricId = id;
    std::strncpy(diag.reqHex, reqHex ? reqHex : "", sizeof(diag.reqHex) - 1);
    diag.reqHex[sizeof(diag.reqHex) - 1] = '\0';
    diag.ok = ok;
    std::strncpy(diag.valueStr, valueStr ? valueStr : "--", sizeof(diag.valueStr) - 1);
    diag.valueStr[sizeof(diag.valueStr) - 1] = '\0';
    diag.failCount = failCount;
    std::strncpy(diag.lastRawHex, lastRawHex ? lastRawHex : "", sizeof(diag.lastRawHex) - 1);
    diag.lastRawHex[sizeof(diag.lastRawHex) - 1] = '\0';
    diag.hasSample = true;
}

void applySuccessfulPidSample(const ObdParamConfig& p,
                              float val,
                              const char* rawHex,
                              BikeTelemetry& telemetry,
                              uint8_t& failCount,
                              ObdPidDiag& diag) {
    char valStr[16] = "--";
    formatMetricValueForDiag(p, val, valStr, sizeof(valStr));
    applyObdMetricValue(telemetry, p, val);
    failCount = 0;
    setPidDiag(diag, p.id, p.requestHex, true, valStr, 0, rawHex);
}

void resetPidDiagArray(ObdPidDiag* diagArray, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        diagArray[i] = ObdPidDiag{};
    }
}

} // namespace

void Elm327Client::begin(BikeTelemetry* telemetry, const ObdConfig* config) {
    g_instance = this;
    _telemetry = telemetry;
    _config = config ? *config : makeDefaultObdConfig();

    if (!_mutex) {
        _mutex = xSemaphoreCreateMutex();
    }

    ObdAdapterBinding loaded;
    const bool hasBinding = loadObdBindingFromNvs(loaded);

    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        _binding = loaded;
        _status = ObdPairingStatus{};
        if (hasBinding && _binding.paired) {
            copyStatusFromBinding(_status, _binding);
            _status.bonded = _binding.bondRequired ||
                             (_binding.pin[0] != '\0') ||
                             NimBLEDevice::isBonded(NimBLEAddress(_binding.mac, _binding.addrType));
            _status.state = ObdLinkState::CONNECTING;
        } else {
            _status.state = ObdLinkState::UNPAIRED;
        }
        pushEventLocked(formatObdStatusEvent(_status));
        xSemaphoreGive(_mutex);
    }

    if (_telemetry) {
        _telemetry->obdConnected = false;
        _telemetry->obdLinkState = hasBinding ? ObdLinkState::CONNECTING : ObdLinkState::UNPAIRED;
    }

    if (!_taskHandle) {
        xTaskCreatePinnedToCore(taskEntry, "elm327", 6144, this, 1, &_taskHandle, 1);
    }
}

void Elm327Client::applyConfig(const ObdConfig& config) {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (_config.protocol != config.protocol) {
            _protocolChanged = true;
        }
        _config = config;
        _configResetPidFails = true;
        xSemaphoreGive(_mutex);
    }
}

bool Elm327Client::isConnected() const {
    if (!_mutex) return false;
    bool ready = false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        ready = (_status.state == ObdLinkState::READY);
        xSemaphoreGive(_mutex);
    }
    return ready;
}

void Elm327Client::notifyTask() {
    if (_taskHandle) {
        xTaskNotifyGive(_taskHandle);
    }
}

void Elm327Client::requestScan(bool includeAllDevices) {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        _stopScanRequested = false;
        _pendingCmd = includeAllDevices ? PendingCmd::SCAN_ALL : PendingCmd::SCAN_OBD;
        xSemaphoreGive(_mutex);
        notifyTask();
    }
}

void Elm327Client::requestStopScan() {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        _stopScanRequested = true;
        if (_pendingCmd == PendingCmd::SCAN_OBD || _pendingCmd == PendingCmd::SCAN_ALL) {
            _pendingCmd = PendingCmd::NONE;
        } else if (_scanActive || _status.state == ObdLinkState::SCANNING) {
            _pendingCmd = PendingCmd::STOP_SCAN;
        }
        xSemaphoreGive(_mutex);
        notifyTask();
    }
}

void Elm327Client::requestPair(const ObdAdapterBinding& binding) {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        _stopScanRequested = true;
        _pendingBinding = binding;
        _pendingCmd = PendingCmd::PAIR;
        xSemaphoreGive(_mutex);
        notifyTask();
    }
}

void Elm327Client::requestUnpair() {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        _stopScanRequested = true;
        _pendingCmd = PendingCmd::UNPAIR;
        xSemaphoreGive(_mutex);
        notifyTask();
    }
}

void Elm327Client::requestReconnect() {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        _stopScanRequested = true;
        _pendingCmd = PendingCmd::RECONNECT;
        xSemaphoreGive(_mutex);
        notifyTask();
    }
}

void Elm327Client::requestStatusPush() {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        pushEventLocked(formatObdStatusEvent(_status));
        xSemaphoreGive(_mutex);
    }
}

void Elm327Client::setMonitorEnabled(bool enabled) {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        _monitorEnabled = enabled;
        if (enabled) {
            _monitorPushImmediate = true;
        }
        xSemaphoreGive(_mutex);
    }
}

void Elm327Client::getStatusSnapshot(ObdPairingStatus& out) const {
    if (!_mutex) {
        out = ObdPairingStatus{};
        return;
    }
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = _status;
        xSemaphoreGive(_mutex);
    }
}

bool Elm327Client::popPendingEvent(std::string& outEvent) {
    if (!_mutex) return false;
    bool hasEvt = false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (_evtCount > 0) {
            outEvent.assign(_eventQueue[_evtHead]);
            _evtHead = (_evtHead + 1) % EVENT_QUEUE_CAP;
            --_evtCount;
            hasEvt = true;
        }
        xSemaphoreGive(_mutex);
    }
    return hasEvt;
}

void Elm327Client::loop() {
    if (!_telemetry || !_mutex) return;

    ObdLinkState linkState = ObdLinkState::UNPAIRED;
    BikeTelemetry obdSnap;
    bool isReady = false;

    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        linkState = _status.state;
        isReady = (linkState == ObdLinkState::READY);
        if (isReady) {
            obdSnap = _obdTelemetry;
        }
        xSemaphoreGive(_mutex);
    } else {
        return;
    }

    _telemetry->obdLinkState = linkState;

    if (isReady) {
        _telemetry->simOverride = false;
        _telemetry->obdConnected = true;
        _telemetry->obdEcuAwake = obdSnap.obdEcuAwake;
        _telemetry->rpm = obdSnap.rpm;
        _telemetry->speedKmh = obdSnap.speedKmh;
        _telemetry->engineTempC = obdSnap.engineTempC;
        _telemetry->batteryVolts = obdSnap.batteryVolts;
        _telemetry->throttlePct = obdSnap.throttlePct;
        _telemetry->intakeTempC = obdSnap.intakeTempC;
        _telemetry->gear = obdSnap.gear;
        _telemetry->oilPressureBar = obdSnap.oilPressureBar;
        _telemetry->leanAngleDeg = obdSnap.leanAngleDeg;
        _telemetry->clutchEngaged = obdSnap.clutchEngaged;
        _telemetry->kickstandDown = obdSnap.kickstandDown;
        _telemetry->absActive = obdSnap.absActive;
        _telemetry->validMask = obdSnap.validMask;
        _telemetry->lastUpdateMs = obdSnap.lastUpdateMs;
        return;
    }

    const uint32_t now = millis();
    if (_telemetry->simOverride) {
        if (now - _telemetry->lastSimUpdateMs > 5000U) {
            _telemetry->simOverride = false;
            _telemetry->obdConnected = false;
            _telemetry->obdEcuAwake = false;
            _telemetry->validMask = 0;
        }
    } else {
        _telemetry->obdConnected = false;
        _telemetry->obdEcuAwake = false;
        _telemetry->validMask = 0;
    }
}

void Elm327Client::pushEventLocked(const std::string& evt) {
    if (evt.empty()) return;
    if (_evtCount >= EVENT_QUEUE_CAP) {
        // Prefer dropping an older scan device or PID diag event rather than losing status/lifecycle events
        size_t dropIdx = _evtHead;
        if (_eventQueue[_evtHead][0] != 'D' && _eventQueue[_evtHead][0] != 'P') {
            for (size_t i = 1; i < _evtCount; ++i) {
                size_t idx = (_evtHead + i) % EVENT_QUEUE_CAP;
                if (_eventQueue[idx][0] == 'D' || _eventQueue[idx][0] == 'P') {
                    dropIdx = idx;
                    break;
                }
            }
        }
        if (dropIdx == _evtHead) {
            _evtHead = (_evtHead + 1) % EVENT_QUEUE_CAP;
            --_evtCount;
        } else {
            // Shift preceding entries forward into dropIdx slot
            size_t cur = dropIdx;
            while (cur != _evtHead) {
                size_t prev = (cur + EVENT_QUEUE_CAP - 1) % EVENT_QUEUE_CAP;
                std::memcpy(_eventQueue[cur], _eventQueue[prev], EVENT_MAX_BYTES);
                cur = prev;
            }
            _evtHead = (_evtHead + 1) % EVENT_QUEUE_CAP;
            --_evtCount;
        }
    }

    std::strncpy(_eventQueue[_evtTail], evt.c_str(), EVENT_MAX_BYTES - 1);
    _eventQueue[_evtTail][EVENT_MAX_BYTES - 1] = '\0';
    _evtTail = (_evtTail + 1) % EVENT_QUEUE_CAP;
    ++_evtCount;
}

void Elm327Client::setStateLocked(ObdLinkState state, const char* err) {
    _status.state = state;
    if (err != nullptr) {
        sanitizePipeField(err, _status.lastError, sizeof(_status.lastError));
    }
    pushEventLocked(formatObdStatusEvent(_status));
}

bool Elm327Client::hasInterruptCmdLocked() const {
    return _pendingCmd != PendingCmd::NONE || _stopScanRequested;
}

bool Elm327Client::hasInterruptCmd() const {
    if (!_mutex) return false;
    bool res = false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        res = (_pendingCmd != PendingCmd::NONE);
        xSemaphoreGive(_mutex);
    }
    return res;
}

void Elm327Client::handleScanDiscovered(const ObdScannedDevice& dev) {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) != pdTRUE) return;

    if (!_scanActive) {
        xSemaphoreGive(_mutex);
        return;
    }

    if (!_scanIncludeAll && !dev.likelyObd) {
        xSemaphoreGive(_mutex);
        return;
    }

    for (uint8_t i = 0; i < _scanDeviceCount; ++i) {
        if (std::strcmp(_scanDevices[i].mac, dev.mac) == 0) {
            bool improved = false;
            if (dev.name[0] != '\0' && std::strcmp(_scanDevices[i].name, dev.name) != 0) {
                std::strncpy(_scanDevices[i].name, dev.name, sizeof(_scanDevices[i].name) - 1);
                _scanDevices[i].name[sizeof(_scanDevices[i].name) - 1] = '\0';
                improved = true;
            }
            if (std::strcmp(dev.svcHint, "NONE") != 0 &&
                std::strcmp(_scanDevices[i].svcHint, "NONE") == 0) {
                std::strncpy(_scanDevices[i].svcHint, dev.svcHint, sizeof(_scanDevices[i].svcHint) - 1);
                _scanDevices[i].svcHint[sizeof(_scanDevices[i].svcHint) - 1] = '\0';
                improved = true;
            }
            if (dev.likelyObd && !_scanDevices[i].likelyObd) {
                _scanDevices[i].likelyObd = true;
                improved = true;
            }
            _scanDevices[i].rssi = dev.rssi;
            _scanDevices[i].addrType = dev.addrType;
            if (improved) {
                pushEventLocked(formatObdScanDeviceEvent(_scanDevices[i]));
            }
            xSemaphoreGive(_mutex);
            return;
        }
    }

    if (_scanDeviceCount < MAX_SCAN_DEVICES) {
        _scanDevices[_scanDeviceCount] = dev;
        ++_scanDeviceCount;
        pushEventLocked(formatObdScanDeviceEvent(dev));
    }

    xSemaphoreGive(_mutex);
}

void Elm327Client::handleScanEnded(int /*reason*/) {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        _scanEnded = true;
        xSemaphoreGive(_mutex);
    }
}

void Elm327Client::handleTargetedScanResult(const char* macUpper, uint8_t addrType) {
    if (!_mutex || !macUpper) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (_targetedScanActive && !_targetedFound && std::strcmp(macUpper, _targetedMac) == 0) {
            _targetedFound = true;
            _targetedAddrType = addrType ? 1 : 0;
        }
        xSemaphoreGive(_mutex);
    }
}

void Elm327Client::handleRxBytes(const uint8_t* data, size_t len) {
    if (!_mutex || !data || len == 0) return;
    bool notify = false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        for (size_t i = 0; i < len; ++i) {
            char c = static_cast<char>(data[i]);
            if (c == '\0') continue;
            if (c == '>') {
                _responseReady = true;
                notify = true;
            } else {
                if (c == '\r') {
                    c = '\n';
                }
                if (_rxBuffer.size() < 512) {
                    _rxBuffer.push_back(c);
                }
            }
        }
        xSemaphoreGive(_mutex);
    }
    if (notify) {
        notifyTask();
    }
}

void Elm327Client::handleClientDisconnect(int /*reason*/) {
    if (!_mutex) return;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        _obdTelemetry.validMask = 0;
        _obdTelemetry.obdEcuAwake = false;
        xSemaphoreGive(_mutex);
    }
    notifyTask();
}

void Elm327Client::handleAuthComplete(bool encrypted, bool bonded) {
    _authEncrypted = encrypted;
    _authBonded = bonded;
    _authCompleted = true;
}

bool Elm327Client::getActivePasskey(uint32_t& outPin) const {
    if (!_mutex) return false;
    bool hasPin = false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        hasPin = _hasActivePin;
        outPin = _activePin;
        xSemaphoreGive(_mutex);
    }
    return hasPin;
}

void Elm327Client::stopScanCleanly() {
    NimBLEScan* scan = NimBLEDevice::getScan();
    if (scan && scan->isScanning()) {
        scan->stop();
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

void Elm327Client::disconnectClientCleanly() {
    g_clientConnected = false;
    g_txChar = nullptr;
    g_rxChar = nullptr;

    if (g_bleClient) {
        if (g_bleClient->isConnected()) {
            g_bleClient->disconnect();
            uint32_t waitStart = millis();
            while (g_bleClient->isConnected() && (millis() - waitStart < 400U)) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
        }
        g_bleClient->cancelConnect();
        g_bleClient->deleteServices();
    }

    if (_mutex && xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        _rxBuffer.clear();
        _responseReady = false;
        _obdTelemetry = BikeTelemetry{};
        resetPidDiagArray(_pidDiag, MAX_OBD_PARAMS);
        xSemaphoreGive(_mutex);
    }
    _activeHeader[0] = '\0';
    _pendingHeaderSwitch = false;
    _ecuAwake = false;
}

void Elm327Client::taskEntry(void* arg) {
    auto* self = static_cast<Elm327Client*>(arg);
    self->taskLoop();
}

void Elm327Client::taskLoop() {
    for (;;) {
        PendingCmd cmd = PendingCmd::NONE;
        ObdAdapterBinding pendingBinding;
        bool paired = false;
        bool protocolChanged = false;
        bool resetPidFails = false;
        ObdLinkState curState = ObdLinkState::UNPAIRED;

        if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
            cmd = _pendingCmd;
            if (cmd != PendingCmd::NONE) {
                pendingBinding = _pendingBinding;
                _pendingCmd = PendingCmd::NONE;
            }
            _stopScanRequested = false;
            paired = _binding.paired;
            curState = _status.state;
            protocolChanged = _protocolChanged;
            _protocolChanged = false;
            resetPidFails = _configResetPidFails;
            _configResetPidFails = false;
            if (resetPidFails) {
                resetPidDiagArray(_pidDiag, MAX_OBD_PARAMS);
            }
            xSemaphoreGive(_mutex);
        }

        if (resetPidFails) {
            std::memset(_pidFailCount, 0, sizeof(_pidFailCount));
            std::memset(_lastPidPollMs, 0, sizeof(_lastPidPollMs));
            _activeHeader[0] = '\0';
            _pendingHeaderSwitch = false;
            _pollIdx = 0;
            _pollCycle = 0;
            _lastPollWasRpm = false;
            _otherFastCursor = 0;
            _slowCursor = 0;
            _singleFrameHintSupported = true;
            _singleFrameHintVerified = false;
        }

        if (cmd != PendingCmd::NONE) {
            switch (cmd) {
                case PendingCmd::SCAN_OBD:
                    runScanSession(false);
                    continue;

                case PendingCmd::SCAN_ALL:
                    runScanSession(true);
                    continue;

                case PendingCmd::STOP_SCAN:
                    stopScanCleanly();
                    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                        if (_binding.paired) {
                            setStateLocked(ObdLinkState::CONNECTING);
                            _nextRetryAtMs = 0;
                        } else {
                            setStateLocked(ObdLinkState::UNPAIRED, "");
                        }
                        xSemaphoreGive(_mutex);
                    }
                    continue;

                case PendingCmd::PAIR: {
                    stopScanCleanly();
                    disconnectClientCleanly();

                    char oldMac[18] = "";
                    uint8_t oldAddrType = 0;
                    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                        std::strncpy(oldMac, _binding.mac, sizeof(oldMac) - 1);
                        oldAddrType = _binding.addrType;
                        _binding = pendingBinding;
                        _status = ObdPairingStatus{};
                        copyStatusFromBinding(_status, _binding);
                        _status.bonded = false;
                        setStateLocked(ObdLinkState::CONNECTING, "");
                        xSemaphoreGive(_mutex);
                    }
                    if (oldMac[0] != '\0' && std::strcmp(oldMac, pendingBinding.mac) != 0) {
                        NimBLEDevice::deleteBond(NimBLEAddress(oldMac, oldAddrType));
                    }
                    // Clear any stale bond for the target adapter on explicit user PAIR
                    NimBLEDevice::deleteBond(NimBLEAddress(pendingBinding.mac, pendingBinding.addrType));
                    saveObdBindingToNvs(pendingBinding);

                    _consecutiveConnectFails = 0;
                    _consecutiveAuthFails = 0;
                    _ecuAwake = false;
                    _backoffMs = 3000;
                    _nextRetryAtMs = 0;
                    continue;
                }

                case PendingCmd::UNPAIR: {
                    stopScanCleanly();
                    disconnectClientCleanly();

                    char oldMac[18] = "";
                    uint8_t oldAddrType = 0;
                    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                        std::strncpy(oldMac, _binding.mac, sizeof(oldMac) - 1);
                        oldAddrType = _binding.addrType;
                        _binding = ObdAdapterBinding{};
                        _status = ObdPairingStatus{};
                        _monitorEnabled = false;
                        _monitorPushImmediate = false;
                        resetPidDiagArray(_pidDiag, MAX_OBD_PARAMS);
                        setStateLocked(ObdLinkState::UNPAIRED, "");
                        xSemaphoreGive(_mutex);
                    }
                    if (oldMac[0] != '\0') {
                        NimBLEDevice::deleteBond(NimBLEAddress(oldMac, oldAddrType));
                    }
                    clearObdBindingFromNvs();
                    _consecutiveConnectFails = 0;
                    _consecutiveAuthFails = 0;
                    _ecuAwake = false;
                    _backoffMs = 3000;
                    _nextRetryAtMs = 0;
                    continue;
                }

                case PendingCmd::RECONNECT:
                    stopScanCleanly();
                    disconnectClientCleanly();
                    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                        if (_binding.paired) {
                            setStateLocked(ObdLinkState::CONNECTING, "");
                        } else {
                            setStateLocked(ObdLinkState::UNPAIRED, "");
                        }
                        xSemaphoreGive(_mutex);
                    }
                    _consecutiveConnectFails = 0;
                    _consecutiveAuthFails = 0;
                    _ecuAwake = false;
                    _backoffMs = 3000;
                    _nextRetryAtMs = 0;
                    continue;

                case PendingCmd::NONE:
                default:
                    break;
            }
        }

        if (!paired) {
            if (curState != ObdLinkState::UNPAIRED) {
                if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                    setStateLocked(ObdLinkState::UNPAIRED, "");
                    xSemaphoreGive(_mutex);
                }
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
            continue;
        }

        // Handle disconnect while READY / INIT_ELM
        if ((curState == ObdLinkState::READY || curState == ObdLinkState::INIT_ELM) &&
            (!g_clientConnected || !g_bleClient || !g_bleClient->isConnected())) {
            disconnectClientCleanly();
            _nextRetryAtMs = millis() + _backoffMs;
            _backoffMs = std::min<uint32_t>(10000U, (_backoffMs == 3000U) ? 5000U : 10000U);
            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                setStateLocked(ObdLinkState::BACKOFF);
                xSemaphoreGive(_mutex);
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
            continue;
        }

        // Wait during BACKOFF or ERROR hold period
        if (curState == ObdLinkState::BACKOFF || curState == ObdLinkState::ERROR) {
            if (static_cast<int32_t>(millis() - _nextRetryAtMs) < 0) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
                continue;
            }
        }

        // Connect + bond + discover if not yet connected
        if (!g_clientConnected || !g_bleClient || !g_bleClient->isConnected() || !g_txChar || !g_rxChar) {
            if (runConnectAndDiscover()) {
                runElmInit();
            }
            continue;
        }

        // Re-init AT if protocol changed in ObdConfig while connected
        if (protocolChanged || curState == ObdLinkState::INIT_ELM) {
            runElmInit();
            continue;
        }

        if (curState == ObdLinkState::READY) {
            if (!_ecuAwake) {
                runEcuWakeStep();
            } else {
                runPollStep();
            }
            if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                const uint32_t now = millis();
                if (_monitorEnabled && (_monitorPushImmediate || (now - _lastMonitorPushMs >= 1000U))) {
                    _monitorPushImmediate = false;
                    _lastMonitorPushMs = now;
                    for (uint8_t i = 0; i < _config.paramCount && i < MAX_OBD_PARAMS; ++i) {
                        if (_config.params[i].enabled &&
                            _pidDiag[i].hasSample &&
                            _pidDiag[i].metricId != MetricId::NONE) {
                            pushEventLocked(formatObdPidDiagEvent(_pidDiag[i]));
                        }
                    }
                }
                xSemaphoreGive(_mutex);
            }
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void Elm327Client::runScanSession(bool includeAll) {
    disconnectClientCleanly();
    stopScanCleanly();

    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        _scanDeviceCount = 0;
        _scanIncludeAll = includeAll;
        _scanActive = true;
        _scanEnded = false;
        _stopScanRequested = false;
        setStateLocked(ObdLinkState::SCANNING, "");
        pushEventLocked("E|SCAN_START");
        xSemaphoreGive(_mutex);
    }

    NimBLEScan* scan = NimBLEDevice::getScan();
    scan->setScanCallbacks(&g_scanCallbacks, true);
    scan->setActiveScan(true);
    scan->setInterval(100);
    scan->setWindow(50);
    scan->setMaxResults(0);

    const bool started = scan->start(8000, false, true);
    const uint32_t scanStartMs = millis();

    if (started) {
        for (;;) {
            bool done = false;
            if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                done = _scanEnded || hasInterruptCmdLocked();
                xSemaphoreGive(_mutex);
            }
            if (done || !scan->isScanning() || (millis() - scanStartMs >= 8500U)) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(40));
        }
        if (scan->isScanning()) {
            scan->stop();
            vTaskDelay(pdMS_TO_TICKS(30));
        }
    }

    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        _scanActive = false;
        char doneEvt[24];
        std::snprintf(doneEvt, sizeof(doneEvt), "E|SCAN_DONE|%u", static_cast<unsigned>(_scanDeviceCount));
        pushEventLocked(doneEvt);

        if (_pendingCmd == PendingCmd::NONE || _pendingCmd == PendingCmd::STOP_SCAN) {
            _pendingCmd = PendingCmd::NONE;
            _stopScanRequested = false;
            if (_binding.paired) {
                _nextRetryAtMs = 0;
                setStateLocked(ObdLinkState::CONNECTING);
            } else {
                setStateLocked(ObdLinkState::UNPAIRED, "");
            }
        }
        xSemaphoreGive(_mutex);
    }
}

bool Elm327Client::runTargetedMacScan(const char* targetMac, uint8_t& outAddrType) {
    if (!targetMac || targetMac[0] == '\0') return false;
    stopScanCleanly();

    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        _targetedScanActive = true;
        _targetedFound = false;
        std::strncpy(_targetedMac, targetMac, sizeof(_targetedMac) - 1);
        _targetedMac[sizeof(_targetedMac) - 1] = '\0';
        _targetedAddrType = 0;
        _scanEnded = false;
        xSemaphoreGive(_mutex);
    }

    NimBLEScan* scan = NimBLEDevice::getScan();
    scan->setScanCallbacks(&g_scanCallbacks, true);
    scan->setActiveScan(true);
    scan->setInterval(100);
    scan->setWindow(50);
    scan->setMaxResults(0);

    bool found = false;
    if (scan->start(3000, false, true)) {
        const uint32_t startMs = millis();
        for (;;) {
            bool done = false;
            if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                found = _targetedFound;
                outAddrType = _targetedAddrType;
                done = found || _scanEnded || hasInterruptCmdLocked();
                xSemaphoreGive(_mutex);
            }
            if (done || !scan->isScanning() || (millis() - startMs >= 3200U)) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(30));
        }
        if (scan->isScanning()) {
            scan->stop();
            vTaskDelay(pdMS_TO_TICKS(30));
        }
    }

    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        _targetedScanActive = false;
        xSemaphoreGive(_mutex);
    }
    return found;
}

bool Elm327Client::runConnectAndDiscover() {
    ObdAdapterBinding binding;
    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        binding = _binding;
        _hasActivePin = (binding.pin[0] != '\0');
        _activePin = _hasActivePin ? static_cast<uint32_t>(std::strtoul(binding.pin, nullptr, 10)) : 0U;
        _authCompleted = false;
        _authEncrypted = false;
        _authBonded = false;
        setStateLocked(ObdLinkState::CONNECTING, "");
        xSemaphoreGive(_mutex);
    }

    if (!binding.paired || binding.mac[0] == '\0') {
        if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
            setStateLocked(ObdLinkState::UNPAIRED, "");
            xSemaphoreGive(_mutex);
        }
        return false;
    }

    stopScanCleanly();
    disconnectClientCleanly();

    // Configure NimBLE security for outbound ELM327 connection before connecting.
    // Note: Phone GATT server characteristics remain unencrypted (QR-token gated).
    if (binding.pin[0] != '\0') {
        NimBLEDevice::setSecurityAuth(true, true, true);
        NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_ONLY);
    } else {
        NimBLEDevice::setSecurityAuth(true, false, true);
        NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
    }

    if (!g_bleClient) {
        g_bleClient = NimBLEDevice::createClient();
        if (!g_bleClient) {
            _nextRetryAtMs = millis() + _backoffMs;
            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                setStateLocked(ObdLinkState::ERROR, "CONNECT_FAILED");
                xSemaphoreGive(_mutex);
            }
            return false;
        }
        g_bleClient->setClientCallbacks(&g_clientCallbacks, false);
    }
    g_bleClient->setConnectionParams(6, 12, 0, 400, 32, 16);
    g_bleClient->setConnectTimeout(5000);

    NimBLEAddress peerAddr(std::string(binding.mac), binding.addrType);
    bool connected = g_bleClient->connect(peerAddr, true, false, true);

    if (!connected) {
        if (hasInterruptCmd()) {
            disconnectClientCleanly();
            return false;
        }

        if (_consecutiveConnectFails < 250) {
            ++_consecutiveConnectFails;
        }
        if (_consecutiveConnectFails >= 2 && (_consecutiveConnectFails % 2) == 0) {
            uint8_t foundType = binding.addrType;
            if (runTargetedMacScan(binding.mac, foundType)) {
                if (foundType != binding.addrType) {
                    binding.addrType = foundType;
                    saveObdBindingToNvs(binding);
                    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                        _binding.addrType = foundType;
                        _status.addrType = foundType;
                        xSemaphoreGive(_mutex);
                    }
                }
                if (!hasInterruptCmd()) {
                    NimBLEAddress retryAddr(std::string(binding.mac), binding.addrType);
                    connected = g_bleClient->connect(retryAddr, true, false, true);
                }
            }
        }
    }

    if (!connected) {
        disconnectClientCleanly();
        if (_consecutiveConnectFails >= 4 && (_consecutiveConnectFails % 4) == 0 && g_bleClient) {
            NimBLEDevice::deleteClient(g_bleClient);
            g_bleClient = nullptr;
        }
        const uint32_t waitMs = _backoffMs;
        _backoffMs = (_backoffMs == 3000U) ? 5000U : 10000U;
        _nextRetryAtMs = millis() + waitMs;
        if (!hasInterruptCmd()) {
            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                setStateLocked(ObdLinkState::BACKOFF, "CONNECT_FAILED");
                xSemaphoreGive(_mutex);
            }
        }
        return false;
    }

    g_clientConnected = true;
    _consecutiveConnectFails = 0;

    if (hasInterruptCmd()) {
        disconnectClientCleanly();
        return false;
    }

    const bool needSecurity = binding.bondRequired ||
                              (binding.pin[0] != '\0') ||
                              NimBLEDevice::isBonded(peerAddr);
    if (needSecurity) {
        if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
            setStateLocked(ObdLinkState::BONDING);
            xSemaphoreGive(_mutex);
        }

        const bool secOk = g_bleClient->secureConnection(false);
        const NimBLEConnInfo info = g_bleClient->getConnInfo();
        if (!secOk || !info.isEncrypted()) {
            disconnectClientCleanly();
            if (_consecutiveAuthFails < 250) {
                ++_consecutiveAuthFails;
            }
            if (_consecutiveAuthFails >= 2 && NimBLEDevice::isBonded(peerAddr)) {
                NimBLEDevice::deleteBond(peerAddr);
            }
            _nextRetryAtMs = millis() + 15000U;
            _backoffMs = 5000U;
            if (!hasInterruptCmd()) {
                if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                    _status.bonded = false;
                    setStateLocked(ObdLinkState::ERROR, "AUTH_FAILED");
                    xSemaphoreGive(_mutex);
                }
            }
            return false;
        }

        if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
            _status.bonded = info.isBonded() || binding.bondRequired || (binding.pin[0] != '\0');
            xSemaphoreGive(_mutex);
        }
    }
    _consecutiveAuthFails = 0;

    if (g_bleClient->isConnected()) {
        g_bleClient->updateConnParams(6, 12, 0, 400);
    }

    if (hasInterruptCmd() || !g_bleClient->isConnected()) {
        disconnectClientCleanly();
        return false;
    }

    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        setStateLocked(ObdLinkState::DISCOVERING);
        xSemaphoreGive(_mutex);
    }

    NimBLERemoteService* foundSvc = nullptr;
    NimBLERemoteCharacteristic* foundRx = nullptr;
    NimBLERemoteCharacteristic* foundTx = nullptr;

    // 1. Try cached service/characteristic UUIDs if stored in NVS
    if (binding.svcUuid[0] != '\0' && binding.txUuid[0] != '\0' && binding.rxUuid[0] != '\0') {
        NimBLERemoteService* svc = g_bleClient->getService(NimBLEUUID(std::string(binding.svcUuid)));
        if (svc) {
            NimBLERemoteCharacteristic* rx = svc->getCharacteristic(NimBLEUUID(std::string(binding.rxUuid)));
            NimBLERemoteCharacteristic* tx = svc->getCharacteristic(NimBLEUUID(std::string(binding.txUuid)));
            if (charHasRx(rx) && charHasTx(tx)) {
                foundSvc = svc;
                foundRx = rx;
                foundTx = tx;
            }
        }
    }

    // 2. Fetch all services once and probe the 6 known OBD/UART profiles
    if (!foundSvc) {
        const auto& allSvcs = g_bleClient->getServices(true);
        (void)allSvcs;

        struct KnownProfile {
            const NimBLEUUID* svc;
            const NimBLEUUID* rx;
            const NimBLEUUID* tx;
            const NimBLEUUID* txFallback;
        };
        static const KnownProfile PROFILES[] = {
            {&UUID_SVC_FFF0, &UUID_CHR_FFF1,     &UUID_CHR_FFF2,     nullptr},
            {&UUID_SVC_18F0, &UUID_CHR_2AF0,     &UUID_CHR_2AF1,     nullptr},
            {&UUID_SVC_FFE0, &UUID_CHR_FFE1,     &UUID_CHR_FFE2,     &UUID_CHR_FFE1},
            {&UUID_SVC_NUS,  &UUID_CHR_NUS_RX,   &UUID_CHR_NUS_TX,   nullptr},
            {&UUID_SVC_ISSC, &UUID_CHR_ISSC_RX,  &UUID_CHR_ISSC_TX,  nullptr},
            {&UUID_SVC_E781, &UUID_CHR_E781_TRX, &UUID_CHR_E781_TRX, nullptr}
        };

        for (const auto& prof : PROFILES) {
            NimBLERemoteService* svc = g_bleClient->getService(*prof.svc);
            if (!svc) continue;
            NimBLERemoteCharacteristic* rx = svc->getCharacteristic(*prof.rx);
            NimBLERemoteCharacteristic* tx = svc->getCharacteristic(*prof.tx);
            if (!charHasTx(tx) && prof.txFallback) {
                tx = svc->getCharacteristic(*prof.txFallback);
            }
            if (charHasRx(rx) && charHasTx(tx)) {
                foundSvc = svc;
                foundRx = rx;
                foundTx = tx;
                break;
            }
        }

        // 3. Fallback: scan all non-standard services for RX (notify/indicate) + TX (write/writeNR)
        if (!foundSvc) {
            for (NimBLERemoteService* svc : g_bleClient->getServices(false)) {
                if (!svc) continue;
                const NimBLEUUID& u = svc->getUUID();
                if (u == UUID_SVC_GAP || u == UUID_SVC_GATT || u == UUID_SVC_DEVINFO || u == UUID_SVC_BATTERY) {
                    continue;
                }
                const auto& chars = svc->getCharacteristics(true);
                NimBLERemoteCharacteristic* candRx = nullptr;
                NimBLERemoteCharacteristic* candTx = nullptr;
                for (NimBLERemoteCharacteristic* chr : chars) {
                    if (!candRx && charHasRx(chr)) candRx = chr;
                    if (!candTx && charHasTx(chr)) candTx = chr;
                    if (candRx && candTx) break;
                }
                if (candRx && candTx) {
                    foundSvc = svc;
                    foundRx = candRx;
                    foundTx = candTx;
                    break;
                }
            }
        }
    }

    if (!foundSvc || !foundRx || !foundTx) {
        disconnectClientCleanly();
        _nextRetryAtMs = millis() + 10000U;
        _backoffMs = 10000U;
        if (!hasInterruptCmd()) {
            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                setStateLocked(ObdLinkState::ERROR, "NO_UART_SERVICE");
                xSemaphoreGive(_mutex);
            }
        }
        return false;
    }

    const bool txWriteWithResp = !foundTx->canWriteNoResponse();
    const bool rxUseIndicate = !foundRx->canNotify() && foundRx->canIndicate();

    bool subOk = foundRx->subscribe(!rxUseIndicate, onElmNotify, true);
    if (!subOk && g_bleClient->isConnected()) {
        NimBLEConnInfo info = g_bleClient->getConnInfo();
        if (!info.isEncrypted()) {
            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                setStateLocked(ObdLinkState::BONDING);
                xSemaphoreGive(_mutex);
            }
            if (!g_bleClient->secureConnection(false)) {
                disconnectClientCleanly();
                if (_consecutiveAuthFails < 250) {
                    ++_consecutiveAuthFails;
                }
                if (_consecutiveAuthFails >= 2 && NimBLEDevice::isBonded(peerAddr)) {
                    NimBLEDevice::deleteBond(peerAddr);
                }
                _nextRetryAtMs = millis() + 15000U;
                _backoffMs = 5000U;
                if (!hasInterruptCmd()) {
                    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                        _status.bonded = false;
                        setStateLocked(ObdLinkState::ERROR, "AUTH_FAILED");
                        xSemaphoreGive(_mutex);
                    }
                }
                return false;
            }
            _consecutiveAuthFails = 0;
            info = g_bleClient->getConnInfo();
            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                _status.bonded = info.isBonded();
                xSemaphoreGive(_mutex);
            }
            subOk = foundRx->subscribe(!rxUseIndicate, onElmNotify, true);
        }
    }

    if (!subOk || !g_bleClient->isConnected()) {
        disconnectClientCleanly();
        _nextRetryAtMs = millis() + 10000U;
        _backoffMs = 10000U;
        if (!hasInterruptCmd()) {
            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                setStateLocked(ObdLinkState::ERROR, "SUBSCRIBE_FAILED");
                xSemaphoreGive(_mutex);
            }
        }
        return false;
    }

    ObdAdapterBinding updated = binding;
    std::strncpy(updated.svcUuid, foundSvc->getUUID().toString().c_str(), sizeof(updated.svcUuid) - 1);
    updated.svcUuid[sizeof(updated.svcUuid) - 1] = '\0';
    std::strncpy(updated.txUuid, foundTx->getUUID().toString().c_str(), sizeof(updated.txUuid) - 1);
    updated.txUuid[sizeof(updated.txUuid) - 1] = '\0';
    std::strncpy(updated.rxUuid, foundRx->getUUID().toString().c_str(), sizeof(updated.rxUuid) - 1);
    updated.rxUuid[sizeof(updated.rxUuid) - 1] = '\0';
    updated.txWriteWithResp = txWriteWithResp;
    updated.rxUseIndicate = rxUseIndicate;

    if (bindingDiscoveryChanged(binding, updated)) {
        saveObdBindingToNvs(updated);
    }

    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        _binding = updated;
        xSemaphoreGive(_mutex);
    }

    g_rxChar = foundRx;
    g_txChar = foundTx;
    return true;
}

bool Elm327Client::writeRawTx(const char* cmd, bool txWithResp) {
    if (!cmd || !g_txChar || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
        return false;
    }
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        _rxBuffer.clear();
        _responseReady = false;
        xSemaphoreGive(_mutex);
    }
    std::string full(cmd);
    full.push_back('\r');
    return g_txChar->writeValue(reinterpret_cast<const uint8_t*>(full.data()), full.size(), txWithResp);
}

bool Elm327Client::sendAtAndWait(const char* cmd, uint32_t timeoutMs, std::string& outResp, bool txWithResp) {
    outResp.clear();
    ulTaskNotifyTake(pdTRUE, 0);
    if (!writeRawTx(cmd, txWithResp)) {
        return false;
    }

    const uint32_t startMs = millis();
    for (;;) {
        if (!g_clientConnected || !g_bleClient || !g_bleClient->isConnected() || hasInterruptCmd()) {
            return false;
        }
        bool ready = false;
        if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            ready = _responseReady;
            if (ready) {
                outResp = _rxBuffer;
                _responseReady = false;
            }
            xSemaphoreGive(_mutex);
        }
        if (ready) {
            return true;
        }
        const uint32_t elapsed = millis() - startMs;
        if (elapsed >= timeoutMs) {
            return false;
        }
        const uint32_t waitMs = std::min<uint32_t>(timeoutMs - elapsed, 50U);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(waitMs));
    }
}

bool Elm327Client::isCanBusActive(ObdProtocol cfgProto) const {
    if (_detectedProtoDigit != '\0') {
        return (_detectedProtoDigit >= '6' && _detectedProtoDigit <= '9') ||
               (_detectedProtoDigit >= 'A' && _detectedProtoDigit <= 'C');
    }
    return cfgProto == ObdProtocol::ISO_15765_11_500 ||
           cfgProto == ObdProtocol::ISO_15765_29_500 ||
           cfgProto == ObdProtocol::AUTO;
}

bool Elm327Client::applyDefaultHeaderForProtocol(ObdProtocol cfgProto, bool txWithResp) {
    const char* hdrCmd = "ATSH686AF1";
    if (isCanBusActive(cfgProto)) {
        hdrCmd = "ATSH7DF";
    } else if (_detectedProtoDigit == '4' || _detectedProtoDigit == '5' ||
               cfgProto == ObdProtocol::ISO_14230_KWP_FAST) {
        hdrCmd = "ATSHC133F1";
    }
    std::string resp;
    return sendAtAndWait(hdrCmd, 800, resp, txWithResp);
}

bool Elm327Client::runElmInit() {
    ObdConfig cfg;
    bool txWithResp = false;
    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        cfg = _config;
        txWithResp = _binding.txWriteWithResp;
        _obdTelemetry.validMask = 0;
        _obdTelemetry.obdEcuAwake = false;
        setStateLocked(ObdLinkState::INIT_ELM, "");
        xSemaphoreGive(_mutex);
    }

    _detectedProtoDigit = '\0';
    _singleFrameHintSupported = true;
    _singleFrameHintVerified = false;
    _ecuAwake = false;
    _consecutiveBusFails = 0;
    _consecutiveTimeouts = 0;
    _consecutiveAllFails = 0;
    _consecutiveWakeFails = 0;
    _consecutiveWakeTimeouts = 0;
    _activeHeader[0] = '\0';
    _pendingHeaderSwitch = false;
    _pollIdx = 0;
    _pollCycle = 0;
    _lastPollWasRpm = false;
    _otherFastCursor = 0;
    _slowCursor = 0;
    std::memset(_lastPidPollMs, 0, sizeof(_lastPidPollMs));
    std::memset(_pidFailCount, 0, sizeof(_pidFailCount));

    std::string resp;
    bool atzOk = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
            return false;
        }
        if (sendAtAndWait("ATZ", 2500, resp, txWithResp)) {
            atzOk = true;
            break;
        }
    }

    if (!atzOk) {
        disconnectClientCleanly();
        _nextRetryAtMs = millis() + _backoffMs;
        _backoffMs = (_backoffMs == 3000U) ? 5000U : 10000U;
        if (!hasInterruptCmd()) {
            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                setStateLocked(ObdLinkState::ERROR, "ELM_NO_PROMPT");
                xSemaphoreGive(_mutex);
            }
        }
        return false;
    }

    const char* setupCmds[] = {"ATE0", "ATL0", "ATS0", "ATH0", "ATAT1"};
    for (const char* cmd : setupCmds) {
        if (!sendAtAndWait(cmd, 1200, resp, txWithResp)) {
            if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
                return false;
            }
        }
    }

    if (cfg.protocol == ObdProtocol::ISO_15765_11_500 ||
        cfg.protocol == ObdProtocol::ISO_15765_29_500) {
        if (!sendAtAndWait("ATAT2", 800, resp, txWithResp)) {
            if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
                return false;
            }
        }
    }

    char parsedVer[25] = "";
    if (sendAtAndWait("ATI", 1200, resp, txWithResp)) {
        std::string ver = extractLastCleanLine(resp, "ATI");
        sanitizePipeField(ver.c_str(), parsedVer, sizeof(parsedVer));
    }
    if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
        return false;
    }

    char parsedVolt[10] = "";
    if (sendAtAndWait("ATRV", 1200, resp, txWithResp)) {
        std::string vline = extractLastCleanLine(resp, "ATRV");
        std::string compact;
        compact.reserve(vline.size());
        for (char c : vline) {
            if (c != ' ' && c != '\t') compact.push_back(c);
        }
        sanitizePipeField(compact.c_str(), parsedVolt, sizeof(parsedVolt));
    }
    if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
        return false;
    }

    char protoCmd[8];
    std::snprintf(protoCmd, sizeof(protoCmd), "ATSP%u", static_cast<unsigned>(cfg.protocol));
    if (!sendAtAndWait(protoCmd, 1500, resp, txWithResp)) {
        if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
            return false;
        }
    }

    if (!g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
        return false;
    }

    const NimBLEConnInfo info = g_bleClient->getConnInfo();
    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        if (parsedVer[0] != '\0') {
            std::strncpy(_status.elmVersion, parsedVer, sizeof(_status.elmVersion) - 1);
            _status.elmVersion[sizeof(_status.elmVersion) - 1] = '\0';
        }
        if (parsedVolt[0] != '\0') {
            std::strncpy(_status.voltage, parsedVolt, sizeof(_status.voltage) - 1);
            _status.voltage[sizeof(_status.voltage) - 1] = '\0';
        }
        std::strncpy(_status.protocol, protoCmd, sizeof(_status.protocol) - 1);
        _status.protocol[sizeof(_status.protocol) - 1] = '\0';
        _status.bonded = info.isBonded() || _binding.bondRequired || (_binding.pin[0] != '\0');
        xSemaphoreGive(_mutex);
    }

    const bool awake = probeEcuWake(true);
    if (!g_clientConnected || !g_bleClient || !g_bleClient->isConnected() || hasInterruptCmd()) {
        return false;
    }

    _backoffMs = 3000;
    _consecutiveConnectFails = 0;

    if (awake) {
        _ecuAwake = true;
        _nextWakeProbeAtMs = 0;
        if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
            _obdTelemetry.obdEcuAwake = true;
            setStateLocked(ObdLinkState::READY, "");
            xSemaphoreGive(_mutex);
        }
    } else {
        _ecuAwake = false;
        _nextWakeProbeAtMs = millis() + 1500U;
        if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
            _obdTelemetry.validMask = 0;
            _obdTelemetry.obdEcuAwake = false;
            setStateLocked(ObdLinkState::READY, "ECU_WAIT");
            xSemaphoreGive(_mutex);
        }
    }
    return true;
}

bool Elm327Client::probeEcuWake(bool initialCheck) {
    ObdConfig cfg;
    bool txWithResp = false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        cfg = _config;
        txWithResp = _binding.txWriteWithResp;
        xSemaphoreGive(_mutex);
    } else {
        return false;
    }

    std::string resp;
    if (!initialCheck) {
        if (!sendAtAndWait("ATPC", 1000, resp, txWithResp)) {
            if (!g_clientConnected || !g_bleClient || !g_bleClient->isConnected() || hasInterruptCmd()) {
                return false;
            }
            if (_consecutiveWakeTimeouts < 250) {
                ++_consecutiveWakeTimeouts;
            }
            if (_consecutiveWakeTimeouts >= 2) {
                runElmInit();
            }
            return false;
        }
        _consecutiveWakeTimeouts = 0;
        _activeHeader[0] = '\0';

        if (_consecutiveWakeFails > 0 && (_consecutiveWakeFails % 4) == 0) {
            char protoCmd[8];
            std::snprintf(protoCmd, sizeof(protoCmd), "ATSP%u", static_cast<unsigned>(cfg.protocol));
            sendAtAndWait(protoCmd, 1500, resp, txWithResp);
            if (!g_clientConnected || !g_bleClient || !g_bleClient->isConnected() || hasInterruptCmd()) {
                return false;
            }
            if (sendAtAndWait("ATRV", 1000, resp, txWithResp)) {
                std::string vline = extractLastCleanLine(resp, "ATRV");
                std::string compact;
                compact.reserve(vline.size());
                for (char c : vline) {
                    if (c != ' ' && c != '\t') compact.push_back(c);
                }
                if (!compact.empty() && xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                    sanitizePipeField(compact.c_str(), _status.voltage, sizeof(_status.voltage));
                    xSemaphoreGive(_mutex);
                }
            }
        }
    }

    int probeIdx = -1;
    for (uint8_t i = 0; i < cfg.paramCount && i < MAX_OBD_PARAMS; ++i) {
        if (cfg.params[i].enabled && cfg.params[i].requestHex[0] != '\0' &&
            cfg.params[i].id == MetricId::RPM) {
            probeIdx = static_cast<int>(i);
            break;
        }
    }
    if (probeIdx < 0) {
        for (uint8_t i = 0; i < cfg.paramCount && i < MAX_OBD_PARAMS; ++i) {
            if (cfg.params[i].enabled && cfg.params[i].requestHex[0] != '\0') {
                probeIdx = static_cast<int>(i);
                break;
            }
        }
    }

    const char* probeReq = (probeIdx >= 0) ? cfg.params[probeIdx].requestHex : "0100";
    if (probeIdx >= 0 && cfg.params[probeIdx].header[0] != '\0') {
        char hdrCmd[16];
        std::snprintf(hdrCmd, sizeof(hdrCmd), "ATSH%s", cfg.params[probeIdx].header);
        if (!sendAtAndWait(hdrCmd, 1000, resp, txWithResp)) {
            return false;
        }
        std::strncpy(_activeHeader, cfg.params[probeIdx].header, sizeof(_activeHeader) - 1);
        _activeHeader[sizeof(_activeHeader) - 1] = '\0';
    }

    // Wait up to 5000 ms so KWP2000 BUS INIT / ATSP0 SEARCHING completes cleanly
    const bool gotReply = sendAtAndWait(probeReq, 5000, resp, txWithResp);
    if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
        return false;
    }

    if (gotReply) {
        _consecutiveWakeTimeouts = 0;
        const ElmReplyFlags flags = classifyElmReply(resp);
        if (!initialCheck && flags.elmRebooted) {
            runElmInit();
            return false;
        }

        uint8_t data[64];
        size_t dataLen = 0;
        bool wakeOk = parseHexResponse(probeReq, resp, data, dataLen);
        float decodedVal = 0.0f;
        if (wakeOk && probeIdx >= 0) {
            wakeOk = false;
            decodedVal = evalObdFormula(cfg.params[probeIdx], data, dataLen, &wakeOk);
        }

        if (wakeOk) {
            char rawHex[25] = "";
            extractCompactRawReply(resp, rawHex, sizeof(rawHex));

            std::string auxResp;
            if (sendAtAndWait("ATDPN", 800, auxResp, txWithResp)) {
                std::string dpn = extractLastCleanLine(auxResp, "ATDPN");
                if (!dpn.empty()) {
                    char last = static_cast<char>(std::toupper(static_cast<unsigned char>(dpn.back())));
                    if (std::isxdigit(static_cast<unsigned char>(last)) && last != '0') {
                        _detectedProtoDigit = last;
                    }
                }
            }
            if (cfg.protocol == ObdProtocol::AUTO && isCanBusActive(cfg.protocol)) {
                sendAtAndWait("ATAT2", 800, auxResp, txWithResp);
            }
            if (sendAtAndWait("ATRV", 800, auxResp, txWithResp)) {
                std::string vline = extractLastCleanLine(auxResp, "ATRV");
                std::string compact;
                compact.reserve(vline.size());
                for (char c : vline) {
                    if (c != ' ' && c != '\t') compact.push_back(c);
                }
                if (!compact.empty() && xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                    sanitizePipeField(compact.c_str(), _status.voltage, sizeof(_status.voltage));
                    xSemaphoreGive(_mutex);
                }
            }

            const uint32_t now = millis();
            _ecuAwake = true;
            _consecutiveBusFails = 0;
            _consecutiveTimeouts = 0;
            _consecutiveAllFails = 0;
            _consecutiveWakeFails = 0;
            _consecutiveWakeTimeouts = 0;
            _lastAnyPidOkMs = now;
            _singleFrameHintSupported = true;
            _singleFrameHintVerified = false;
            _lastPollWasRpm = false;
            std::memset(_pidFailCount, 0, sizeof(_pidFailCount));
            std::memset(_lastPidPollMs, 0, sizeof(_lastPidPollMs));

            if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
                _obdTelemetry.obdEcuAwake = true;
                if (probeIdx >= 0) {
                    applySuccessfulPidSample(cfg.params[probeIdx],
                                             decodedVal,
                                             rawHex,
                                             _obdTelemetry,
                                             _pidFailCount[probeIdx],
                                             _pidDiag[probeIdx]);
                    _lastPidPollMs[probeIdx] = now;
                }
                if (!initialCheck) {
                    setStateLocked(ObdLinkState::READY, "");
                }
                xSemaphoreGive(_mutex);
            }
            return true;
        }
    } else {
        if (_consecutiveWakeTimeouts < 250) {
            ++_consecutiveWakeTimeouts;
        }
        if (!initialCheck && _consecutiveWakeTimeouts >= 2) {
            runElmInit();
            return false;
        }
    }

    if (_consecutiveWakeFails < 250) {
        ++_consecutiveWakeFails;
    }
    return false;
}

void Elm327Client::runEcuWakeStep() {
    while (static_cast<int32_t>(millis() - _nextWakeProbeAtMs) < 0) {
        if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
            return;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
    }

    if (!probeEcuWake(false)) {
        _nextWakeProbeAtMs = millis() + 1500U;
    }
}

void Elm327Client::enterEcuWait(const char* diagReason) {
    (void)diagReason;
    _ecuAwake = false;
    _consecutiveBusFails = 0;
    _consecutiveTimeouts = 0;
    _consecutiveAllFails = 0;
    _consecutiveWakeFails = 0;
    _consecutiveWakeTimeouts = 0;
    _nextWakeProbeAtMs = millis() + 500U;
    std::memset(_pidFailCount, 0, sizeof(_pidFailCount));
    std::memset(_lastPidPollMs, 0, sizeof(_lastPidPollMs));

    if (xSemaphoreTake(_mutex, portMAX_DELAY) == pdTRUE) {
        _obdTelemetry.validMask = 0;
        _obdTelemetry.obdEcuAwake = false;
        setStateLocked(ObdLinkState::READY, "ECU_WAIT");
        xSemaphoreGive(_mutex);
    }
}

int Elm327Client::selectNextPollIndex(const ObdConfig& cfg, bool monitorEnabled, uint32_t nowMs) {
    if (cfg.paramCount == 0) return -1;

    auto isEligible = [&](uint8_t i) -> bool {
        const ObdParamConfig& p = cfg.params[i];
        if (!p.enabled || p.requestHex[0] == '\0') return false;
        if (!monitorEnabled && !isMetricDisplayed(cfg.display, p.id)) return false;
        if (_pidFailCount[i] >= 3 &&
            _lastPidPollMs[i] != 0 &&
            (nowMs - _lastPidPollMs[i]) < 15000U) {
            return false;
        }
        return true;
    };

    int rpmIdx = -1;
    for (uint8_t i = 0; i < cfg.paramCount; ++i) {
        if (cfg.params[i].id == MetricId::RPM && isEligible(i)) {
            rpmIdx = static_cast<int>(i);
            break;
        }
    }

    if (rpmIdx >= 0 && !_lastPollWasRpm) {
        _lastPollWasRpm = true;
        return rpmIdx;
    }

    const uint32_t slowIntervalMs = monitorEnabled ? 2500U : 6000U;
    for (uint8_t step = 0; step < cfg.paramCount; ++step) {
        uint8_t idx = (_slowCursor + step) % cfg.paramCount;
        if (!isEligible(idx)) continue;
        if (isFastMetric(cfg.params[idx].id)) continue;
        if (_lastPidPollMs[idx] == 0 || (nowMs - _lastPidPollMs[idx]) >= slowIntervalMs) {
            _slowCursor = (idx + 1) % cfg.paramCount;
            _lastPollWasRpm = false;
            return static_cast<int>(idx);
        }
    }

    for (uint8_t step = 0; step < cfg.paramCount; ++step) {
        uint8_t idx = (_otherFastCursor + step) % cfg.paramCount;
        if (!isEligible(idx)) continue;
        const MetricId id = cfg.params[idx].id;
        if (isFastMetric(id) && id != MetricId::RPM) {
            _otherFastCursor = (idx + 1) % cfg.paramCount;
            _lastPollWasRpm = false;
            return static_cast<int>(idx);
        }
    }

    if (rpmIdx >= 0) {
        _lastPollWasRpm = true;
        return rpmIdx;
    }
    return -1;
}

bool Elm327Client::parseHexResponse(const char* reqHex, const std::string& resp, uint8_t* outData, size_t& outLen) {
    outLen = 0;
    if (!reqHex || resp.empty()) return false;

    const size_t reqHexLen = std::strlen(reqHex);
    const size_t echoBytes = reqHexLen / 2;
    if (echoBytes == 0 || echoBytes > 16) return false;

    uint8_t expectedEcho[16] = {};
    for (size_t b = 0; b < echoBytes; ++b) {
        int hi = hexVal(reqHex[b * 2]);
        int lo = hexVal(reqHex[b * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        uint8_t byteVal = static_cast<uint8_t>((hi << 4) | lo);
        if (b == 0) {
            byteVal = static_cast<uint8_t>(byteVal + 0x40);
        }
        expectedEcho[b] = byteVal;
    }

    size_t pos = 0;
    while (pos <= resp.size()) {
        size_t nl = resp.find('\n', pos);
        std::string rawLine = (nl == std::string::npos) ? resp.substr(pos) : resp.substr(pos, nl - pos);

        std::string clean;
        clean.reserve(rawLine.size());
        for (char c : rawLine) {
            if (!std::isspace(static_cast<unsigned char>(c)) && c != '>') {
                clean.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            }
        }

        if (!clean.empty()) {
            if (clean.find("NODATA") != std::string::npos ||
                clean.find("ERROR") != std::string::npos ||
                clean.find('?') != std::string::npos) {
                return false;
            }
            if (clean.rfind("7F", 0) == 0 && clean.size() >= 6) {
                return false;
            }

            uint8_t rawBytes[64];
            size_t rawCount = 0;
            for (size_t i = 0; i + 1 < clean.size() && rawCount < sizeof(rawBytes); i += 2) {
                int hi = hexVal(clean[i]);
                int lo = hexVal(clean[i + 1]);
                if (hi < 0 || lo < 0) {
                    rawCount = 0;
                    break;
                }
                rawBytes[rawCount++] = static_cast<uint8_t>((hi << 4) | lo);
            }

            if (rawCount > echoBytes) {
                bool echoMatch = true;
                for (size_t b = 0; b < echoBytes; ++b) {
                    if (rawBytes[b] != expectedEcho[b]) {
                        echoMatch = false;
                        break;
                    }
                }
                if (echoMatch) {
                    outLen = rawCount - echoBytes;
                    std::memcpy(outData, rawBytes + echoBytes, outLen);
                    return true;
                }
            }
        }

        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    return false;
}

void Elm327Client::runPollStep() {
    ObdConfig cfg;
    bool txWithResp = false;
    bool monitorEnabled = false;
    if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        cfg = _config;
        txWithResp = _binding.txWriteWithResp;
        monitorEnabled = _monitorEnabled;
        xSemaphoreGive(_mutex);
    } else {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        return;
    }

    const uint32_t now = millis();
    const int idx = selectNextPollIndex(cfg, monitorEnabled, now);
    if (idx < 0) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30));
        return;
    }

    _lastPidPollMs[idx] = now;
    const ObdParamConfig& p = cfg.params[idx];
    std::string resp;

    if (std::strcmp(_activeHeader, p.header) != 0) {
        bool hdrOk = false;
        if (p.header[0] != '\0') {
            char hdrCmd[16];
            std::snprintf(hdrCmd, sizeof(hdrCmd), "ATSH%s", p.header);
            hdrOk = sendAtAndWait(hdrCmd, 800, resp, txWithResp);
        } else {
            hdrOk = applyDefaultHeaderForProtocol(cfg.protocol, txWithResp);
        }
        if (!hdrOk) {
            if (hasInterruptCmd() || !g_clientConnected || !g_bleClient || !g_bleClient->isConnected()) {
                return;
            }
            if (_consecutiveTimeouts < 250) ++_consecutiveTimeouts;
            if (_consecutiveBusFails < 250) ++_consecutiveBusFails;
            if (_consecutiveAllFails < 250) ++_consecutiveAllFails;
            if (_consecutiveTimeouts >= 3) {
                runElmInit();
                return;
            }
            if (_consecutiveBusFails >= 2 || _consecutiveTimeouts >= 2) {
                enterEcuWait();
                return;
            }
            return;
        }
        std::strncpy(_activeHeader, p.header, sizeof(_activeHeader) - 1);
        _activeHeader[sizeof(_activeHeader) - 1] = '\0';
    }

    const bool canUseHint = _singleFrameHintSupported &&
                            std::strlen(p.requestHex) == 4 &&
                            p.requestHex[0] == '0' &&
                            p.requestHex[1] == '1' &&
                            (static_cast<uint16_t>(p.byteOffset) + p.byteLength) <= 4U;

    char wireReq[16];
    if (canUseHint) {
        std::snprintf(wireReq, sizeof(wireReq), "%s1", p.requestHex);
    } else {
        std::snprintf(wireReq, sizeof(wireReq), "%s", p.requestHex);
    }

    const bool canBus = isCanBusActive(cfg.protocol);
    const uint32_t pollTimeoutMs = canBus ? 800U : 1200U;

    uint8_t data[64];
    size_t dataLen = 0;
    bool formulaOk = false;
    float val = 0.0f;

    bool gotReply = sendAtAndWait(wireReq, pollTimeoutMs, resp, txWithResp);
    if (gotReply) {
        if (classifyElmReply(resp).elmRebooted) {
            runElmInit();
            return;
        }
        if (parseHexResponse(p.requestHex, resp, data, dataLen)) {
            val = evalObdFormula(p, data, dataLen, &formulaOk);
        }
    }

    // Auto-fallback to plain request if single-frame trailing '1' hasn't been verified yet
    if (canUseHint && !formulaOk && !_singleFrameHintVerified &&
        g_clientConnected && g_bleClient && g_bleClient->isConnected() && !hasInterruptCmd()) {
        std::string fallbackResp;
        const bool fbReply = sendAtAndWait(p.requestHex, pollTimeoutMs, fallbackResp, txWithResp);
        if (fbReply) {
            resp = fallbackResp;
            gotReply = true;
            if (classifyElmReply(resp).elmRebooted) {
                runElmInit();
                return;
            }
            uint8_t fbData[64];
            size_t fbLen = 0;
            bool fbOk = false;
            if (parseHexResponse(p.requestHex, fallbackResp, fbData, fbLen)) {
                float fbVal = evalObdFormula(p, fbData, fbLen, &fbOk);
                if (fbOk) {
                    val = fbVal;
                    formulaOk = true;
                    _singleFrameHintSupported = false;
                }
            }
        }
    }

    char rawHex[25] = "";
    if (gotReply) {
        extractCompactRawReply(resp, rawHex, sizeof(rawHex));
    } else if (g_clientConnected && g_bleClient && g_bleClient->isConnected() && !hasInterruptCmd()) {
        std::strncpy(rawHex, "TIMEOUT", sizeof(rawHex) - 1);
        rawHex[sizeof(rawHex) - 1] = '\0';
    }

    if (formulaOk) {
        if (canUseHint) {
            _singleFrameHintVerified = true;
        }
        _consecutiveBusFails = 0;
        _consecutiveTimeouts = 0;
        _consecutiveAllFails = 0;
        _lastAnyPidOkMs = millis();

        if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            _obdTelemetry.obdEcuAwake = true;
            applySuccessfulPidSample(p, val, rawHex, _obdTelemetry, _pidFailCount[idx], _pidDiag[idx]);
            xSemaphoreGive(_mutex);
        }
    } else if (g_clientConnected && g_bleClient && g_bleClient->isConnected() && !hasInterruptCmd()) {
        if (!gotReply) {
            if (_consecutiveTimeouts < 250) ++_consecutiveTimeouts;
            if (_consecutiveBusFails < 250) ++_consecutiveBusFails;
            if (_consecutiveAllFails < 250) ++_consecutiveAllFails;
        } else {
            _consecutiveTimeouts = 0;
            const ElmReplyFlags flags = classifyElmReply(resp);
            if (flags.busLost) {
                _consecutiveBusFails = (_consecutiveBusFails <= 248) ? (_consecutiveBusFails + 2) : 250;
            }
            if (_consecutiveAllFails < 250) ++_consecutiveAllFails;
        }

        if (_pidFailCount[idx] < 255) {
            ++_pidFailCount[idx];
        }
        if (xSemaphoreTake(_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (_pidFailCount[idx] >= 3) {
                _obdTelemetry.setValid(p.id, false);
            }
            setPidDiag(_pidDiag[idx], p.id, p.requestHex, false, "--", _pidFailCount[idx], rawHex);
            xSemaphoreGive(_mutex);
        }

        const uint32_t failNow = millis();
        if (_consecutiveTimeouts >= 3) {
            runElmInit();
            return;
        }
        if (_consecutiveBusFails >= 2 ||
            _consecutiveTimeouts >= 2 ||
            (_consecutiveAllFails >= 4 && (failNow - _lastAnyPidOkMs >= 2500U))) {
            enterEcuWait();
            return;
        }
    }

    vTaskDelay(pdMS_TO_TICKS(canBus ? 2 : 5));
}
