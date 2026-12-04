#include "obd_pairing.h"

#include <Preferences.h>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace {

constexpr const char* ELM_NVS_NAMESPACE = "espmoto_elm";
constexpr const char* KEY_PAIRED        = "paired";
constexpr const char* KEY_MAC           = "mac";
constexpr const char* KEY_ADDR_TYPE     = "addrType";
constexpr const char* KEY_NAME          = "name";
constexpr const char* KEY_PIN           = "pin";
constexpr const char* KEY_BOND          = "bond";
constexpr const char* KEY_SVC           = "svc";
constexpr const char* KEY_TX            = "tx";
constexpr const char* KEY_RX            = "rx";
constexpr const char* KEY_TX_RESP       = "txResp";
constexpr const char* KEY_RX_IND        = "rxInd";

constexpr size_t MAX_EVT_WIRE_BYTES = 140;

void copyNvsString(Preferences& prefs, const char* key, char* dst, size_t dstSize) {
    if (!dst || dstSize == 0) return;
    String val = prefs.getString(key, "");
    std::strncpy(dst, val.c_str(), dstSize - 1);
    dst[dstSize - 1] = '\0';
}

bool splitExactFields(const std::string& raw, char delim, std::string* outFields, size_t expectedCount) {
    size_t idx = 0;
    size_t start = 0;
    while (idx + 1 < expectedCount) {
        size_t pos = raw.find(delim, start);
        if (pos == std::string::npos) {
            return false;
        }
        outFields[idx++] = raw.substr(start, pos - start);
        start = pos + 1;
    }
    // Reject extra delimiters beyond expectedCount fields
    if (raw.find(delim, start) != std::string::npos) {
        return false;
    }
    outFields[idx] = raw.substr(start);
    return true;
}

bool isValidPinString(const std::string& pin) {
    if (pin.empty()) return true;
    if (pin.size() > 6) return false;
    for (char c : pin) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

std::string clampWireEvent(std::string evt) {
    if (evt.size() > MAX_EVT_WIRE_BYTES) {
        evt.resize(MAX_EVT_WIRE_BYTES);
        // Avoid leaving a dangling UTF-8 continuation byte at the end
        while (!evt.empty() && (static_cast<unsigned char>(evt.back()) & 0xC0U) == 0x80U) {
            evt.pop_back();
        }
        if (!evt.empty() && (static_cast<unsigned char>(evt.back()) & 0x80U) != 0U) {
            evt.pop_back();
        }
    }
    return evt;
}

} // namespace

bool normalizeMacAddress(const char* raw, char* out, size_t outSize) {
    if (!raw || !out || outSize < 18) return false;
    if (std::strlen(raw) != 17) return false;

    char buf[18];
    for (size_t i = 0; i < 17; ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if ((i % 3) == 2) {
            if (c != ':') return false;
            buf[i] = ':';
        } else {
            if (!std::isxdigit(c)) return false;
            buf[i] = static_cast<char>(std::toupper(c));
        }
    }
    buf[17] = '\0';
    std::memcpy(out, buf, 18);
    return true;
}

void sanitizePipeField(const char* src, char* dst, size_t dstSize) {
    if (!dst || dstSize == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }

    size_t outIdx = 0;
    for (size_t i = 0; src[i] != '\0' && outIdx + 1 < dstSize; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '|' || c == '\r' || c == '\n' || c < 0x20U || c == 0x7FU) {
            continue;
        }
        dst[outIdx++] = static_cast<char>(c);
    }
    // Trim incomplete trailing UTF-8 sequence if truncated mid-character
    if (outIdx > 0) {
        size_t pos = outIdx - 1;
        while (pos > 0 && (static_cast<unsigned char>(dst[pos]) & 0xC0U) == 0x80U) {
            --pos;
        }
        unsigned char lead = static_cast<unsigned char>(dst[pos]);
        if (lead >= 0x80U) {
            size_t expected = 1;
            if ((lead & 0xE0U) == 0xC0U) expected = 2;
            else if ((lead & 0xF0U) == 0xE0U) expected = 3;
            else if ((lead & 0xF8U) == 0xF0U) expected = 4;
            else expected = 99;
            if ((outIdx - pos) < expected) {
                outIdx = pos;
            }
        }
    }
    dst[outIdx] = '\0';
}

