/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// NetworkSystem 
// Handles WiFi / Ethernet and IP
//
// Rob Dobson 2018-2020
//
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include <time.h>
#include <string.h>
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "lwip/stats.h"
#include "esp_wifi.h"
#include "esp_idf_version.h"
#include "nvs_flash.h"
#include "esp_attr.h"
#include "soc/soc_caps.h"
// Not present when the esp_wifi API is provided by esp_wifi_remote (e.g. ESP32-P4)
#if __has_include("esp_private/wifi.h")
#include "esp_private/wifi.h"
#endif
#include "sdkconfig.h"
#include "Logger.h"
#include "NetworkSystem.h"
#include "RaftJsonNVS.h"
#include "RaftJson.h"
#include "RaftUtils.h"
#include "PlatformUtils.h"
#include "RaftArduino.h"
#include "RaftSystemTime.h"
#include "RaftMainTask.h"
#include "esp_idf_version.h"

#include "mdns.h"

// NetBIOS name service (for IP scanner hostname discovery)
#include "lwip/apps/netbiosns.h"

// Only for recent versions of ESP-IDF
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#ifdef ETHERNET_IS_ENABLED
#include "esp_eth_netif_glue.h"
#endif
#endif

// SPI Ethernet support (W5500). Gated on HW_ETH_USE_W5500 (set by the SysType)
// so non-W5500 builds pull in none of this. In IDF 6.0 the W5500 driver was
// moved out of esp_eth to the external espressif/w5500 component, which provides
// the esp_eth_{mac,phy}_w5500.h headers; pre-6.0 declared them in esp_eth.
#if defined(ETHERNET_IS_ENABLED) && defined(HW_ETH_USE_W5500) && defined(CONFIG_ETH_USE_SPI_ETHERNET)
#include "driver/spi_master.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"
#else
#include "esp_eth_phy.h"
#include "esp_eth_mac.h"
#endif
#endif

// Global object
NetworkSystem networkSystem;

// WiFi STA fast reconnect - the AP last connected to (see NetworkSettings::wifiSTAFastReconnect). In RTC memory
// (where there is some) so that it survives deep sleep; cleared on power on as the magic is then wrong
namespace
{
    struct WiFiFastReconnectHint
    {
        uint32_t magic;
        uint8_t bssid[6];
        uint8_t channel;
        uint8_t ssidLen;
        uint8_t ssid[32];
        uint32_t uses;
    };
    constexpr uint32_t WIFI_FAST_RECONNECT_HINT_MAGIC = 0x4e434653;
#if SOC_RTC_MEM_SUPPORTED
    RTC_DATA_ATTR WiFiFastReconnectHint s_wifiFastReconnectHint;
#else
    WiFiFastReconnectHint s_wifiFastReconnectHint;
#endif
}

// Static flag posted by SNTP sync_cb (tcpip thread) and consumed by
// NetworkSystem::loop() to safely fire RaftSystemTime::notifyChanged("sntp").
volatile bool NetworkSystem::_sntpSyncPendingNotify = false;

// Warnings
#define WARN_ON_WIFI_DISCONNECT_IF_ETH_NOT_CONNECTED
#define WARN_NETWORK_EVENTS

// Debug
// #define DEBUG_RSSI_GET_TIME
// #define DEBUG_HOSTNAME_SETTING
// #define DEBUG_NETWORK_EVENTS
// #define DEBUG_NETWORK_EVENTS_DETAIL

#ifdef DEBUG_NETWORK_EVENTS
#define LOG_NETWORK_EVENT_INFO( tag, format, ... ) LOG_I( tag, format, ##__VA_ARGS__ )
#else
#define LOG_NETWORK_EVENT_INFO( tag, format, ... )
#endif
#ifdef WARN_NETWORK_EVENTS
#define LOG_NETWORK_EVENT_WARN( tag, format, ... ) LOG_W( tag, format, ##__VA_ARGS__ )
#else
#define LOG_NETWORK_EVENT_WARN( tag, format, ... )
#endif

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Constructor
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

NetworkSystem::NetworkSystem()
{
    RaftMutex_init(_connInfoMutex);
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Connection info strings - these are written in event handlers (sys_evt task) and read on the main task
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

String NetworkSystem::getConnInfoStr(const String& connInfoStr) const
{
    if (!RaftMutex_lock(_connInfoMutex, RAFT_MUTEX_WAIT_FOREVER))
        return "";
    String retStr = connInfoStr;
    RaftMutex_unlock(_connInfoMutex);
    return retStr;
}

void NetworkSystem::setConnInfoStr(String& connInfoStr, const String& newValue)
{
    if (!RaftMutex_lock(_connInfoMutex, RAFT_MUTEX_WAIT_FOREVER))
        return;
    connInfoStr = newValue;
    RaftMutex_unlock(_connInfoMutex);
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Setup
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool NetworkSystem::setup(const NetworkSettings& networkSettings)
{
    // Check if already setup
    if (_isSetup)
    {
        LOG_W(MODULE_PREFIX, "setup called when already setup");
        return false;
    }

    // Save settings
    _networkSettings = networkSettings;

    // Create an RTOS event group to record network events
    _networkRTOSEventGroup = xEventGroupCreate();
    if (!_networkRTOSEventGroup)
    {
        LOG_E(MODULE_PREFIX, "setup failed to create RTOS event group");
        return false;
    }

    // Create the default event loop
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK)
    {
        LOG_E(MODULE_PREFIX, "setup failed to create default event loop");
        return false;
    }

    // Not initially connected
    xEventGroupClearBits(_networkRTOSEventGroup, WIFI_STA_CONNECTED_BIT);
    xEventGroupClearBits(_networkRTOSEventGroup, WIFI_STA_IP_CONNECTED_BIT);
    xEventGroupClearBits(_networkRTOSEventGroup, WIFI_STA_FAIL_BIT);
    xEventGroupClearBits(_networkRTOSEventGroup, ETH_CONNECTED_BIT);
    xEventGroupClearBits(_networkRTOSEventGroup, ETH_IP_CONNECTED_BIT);

    // Is setup
    _isSetup = true;

    // Record why we last reset - helps tell crashes/watchdog/brownout from power cycles
    LOG_W(MODULE_PREFIX, "setup reset reason %d (1=power-on 3=sw 4=panic 5=int-wdt 6=task-wdt 7=wdt 9=brownout)",
                (int)esp_reset_reason());

    // Check if no network enabled
    if (!(_networkSettings.enableEthernet || 
          _networkSettings.enableWifiSTAMode || 
          _networkSettings.enableWifiAPMode))
    {
        LOG_I(MODULE_PREFIX, "setup - no network enabled");
        return false;
    }

    // Init netif
    err = esp_netif_init();
    if (err != ESP_OK)
    {
        LOG_E(MODULE_PREFIX, "setup failed to init netif err %s", esp_err_to_name(err));
        return false;
    }

    // Start WiFi if required (unless it is started on demand)
    if (_networkSettings.enableWifiSTAMode || _networkSettings.enableWifiAPMode)
    {
        if (_networkSettings.wifiStartOnDemand)
        {
            LOG_I(MODULE_PREFIX, "setup WiFi will start on demand");
        }
        else
        {
            wifiStart();
        }
    }

#ifdef ETHERNET_IS_ENABLED
    // Start ethernet if required
    if (_networkSettings.enableEthernet)
    {
        // Start Ethernet
        startEthernet();
    }
#endif

    // Timezone
    if (!_networkSettings.timezone.isEmpty())
    {
        setenv("TZ", _networkSettings.timezone.c_str(), 1);
        tzset();
    }

    // Debug
    LOG_I(MODULE_PREFIX, "setup OK");
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Service
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::loop()
{
#ifdef ETHERNET_IS_ENABLED
    // Ethernet health diagnostics (serial/log only - no recovery action)
    ethDiagLoop();
#endif

    // Dispatch any pending SNTP sync notification posted from the tcpip thread
    if (_sntpSyncPendingNotify)
    {
        _sntpSyncPendingNotify = false;
        RaftSystemTime::notifyChanged("sntp");
    }

    if (_pendingWiFiDisconnectWarn.exchange(false))
    {
        LOG_W(MODULE_PREFIX, "WiFi disconnected, retry to connect to the AP retries %d reason %d",
                _pendingWiFiDisconnectWarnRetries.load(), _lastWiFiDisconnectReason.load());
    }

    // Get WiFi RSSI value if connected
    // Don't set WIFI_RSSI_CHECK_MS too low as getting AP info takes ~2ms
    if (Raft::isTimeout(millis(), _wifiRSSILastMs, WIFI_RSSI_CHECK_MS))
    {
        _wifiRSSILastMs = millis();
        int8_t wifiRSSI = 0;
        if (isWifiStaConnectedWithIP())
        {
#ifdef DEBUG_RSSI_GET_TIME
            uint64_t startUs = micros();
#endif
            wifi_ap_record_t ap;
            esp_err_t rslt = esp_wifi_sta_get_ap_info(&ap);
            wifiRSSI = ap.rssi;
#ifdef DEBUG_RSSI_GET_TIME
            uint64_t endUs = micros();
            LOG_I(MODULE_PREFIX, "loop get RSSI %d us", (int)(endUs - startUs));
#endif
            if (rslt != ESP_OK)
            {
                wifiRSSI = 0;
                // Debug
#ifdef DEBUG_RSSI_GET_TIME
                LOG_W(MODULE_PREFIX, "loop get RSSI failed %s", esp_err_to_name(rslt));
#endif
            }
        }
        _wifiRSSI = wifiRSSI;
    }

    // Collect completed WiFi scan results promptly
    _wifiScanner.loop();

    // WiFi diagnostics
    _wifiDiagnostics.loop(_pWifiStaNetIf, isWifiStaConnectedWithIP(), _wifiScanner);

    // Resume auto-reconnect once a scan that paused it has finished (or taken too long)
    if (_reconnectPausedForScan)
    {
        if (_wifiScanner.isScanInProgress() && Raft::isTimeout(millis(), _reconnectPausedForScanMs, SCAN_RECONNECT_PAUSE_MAX_MS))
        {
            LOG_W(MODULE_PREFIX, "loop WiFi scan timed out - resuming reconnect");
            _wifiScanner.scanAbandon();
        }
        if (!_wifiScanner.isScanInProgress())
            resumeReconnectAfterScan();
    }

    // Handle deferred mDNS setup
    if (_mdnsSetupPending && Raft::isTimeout(millis(), _mdnsSetupPendingMs.load(), MDNS_SETUP_DELAY_MS))
    {
        _mdnsSetupPending = false;
        setupMDNS();
    }

    // Handle time sync - over whichever interface has an IP (WiFi STA or Ethernet)
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
    if (isWifiStaConnectedWithIP() || isEthConnectedWithIP())
    {
        // Check time of last time sync
        if (!_timeSyncInitialDone || Raft::isTimeout(millis(), _timeSyncLastMs, TIME_SYNC_INTERVAL_MS))
        {
            _timeSyncLastMs = millis();
            bool sntpInitialised = _timeSyncInitialDone;
            _timeSyncInitialDone = true;
            if (_networkSettings.ntpServer.isEmpty())
            {
                // No NTP server configured
            }
            else if (sntpInitialised)
            {
                // SNTP is already running (lwIP re-syncs every CONFIG_LWIP_SNTP_UPDATE_DELAY) - initialising
                // it again would fail with ESP_ERR_INVALID_STATE, so just ask for a sync now
                esp_netif_sntp_start();
            }
            else
            {
                // Config
                esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(_networkSettings.ntpServer.c_str());

                // Sync callback
                // IMPORTANT: This callback runs in the lwIP tcpip thread context.
                // Do NOT use LOG_I here - it may dispatch to other loggers which may call
                // sendto(), and sendto() posts to the tcpip thread mailbox and waits for
                // processing - causing a deadlock since we ARE the tcpip thread.
                // Use ESP_LOGI (console only) instead.
                config.sync_cb = [](timeval *pTV) {
                    // Debug
                    time_t now = pTV->tv_sec;
                    struct tm timeinfo;
                    localtime_r(&now, &timeinfo);
                    char strftime_buf[64];
                    strftime(strftime_buf, sizeof(strftime_buf), "%Y-%m-%d %H:%M:%S", &timeinfo);
                    ESP_LOGI(MODULE_PREFIX, "time sync %s.%03d", strftime_buf, (int)(pTV->tv_usec / 1000));
                    // Defer the system-time-changed notification to the main
                    // task (NetworkSystem::loop) since we're on the lwIP
                    // tcpip thread here.
                    NetworkSystem::_sntpSyncPendingNotify = true;
                };

                // Sync time
                esp_netif_sntp_init(&config);
            }
        }
    }
#endif
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Status
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool NetworkSystem::isWifiStaConnectedWithIP() const
{
    // Check valid
    if (!_isSetup)
        return false;
    // Use the clear bits function with nothing to clear as a way to get the current value
    uint connBits = xEventGroupClearBits(_networkRTOSEventGroup, 0);
    return (connBits & WIFI_STA_CONNECTED_BIT) && (connBits & WIFI_STA_IP_CONNECTED_BIT);
}

bool NetworkSystem::isIPConnected() const
{
    // Check valid
    if (!_isSetup)
        return false;
    // Use the clear bits function with nothing to clear as a way to get the current value
    uint connBits = xEventGroupClearBits(_networkRTOSEventGroup, 0);
    return (connBits & WIFI_STA_IP_CONNECTED_BIT) | (connBits & ETH_IP_CONNECTED_BIT);
}

bool NetworkSystem::isEthConnectedWithIP() const
{
    // Check valid
    if (!_isSetup)
        return false;
    // Use the clear bits function with nothing to clear as a way to get the current value
    uint connBits = xEventGroupClearBits(_networkRTOSEventGroup, 0);
    return (connBits & ETH_CONNECTED_BIT) && (connBits & ETH_IP_CONNECTED_BIT);
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/// @brief Get JSON settings
/// @param includeBraces true to include braces
/// @return String JSON settings
String NetworkSystem::getSettingsJSON(bool includeBraces) const
{
    // Get the setting JSON
    String jsonStr = R"("wifiSTA":")" + String(_networkSettings.enableWifiSTAMode) + 
                        R"(","wifiAP":")" + String(_networkSettings.enableWifiAPMode) + 
                        R"(","eth":")" + String(_networkSettings.enableEthernet) +
                        R"(","hostname":")" + _hostname +
                        R"(")";

    // Add braces if required
    if (includeBraces)
        return "{" + jsonStr + "}";
    return jsonStr;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/// @brief Get conn state JSON
/// @param includeBraces true to include braces
/// @param staInfo true to include STA info
/// @param apInfo true to include AP info
/// @param ethInfo true to include Ethernet info
/// @param useBeforePauseValue true to use the value before pause
/// @return String JSON connection state
String NetworkSystem::getConnStateJSON(bool includeBraces, bool staInfo, bool apInfo, bool ethInfo, bool useBeforePauseValue) const
{
    // Get copies of connection info (this is written in event handlers on another task)
    String wifiStaSSID = getConnInfoStr(_wifiStaSSID);
    String wifiIPV4Addr = getConnInfoStr(_wifiIPV4Addr);
    int wifiRSSI = _wifiRSSI;

    // Get the status JSON
    String jsonStr = R"("hostname":")" + _hostname + R"(")";
    if (staInfo && _networkSettings.enableWifiSTAMode)
    {
        if (!jsonStr.isEmpty())
            jsonStr += R"(,)";
        bool wifiStaConnWithIP = isWifiStaConnectedWithIP();
        // The value before pause is only relevant while paused (if WiFi has never been paused it is false)
        if (useBeforePauseValue && isPaused())
            wifiStaConnWithIP = _wifiStaConnWithIPBeforePause;
        String ssidToUse = wifiStaConnWithIP ? wifiStaSSID : _wifiStaSSIDConnectingTo;
        jsonStr += R"("wifiSTA":{"conn":)" + String(wifiStaConnWithIP) + 
                            R"(,"SSID":")" + ssidToUse + R"(")";
        if (wifiStaConnWithIP)
        {
            jsonStr += R"(,"MAC":")" + getSystemMACAddressStr(ESP_MAC_WIFI_STA, ":") + 
                        R"(","RSSI":)" + String(wifiRSSI) +
                        R"(,"IP":")" + wifiIPV4Addr + R"(")";
        }
        else
        {
            jsonStr += R"(,"MAC":")" + getSystemMACAddressStr(ESP_MAC_WIFI_STA, ":") + R"(")";
        }
        if (isPaused() && !wifiStaConnWithIP)
        {
            // (RSSI and IP have already been added above if connected)
            jsonStr += R"(,"RSSI":)" + String(wifiRSSI) +
            R"(,"IP":")" + wifiIPV4Addr + R"(")";
        }
        if (isPaused())
        {
            jsonStr += R"(,"paused":1)";
        }
        jsonStr += R"(})";
    }
    if (apInfo && _networkSettings.enableWifiAPMode)
    {
        if (!jsonStr.isEmpty())
            jsonStr += R"(,)";
        jsonStr += R"("wifiAP":{"SSID":")" + _wifiAPSSID + R"(")";
        uint8_t wifiAPClientCount = _wifiAPClientCount;
        if (wifiAPClientCount > 0)
            jsonStr += R"(,"clients":)" + String(wifiAPClientCount);
        jsonStr += R"(})";
    }
#ifdef ETHERNET_IS_ENABLED
    if (ethInfo && _networkSettings.enableEthernet)
    {
        if (!jsonStr.isEmpty())
            jsonStr += R"(,)";
        jsonStr += R"("eth":{"conn":)" + String(isEthConnectedWithIP()) +
                        R"(,"IP":")" + getConnInfoStr(_ethIPV4Addr) +
                        R"(","MAC":")" + getConnInfoStr(_ethMACAddress) + R"(")";
        jsonStr += R"(})";
    }
