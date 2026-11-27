#pragma once
#include <WiFi.h>
#include <WiFiManager.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include "TelemetrySource.h"
#include "DashboardWiFiCredentials.h"

// WiFiManager can wait during HTTP scans and credential saves even in its
// nonblocking portal mode. Keep that work off the USB/render loop. Only this
// task owns WiFiManager; commands/status cross queues, never shared Strings.
class DashboardNetwork {
public:
    enum class Action : uint8_t { Configure, Reset, StartPortal, StopPortal };
    struct Command { Action action; TelemetryMode mode; bool requireSetup; };
    struct Status { bool connected; bool portal; uint32_t resetsCompleted; uint32_t setupFailure; char message[64]; };
    bool begin() {
        commands = xQueueCreate(8, sizeof(Command));
        statuses = xQueueCreate(1, sizeof(Status));
        if (commands && statuses &&
            xTaskCreatePinnedToCore(taskEntry, "dash-wifi", 6144, this, 1, nullptr, 0) == pdPASS) return true;
        if (commands) vQueueDelete(commands);
        if (statuses) vQueueDelete(statuses);
        commands = statuses = nullptr;
        return false;
    }
    bool send(Action action, TelemetryMode mode, bool requireSetup = false) {
        Command command{action, mode, requireSetup};
        return commands && xQueueSend(commands, &command, 0) == pdTRUE;
    }
    bool receive(Status &status) { return statuses && xQueueReceive(statuses, &status, 0) == pdTRUE; }
private:
    QueueHandle_t commands = nullptr, statuses = nullptr;
    static void taskEntry(void *self) { static_cast<DashboardNetwork *>(self)->run(); }
    void run() {
        bool credentialsSubmitted = false;
        bool setupFailed = false;
        uint32_t failureTime = 0, failureCount = 0, resetsCompleted = 0;
        WiFiManager manager;
        manager.setPreSaveConfigCallback([&]() { credentialsSubmitted = true; });
        manager.setDebugOutput(false);
        manager.setConfigPortalBlocking(false);
        manager.setConnectTimeout(2);
        manager.setSaveConnectTimeout(2);
        // Keep setup available for retries until Wi-Fi connects or the user goes back.
        manager.setConfigPortalTimeout(0);
        manager.setBreakAfterConfig(false);
        manager.setClass("invert");
        manager.setTitle("GT7 DASH SETUP");
        std::vector<const char *> menu = {"wifi", "info"};
        manager.setMenu(menu);
        TelemetryMode mode = TelemetryMode::SimHub;
        bool enabled = false, requireSetup = false;
        uint32_t attemptTime = 0;
        const auto stopPortal = [&]() {
            setupFailed = false;
            if (manager.getConfigPortalActive()) manager.stopConfigPortal();
            if (WiFi.getMode() != WIFI_OFF) WiFi.softAPdisconnect(true);
        };
        const auto startPortal = [&]() {
            if (enabled && !manager.getConfigPortalActive()) manager.startConfigPortal("GT7-DASH-SETUP");
        };
        for (;;) {
            Command command;
            while (xQueueReceive(commands, &command, 0) == pdTRUE) {
                if (command.action == Action::Configure) {
                    stopPortal();
                    mode = command.mode;
                    enabled = mode == TelemetryMode::GT7;
                    requireSetup = enabled && command.requireSetup;
                    if (!enabled) WiFi.mode(WIFI_OFF);
                    else {
                        WiFi.mode(WIFI_STA);
                        WiFi.setAutoReconnect(!requireSetup);
                        attemptTime = millis();
                        if (requireSetup) {
                            WiFi.disconnect();
                            startPortal();
                        } else if (dashboardHasSavedWifi()) WiFi.begin();
                    }
                } else if (command.action == Action::Reset) {
                    stopPortal(); WiFi.persistent(true); WiFi.mode(WIFI_STA);
                    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
                    WiFi.setAutoReconnect(false); WiFi.disconnect(true, true);
                    requireSetup = false;
                    enabled = false;
                    WiFi.mode(WIFI_OFF);
                    ++resetsCompleted;
                } else if (command.action == Action::StartPortal) {
                    // Wi-Fi setup is independent from the telemetry mode.  A
                    // SimHub-only user may configure credentials now and
                    // switch to Auto/GT7 later.
                    enabled = true;
                    WiFi.mode(WIFI_STA);
                    WiFi.setAutoReconnect(false);
                    WiFi.disconnect();
                    requireSetup = true;
                    startPortal();
                } else {
                    stopPortal();
                    if (requireSetup || !dashboardHasSavedWifi()) { enabled = false; WiFi.mode(WIFI_OFF); }
                    requireSetup = false;
                }
            }
            if (manager.getConfigPortalActive()) {
                credentialsSubmitted = false;
                const bool connectedAfterSave = manager.process();
                if (credentialsSubmitted) {
                    setupFailed = !connectedAfterSave;
                    failureTime = millis();
                    if (setupFailed) ++failureCount;
                }
            }
            const bool connected = enabled && WiFi.status() == WL_CONNECTED;
            if (enabled && !requireSetup && !connected && !manager.getConfigPortalActive() &&
                uint32_t(millis() - attemptTime) > 15000 && dashboardHasSavedWifi()) {
                attemptTime = millis(); WiFi.begin();
            }
            Status status{};
            status.connected = connected;
            const auto wifiMode = WiFi.getMode();
            status.portal = manager.getConfigPortalActive() &&
                (wifiMode == WIFI_AP || wifiMode == WIFI_AP_STA);
            status.resetsCompleted = resetsCompleted;
            if (status.portal && !connected && setupFailed && uint32_t(millis() - failureTime) < 4000)
                status.setupFailure = failureCount;
            String message = !enabled ? "Wi-Fi not used" : status.portal ? "Wi-Fi setup is open" :
                connected ? WiFi.localIP().toString() : requireSetup ? "Wi-Fi setup unavailable" : dashboardHasSavedWifi() ?
                "Wi-Fi disconnected / retrying" : "GT7 Wi-Fi not configured";
            message.toCharArray(status.message, sizeof(status.message));
            xQueueOverwrite(statuses, &status);
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
};
