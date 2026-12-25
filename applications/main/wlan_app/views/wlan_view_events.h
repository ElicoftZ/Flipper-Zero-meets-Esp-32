#pragma once

#include <stdint.h>

/** Zentrale Definition aller Custom-Events der WLAN-App.
 *  Wird sowohl von wlan_app.h als auch von den Custom-Views inkludiert,
 *  damit Views keine Magic-Numbers mehr spiegeln müssen. */
typedef enum {
    WlanAppCustomEventScanComplete = 100,
    WlanAppCustomEventConnectSuccess = 101,
    WlanAppCustomEventConnectFailed = 102,
    WlanAppCustomEventNetworkScanComplete = 103,
    WlanAppCustomEventNetworkScanRetry = 110,
    WlanAppCustomEventNetworkScanCancel = 111,

    WlanAppCustomEventLanItemOk = 130,
    WlanAppCustomEventLanItemLongOk = 131,
    WlanAppCustomEventLanMenuOk = 132,
    WlanAppCustomEventLanPopupDone = 133,

    WlanAppCustomEventApSelected = 140,
    WlanAppCustomEventConnectLongOk = 141,
    WlanAppCustomEventConnectMenuOk = 142,

    WlanAppCustomEventSsidConnect = 105,
    WlanAppCustomEventSsidSelect = 106,
    WlanAppCustomEventPasswordEntered = 107,

    WlanAppCustomEventPortscanOk = 150,

    WlanAppCustomEventHandshakeDeauthStart = 160,
    WlanAppCustomEventHandshakeDeauthStop = 161,
    WlanAppCustomEventDeautherStart = 162,
    WlanAppCustomEventDeautherStop = 163,
    WlanAppCustomEventDeautherTargets = 164,
    WlanAppCustomEventDeautherAuto = 165,
    WlanAppCustomEventDeautherChannelUp = 166,
    WlanAppCustomEventDeautherChannelDown = 167,
    WlanAppCustomEventHandshakeChannelUp = 168,
    WlanAppCustomEventHandshakeChannelDown = 169,
    WlanAppCustomEventHandshakeChannelConfirm = 182,
    WlanAppCustomEventHandshakeChannelCancel = 183,
    WlanAppCustomEventHandshakeSettingsOpen = 184,
    WlanAppCustomEventHandshakeSavePathEntered = 185,
    WlanAppCustomEventHandshakeAutoToggle = 188,

    WlanAppCustomEventEvilPortalSsidEntered = 170,
    WlanAppCustomEventEvilPortalCapturedBack = 171,
    WlanAppCustomEventEvilPortalCredCaptured = 172,
    WlanAppCustomEventEvilPortalCredsValid = 173,
    WlanAppCustomEventEvilPortalTogglePause = 174,
    WlanAppCustomEventEvilPortalBridgeSsidEntered = 175,
    WlanAppCustomEventEvilPortalBridgePwdEntered = 176,

    WlanAppCustomEventMitmMenuInjectCode = 191,
    WlanAppCustomEventMitmMenuStart = 193,
    WlanAppCustomEventMitmInjectCodeEntered = 194,
    WlanAppCustomEventMitmMenuPayloadChanged = 195,

    WlanAppCustomEventUpdateSdStart = 200,
    WlanAppCustomEventUpdateSdCancel = 201,
    WlanAppCustomEventUpdateSdFinished = 202,

    WlanAppCustomEventWardriveStop = 210,

    WlanAppCustomEventSmartDeauthToggle = 220,

    WlanAppCustomEventSmbInputDone = 230,
    WlanAppCustomEventSmbRetry = 231,
    WlanAppCustomEventSmbDownloadConfirm = 232,
    WlanAppCustomEventSmbDownloadCancel = 233,

    WlanAppCustomEventAndroidTvPinDone = 260,
    WlanAppCustomEventAndroidTvRetry = 261,

    WlanAppCustomEventAirSnitchRetry = 270,

    WlanAppCustomEventWebFsSelectWifi = 300,
    WlanAppCustomEventWebFsDedicatedAp = 301,
    WlanAppCustomEventWebFsApSsid = 302,
    WlanAppCustomEventWebFsApPassword = 303,
    WlanAppCustomEventWebFsApAddress = 304,
    WlanAppCustomEventWebFsApStart = 305,
    WlanAppCustomEventWebFsInputDone = 306,

    // AirPrint uses free IDs above the local WebFS/AndroidTV/AirSnitch range.
    WlanAppCustomEventAirPrintStop = 310,
    WlanAppCustomEventAirPrintConfig = 311,
    WlanAppCustomEventAirPrintNameDone = 312,
    WlanAppCustomEventAirPrintHijackScanDone = 313,
} WlanAppCustomEvent;