#endif
    // Add braces if required
    if (includeBraces)
        return "{" + jsonStr + "}";
    return jsonStr;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// WiFi Event handler
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::networkEventHandler(void *arg, esp_event_base_t event_base,
                                      int32_t event_id, void *pEventData)
{
#ifdef DEBUG_NETWORK_EVENTS_DETAIL
    LOG_I(MODULE_PREFIX, "====== Network EVENT base %d id %d ======", (int)event_base, event_id);
    delay(2);
#endif
    if (event_base == WIFI_EVENT)
    {
        networkSystem.wifiEventHandler(arg, event_id, pEventData);
    }
    else if (event_base == IP_EVENT)
    {
        networkSystem.ipEventHandler(arg, event_id, pEventData);
    }
#ifdef ETHERNET_IS_ENABLED
    else if (event_base == ETH_EVENT)
    {
        networkSystem.ethEventHandler(arg, event_id, pEventData);
    }
#endif
#ifdef DEBUG_NETWORK_EVENTS_DETAIL
    LOG_I(MODULE_PREFIX, "====== Network EVENT DONE base %d id %d ======", (int)event_base, event_id);
    delay(2);
#endif
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Start WiFi
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool NetworkSystem::startWifi()
{
    // Statistics for this start
    _fastReconnectUsedThisStart = false;

    // Create the default WiFi elements
    bool enWifiSTAMode = _networkSettings.enableWifiSTAMode;
#if CONFIG_ESP_WIFI_SOFTAP_SUPPORT
    bool enWifiAPMode = _networkSettings.enableWifiAPMode;
#else
    bool enWifiAPMode = false;
#endif
    if (enWifiSTAMode && !_pWifiStaNetIf)
        _pWifiStaNetIf = esp_netif_create_default_wifi_sta();
#if CONFIG_ESP_WIFI_SOFTAP_SUPPORT
    if (enWifiAPMode && !_pWifiApNetIf)
        _pWifiApNetIf = esp_netif_create_default_wifi_ap();
#endif

    // Set hostname
    if (_pWifiStaNetIf && !_hostname.isEmpty())
        esp_netif_set_hostname(_pWifiStaNetIf, _hostname.c_str());

    // Static IP (no DHCP) if configured - and DHCP again if a static IP was used at an earlier start but is now
    // cleared (setWifiStaticIP) or can't be applied
    if (_pWifiStaNetIf)
    {
        bool staticApplied = !_networkSettings.wifiStaticIP.isEmpty() && applyStaStaticIP();
        if (!staticApplied && _wifiStaticIPInUse)
        {
            esp_netif_dhcpc_start(_pWifiStaNetIf);
            _wifiStaticIPInUse = false;
            LOG_I(MODULE_PREFIX, "startWifi static IP no longer used - DHCP");
        }
    }

    // esp_wifi_init fails with ESP_ERR_NVS_NOT_INITIALIZED unless NVS is up.
    // It always is when a RaftJsonNVS (e.g. RaftCoreApp's system config) has
    // been constructed first; this covers an application that has not.
    RaftJsonNVS::ensureNVSInitialised();

    // Setup a config to initialise the WiFi resources
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK)
    {
        LOG_E(MODULE_PREFIX, "startWifi failed to init err %s (%d)", esp_err_to_name(err), err);
        return false;
    }

    // Attach event handlers
    if (!_wifiEventHandlerInstance)
    {
        esp_err_t regErr = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                &networkEventHandler, nullptr, &_wifiEventHandlerInstance);
        if (regErr != ESP_OK)
            LOG_E(MODULE_PREFIX, "startWifi failed to register WiFi event handler err %s (%d)", esp_err_to_name(regErr), regErr);
    }
    if (!_ipGotEventHandlerInstance)
    {
        esp_err_t regErr = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                &networkEventHandler, nullptr, &_ipGotEventHandlerInstance);
        if (regErr != ESP_OK)
            LOG_E(MODULE_PREFIX, "startWifi failed to register IP got event handler err %s (%d)", esp_err_to_name(regErr), regErr);
    }
    if (!_ipLostEventHandlerInstance)
    {
        esp_err_t regErr = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                &networkEventHandler, nullptr, &_ipLostEventHandlerInstance);
        if (regErr != ESP_OK)
            LOG_E(MODULE_PREFIX, "startWifi failed to register IP lost event handler err %s (%d)", esp_err_to_name(regErr), regErr);
    }

    // Set storage
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);

    // Set mode
    wifi_mode_t mode = WIFI_MODE_APSTA;
#if CONFIG_ESP_WIFI_SOFTAP_SUPPORT
    if (!enWifiSTAMode) mode = WIFI_MODE_AP;
    if (!enWifiAPMode) mode = WIFI_MODE_STA;
#else
    mode = WIFI_MODE_STA;
