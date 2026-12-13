#pragma once

#include <lvgl.h>
#include "nav_state.h"
#include "obd_config.h"

enum class ScreenPage : uint8_t {
    NAVIGATION = 0,
    TELEMETRY  = 1,
    SETTINGS   = 2,
    PAIRING    = 3
};

class UiRenderer {
public:
    void begin();
    void setPage(ScreenPage page);
    void returnToMain();
    ScreenPage currentPage() const { return _page; }
    void setPairingPayload(const char* payload, const char* subtitle = nullptr);
    void render(const NavState& nav,
                const BikeTelemetry& bike,
                bool phoneConnected,
                const ObdConfig* obdConfig = nullptr);

private:
    ScreenPage _page = ScreenPage::TELEMETRY;
    ScreenPage _returnPage = ScreenPage::TELEMETRY;
    bool _initialized = false;

    // Root screen containers
    lv_obj_t* _navCont = nullptr;
    lv_obj_t* _telCont = nullptr;
    lv_obj_t* _settingsCont = nullptr;
    lv_obj_t* _pairingCont = nullptr;

    // Navigation page widgets
    lv_obj_t* _navBezelArc = nullptr;
    lv_obj_t* _navStatusPill = nullptr;
    lv_obj_t* _navStatusLabel = nullptr;
    lv_obj_t* _navIconBox = nullptr;
    lv_obj_t* _navRbtBaseRing = nullptr;
    lv_obj_t* _navRbtStub[3] = {nullptr, nullptr, nullptr};
    lv_obj_t* _navRbtExitLabel = nullptr;
    lv_obj_t* _navArrowRing = nullptr;
    lv_obj_t* _navArrowShaft = nullptr;
    lv_obj_t* _navArrowHead = nullptr;
    lv_obj_t* _navArrowAux = nullptr;
    lv_obj_t* _navDistLabel = nullptr;
    lv_obj_t* _navStreetLabel = nullptr;
    lv_obj_t* _navDivider = nullptr;
    lv_obj_t* _navEtaPill = nullptr;
    lv_obj_t* _navEtaLabel = nullptr;

    // Telemetry page widgets
    lv_obj_t* _telRpmArc = nullptr;
    lv_obj_t* _telInnerArc = nullptr;
    lv_obj_t* _telHeaderLabel = nullptr;
    lv_obj_t* _telUnitLabel = nullptr;
    lv_obj_t* _telGearBadge = nullptr;
    lv_obj_t* _telGearLabel = nullptr;
    lv_obj_t* _telRpmLabel = nullptr;
    lv_obj_t* _telTempLabel = nullptr;
    lv_obj_t* _telVoltLabel = nullptr;
    lv_obj_t* _telAuxLabel = nullptr;

    // Settings & Pairing widgets
    lv_obj_t* _pairingQr = nullptr;
    lv_obj_t* _pairingSubtitleLabel = nullptr;

    // Persistent polyline buffers for LVGL line widgets
    lv_point_precise_t _shaftPts[8] = {};
    lv_point_precise_t _headPts[4] = {};
    lv_point_precise_t _auxPts[4] = {};
    lv_point_precise_t _rbtStubPts[3][2] = {};
    lv_point_precise_t _dividerPts[2] = {};

    // Cached state to avoid redundant widget updates
    ManeuverType _lastManeuver = ManeuverType::NONE;
    uint8_t _lastRoundaboutExit = 0;
    bool _lastNavActive = false;
    bool _lastAutoNavActive = false;
    bool _forceIconRefresh = true;
    uint16_t _lastMaxRpm = 0;

    // Cached telemetry state & arc smoothing
    float _displayedRpm = 0.0f;
    bool _lastRpmValid = false;
    int32_t _lastRpmArcVal = -1;
    uint32_t _lastRpmArcHex = 0xFFFFFFFFU;
    uint32_t _lastRpmNumHex = 0xFFFFFFFFU;
    uint32_t _lastRpmUnitHex = 0xFFFFFFFFU;
    uint32_t _lastHdrHex = 0xFFFFFFFFU;
    uint32_t _lastCenterTextHex = 0xFFFFFFFFU;
    uint32_t _lastCenterBorderHex = 0xFFFFFFFFU;
    uint32_t _lastLeftHex = 0xFFFFFFFFU;
    uint32_t _lastRightHex = 0xFFFFFFFFU;
    uint32_t _lastAuxHex = 0xFFFFFFFFU;
    const lv_font_t* _lastCenterFont = nullptr;
    bool _lastCenterHidden = false;
    bool _lastAuxHidden = true;
    uint32_t _lastTelRenderMs = 0;

    void buildNavScreen(lv_obj_t* root);
    void buildTelemetryScreen(lv_obj_t* root);
    void buildSettingsScreen(lv_obj_t* root);
    void buildPairingScreen(lv_obj_t* root);
    void updatePageVisibility();
    void updateNavScreen(const NavState& nav, bool phoneConnected);
    void updateTelemetryScreen(const BikeTelemetry& bike, const ObdDisplayConfig& display);
    void updateManeuverIcon(ManeuverType type, uint8_t roundaboutExit, bool active);
};