const char* obdLinkStateName(ObdLinkState state) {
    switch (state) {
        case ObdLinkState::UNPAIRED:    return "UNPAIRED";
        case ObdLinkState::SCANNING:    return "SCANNING";
        case ObdLinkState::CONNECTING:  return "CONNECTING";
        case ObdLinkState::BONDING:     return "BONDING";
        case ObdLinkState::DISCOVERING: return "DISCOVERING";
        case ObdLinkState::INIT_ELM:    return "INIT_ELM";
        case ObdLinkState::READY:       return "READY";
        case ObdLinkState::BACKOFF:     return "BACKOFF";
        case ObdLinkState::ERROR:       return "ERROR";
        default:                        return "UNPAIRED";
    }
}

bool loadObdBindingFromNvs(ObdAdapterBinding& out) {
    out = ObdAdapterBinding{};
    Preferences prefs;
    if (!prefs.begin(ELM_NVS_NAMESPACE, true)) {
        return false;
    }

    const bool paired = prefs.getBool(KEY_PAIRED, false);
    if (!paired) {
        prefs.end();
        return false;
    }

    char rawMac[18] = "";
    copyNvsString(prefs, KEY_MAC, rawMac, sizeof(rawMac));
    if (!normalizeMacAddress(rawMac, out.mac, sizeof(out.mac))) {
        prefs.end();
        out = ObdAdapterBinding{};
        return false;
    }

    out.paired = true;
    out.addrType = prefs.getUChar(KEY_ADDR_TYPE, 0) ? 1 : 0;

    char tmpName[25] = "";
    copyNvsString(prefs, KEY_NAME, tmpName, sizeof(tmpName));
    sanitizePipeField(tmpName, out.name, sizeof(out.name));

    char tmpPin[7] = "";
    copyNvsString(prefs, KEY_PIN, tmpPin, sizeof(tmpPin));
    if (isValidPinString(tmpPin)) {
        std::strncpy(out.pin, tmpPin, sizeof(out.pin) - 1);
        out.pin[sizeof(out.pin) - 1] = '\0';
    }

    out.bondRequired = prefs.getBool(KEY_BOND, false);
    copyNvsString(prefs, KEY_SVC, out.svcUuid, sizeof(out.svcUuid));
    copyNvsString(prefs, KEY_TX, out.txUuid, sizeof(out.txUuid));
    copyNvsString(prefs, KEY_RX, out.rxUuid, sizeof(out.rxUuid));
    out.txWriteWithResp = prefs.getBool(KEY_TX_RESP, false);
    out.rxUseIndicate = prefs.getBool(KEY_RX_IND, false);
    prefs.end();
    return true;
}

bool saveObdBindingToNvs(const ObdAdapterBinding& in) {
    Preferences prefs;
    if (!prefs.begin(ELM_NVS_NAMESPACE, false)) {
        return false;
    }

    prefs.putBool(KEY_PAIRED, in.paired);
    prefs.putString(KEY_MAC, in.mac);
    prefs.putUChar(KEY_ADDR_TYPE, in.addrType ? 1 : 0);
    prefs.putString(KEY_NAME, in.name);
    prefs.putString(KEY_PIN, in.pin);
    prefs.putBool(KEY_BOND, in.bondRequired);
    prefs.putString(KEY_SVC, in.svcUuid);
    prefs.putString(KEY_TX, in.txUuid);
    prefs.putString(KEY_RX, in.rxUuid);
    prefs.putBool(KEY_TX_RESP, in.txWriteWithResp);
    prefs.putBool(KEY_RX_IND, in.rxUseIndicate);
    prefs.end();
    return true;
}

bool clearObdBindingFromNvs() {
    Preferences prefs;
    if (!prefs.begin(ELM_NVS_NAMESPACE, false)) {
        return false;
    }
    bool ok = prefs.clear();
    prefs.end();
    return ok;
}