#endif
    err = esp_wifi_set_mode(mode);
    if (err != ESP_OK)
    {
        LOG_E(MODULE_PREFIX, "start failed to set mode err %s (%d)", esp_err_to_name(err), err);
        return false;
    }

    // Wifi config
    if (enWifiSTAMode)
    {
        // Get the config from NVS if present
        // TODO - this is a hacky fix to avoid a warning - need to fix properly
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
        wifi_config_t currentWifiConfig = {0};
#pragma GCC diagnostic pop
        esp_err_t err = esp_wifi_get_config(ESP_IDF_WIFI_STA_MODE_FLAG, &currentWifiConfig);
        const wifi_scan_method_t scanMethod = getWifiSTAScanMethod();
        const wifi_sort_method_t sortMethod = getWifiSTASortMethod();
        if ((err != ESP_OK) ||
            (currentWifiConfig.sta.threshold.authmode != _networkSettings.wifiSTAScanThreshold) ||
            (currentWifiConfig.sta.scan_method != scanMethod) ||
            (currentWifiConfig.sta.sort_method != sortMethod))
        {
            // Amend config as required (the stored config may predate these settings)
            LOG_I(MODULE_PREFIX, "startWifi threshold %d set to %d scanMethod %d set to %d sortMethod %d set to %d",
                        currentWifiConfig.sta.threshold.authmode,
                        _networkSettings.wifiSTAScanThreshold,
                        currentWifiConfig.sta.scan_method, scanMethod,
                        currentWifiConfig.sta.sort_method, sortMethod);

            // Set new settings
            currentWifiConfig.sta.threshold.authmode = _networkSettings.wifiSTAScanThreshold;
            currentWifiConfig.sta.scan_method = scanMethod;
            currentWifiConfig.sta.sort_method = sortMethod;
            esp_wifi_set_config(ESP_IDF_WIFI_STA_MODE_FLAG, &currentWifiConfig);

            // Set SSID we're trying to connect to
            String ssid = String((char*)currentWifiConfig.sta.ssid, sizeof(currentWifiConfig.sta.ssid));
            Raft::trimString(ssid);
            _wifiStaSSIDConnectingTo = ssid;

            // Debug
            LOG_I(MODULE_PREFIX, "setup connecting to ssid %s", ssid.c_str());
        }

        // Full scan if requested for this start, otherwise fast reconnect (go straight to the AP last
        // connected to) if enabled
        if (err == ESP_OK)
        {
            if (_fullScanThisStart)
                applyStaFullScan(currentWifiConfig);
            else if (_networkSettings.wifiSTAFastReconnect)
                applyStaFastReconnectHint(currentWifiConfig);
        }
    }

    // Start WiFi
    _wifiConnectMs = 0;
    _wifiStartMs = millis();
    err = esp_wifi_start();
    if (err != ESP_OK)
    {
        LOG_E(MODULE_PREFIX, "startWifi failed to start WiFi err %s (%d)", esp_err_to_name(err), err);
        return false;
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Stop WiFi - called when pausing
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::stopWifi()
{
    // Stop WiFi
    esp_wifi_stop();

    // Remove event handlers
    if (_ipGotEventHandlerInstance)
    {
        esp_err_t unregErr = esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, _ipGotEventHandlerInstance);
        if (unregErr == ESP_OK)
            _ipGotEventHandlerInstance = nullptr;
        else
            LOG_W(MODULE_PREFIX, "stopWifi failed to unregister IP got event handler err %s (%d)", esp_err_to_name(unregErr), unregErr);
    }
    if (_ipLostEventHandlerInstance)
    {
        esp_err_t unregErr = esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_LOST_IP, _ipLostEventHandlerInstance);
        if (unregErr == ESP_OK)
            _ipLostEventHandlerInstance = nullptr;
        else
            LOG_W(MODULE_PREFIX, "stopWifi failed to unregister IP lost event handler err %s (%d)", esp_err_to_name(unregErr), unregErr);
    }
    if (_wifiEventHandlerInstance)
    {
        esp_err_t unregErr = esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, _wifiEventHandlerInstance);
        if (unregErr == ESP_OK)
            _wifiEventHandlerInstance = nullptr;
        else
            LOG_W(MODULE_PREFIX, "stopWifi failed to unregister WiFi event handler err %s (%d)", esp_err_to_name(unregErr), unregErr);
    }

    // Deinit WiFi
    esp_wifi_deinit();

    // Debug
    LOG_I(MODULE_PREFIX, "stopWifi complete");
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Start WiFi (at setup or on demand)
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool NetworkSystem::wifiStart(bool fullScan)
{
    // WiFi control operations are not thread safe and must be called from the main task
    RAFT_CHECK_MAIN_TASK(MODULE_PREFIX, "wifiStart");

    // Check enabled
    if (!_isSetup || !(_networkSettings.enableWifiSTAMode || _networkSettings.enableWifiAPMode))
        return false;
    if (_wifiRequested)
        return true;
    _wifiRequested = true;
    _fullScanThisStart = fullScan;

    // When paused WiFi is started on resume
    if (_isPaused)
        return true;

    // Start
    _numWifiConnectRetries = 0;
    if (!startWifi())
        return false;
    applyWifiStartOptions();
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Stop WiFi (started on demand or at setup)
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::wifiStop()
{
    // WiFi control operations are not thread safe and must be called from the main task
    RAFT_CHECK_MAIN_TASK(MODULE_PREFIX, "wifiStop");

    // Clear requested BEFORE stopping WiFi since stopping raises a STA_DISCONNECTED event (handled on the
    // sys_evt task) which must not attempt to reconnect
    if (!_wifiRequested)
        return;
    _wifiRequested = false;
    _wifiScanner.scanAbandon();
    if (!_isPaused)
        stopWifi();
    setConnInfoStr(_wifiIPV4Addr, "");
    setConnInfoStr(_wifiStaSSID, "");
    xEventGroupClearBits(_networkRTOSEventGroup, WIFI_STA_CONNECTED_BIT);
    xEventGroupClearBits(_networkRTOSEventGroup, WIFI_STA_IP_CONNECTED_BIT);
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Apply options once WiFi is started (TX power and link options from config)
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::applyWifiStartOptions()
{
    // Maximum TX power (applied before the first connection)
    if (_networkSettings.wifiTxPowerDbm > 0)
    {
        String errStr;
        String txPwrJSON = "{\"txPwr\":" + String(_networkSettings.wifiTxPowerDbm) + "}";
        if (!_wifiDiagnostics.setOptions(RaftJson(txPwrJSON), errStr))
            LOG_W(MODULE_PREFIX, "wifiStart wifiTxPowerDbm %d invalid %s", _networkSettings.wifiTxPowerDbm, errStr.c_str());
    }

    // WiFi diagnostics and link options from config (these override the settings above)
    if (_networkSettings.wifiDiagJSON.length() > 0)
    {
        String errStr;
        if (!_wifiDiagnostics.setOptions(RaftJson(_networkSettings.wifiDiagJSON), errStr))
            LOG_W(MODULE_PREFIX, "wifiStart wifiDiag options invalid %s", errStr.c_str());
    }
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// WiFi STA fast reconnect (see NetworkSettings::wifiSTAFastReconnect)
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::applyStaFastReconnectHint(const wifi_config_t& staConfig)
{
    // Check there is a remembered AP for the configured SSID
    WiFiFastReconnectHint& hint = s_wifiFastReconnectHint;
    size_t ssidLen = strnlen((const char*)staConfig.sta.ssid, sizeof(staConfig.sta.ssid));
    if ((hint.magic != WIFI_FAST_RECONNECT_HINT_MAGIC) || (hint.channel == 0) || (ssidLen == 0) ||
                (hint.ssidLen != ssidLen) || (memcmp(hint.ssid, staConfig.sta.ssid, ssidLen) != 0))
        return;

    // Scan again (forgetting the AP) after it has been used the maximum number of times
    if ((_networkSettings.wifiSTAFastReconnectMaxUses > 0) && (hint.uses >= _networkSettings.wifiSTAFastReconnectMaxUses))
    {
        LOG_I(MODULE_PREFIX, "startWifi fast reconnect AP used %d times - scanning", (int)hint.uses);
        hint.magic = 0;
        return;
    }
    hint.uses++;

    // Connect to it without scanning other channels - set in RAM only so that the stored config (used again if
    // this fails) is unchanged and nothing is written to flash on each start
    wifi_config_t hintConfig = staConfig;
    hintConfig.sta.channel = hint.channel;
    memcpy(hintConfig.sta.bssid, hint.bssid, sizeof(hintConfig.sta.bssid));
    hintConfig.sta.bssid_set = true;
    hintConfig.sta.scan_method = WIFI_FAST_SCAN;
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_err_t err = esp_wifi_set_config(ESP_IDF_WIFI_STA_MODE_FLAG, &hintConfig);
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    _fastReconnectHintInUse = (err == ESP_OK);
    _fastReconnectUsedThisStart = _fastReconnectHintInUse.load();
    LOG_I(MODULE_PREFIX, "startWifi fast reconnect to %s channel %d %s",
                Raft::formatMACAddr(hint.bssid, ":").c_str(), hint.channel, esp_err_to_name(err));
}

void NetworkSystem::storeStaFastReconnectHint(const wifi_event_sta_connected_t* pEvent)
{
    // Called on the WiFi event task when connected
    if (!pEvent)
        return;

    // Don't remember an AP with a weak signal (so that a better one is looked for next time)
    WiFiFastReconnectHint& hint = s_wifiFastReconnectHint;
    if (_networkSettings.wifiSTAFastReconnectMinRSSI != 0)
    {
        wifi_ap_record_t apInfo;
        if ((esp_wifi_sta_get_ap_info(&apInfo) == ESP_OK) && (apInfo.rssi < _networkSettings.wifiSTAFastReconnectMinRSSI))
        {
            hint.magic = 0;
            LOG_I(MODULE_PREFIX, "fast reconnect AP not remembered RSSI %d < %d",
                        apInfo.rssi, _networkSettings.wifiSTAFastReconnectMinRSSI);
            return;
        }
    }

    // Keep the count of uses if it's the same AP
    bool sameAP = (hint.magic == WIFI_FAST_RECONNECT_HINT_MAGIC) && (hint.channel == pEvent->channel) &&
                (memcmp(hint.bssid, pEvent->bssid, sizeof(hint.bssid)) == 0);
    hint.magic = 0;
    memcpy(hint.bssid, pEvent->bssid, sizeof(hint.bssid));
    hint.channel = pEvent->channel;
    hint.ssidLen = pEvent->ssid_len > sizeof(hint.ssid) ? sizeof(hint.ssid) : pEvent->ssid_len;
    memcpy(hint.ssid, pEvent->ssid, hint.ssidLen);
    if (!sameAP)
        hint.uses = 0;
    hint.magic = WIFI_FAST_RECONNECT_HINT_MAGIC;
}

void NetworkSystem::applyStaFullScan(const wifi_config_t& staConfig)
{
    // Scan all channels for the strongest AP - set in RAM only (as for fast reconnect) - and forget the
    // remembered AP
    s_wifiFastReconnectHint.magic = 0;
    wifi_config_t scanConfig = staConfig;
    scanConfig.sta.channel = 0;
    scanConfig.sta.bssid_set = false;
    scanConfig.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    scanConfig.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_err_t err = esp_wifi_set_config(ESP_IDF_WIFI_STA_MODE_FLAG, &scanConfig);
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    LOG_I(MODULE_PREFIX, "startWifi full scan %s", esp_err_to_name(err));
}

void NetworkSystem::clearStaFastReconnectHint()
{
    // Called on the WiFi event task when a connection to the remembered AP has been lost or failed - forget it
    // and go back to the stored config (which scans)
    s_wifiFastReconnectHint.magic = 0;
    _fastReconnectHintInUse = false;
    _fastReconnectFallbacks++;
    wifi_config_t staConfig;
    memset(&staConfig, 0, sizeof(staConfig));
    if (esp_wifi_get_config(ESP_IDF_WIFI_STA_MODE_FLAG, &staConfig) != ESP_OK)
        return;
    staConfig.sta.channel = 0;
    staConfig.sta.bssid_set = false;
    staConfig.sta.scan_method = getWifiSTAScanMethod();
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_config(ESP_IDF_WIFI_STA_MODE_FLAG, &staConfig);
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    LOG_W(MODULE_PREFIX, "fast reconnect AP lost or failed (reason %d) - scanning", _lastWiFiDisconnectReason.load());
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// WiFi STA static IP (see NetworkSettings::wifiStaticIP) - the got IP event is still raised on connection
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::setWifiStaticIP(const String& ip, const String& gateway, const String& netmask, const String& dns)
{
    _networkSettings.wifiStaticIP = ip;
    _networkSettings.wifiStaticGateway = gateway;
    _networkSettings.wifiStaticNetmask = netmask.isEmpty() ? "255.255.255.0" : netmask;
    _networkSettings.wifiStaticDNS = dns;
}


bool NetworkSystem::applyStaStaticIP()
{
    // Parse addresses
    esp_netif_ip_info_t ipInfo;
    memset(&ipInfo, 0, sizeof(ipInfo));
    const String& dnsStr = _networkSettings.wifiStaticDNS.isEmpty() ?
                _networkSettings.wifiStaticGateway : _networkSettings.wifiStaticDNS;
    esp_netif_dns_info_t dnsInfo;
    memset(&dnsInfo, 0, sizeof(dnsInfo));
    dnsInfo.ip.type = ESP_IPADDR_TYPE_V4;
    if ((esp_netif_str_to_ip4(_networkSettings.wifiStaticIP.c_str(), &ipInfo.ip) != ESP_OK) ||
        (esp_netif_str_to_ip4(_networkSettings.wifiStaticGateway.c_str(), &ipInfo.gw) != ESP_OK) ||
        (esp_netif_str_to_ip4(_networkSettings.wifiStaticNetmask.c_str(), &ipInfo.netmask) != ESP_OK) ||
        (esp_netif_str_to_ip4(dnsStr.c_str(), &dnsInfo.ip.u_addr.ip4) != ESP_OK))
    {
        LOG_W(MODULE_PREFIX, "applyStaStaticIP invalid ip %s gateway %s netmask %s dns %s - using DHCP",
                    _networkSettings.wifiStaticIP.c_str(), _networkSettings.wifiStaticGateway.c_str(),
                    _networkSettings.wifiStaticNetmask.c_str(), dnsStr.c_str());
        return false;
    }

    // Stop DHCP and set the address
    esp_err_t err = esp_netif_dhcpc_stop(_pWifiStaNetIf);
    if ((err != ESP_OK) && (err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED))
    {
        LOG_W(MODULE_PREFIX, "applyStaStaticIP failed to stop DHCP %s - using DHCP", esp_err_to_name(err));
        return false;
    }
    err = esp_netif_set_ip_info(_pWifiStaNetIf, &ipInfo);
    if (err != ESP_OK)
    {
        LOG_W(MODULE_PREFIX, "applyStaStaticIP failed to set IP %s - using DHCP", esp_err_to_name(err));
        esp_netif_dhcpc_start(_pWifiStaNetIf);
        return false;
    }
    esp_netif_set_dns_info(_pWifiStaNetIf, ESP_NETIF_DNS_MAIN, &dnsInfo);
    _wifiStaticIPInUse = true;
    LOG_I(MODULE_PREFIX, "applyStaStaticIP ip %s gateway %s netmask %s dns %s",
                _networkSettings.wifiStaticIP.c_str(), _networkSettings.wifiStaticGateway.c_str(),
                _networkSettings.wifiStaticNetmask.c_str(), dnsStr.c_str());
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// WiFi band (see NetworkSettings::wifiBand) - called on the WiFi event task when the station starts
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::applyWifiBandMode()
{
#if SOC_WIFI_SUPPORT_5G && (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0))
    // Only when a band is configured - otherwise the driver's setting (which the app may have made) is left alone
    wifi_band_mode_t bandMode = WIFI_BAND_MODE_AUTO;
    if (_networkSettings.wifiBand.equalsIgnoreCase("2g"))
        bandMode = WIFI_BAND_MODE_2G_ONLY;
    else if (_networkSettings.wifiBand.equalsIgnoreCase("5g"))
        bandMode = WIFI_BAND_MODE_5G_ONLY;
    else
        return;

    // Only change it if different (changing the band affects a connection already being made)
    wifi_band_mode_t curBandMode = WIFI_BAND_MODE_AUTO;
    if ((esp_wifi_get_band_mode(&curBandMode) == ESP_OK) && (curBandMode == bandMode))
        return;
    esp_err_t err = esp_wifi_set_band_mode(bandMode);
    if (err != ESP_OK)
        LOG_W(MODULE_PREFIX, "applyWifiBandMode %s failed %s", _networkSettings.wifiBand.c_str(), esp_err_to_name(err));
#endif
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Configure Wifi STA mode
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool NetworkSystem::configWifiSTA(const String& ssidIn, const String& pwIn, bool skipIfUnchanged)
{
    // WiFi control operations are not thread safe and must be called from the main task
    RAFT_CHECK_MAIN_TASK(MODULE_PREFIX, "configWifiSTA");

    // Check valid
    if (!_isSetup)
        return false;

    // Unescape strings
    String ssidUnescaped = Raft::unescapeString(ssidIn.c_str());
    String pwUnescaped = Raft::unescapeString(pwIn.c_str());

    LOG_I(MODULE_PREFIX, "configWifiSTA SSID %s (original %s) PW %s", 
                    ssidUnescaped.isEmpty() ? "<<NONE>>" : ssidUnescaped.c_str(),
                    ssidIn.isEmpty() ? "<<NONE>>" : ssidIn.c_str(),
                    pwUnescaped.isEmpty() ? "<<NONE>>" : "OK");

    // Handle STA mode config
    if (!_networkSettings.enableWifiSTAMode)
        return false;

    // Check if both SSID and pw have now been set
    if ((ssidUnescaped.isEmpty()) || (pwUnescaped.isEmpty()))
        return false;

    // Populate configuration for WiFi
    // TODO - this is a hacky fix to avoid a warning - need to fix properly
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    wifi_config_t currentWifiConfig = {};
#pragma GCC diagnostic pop
    esp_err_t err = esp_wifi_get_config(ESP_IDF_WIFI_STA_MODE_FLAG, &currentWifiConfig);
    if (err != ESP_OK)
    {
        LOG_E(MODULE_PREFIX, "configWifiSTA failed to get config err %s (%d)", esp_err_to_name(err), err);
        return false;
    }

    // Nothing to do if the stored config already has these credentials (when the caller allows it) - the
    // disconnect and reconnect below would otherwise happen on every start which applies credentials from
    // config, and would forget the fast reconnect AP
    if (skipIfUnchanged &&
        (strncmp((const char*)currentWifiConfig.sta.ssid, ssidUnescaped.c_str(), sizeof(currentWifiConfig.sta.ssid)) == 0) &&
        (strncmp((const char*)currentWifiConfig.sta.password, pwUnescaped.c_str(), sizeof(currentWifiConfig.sta.password)) == 0))
    {
        _wifiStaSSIDConnectingTo = ssidUnescaped;
        LOG_I(MODULE_PREFIX, "configWifiSTA unchanged SSID %s", ssidUnescaped.c_str());
        return true;
    }

    // Setup config
    strlcpy((char *)currentWifiConfig.sta.ssid, ssidUnescaped.c_str(), 32);
    strlcpy((char *)currentWifiConfig.sta.password, pwUnescaped.c_str(), 64);
    currentWifiConfig.sta.threshold.authmode = _networkSettings.wifiSTAScanThreshold;
    currentWifiConfig.sta.scan_method = getWifiSTAScanMethod();
    currentWifiConfig.sta.sort_method = getWifiSTASortMethod();

    // Not the fast reconnect AP (that's only ever set in RAM - this config is stored) - a new SSID means a scan
    currentWifiConfig.sta.channel = 0;
    currentWifiConfig.sta.bssid_set = false;
    _fastReconnectHintInUse = false;
    s_wifiFastReconnectHint.magic = 0;

    // esp_wifi_set_config is rejected with ESP_ERR_WIFI_STATE if a connect attempt
    // is currently in progress. Suppress auto-reconnect, issue a disconnect, and
    // wait briefly for STA to become idle before applying the new configuration.
    // (this takes over from any reconnect pause for a scan - the connect below resumes it)
    _reconnectPausedForScan = false;
    _suppressWifiAutoReconnect = true;
    esp_err_t discErr = esp_wifi_disconnect();
    if ((discErr != ESP_OK) && (discErr != ESP_ERR_WIFI_NOT_STARTED) && (discErr != ESP_ERR_WIFI_NOT_CONNECT))
    {
        LOG_W(MODULE_PREFIX, "configWifiSTA pre-disconnect err %s (%d)", esp_err_to_name(discErr), discErr);
    }

    // Retry esp_wifi_set_config until STA leaves the connecting state (or timeout)
    static const uint32_t SET_CONFIG_TOTAL_TIMEOUT_MS = 2000;
    static const uint32_t SET_CONFIG_RETRY_DELAY_MS = 20;
    uint32_t startMs = millis();
    while (true)
    {
        err = esp_wifi_set_config(ESP_IDF_WIFI_STA_MODE_FLAG, &currentWifiConfig);
        if (err == ESP_OK)
            break;
        if ((err != ESP_ERR_WIFI_STATE) || (Raft::timeElapsed(millis(), startMs) > SET_CONFIG_TOTAL_TIMEOUT_MS))
        {
            _suppressWifiAutoReconnect = false;
            LOG_E(MODULE_PREFIX, "configWifiSTA FAILED err %s (%d) ***", esp_err_to_name(err), err);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(SET_CONFIG_RETRY_DELAY_MS));
    }
    _wifiStaSSIDConnectingTo = ssidUnescaped;
    _numWifiConnectRetries = 0;

    // Re-enable auto-reconnect and connect
    _suppressWifiAutoReconnect = false;
    esp_err_t connErr = esp_wifi_connect();
    LOG_I(MODULE_PREFIX, "configWifiSTA connect requested SSID %s err %s",
                ssidUnescaped.c_str(), esp_err_to_name(connErr));
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Configure Wifi AP
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#if CONFIG_ESP_WIFI_SOFTAP_SUPPORT
bool NetworkSystem::configWifiAP(const String& apSSID, const String& apPassword)
{
    // WiFi control operations are not thread safe and must be called from the main task
    RAFT_CHECK_MAIN_TASK(MODULE_PREFIX, "configWifiAP");

    // Handle AP mode config
    if (!_networkSettings.enableWifiAPMode)
        return false;

    // Populate configuration for AP
    // TODO - this is a hacky fix to avoid a warning - need to fix properly
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    wifi_config_t wifiAPConfig = {0};
#pragma GCC diagnostic pop

    // Settings
    wifiAPConfig.ap.channel = _networkSettings.wifiAPChannel;
    wifiAPConfig.ap.max_connection = _networkSettings.wifiAPMaxConn;
    wifiAPConfig.ap.authmode = _networkSettings.wifiAPAuthMode;
    strlcpy((char *)wifiAPConfig.ap.ssid, apSSID.c_str(), 32);
    strlcpy((char *)wifiAPConfig.ap.password, apPassword.c_str(), 64);

    // Set configuration
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &wifiAPConfig);
    if (err != ESP_OK)
    {
        LOG_E(MODULE_PREFIX, "configWifiAP FAILED err %s (%d)", esp_err_to_name(err), err);
        return false;
    }

    // Debug
    _wifiAPSSID = apSSID;
    return true;
}
#endif

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Clear credentials
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

esp_err_t NetworkSystem::clearCredentials()
{
    // WiFi control operations are not thread safe and must be called from the main task
    RAFT_CHECK_MAIN_TASK(MODULE_PREFIX, "clearCredentials");

    // Check valid
    if (!_networkSettings.enableWifiSTAMode)
        return ESP_ERR_INVALID_STATE;

    // Restore to system defaults
    esp_wifi_disconnect();
    esp_err_t err = esp_wifi_restore();
    if (err == ESP_OK)
    {
        setConnInfoStr(_wifiStaSSID, "");
        setConnInfoStr(_wifiIPV4Addr, "");
        _wifiStaSSIDConnectingTo.clear();
        LOG_I(MODULE_PREFIX, "apiWifiClear CLEARED WiFi Credentials");
    }
    else
    {
        LOG_W(MODULE_PREFIX, "apiWifiClear Failed to clear WiFi credentials esp_err %s (%d)", esp_err_to_name(err), err);
    }
    return err;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Pause WiFi operation - used to help with BLE vs WiFi contention in ESP32
// (they share the same radio)
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::pauseWiFi(bool pause)
{
    // WiFi control operations are not thread safe and must be called from the main task
    RAFT_CHECK_MAIN_TASK(MODULE_PREFIX, "pauseWiFi");

    // Check if pause or resume
    if (pause)
    {
        // Check already paused
        if (_isPaused)
            return;

        // Store current connection state
        _wifiStaConnWithIPBeforePause = isWifiStaConnectedWithIP();

        // Set paused BEFORE stopping WiFi since stopping raises a STA_DISCONNECTED event (handled on
        // the sys_evt task) which must not attempt to reconnect or clear the connection info
        _isPaused = true;

        // A scan cannot complete while paused
        _wifiScanner.scanAbandon();

        // Stop WiFi (if it is running - it may be stopped as it is started on demand)
        if (_wifiRequested)
            stopWifi();

        // Debug
        LOG_I(MODULE_PREFIX, "pauseWiFi - WiFi disconnected");
    }
    else
    {
        // Check already unpaused
        if (!_isPaused)
            return;

        // Clear paused BEFORE starting WiFi so that events raised during start are handled normally
        _isPaused = false;

        // Start WiFi if enabled and wanted (it may be stopped as it is started on demand)
        if ((_networkSettings.enableWifiSTAMode || _networkSettings.enableWifiAPMode) && _wifiRequested)
        {
            _numWifiConnectRetries = 0;
            startWifi();

            // Debug
            LOG_I(MODULE_PREFIX, "pauseWiFi - WiFi reconnect requested");
        }
    }
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Scan WiFi
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool NetworkSystem::wifiScan(bool start, String& jsonResult)
{
    // WiFi control operations are not thread safe and must be called from the main task
    RAFT_CHECK_MAIN_TASK(MODULE_PREFIX, "wifiScan");

    // Start returns the scan status (and fails only if the scan could not be started). Results
    // return the scan status and the cached results of the last completed scan - the status
    // state indicates whether a scan is in progress, done or failed
    if (start)
    {
        // When the STA isn't connected it is continually retrying the connection and a connection
        // attempt prevents scanning - so pause auto-reconnect, stop the attempt and scan (retrying
        // while the attempt finishes). Reconnecting resumes in loop() when the scan finishes.
        // When connected the scan runs alongside the connection.
        uint32_t busyRetryMs = 0;
        if (_isSetup && !_wifiScanner.isScanInProgress() && !_reconnectPausedForScan && !_isPaused &&
                    _networkSettings.enableWifiSTAMode && !(xEventGroupGetBits(_networkRTOSEventGroup) & WIFI_STA_CONNECTED_BIT))
        {
            _reconnectPausedForScan = true;
            _reconnectPausedForScanMs = millis();
            _suppressWifiAutoReconnect = true;
            esp_err_t discErr = esp_wifi_disconnect();
            if ((discErr != ESP_OK) && (discErr != ESP_ERR_WIFI_NOT_STARTED) && (discErr != ESP_ERR_WIFI_NOT_CONNECT))
            {
                LOG_W(MODULE_PREFIX, "wifiScan pre-disconnect err %s (%d)", esp_err_to_name(discErr), discErr);
            }
            busyRetryMs = SCAN_START_BUSY_RETRY_MS;
            LOG_I(MODULE_PREFIX, "wifiScan STA not connected - reconnect paused for scan");
        }
        bool rslt = _wifiScanner.scanStart(busyRetryMs);
        if (_reconnectPausedForScan && !_wifiScanner.isScanInProgress())
            resumeReconnectAfterScan();
        jsonResult = _wifiScanner.getStatusJSON();
        return rslt;
    }
    jsonResult = _wifiScanner.getResultsJSON();
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Resume auto-reconnect after a scan (main task)
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::resumeReconnectAfterScan()
{
    _reconnectPausedForScan = false;
    _suppressWifiAutoReconnect = false;
    if (_isPaused)
        return;
    esp_err_t connErr = esp_wifi_connect();
    LOG_I(MODULE_PREFIX, "resumeReconnectAfterScan connect %s", esp_err_to_name(connErr));
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Set Hostname
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::setHostname(const char* hostname)
{
    // Network control operations are not thread safe and must be called from the main task
    RAFT_CHECK_MAIN_TASK(MODULE_PREFIX, "setHostname");

    _hostname = hostnameMakeValid(hostname);

    // Re-apply hostname to active network interfaces so DHCP hostname is updated
    if (!_hostname.isEmpty())
    {
        if (_pWifiStaNetIf)
        {
            esp_netif_set_hostname(_pWifiStaNetIf, _hostname.c_str());
            // Restart DHCP client to send new hostname to router (not with a static IP - DHCP isn't used)
            if (!_wifiStaticIPInUse)
            {
                esp_netif_dhcpc_stop(_pWifiStaNetIf);
                esp_netif_dhcpc_start(_pWifiStaNetIf);
            }
        }
#ifdef ETHERNET_IS_ENABLED
        // Also apply to ethernet interface if available
        // (the ethernet netif is created with ESP_NETIF_DEFAULT_ETH so has the default key - this
        // lookup is thread-safe unlike iterating with esp_netif_next_unsafe)
        esp_netif_t* pEthNetif = esp_netif_get_handle_from_ifkey("ETH_DEF");
        if (pEthNetif)
        {
            esp_netif_set_hostname(pEthNetif, _hostname.c_str());
            esp_netif_dhcpc_stop(pEthNetif);
            esp_netif_dhcpc_start(pEthNetif);
        }
#endif
    }

    // Update NetBIOS name if it was already started
    // NetBIOS name max length is 15 characters; guard to avoid lwIP assert.
    const size_t netbiosMaxLen = 15;
    if (_hostname.isEmpty())
    {
        LOG_W(MODULE_PREFIX, "setHostname empty NetBIOS name, skipping");
    }
    else
    {
        const bool needsClamp = _hostname.length() > netbiosMaxLen;
        String netbiosName = needsClamp ? _hostname.substring(0, netbiosMaxLen) : _hostname;
        if (needsClamp)
        {
            LOG_W(MODULE_PREFIX, "setHostname NetBIOS name too long (%d > %d), clamping to %s", (int)_hostname.length(), (int)netbiosMaxLen, netbiosName.c_str());
        }
        // Only set the name if NetBIOS has been started (it is started in setupMDNS which also sets the name)
        if (_mdnsIsSetup)
            setupNetBIOS(netbiosName, false);
    }

#ifdef DEBUG_HOSTNAME_SETTING
    LOG_I(MODULE_PREFIX, "setHostname (req %s) actual %s applied %s", hostname, _hostname.c_str(),
                _pWifiStaNetIf ? "toNetif" : "deferredOnly");
#endif    
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Hostname can only contain certain characters
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

String NetworkSystem::hostnameMakeValid(const String& hostname)
{
    String okHostname;
    for (uint32_t i = 0; i < hostname.length(); i++)
    {
        if (isalpha(hostname[i]) || isdigit(hostname[i]) || (hostname[i] == '-'))
            okHostname += hostname[i];
    }
    return okHostname;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Set log level
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::setLogLevel(esp_log_level_t logLevel)
{
    // WiFi log level
    esp_log_level_set("wifi", ESP_LOG_WARN);
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Start ethernet
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#ifdef ETHERNET_IS_ENABLED

bool NetworkSystem::startEthernet()
{
    esp_event_handler_instance_register(ETH_EVENT, ESP_EVENT_ANY_ID, &networkEventHandler, nullptr, nullptr);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &networkEventHandler, nullptr, nullptr);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, &networkEventHandler, nullptr, nullptr);

    // Debug
    LOG_I(MODULE_PREFIX, "startEthernet - lanChip %d phyAddr %d phyRstPin %d smiMDCPin %d smiMDIOPin %d powerPin %d powerOffMs %d",
                _networkSettings.ethLanChip, _networkSettings.phyAddr, _networkSettings.phyRstPin,
                _networkSettings.smiMDCPin, _networkSettings.smiMDIOPin, _networkSettings.powerPin,
                _networkSettings.powerOffMs);
                
    if (!_networkSettings.enableEthernet || (_networkSettings.ethLanChip == NetworkSettings::ETH_CHIP_TYPE_NONE))
    {
        LOG_I(MODULE_PREFIX, "startEthernet - ethernet disabled");
        return false;
    }

    // Create ethernet event loop that running in background
    esp_netif_t *pEthNetif = nullptr;
    _ethernetHandle = nullptr;
    // Create new default instance of esp-netif for Ethernet
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    pEthNetif = esp_netif_new(&cfg);

    // Set hostname
    if (pEthNetif && !_hostname.isEmpty())
        esp_netif_set_hostname(pEthNetif, _hostname.c_str());

    // Handle W5500 SPI Ethernet. Gated on HW_ETH_USE_W5500 (SysType-set) rather
    // than the removed CONFIG_ETH_SPI_ETHERNET_W5500 Kconfig. The driver itself
    // comes from the espressif/w5500 component (see RaftCore CMakeLists).
#if defined(HW_ETH_USE_W5500) && defined(CONFIG_ETH_USE_SPI_ETHERNET)
    if (_networkSettings.ethLanChip == NetworkSettings::ETH_CHIP_TYPE_W5500)
    {
        LOG_I(MODULE_PREFIX, "startEthernet - W5500 SPI mode MOSI:%d MISO:%d SCLK:%d CS:%d INT:%d RST:%d",
                    _networkSettings.spiMOSIPin, _networkSettings.spiMISOPin, _networkSettings.spiSCLKPin,
                    _networkSettings.spiCSPin, _networkSettings.spiIntPin, _networkSettings.phyRstPin);

        // Configure SPI bus
        spi_bus_config_t buscfg = {
            .mosi_io_num = _networkSettings.spiMOSIPin,
            .miso_io_num = _networkSettings.spiMISOPin,
            .sclk_io_num = _networkSettings.spiSCLKPin,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .data4_io_num = -1,
            .data5_io_num = -1,
            .data6_io_num = -1,
            .data7_io_num = -1,
            .data_io_default_level = 0,
            .max_transfer_sz = 0,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
            .dma_burst_size = 0,
#endif
            .flags = 0,
            .isr_cpu_id = ESP_INTR_CPU_AFFINITY_AUTO,
            .intr_flags = 0
        };
        esp_err_t err = spi_bus_initialize((spi_host_device_t)_networkSettings.spiHostDevice, &buscfg, SPI_DMA_CH_AUTO);
        if (err != ESP_OK)
        {
            LOG_E(MODULE_PREFIX, "startEthernet - W5500 SPI bus init failed err %s", esp_err_to_name(err));
            return false;
        }

        // Configure SPI device
        spi_device_interface_config_t devcfg = {};
        devcfg.command_bits = 16;
        devcfg.address_bits = 8;
        devcfg.mode = 0;
        devcfg.clock_speed_hz = _networkSettings.spiClockSpeedMHz * 1000 * 1000;
        devcfg.queue_size = 20;
        devcfg.spics_io_num = _networkSettings.spiCSPin;

        // W5500 specific configuration
        eth_w5500_config_t w5500_config = ETH_W5500_DEFAULT_CONFIG((spi_host_device_t)_networkSettings.spiHostDevice, &devcfg);
        w5500_config.int_gpio_num = _networkSettings.spiIntPin;
        // When no interrupt pin is wired, the driver must poll the W5500
        if (_networkSettings.spiIntPin < 0)
            w5500_config.poll_period_ms = 10;

        // MAC configuration
        eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
        mac_config.rx_task_stack_size = 4096;
        
        // Create MAC instance
        esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500_config, &mac_config);
        if (!mac)
        {
            LOG_E(MODULE_PREFIX, "startEthernet - W5500 MAC creation failed");
            return false;
        }

        // PHY configuration
        eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
        phy_config.phy_addr = _networkSettings.phyAddr;
        phy_config.reset_gpio_num = _networkSettings.phyRstPin;

        // Create PHY instance
        esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_config);
        if (!phy)
        {
            LOG_E(MODULE_PREFIX, "startEthernet - W5500 PHY creation failed");
            return false;
        }

        // Install Ethernet driver
        esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
        err = esp_eth_driver_install(&eth_config, &_ethernetHandle);
        if (err != ESP_OK)
        {
            LOG_E(MODULE_PREFIX, "startEthernet - W5500 driver install failed err %s", esp_err_to_name(err));
            return false;
        }

        // Set MAC address for W5500 from ESP32's base MAC
        uint8_t eth_mac[6];
        esp_read_mac(eth_mac, ESP_MAC_ETH);
        err = esp_eth_ioctl(_ethernetHandle, ETH_CMD_S_MAC_ADDR, eth_mac);
        if (err != ESP_OK)
        {
            LOG_E(MODULE_PREFIX, "startEthernet - W5500 set MAC failed err %s", esp_err_to_name(err));
            return false;
        }
        LOG_I(MODULE_PREFIX, "startEthernet - W5500 MAC set to %02x:%02x:%02x:%02x:%02x:%02x", 
              eth_mac[0], eth_mac[1], eth_mac[2], eth_mac[3], eth_mac[4], eth_mac[5]);

        // Attach Ethernet driver to TCP/IP stack
        err = esp_netif_attach(pEthNetif, esp_eth_new_netif_glue(_ethernetHandle));
        if (err != ESP_OK)
        {
            LOG_E(MODULE_PREFIX, "startEthernet - W5500 netif attach failed err %s", esp_err_to_name(err));
            return false;
        }

        // Start Ethernet driver
        err = esp_eth_start(_ethernetHandle);
        if (err != ESP_OK)
        {
            LOG_E(MODULE_PREFIX, "startEthernet - W5500 start failed err %s", esp_err_to_name(err));
            return false;
        }

        LOG_I(MODULE_PREFIX, "startEthernet - W5500 initialized successfully");
        return true;
    }
#endif

    // RMII-based Ethernet (LAN87XX, etc.)
#if defined(CONFIG_ETH_USE_ESP32_EMAC)
    // Handle power pin
    if (_networkSettings.powerPin >= 0)
    {
        // Zero-init then assign fields (newer targets/IDF versions add extra
        // fields, e.g. hys_ctrl_mode on ESP32-P4, which would otherwise trip
        // -Werror=missing-field-initializers)
        gpio_config_t powerPinConfig = {};
        powerPinConfig.pin_bit_mask = (1ULL << _networkSettings.powerPin);
        powerPinConfig.mode = GPIO_MODE_OUTPUT;
        powerPinConfig.pull_up_en = GPIO_PULLUP_DISABLE;
        powerPinConfig.pull_down_en = GPIO_PULLDOWN_DISABLE;
        powerPinConfig.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&powerPinConfig);

        // Power-cycle the PHY: after a software reset the pin may still be driving the PHY's power (GPIOs keep their
        // state through some resets), so the PHY would keep whatever state it was in - turn it off first
        if (_networkSettings.powerOffMs > 0)
        {
            gpio_set_level((gpio_num_t) _networkSettings.powerPin, 0);
            vTaskDelay(pdMS_TO_TICKS(_networkSettings.powerOffMs));
        }
        gpio_set_level((gpio_num_t) _networkSettings.powerPin, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    // Init MAC and PHY configs to default
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();

    // Create Ethernet driver
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
    // Runtime EMAC config (IDF 6.0 removed the CONFIG_ETH_RMII_CLK_* Kconfig
    // options; clock mode/GPIO now come from NetworkSettings JSON).
    // Note: ETH_ESP32_EMAC_DEFAULT_CONFIG() is not used because on some
    // targets (e.g. ESP32-P4) it uses out-of-order designated initializers
    // which are invalid in C++; zero-init and assign the fields we need.
    eth_esp32_emac_config_t esp32_emac_config = {};
    esp32_emac_config.dma_burst_len = ETH_DMA_BURST_LEN_32;
    esp32_emac_config.smi_gpio.mdc_num = (gpio_num_t) _networkSettings.smiMDCPin;
    esp32_emac_config.smi_gpio.mdio_num = (gpio_num_t) _networkSettings.smiMDIOPin;
    esp32_emac_config.interface = EMAC_DATA_INTERFACE_RMII;
    esp32_emac_config.clock_config.rmii.clock_mode =
        (_networkSettings.ethRmiiClockMode == NetworkSettings::ETH_RMII_CLK_EXT_IN)
            ? EMAC_CLK_EXT_IN : EMAC_CLK_OUT;
    esp32_emac_config.clock_config.rmii.clock_gpio = _networkSettings.ethRmiiClockGpio;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&esp32_emac_config, &mac_config);
#elif ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
    eth_esp32_emac_config_t esp32_emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    esp32_emac_config.smi_mdc_gpio_num = (gpio_num_t) _networkSettings.smiMDCPin;
    esp32_emac_config.smi_mdio_gpio_num = (gpio_num_t) _networkSettings.smiMDIOPin;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&esp32_emac_config, &mac_config);
#else
    mac_config.smi_mdc_gpio_num = (gpio_num_t) _networkSettings.smiMDCPin;
    mac_config.smi_mdio_gpio_num = (gpio_num_t) _networkSettings.smiMDIOPin;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&mac_config);
#endif

    // PHY config
#if defined(HW_ETH_PHY_IP101) || defined(HW_ETH_PHY_RTL8201) || defined(HW_ETH_PHY_LAN87XX) || \
        defined(HW_ETH_PHY_DP83848) || defined(HW_ETH_PHY_KSZ8041) || defined(HW_ETH_PHY_KSZ8081)
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = _networkSettings.phyAddr;
    phy_config.reset_gpio_num = _networkSettings.phyRstPin;
#endif

    // Create Ethernet PHY instance. In IDF 6.0 the per-chip PHY constructors
    // were moved out of esp_eth to esp-eth-drivers; the generic 802.3 driver
    // covers all IEEE 802.3 compliant PHYs (LAN87XX, IP101, RTL8201, etc.).
    esp_eth_phy_t *phy = nullptr;
#if defined(HW_ETH_PHY_IP101) || defined(HW_ETH_PHY_RTL8201) || defined(HW_ETH_PHY_LAN87XX) || \
        defined(HW_ETH_PHY_DP83848) || defined(HW_ETH_PHY_KSZ8041) || defined(HW_ETH_PHY_KSZ8081)
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    phy = esp_eth_phy_new_generic(&phy_config);
#elif defined(HW_ETH_PHY_IP101)
    phy = esp_eth_phy_new_ip101(&phy_config);
#elif defined(HW_ETH_PHY_RTL8201)
    phy = esp_eth_phy_new_rtl8201(&phy_config);
#elif defined(HW_ETH_PHY_LAN87XX)
    phy = esp_eth_phy_new_lan87xx(&phy_config);
#elif defined(HW_ETH_PHY_DP83848)
    phy = esp_eth_phy_new_dp83848(&phy_config);
#elif defined(HW_ETH_PHY_KSZ8041)
    phy = esp_eth_phy_new_ksz8041(&phy_config);
#elif defined(HW_ETH_PHY_KSZ8081)
    phy = esp_eth_phy_new_ksz8081(&phy_config);
#endif
#endif
    if (!phy)
    {
        LOG_W(MODULE_PREFIX, "setup failed to create phy");
        return false;
    }

    // Ethernet config
    esp_eth_config_t config = ETH_DEFAULT_CONFIG(mac, phy);

    // Install Ethernet driver
    esp_err_t err = esp_eth_driver_install(&config, &_ethernetHandle);

    // Check driver ok
    if (err != ESP_OK)
    {
        LOG_W(MODULE_PREFIX, "setup failed to install eth driver");
        return false;
    }

    if (!pEthNetif)
    {
        LOG_W(MODULE_PREFIX, "setup failed to create netif for ethernet");
        return false;
    }

    // Attach Ethernet driver to Ethernet netif
    err = esp_netif_attach(pEthNetif, esp_eth_new_netif_glue(_ethernetHandle));
    // Check event handler ok
    if (err != ESP_OK)
    {
        LOG_W(MODULE_PREFIX, "setup failed to attach eth driver");
        return false;
    }

    // Start Ethernet driver state machine
    err = esp_eth_start(_ethernetHandle);
    if (err != ESP_OK)
    {
        LOG_W(MODULE_PREFIX, "setup failed to start eth driver");
        return false;
    }

    // Debug
    LOG_I(MODULE_PREFIX, "setup ethernet OK");
    return true;
#endif // CONFIG_ETH_USE_ESP32_EMAC

    // If we get here, no supported ethernet type was configured
    LOG_E(MODULE_PREFIX, "startEthernet - no supported Ethernet type configured");
    return false;
}
#endif // ETHERNET_IS_ENABLED

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Handle WiFi events
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::wifiEventHandler(void *pArg, int32_t eventId, void *pEventData)
{
    // Diagnostics
    _wifiDiagnostics.onWiFiEvent(eventId, pEventData);

    // Check event id
    switch (eventId)
    {
    case WIFI_EVENT_SCAN_DONE:
    {
        const wifi_event_sta_scan_done_t* pScanDone = (const wifi_event_sta_scan_done_t*)pEventData;
        networkSystem._wifiScanner.scanComplete(pScanDone && (pScanDone->status == 0),
                    pScanDone ? pScanDone->number : 0);
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi scan done");
    }
        break;
    case WIFI_EVENT_WIFI_READY:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi ready");
        break;
    case WIFI_EVENT_STA_START:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station start");
        // The band can only be set once WiFi has started, so set it here before connecting
        applyWifiBandMode();
        esp_wifi_connect();
        break;
    case WIFI_EVENT_STA_STOP:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station stopped");
        break;
    case WIFI_EVENT_STA_CONNECTED:
    {
        // Get event data and check
        wifi_event_sta_connected_t *pEvent = (wifi_event_sta_connected_t *)pEventData;
        String wifiStaSSID = String((const char*)(pEvent->ssid),
                    pEvent->ssid_len > sizeof(wifi_event_sta_connected_t::ssid) ?
                    sizeof(wifi_event_sta_connected_t::ssid) : pEvent->ssid_len);
        Raft::trimString(wifiStaSSID);
        setConnInfoStr(_wifiStaSSID, wifiStaSSID);
        if (_networkSettings.wifiSTAFastReconnect)
            storeStaFastReconnectHint(pEvent);
        xEventGroupSetBits(_networkRTOSEventGroup, WIFI_STA_CONNECTED_BIT);
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station connected");
        break;
    }
    case WIFI_EVENT_STA_DISCONNECTED:
    {
        // Record the reason (shown in the disconnect warning) and handle disconnect
        if (pEventData)
            _lastWiFiDisconnectReason = ((const wifi_event_sta_disconnected_t*)pEventData)->reason;
        handleWiFiStaDisconnectEvent();
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station disconnected");
        break;
    }
    case WIFI_EVENT_STA_AUTHMODE_CHANGE:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station auth mode changed");
        break;
    case WIFI_EVENT_STA_WPS_ER_SUCCESS:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station WPS success");
        break;
    case WIFI_EVENT_STA_WPS_ER_FAILED:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station WPS failed");
        break;
    case WIFI_EVENT_STA_WPS_ER_TIMEOUT:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station WPS timeout");
        break;
    case WIFI_EVENT_STA_WPS_ER_PIN:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station WPS pin");
        break;
#if CONFIG_ESP_WIFI_SOFTAP_SUPPORT
    case WIFI_EVENT_AP_START:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP started");
        break;
    case WIFI_EVENT_AP_STOP:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP stopped");
        break;
    case WIFI_EVENT_AP_STACONNECTED:
    {
        wifi_event_ap_staconnected_t *pEvent = (wifi_event_ap_staconnected_t *)pEventData;
        String macStr = Raft::formatMACAddr(pEvent->mac, ":");
        _wifiAPClientCount++;
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP station connected MAC %s aid %d numClients %d",
                        macStr.c_str(), pEvent->aid, _wifiAPClientCount.load());
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED:
    {
        wifi_event_ap_stadisconnected_t *pEvent = (wifi_event_ap_stadisconnected_t *)pEventData;
        String macStr = Raft::formatMACAddr(pEvent->mac, ":");
        LOG_I(MODULE_PREFIX, "WiFi AP client leave MAC %s aid %d", macStr.c_str(), pEvent->aid);
        if (_wifiAPClientCount > 0)
            _wifiAPClientCount--;
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP station disconnected MAC %s aid %d numClients %d",
                        macStr.c_str(), pEvent->aid, _wifiAPClientCount.load());
        break;
    }
    case WIFI_EVENT_AP_PROBEREQRECVED:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP probe request received");
        break;
#endif
    case WIFI_EVENT_FTM_REPORT:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi FTM report");
        break;
    case WIFI_EVENT_STA_BSS_RSSI_LOW:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station BSS RSSI low");
        break;
    case WIFI_EVENT_ACTION_TX_STATUS:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi action TX status");
        break;
    case WIFI_EVENT_ROC_DONE:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi ROC done");
        break;
    case WIFI_EVENT_STA_BEACON_TIMEOUT:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station beacon timeout");
        break;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
    case WIFI_EVENT_AP_WPS_RG_SUCCESS:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP WPS RG success");
        break;
    case WIFI_EVENT_AP_WPS_RG_FAILED:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP WPS RG failed");
        break;
    case WIFI_EVENT_AP_WPS_RG_TIMEOUT:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP WPS RG timeout");
        break;
#endif
    default:
        break;
    }
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Ethernet Event handler
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Time since a packet was last received (from the Ethernet diagnostics packet counters)
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool NetworkSystem::getMsSinceLastRx(uint32_t& msSinceLastRx) const
{
    msSinceLastRx = 0;
#if defined(ETHERNET_IS_ENABLED) && LWIP_STATS && IP_STATS && ETHARP_STATS
    if (!_isSetup || !_ethernetHandle || (_ethDiagLastRxChangeMs == 0))
        return false;
    msSinceLastRx = millis() - _ethDiagLastRxChangeMs;
    return true;
#else
    return false;
#endif
}

#ifdef ETHERNET_IS_ENABLED

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Ethernet diagnostics
// Every ETH_DIAG_REPORT_MS logs an "EthDiag" line; logs a WARN immediately when the health state
// changes. States: ok, link-down (PHY reports no link), rx-stalled (PHY link up but no IP/ARP packets
// received for ETH_DIAG_RX_STALL_MS - suggests stuck EMAC/DMA), phy-dead (MDIO reads fail or return
// 0x0000/0xFFFF - PHY unpowered/unclocked; note a dead PHY can still look "linked" to the driver).
// Packet counts need CONFIG_LWIP_STATS=y (otherwise shown as 0 and rx-stalled is never reported).
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

bool NetworkSystem::ethReadPhyReg(uint32_t regAddr, uint32_t& regVal)
{
    regVal = 0;
    esp_eth_phy_reg_rw_data_t rw = { .reg_addr = regAddr, .reg_value_p = &regVal };
    return esp_eth_ioctl(_ethernetHandle, ETH_CMD_READ_PHY_REG, &rw) == ESP_OK;
}

void NetworkSystem::ethDiagLoop()
{
    if (!_isSetup || !_ethernetHandle)
        return;

    // Log ethernet events flagged by the event handlers (logging is deferred to here so it
    // doesn't use the small sys_evt task stack). Order within one loop pass is not preserved.
    uint32_t evts = __atomic_exchange_n(&_ethDiagEventsPending, 0, __ATOMIC_RELAXED);
    if (evts)
    {
        LOG_W(MODULE_PREFIX, "EthEvent%s%s%s%s%s%s MAC %s IP %s",
                (evts & ETH_DIAG_EVT_START) ? " started" : "",
                (evts & ETH_DIAG_EVT_LINK_UP) ? " link-up" : "",
                (evts & ETH_DIAG_EVT_GOT_IP) ? " got-IP" : "",
                (evts & ETH_DIAG_EVT_LINK_DOWN) ? " LINK-DOWN" : "",
                (evts & ETH_DIAG_EVT_LOST_IP) ? " LOST-IP" : "",
                (evts & ETH_DIAG_EVT_STOP) ? " stopped" : "",
                getConnInfoStr(_ethMACAddress).c_str(), getConnInfoStr(_ethIPV4Addr).c_str());
        _ethDiagLastCheckMs = 0;  // also take a diagnostic snapshot now
    }

    uint32_t nowMs = millis();
    if (!Raft::isTimeout(nowMs, _ethDiagLastCheckMs, ETH_DIAG_CHECK_MS))
        return;
    _ethDiagLastCheckMs = nowMs;

    // PHY registers: BMCR, BMSR (read twice - link bit latches low), PHY ID1 (LAN87xx = 0x0007),
    // LAN87xx mode control/status (0x11, bit1 ENERGYON) and special control/status (0x1F, bit12 autoneg done)
    uint32_t bmcr = 0, bmsr = 0, id1 = 0, mcsr = 0, pscsr = 0;
    bool readOk = ethReadPhyReg(0x00, bmcr);
    readOk = ethReadPhyReg(0x01, bmsr) && readOk;
    readOk = ethReadPhyReg(0x01, bmsr) && readOk;
    readOk = ethReadPhyReg(0x02, id1) && readOk;
    readOk = ethReadPhyReg(0x11, mcsr) && readOk;
    readOk = ethReadPhyReg(0x1F, pscsr) && readOk;
    bool phyDead = !readOk || (id1 == 0xFFFF) || (id1 == 0x0000);
    bool phyLink = !phyDead && (bmsr & 0x0004);

    // Packet counters (all interfaces; on an ethernet-only device that is the ethernet port)
    uint32_t rxPkts = 0, txPkts = 0, rxDrop = 0;
    bool rxStalled = false;
#if LWIP_STATS && IP_STATS && ETHARP_STATS
    rxPkts = lwip_stats.ip.recv + lwip_stats.etharp.recv;
    txPkts = lwip_stats.ip.xmit + lwip_stats.etharp.xmit;
    rxDrop = lwip_stats.ip.drop + lwip_stats.etharp.drop;
    if ((rxPkts != _ethDiagLastRxPkts) || (_ethDiagLastRxChangeMs == 0))
    {
        _ethDiagLastRxPkts = rxPkts;
        _ethDiagLastRxChangeMs = nowMs;
    }
    rxStalled = phyLink && Raft::isTimeout(nowMs, _ethDiagLastRxChangeMs, ETH_DIAG_RX_STALL_MS);
#endif

    // Driver view
    uint connBits = xEventGroupClearBits(_networkRTOSEventGroup, 0);
    bool drvLink = connBits & ETH_CONNECTED_BIT;
    bool hasIP = connBits & ETH_IP_CONNECTED_BIT;

    char diagStr[300];
    snprintf(diagStr, sizeof(diagStr),
            "EthDiag upS %u drvLink %d IP %d(%s) phyRd %d bmcr %04x bmsr %04x id1 %04x mcsr %04x pscsr %04x "
            "rxPkts %u txPkts %u rxDrop %u rxIdleS %u heap %u minHeap %u dmaFree %u",
            (unsigned)(esp_timer_get_time() / 1000000), drvLink, hasIP, getConnInfoStr(_ethIPV4Addr).c_str(), readOk,
            (unsigned)bmcr, (unsigned)bmsr, (unsigned)id1, (unsigned)mcsr, (unsigned)pscsr,
            (unsigned)rxPkts, (unsigned)txPkts, (unsigned)rxDrop,
            (unsigned)((nowMs - _ethDiagLastRxChangeMs) / 1000),
            (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size(),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));

    static const char* stateNames[] = { "ok", "link-down", "rx-stalled", "phy-dead" };
    int state = phyDead ? 3 : (rxStalled ? 2 : (phyLink ? 0 : 1));
    if (state != _ethDiagLastState)
    {
        LOG_W(MODULE_PREFIX, "EthDiag STATE %s -> %s | %s",
                _ethDiagLastState < 0 ? "start" : stateNames[_ethDiagLastState], stateNames[state], diagStr);
        _ethDiagLastState = state;
        _ethDiagLastReportMs = nowMs;
    }
    else if (Raft::isTimeout(nowMs, _ethDiagLastReportMs, ETH_DIAG_REPORT_MS))
    {
        LOG_I(MODULE_PREFIX, "%s", diagStr);
        _ethDiagLastReportMs = nowMs;
    }
}

void NetworkSystem::ethEventHandler(void *arg, int32_t event_id, void *pEventData)
{
    switch (event_id)
    {
    case ETHERNET_EVENT_CONNECTED:
    {
        // get the ethernet driver handle from event data
        esp_eth_handle_t ethHandle = *(esp_eth_handle_t *)pEventData;
        uint8_t mac_addr[6] = {0};
        esp_eth_ioctl(ethHandle, ETH_CMD_G_MAC_ADDR, mac_addr);
        String ethMACAddress = Raft::formatMACAddr(mac_addr, ":");
        setConnInfoStr(_ethMACAddress, ethMACAddress);
        xEventGroupSetBits(_networkRTOSEventGroup, ETH_CONNECTED_BIT);
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "Ethernet Link Up HW Addr %s", ethMACAddress.c_str());
        __atomic_fetch_or(&_ethDiagEventsPending, ETH_DIAG_EVT_LINK_UP, __ATOMIC_RELAXED);
        break;
    }
    case ETHERNET_EVENT_DISCONNECTED:
    {
        xEventGroupClearBits(_networkRTOSEventGroup, ETH_CONNECTED_BIT);
        setConnInfoStr(_ethMACAddress, "");
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "Ethernet Link Down");
        __atomic_fetch_or(&_ethDiagEventsPending, ETH_DIAG_EVT_LINK_DOWN, __ATOMIC_RELAXED);
        break;
    }
    case ETHERNET_EVENT_START:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "Ethernet Started");
        __atomic_fetch_or(&_ethDiagEventsPending, ETH_DIAG_EVT_START, __ATOMIC_RELAXED);
        break;
    case ETHERNET_EVENT_STOP:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "Ethernet Stopped");
        __atomic_fetch_or(&_ethDiagEventsPending, ETH_DIAG_EVT_STOP, __ATOMIC_RELAXED);
        break;
    default:
        break;
    }
}

#endif

////////////////////////////////////////////////////////////////////////////////
// Handle IP events
////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::ipEventHandler(void *arg, int32_t event_id, void *pEventData)
{
    // Get event data
    ip_event_got_ip_t *pEvent = (ip_event_got_ip_t *)pEventData;
    char ipAddrStr[32];
    switch (event_id)
    {
    case IP_EVENT_STA_GOT_IP:
    {
        // Get IP address string
        sprintf(ipAddrStr, IPSTR, IP2STR(&pEvent->ip_info.ip));
        setConnInfoStr(_wifiIPV4Addr, ipAddrStr);
        _numWifiConnectRetries = 0;
        // Connection statistics - time from start and RSSI now (rather than waiting for the periodic
        // update in loop() which a short-lived connection may not reach)
        if (_wifiConnectMs == 0)
            _wifiConnectMs = Raft::timeElapsed(millis(), _wifiStartMs);
        {
            wifi_ap_record_t apInfo;
            if (esp_wifi_sta_get_ap_info(&apInfo) == ESP_OK)
                _wifiRSSI = apInfo.rssi;
        }
        // Set event group bit
        xEventGroupSetBits(_networkRTOSEventGroup, WIFI_STA_IP_CONNECTED_BIT);
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station got IP %s", ipAddrStr);
        // Apply link options - this disables WiFi power save (unless configured otherwise) to ensure
        // multicast (mDNS) packets are received
        _wifiDiagnostics.onGotIP();
        // Defer mDNS setup to loop so network stack is fully settled
        requestMDNSSetup();
        break;
    }
    case IP_EVENT_STA_LOST_IP:
    {
        if (!_isPaused)
            setConnInfoStr(_wifiIPV4Addr, "");
        xEventGroupClearBits(_networkRTOSEventGroup, WIFI_STA_IP_CONNECTED_BIT);
        _wifiDiagnostics.onLostIP();
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station lost IP");
        break;
    }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    case IP_EVENT_ASSIGNED_IP_TO_CLIENT:
#else
    case IP_EVENT_AP_STAIPASSIGNED:
#endif
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi AP station assigned IP");
        break;
    case IP_EVENT_GOT_IP6:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "WiFi station/AP IPv6 preferred");
        break;
#ifdef ETHERNET_IS_ENABLED
    case IP_EVENT_ETH_GOT_IP:
    {
        // Get IP address string
        sprintf(ipAddrStr, IPSTR, IP2STR(&pEvent->ip_info.ip));
        setConnInfoStr(_ethIPV4Addr, ipAddrStr);
        // Set event group bit
        xEventGroupSetBits(_networkRTOSEventGroup, ETH_IP_CONNECTED_BIT);
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "Ethernet got IP %s", ipAddrStr);
        __atomic_fetch_or(&_ethDiagEventsPending, ETH_DIAG_EVT_GOT_IP, __ATOMIC_RELAXED);
        // Defer mDNS setup to loop so network stack is fully settled
        requestMDNSSetup();
        break;
    }
    case IP_EVENT_ETH_LOST_IP:
    {
        setConnInfoStr(_ethIPV4Addr, "");
        xEventGroupClearBits(_networkRTOSEventGroup, ETH_IP_CONNECTED_BIT);
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "Ethernet lost IP");
        __atomic_fetch_or(&_ethDiagEventsPending, ETH_DIAG_EVT_LOST_IP, __ATOMIC_RELAXED);
        break;
    }
#endif
    case IP_EVENT_PPP_GOT_IP:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "PPP got IP");
        // Defer mDNS setup to loop so network stack is fully settled
        requestMDNSSetup();
        break;
    case IP_EVENT_PPP_LOST_IP:
        LOG_NETWORK_EVENT_INFO(MODULE_PREFIX, "PPP lost IP");
        break;
    }

}

