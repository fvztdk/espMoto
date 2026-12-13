#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <cstdint>
#include <string>
#include "nav_state.h"
#include "obd_config.h"
#include "obd_pairing.h"

class Elm327Client {
public:
    void begin(BikeTelemetry* telemetry, const ObdConfig* config);
    void applyConfig(const ObdConfig& config);
    void loop();

    bool isConnected() const;

    void requestScan(bool includeAllDevices);
    void requestStopScan();
    void requestPair(const ObdAdapterBinding& binding);
    void requestUnpair();
    void requestReconnect();
    void requestStatusPush();
    void setMonitorEnabled(bool enabled);

    void getStatusSnapshot(ObdPairingStatus& out) const;
    bool popPendingEvent(std::string& outEvent);

    // Internal callbacks invoked from NimBLE host context
    void handleScanDiscovered(const ObdScannedDevice& dev);
    void handleScanEnded(int reason);
    void handleTargetedScanResult(const char* macUpper, uint8_t addrType);
    void handleRxBytes(const uint8_t* data, size_t len);
    void handleClientDisconnect(int reason);
    void handleAuthComplete(bool encrypted, bool bonded);
    bool getActivePasskey(uint32_t& outPin) const;

private:
    enum class PendingCmd : uint8_t {
        NONE = 0,
        SCAN_OBD,
        SCAN_ALL,
        STOP_SCAN,
        PAIR,
        UNPAIR,
        RECONNECT
    };

    static constexpr size_t MAX_SCAN_DEVICES = 24;
    static constexpr size_t EVENT_QUEUE_CAP  = 40;
    static constexpr size_t EVENT_MAX_BYTES  = 144;

    BikeTelemetry* _telemetry = nullptr;
    TaskHandle_t _taskHandle = nullptr;
    mutable SemaphoreHandle_t _mutex = nullptr;

    ObdConfig _config;
    bool _protocolChanged = false;
    bool _configResetPidFails = false;

    ObdAdapterBinding _binding;
    ObdPairingStatus _status;
    BikeTelemetry _obdTelemetry;

    PendingCmd _pendingCmd = PendingCmd::NONE;
    ObdAdapterBinding _pendingBinding;
    volatile bool _stopScanRequested = false;

    // Scan state (protected by _mutex)
    bool _scanActive = false;
    bool _scanEnded = false;
    bool _scanIncludeAll = false;
    ObdScannedDevice _scanDevices[MAX_SCAN_DEVICES];
    uint8_t _scanDeviceCount = 0;

    // Targeted reconnect scan state (protected by _mutex)
    bool _targetedScanActive = false;
    bool _targetedFound = false;
    char _targetedMac[18] = "";
    uint8_t _targetedAddrType = 0;

    // Event ring buffer (protected by _mutex)
    char _eventQueue[EVENT_QUEUE_CAP][EVENT_MAX_BYTES] = {};
    size_t _evtHead = 0;
    size_t _evtTail = 0;
    size_t _evtCount = 0;

    // Live PID monitor diagnostics (protected by _mutex)
    bool _monitorEnabled = false;
    bool _monitorPushImmediate = false;
    uint32_t _lastMonitorPushMs = 0;
    ObdPidDiag _pidDiag[MAX_OBD_PARAMS];

    // ELM RX buffer & response state (protected by _mutex)
    std::string _rxBuffer;
    bool _responseReady = false;

    // Auth passkey snapshot (protected by _mutex)
    bool _hasActivePin = false;
    uint32_t _activePin = 0;
    volatile bool _authCompleted = false;
    volatile bool _authEncrypted = false;
    volatile bool _authBonded = false;

    // Polling state (owned by elm327_task)
    uint8_t _pollIdx = 0;
    uint16_t _pollCycle = 0;
    uint32_t _lastPidPollMs[MAX_OBD_PARAMS] = {};
    bool _lastPollWasRpm = false;
    uint8_t _otherFastCursor = 0;
    uint8_t _slowCursor = 0;
    char _activeHeader[8] = "";
    bool _pendingHeaderSwitch = false;
    uint8_t _pidFailCount[MAX_OBD_PARAMS] = {};

    // Protocol & fast-polling state (owned by elm327_task)
    char _detectedProtoDigit = '\0';
    bool _singleFrameHintSupported = true;
    bool _singleFrameHintVerified = false;

    // ECU wake & bus-loss recovery state (owned by elm327_task)
    bool _ecuAwake = false;
    uint32_t _lastAnyPidOkMs = 0;
    uint32_t _nextWakeProbeAtMs = 0;
    uint8_t _consecutiveBusFails = 0;
    uint8_t _consecutiveTimeouts = 0;
    uint8_t _consecutiveAllFails = 0;
    uint8_t _consecutiveWakeFails = 0;
    uint8_t _consecutiveWakeTimeouts = 0;
    uint8_t _consecutiveAuthFails = 0;

    // Reconnect / backoff state (owned by elm327_task)
    uint8_t _consecutiveConnectFails = 0;
    uint32_t _backoffMs = 3000;
    uint32_t _nextRetryAtMs = 0;

    static void taskEntry(void* arg);
    void taskLoop();

    void notifyTask();
    void pushEventLocked(const std::string& evt);
    void setStateLocked(ObdLinkState state, const char* err = nullptr);
    bool hasInterruptCmdLocked() const;
    bool hasInterruptCmd() const;

    void stopScanCleanly();
    void disconnectClientCleanly();

    void handlePendingCommand();
    void runScanSession(bool includeAll);
    bool runTargetedMacScan(const char* targetMac, uint8_t& outAddrType);
    bool runConnectAndDiscover();
    bool runElmInit();
    bool isCanBusActive(ObdProtocol cfgProto) const;
    bool applyDefaultHeaderForProtocol(ObdProtocol cfgProto, bool txWithResp);
    bool probeEcuWake(bool initialCheck);
    void runEcuWakeStep();
    void enterEcuWait(const char* diagReason = nullptr);
    void runPollStep();

    bool sendAtAndWait(const char* cmd, uint32_t timeoutMs, std::string& outResp, bool txWithResp);
    bool writeRawTx(const char* cmd, bool txWithResp);
    bool parseHexResponse(const char* reqHex, const std::string& resp, uint8_t* outData, size_t& outLen);
    int selectNextPollIndex(const ObdConfig& cfg, bool monitorEnabled, uint32_t nowMs);
};
