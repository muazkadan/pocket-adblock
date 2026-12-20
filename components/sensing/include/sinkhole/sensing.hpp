#pragma once
// RuView Wi-Fi sensing: streams CSI (channel state information) to a RuView
// sensing server on the LAN as ADR-018 frames (magic 0xC5110001, UDP).
//
// Off until turned on ("sense on IP [HZ]" over the tailnet), kept in NVS.
// Safe mode only, so the DNS service is not put at risk:
//   - no promiscuous capture and no channel hopping: the station stays
//     associated on its channel;
//   - CSI comes from the router's replies to a steady ping (10-50 Hz) and is
//     filtered to frames from the router's BSSID;
//   - the Wi-Fi callback only copies into a small queue; a low-priority task
//     sends; a full queue drops frames;
//   - the radio is kept awake while on (modem sleep starves CSI);
//   - it turns itself off when free internal RAM drops below
//     CONFIG_SENSING_MIN_FREE_INTERNAL_KB, and stays off until turned on again.

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sdkconfig.h"
#include "sinkhole/rtos.hpp"
#include "sinkhole/wifi_manager.hpp"

#if CONFIG_SENSING_ENABLE
#define SENSING_DEFAULT_HZ CONFIG_SENSING_DEFAULT_HZ
#define CONFIG_SENSING_ENABLE_OR_0 true
#else
#define CONFIG_SENSING_ENABLE_OR_0 false
#define SENSING_DEFAULT_HZ 20
#endif

namespace sinkhole {

class Sensing {
public:
    explicit Sensing(WifiManager& wifi) : wifi_(wifi) {}

    void begin();                 // loads the setting, starts the task
    void uplink(bool connected);  // from the Wi-Fi listener: non-blocking

    // Any task. ip: network order, must be on the station's subnet.
    esp_err_t turnOn(uint32_t ip, uint16_t port, uint8_t hz);
    void turnOff();
    size_t status(char* out, size_t cap) const;
    bool compiledIn() const;

    static constexpr size_t kSlotBytes = 20 + 640;  // header + I/Q (S3 HT20: <= 612)
    void onCsi(const void* info);  // Wi-Fi task: wifi_csi_info_t*

    struct Frame {
        uint16_t len;
        uint8_t data[kSlotBytes];
    };

private:
    struct Stored {
        uint8_t version;
        uint8_t on;
        uint8_t hz;
        uint8_t nodeId;
        uint32_t ip;
        uint16_t port;
        uint16_t pad;
    };

    static void taskEntry(void* arg);
    void run();
    void start();  // task only
    void stop();   // task only
    void save();

    WifiManager& wifi_;
#if CONFIG_SENSING_ENABLE  // ~6 KB of internal RAM, only when built in
    StaticTask<3584> task_;
    StaticQueue_t qBuf_{};
    uint8_t qStorage_[3 * sizeof(Frame)]{};
#endif
    QueueHandle_t q_ = nullptr;

    Stored cfg_{1, 0, SENSING_DEFAULT_HZ, 1, 0, 5005, 0};
    std::atomic<bool> want_{false};
    std::atomic<bool> up_{false};
    std::atomic<bool> dirty_{true};
    std::atomic<bool> restart_{false};
    mutable Mutex mu_;  // cfg_
    bool running_ = false;  // task only
    uint32_t lastTry_ = 0;  // task only, uptime s
    void* ping_ = nullptr;  // esp_ping_handle_t, task only
    int sock_ = -1;         // task only

    // Read by the Wi-Fi callback.
    uint8_t bssid_[6]{};
    std::atomic<int64_t> lastUs_{0};
    std::atomic<uint32_t> seq_{0};

    // Counters for "sense".
    std::atomic<uint32_t> cbFrames_{0}, sent_{0}, dropped_{0}, sendFail_{0}, foreign_{0};
    std::atomic<int8_t> lastRssi_{0};
    std::atomic<uint16_t> lastSub_{0};
    std::atomic<uint32_t> minFreeKb_{0};
    char lastStop_[48] = "";
};

}  // namespace sinkhole