////////////////////////////////////////////////////////////////////////////////
// Handle WiFi disconnect event
////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::handleWiFiStaDisconnectEvent()
{
    // Handle pause / suppression while config is being applied / stopped
    if (!_isPaused && !_suppressWifiAutoReconnect && _wifiRequested)
    {
        if ((WIFI_CONNECT_MAX_RETRY < 0) || (_numWifiConnectRetries < WIFI_CONNECT_MAX_RETRY))
        {
            warnOnWiFiDisconnectIfEthNotConnected();
            // If the connection was to a remembered AP then forget it and scan (the AP may have moved)
            if (_fastReconnectHintInUse)
                clearStaFastReconnectHint();
            esp_wifi_connect();
            _numWifiConnectRetries++;
        }
        else
        {
            xEventGroupSetBits(_networkRTOSEventGroup, WIFI_STA_FAIL_BIT);
        }
        setConnInfoStr(_wifiIPV4Addr, "");
        setConnInfoStr(_wifiStaSSID, "");
    }
    // Clear connected bits (the IP is lost with the connection - IP_EVENT_STA_LOST_IP only
    // arrives after a timeout, so without this the IP bit is still set on re-association)
    xEventGroupClearBits(_networkRTOSEventGroup, WIFI_STA_CONNECTED_BIT);
    xEventGroupClearBits(_networkRTOSEventGroup, WIFI_STA_IP_CONNECTED_BIT);
}