std::string formatObdStatusEvent(const ObdPairingStatus& status) {
    char mac[18];
    char name[25];
    char elmVer[25];
    char voltage[10];
    char proto[8];
    char err[33];

    sanitizePipeField(status.mac, mac, sizeof(mac));
    sanitizePipeField(status.name, name, sizeof(name));
    sanitizePipeField(status.elmVersion, elmVer, sizeof(elmVer));
    sanitizePipeField(status.voltage, voltage, sizeof(voltage));
    sanitizePipeField(status.protocol, proto, sizeof(proto));
    sanitizePipeField(status.lastError, err, sizeof(err));

    char buf[160];
    std::snprintf(buf,
                  sizeof(buf),
                  "S|%s|%s|%u|%s|%u|%s|%s|%s|%s",
                  obdLinkStateName(status.state),
                  mac,
                  static_cast<unsigned>(status.addrType ? 1 : 0),
                  name,
                  status.bonded ? 1U : 0U,
                  elmVer,
                  voltage,
                  proto,
                  err);
    return clampWireEvent(std::string(buf));
}

std::string formatObdScanDeviceEvent(const ObdScannedDevice& dev) {
    char mac[18];
    char svcHint[8];
    char name[25];

    sanitizePipeField(dev.mac, mac, sizeof(mac));
    sanitizePipeField(dev.svcHint[0] ? dev.svcHint : "NONE", svcHint, sizeof(svcHint));
    sanitizePipeField(dev.name, name, sizeof(name));

    char buf[160];
    std::snprintf(buf,
                  sizeof(buf),
                  "D|%s|%u|%d|%u|%s|%s",
                  mac,
                  static_cast<unsigned>(dev.addrType ? 1 : 0),
                  static_cast<int>(dev.rssi),
                  dev.likelyObd ? 1U : 0U,
                  svcHint,
                  name);
    return clampWireEvent(std::string(buf));
}

std::string formatObdPidDiagEvent(const ObdPidDiag& diag) {
    char reqHex[12];
    char valueStr[16];
    char lastRawHex[25];

    sanitizePipeField(diag.reqHex, reqHex, sizeof(reqHex));
    sanitizePipeField(diag.valueStr[0] ? diag.valueStr : "--", valueStr, sizeof(valueStr));
    sanitizePipeField(diag.lastRawHex, lastRawHex, sizeof(lastRawHex));

    char buf[160];
    std::snprintf(buf,
                  sizeof(buf),
                  "P|%u|%s|%u|%s|%u|%s",
                  static_cast<unsigned>(diag.metricId),
                  reqHex,
                  diag.ok ? 1U : 0U,
                  valueStr,
                  static_cast<unsigned>(diag.failCount),
                  lastRawHex);
    return clampWireEvent(std::string(buf));
}

bool parseObdPairCommand(const std::string& raw, ObdAdapterBinding& out) {
    std::string trimmed = raw;
    while (!trimmed.empty() && (trimmed.back() == '\r' || trimmed.back() == '\n' || trimmed.back() == '\0')) {
        trimmed.pop_back();
    }

    std::string fields[6];
    if (!splitExactFields(trimmed, '|', fields, 6)) {
        return false;
    }
    if (fields[0] != "PAIR") {
        return false;
    }

    ObdAdapterBinding parsed;
    if (!normalizeMacAddress(fields[1].c_str(), parsed.mac, sizeof(parsed.mac))) {
        return false;
    }

    if (fields[2] == "0") {
        parsed.addrType = 0;
    } else if (fields[2] == "1") {
        parsed.addrType = 1;
    } else {
        return false;
    }

    sanitizePipeField(fields[3].c_str(), parsed.name, sizeof(parsed.name));

    if (!isValidPinString(fields[4])) {
        return false;
    }
    std::strncpy(parsed.pin, fields[4].c_str(), sizeof(parsed.pin) - 1);
    parsed.pin[sizeof(parsed.pin) - 1] = '\0';

    if (fields[5] == "0") {
        parsed.bondRequired = false;
    } else if (fields[5] == "1") {
        parsed.bondRequired = true;
    } else {
        return false;
    }

    parsed.paired = true;
    out = parsed;
    return true;
}