////////////////////////////////////////////////////////////////////////////////
// Debug and Warnings
////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::warnOnWiFiDisconnectIfEthNotConnected()
{
#ifdef WARN_ON_WIFI_DISCONNECT_IF_ETH_NOT_CONNECTED
    if (!isEthConnectedWithIP())
    {
        if ((_numWifiConnectRetries < 3) || 
            ((_numWifiConnectRetries < 100) && (_numWifiConnectRetries % 10) == 0) ||
            ((_numWifiConnectRetries < 1000) && (_numWifiConnectRetries % 100) == 0) ||
            ((_numWifiConnectRetries % 1000) == 0))
        {
            // Data must be written before the flag (which is acted on by the main task)
            _pendingWiFiDisconnectWarnRetries = _numWifiConnectRetries.load();
            _pendingWiFiDisconnectWarn = true;
        }
    }
#endif
}

////////////////////////////////////////////////////////////////////////////////
// Setup mDNS
////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::setupMDNS()
{
// Check valid
    if (!_isSetup)
        return;

    // Check if mDNS is enabled
    if (!_networkSettings.enableMDNS)
        return;

    // Check if mDNS is already setup
    if (_mdnsIsSetup)
        return;

    // Check if we have an IP address
    if (getConnInfoStr(_wifiIPV4Addr).isEmpty() && getConnInfoStr(_ethIPV4Addr).isEmpty())
        return;

    // Set hostname
    if (_hostname.isEmpty())
        _hostname = "esp32";

    // Start mDNS
    esp_err_t err = mdns_init();
    if (err != ESP_OK)
    {
        LOG_W(MODULE_PREFIX, "setupMDNS failed to init err %s", esp_err_to_name(err));
        return;
    }

    // Set hostname
    err = mdns_hostname_set(_hostname.c_str());
    if (err != ESP_OK)
    {
        LOG_W(MODULE_PREFIX, "setupMDNS failed to set hostname err %s", esp_err_to_name(err));
        return;
    }

    // Set instance name (used by some discovery clients)
    mdns_instance_name_set(_hostname.c_str());

    // Add service
    mdns_txt_item_t serviceTxtData[] = {
        {"board", "esp32"},
        {"path", "/"}
    };
    err = mdns_service_add(_hostname.c_str(), "_http", "_tcp", 80, serviceTxtData, 2);
    if (err != ESP_OK)
    {
        LOG_W(MODULE_PREFIX, "setupMDNS failed to add service err %s", esp_err_to_name(err));
        return;
    }

    // Debug
    LOG_I(MODULE_PREFIX, "setupMDNS OK hostname %s", _hostname.c_str());

    // Start NetBIOS name service responder so IP scanners (e.g. Advanced IP Scanner,
    // Angry IP Scanner) can discover the device hostname via NBNS queries on UDP port 137
    // NetBIOS name max length is 15 characters; truncate to avoid lwIP assert.
    const size_t netbiosMaxLen = 15;
    String netbiosName = _hostname.length() > netbiosMaxLen ? _hostname.substring(0, netbiosMaxLen) : _hostname;
    setupNetBIOS(netbiosName, true);
    LOG_I(MODULE_PREFIX, "NetBIOS name service started, name %s", netbiosName.c_str());

    // Mark setup complete so repeated IP events don't re-add the same mDNS service
    _mdnsIsSetup = true;
}

////////////////////////////////////////////////////////////////////////////////
// Request deferred mDNS setup (called from event handlers on the sys_evt task)
// The time MUST be written before the flag since the main task acts on the flag
////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::requestMDNSSetup()
{
    _mdnsSetupPendingMs = millis();
    _mdnsSetupPending = true;
}

////////////////////////////////////////////////////////////////////////////////
// Setup NetBIOS name service
// The netbiosns_xxx functions are part of the lwIP raw API and must be executed
// in the context of the lwIP tcpip thread
////////////////////////////////////////////////////////////////////////////////

void NetworkSystem::setupNetBIOS(const String& netbiosName, bool init)
{
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
    struct NetBIOSSetupInfo
    {
        const char* pName;
        bool init;
    };
    NetBIOSSetupInfo setupInfo = { netbiosName.c_str(), init };

    // This call blocks until the function has executed on the tcpip thread (so setupInfo remains valid)
    esp_err_t err = esp_netif_tcpip_exec([](void* pCtx) -> esp_err_t {
            NetBIOSSetupInfo* pInfo = (NetBIOSSetupInfo*)pCtx;
            if (pInfo->init)
                netbiosns_init();
            netbiosns_set_name(pInfo->pName);
            return ESP_OK;
        }, &setupInfo);
    if (err != ESP_OK)
    {
        LOG_W(MODULE_PREFIX, "setupNetBIOS failed err %s", esp_err_to_name(err));
    }
#else
    if (init)
        netbiosns_init();
    netbiosns_set_name(netbiosName.c_str());
#endif
}
