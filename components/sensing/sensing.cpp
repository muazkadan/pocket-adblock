#include "sinkhole/sensing.hpp"

#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "ping/ping_sock.h"
#include "sinkhole/config.hpp"
#include "sinkhole/power.hpp"

namespace sinkhole {

namespace {
constexpr const char* TAG = "sensing";
constexpr const char* kKey = "sensing";
constexpr uint32_t kMagic = 0xC5110001u;  // RuView ADR-018 raw CSI frame
constexpr size_t kHeader = 20;

#if CONFIG_SENSING_ENABLE
constexpr uint32_t kMinFreeBytes = CONFIG_SENSING_MIN_FREE_INTERNAL_KB * 1024u;
#else
constexpr uint32_t kMinFreeBytes = 0;
#endif

uint32_t freeInternal()
{
    return static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

uint32_t channelMhz(uint8_t ch)
{
    if (ch >= 1 && ch <= 13) return 2412 + (ch - 1) * 5;
    if (ch == 14) return 2484;
    if (ch >= 36 && ch <= 177) return 5000 + ch * 5;
    return 0;
}

void pingNoop(esp_ping_handle_t, void*) {}

#if CONFIG_SENSING_ENABLE
void csiTrampoline(void* ctx, wifi_csi_info_t* info)
{
    static_cast<Sensing*>(ctx)->onCsi(info);
}
#endif
}  // namespace

bool Sensing::compiledIn() const
{
    return CONFIG_SENSING_ENABLE_OR_0;
}

void Sensing::begin()
{
#if CONFIG_SENSING_ENABLE
    Stored s{};
    size_t n = 0;
    if (nvs::loadBlob(kKey, &s, sizeof(s), &n) == ESP_OK && n == sizeof(s) && s.version == 1) {
        if (s.hz < 10 || s.hz > 50) s.hz = SENSING_DEFAULT_HZ;
        cfg_ = s;
    }
    want_ = cfg_.on != 0;
    q_ = xQueueCreateStatic(3, sizeof(Frame), qStorage_, &qBuf_);
    minFreeKb_ = freeInternal() / 1024;
    // Priority 2: below DNS, Wi-Fi, lwIP and the tailnet task.
    if (!q_ || !task_.start("sensing", &Sensing::taskEntry, this, 2)) {
        ESP_LOGE(TAG, "task start failed");
        return;
    }
    ESP_LOGI(TAG, "built in, %s", want_ ? "on" : "off (turn on with the tailnet command \"sense on IP\")");
#endif
}

void Sensing::uplink(bool connected)
{
    up_ = connected;
    dirty_ = true;
#if CONFIG_SENSING_ENABLE
    task_.notify();
#endif
}

esp_err_t Sensing::turnOn(uint32_t ip, uint16_t port, uint8_t hz)
{
#if CONFIG_SENSING_ENABLE
    const uint32_t me = wifi_.staIp();
    const uint32_t mask = wifi_.staNetmask();
    if (!me || !mask) return ESP_ERR_INVALID_STATE;
    // LAN only: the stream never leaves the home network.
    if ((ip & mask) != (me & mask) || ip == me) return ESP_ERR_INVALID_ARG;
    if (hz < 10 || hz > 50) return ESP_ERR_INVALID_SIZE;
    {
        LockGuard g(mu_);
        cfg_.ip = ip;
        cfg_.port = port ? port : 5005;
        cfg_.hz = hz;
        cfg_.on = 1;
    }
    lastStop_[0] = '\0';
    want_ = true;
    restart_ = true;
    dirty_ = true;
    save();
    task_.notify();
    return ESP_OK;
#else
    (void)ip;
    (void)port;
    (void)hz;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void Sensing::turnOff()
{
    {
        LockGuard g(mu_);
        cfg_.on = 0;
    }
    want_ = false;
    dirty_ = true;
    save();
#if CONFIG_SENSING_ENABLE
    task_.notify();
#endif
}

void Sensing::save()
{
#if CONFIG_SENSING_ENABLE
    Stored s;
    {
        LockGuard g(mu_);
        s = cfg_;
    }
    if (nvs::saveBlob(kKey, &s, sizeof(s)) != ESP_OK) ESP_LOGW(TAG, "setting not saved");
#endif
}

void Sensing::taskEntry(void* arg)
{
    static_cast<Sensing*>(arg)->run();
}

void Sensing::run()
{
#if CONFIG_SENSING_ENABLE
    Frame f;
    for (;;) {
        // Frames arrive at <= 50 Hz; the 1 s timeout runs the checks below
        // even when none do.
        const bool got = xQueueReceive(q_, &f, pdMS_TO_TICKS(1000)) == pdTRUE;
        ulTaskNotifyTake(pdTRUE, 0);
        const bool changed = dirty_.exchange(false);
        const bool should = want_ && up_ && !wifi_.ethernet();
        if (running_ && (!should || restart_.exchange(false))) stop();
        // Not started yet (no association or gateway): retry every 10 s.
        const uint32_t now = uptimeSeconds();
        if (!running_ && should && (changed || now - lastTry_ >= 10)) {
            lastTry_ = now;
            restart_ = false;
            start();
        }

        const uint32_t freeB = freeInternal();
        if (freeB / 1024 < minFreeKb_) minFreeKb_ = freeB / 1024;
        if (running_ && freeB < kMinFreeBytes) {
            snprintf(lastStop_, sizeof(lastStop_), "low internal RAM (%u KB free)",
                     static_cast<unsigned>(freeB / 1024));
            ESP_LOGW(TAG, "turning off: %s", lastStop_);
            stop();
            {
                LockGuard g(mu_);
                cfg_.on = 0;
            }
            want_ = false;
            save();
            continue;
        }

        if (!got || !running_ || sock_ < 0) continue;
        sockaddr_in to{};
        to.sin_family = AF_INET;
        {
            LockGuard g(mu_);
            to.sin_port = htons(cfg_.port);
            to.sin_addr.s_addr = cfg_.ip;
        }
        if (sendto(sock_, f.data, f.len, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&to), sizeof(to)) > 0) sent_++;
        else sendFail_++;
    }
#endif
}

void Sensing::start()
{
#if CONFIG_SENSING_ENABLE
    wifi_ap_record_t ap{};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        ESP_LOGW(TAG, "not associated: waiting");
        return;
    }
    memcpy(bssid_, ap.bssid, sizeof(bssid_));
    const uint32_t gw = wifi_.gateway();
    if (!gw) {
        ESP_LOGW(TAG, "no gateway yet: waiting");
        return;
    }
    Stored c;
    {
        LockGuard g(mu_);
        c = cfg_;
    }

    sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock_ < 0) {
        ESP_LOGE(TAG, "no socket");
        return;
    }

    power::holdRadio(true);  // modem sleep starves CSI

    wifi_csi_config_t csi{};
    csi.lltf_en = true;
    csi.htltf_en = true;
    csi.stbc_htltf2_en = true;
    csi.ltf_merge_en = true;
    csi.channel_filter_en = false;
    csi.manu_scale = false;
    csi.shift = 0;
    esp_err_t err = esp_wifi_set_csi_config(&csi);
    if (err == ESP_OK) err = esp_wifi_set_csi_rx_cb(&csiTrampoline, this);
    if (err == ESP_OK) err = esp_wifi_set_csi(true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "CSI not enabled: %s", esp_err_to_name(err));
        snprintf(lastStop_, sizeof(lastStop_), "CSI error: %s", esp_err_to_name(err));
        esp_wifi_set_csi(false);
        power::holdRadio(false);
        close(sock_);
        sock_ = -1;
        {
            LockGuard g(mu_);
            cfg_.on = 0;
        }
        want_ = false;  // a driver error does not fix itself: stay off
        save();
        return;
    }

    // The router's echo replies are the CSI source (unicast OFDM frames from
    // the BSSID), so no promiscuous capture is needed.
    esp_ping_config_t pc = ESP_PING_DEFAULT_CONFIG();
    pc.target_addr.type = IPADDR_TYPE_V4;
    ip_2_ip4(&pc.target_addr)->addr = gw;
    pc.count = ESP_PING_COUNT_INFINITE;
    pc.interval_ms = 1000u / c.hz;
    pc.timeout_ms = 1000;
    pc.data_size = 16;
    pc.task_prio = 2;
    esp_ping_callbacks_t cbs{};
    cbs.on_ping_success = pingNoop;
    cbs.on_ping_timeout = pingNoop;
    cbs.on_ping_end = pingNoop;
    esp_ping_handle_t h = nullptr;
    if (esp_ping_new_session(&pc, &cbs, &h) == ESP_OK && h) {
        esp_ping_start(h);
        ping_ = h;
    } else {
        ESP_LOGW(TAG, "ping session failed: CSI only from beacons and other traffic");
    }

    running_ = true;
    char ip[16];
    inet_ntoa_r(*reinterpret_cast<const in_addr*>(&c.ip), ip, sizeof(ip));
    ESP_LOGI(TAG, "on: CSI to %s:%u at %u Hz, channel %u, free internal RAM %u KB", ip,
             static_cast<unsigned>(c.port), static_cast<unsigned>(c.hz), static_cast<unsigned>(ap.primary),
             static_cast<unsigned>(freeInternal() / 1024));
#endif
}

void Sensing::stop()
{
#if CONFIG_SENSING_ENABLE
    esp_wifi_set_csi(false);
    esp_wifi_set_csi_rx_cb(nullptr, nullptr);
    if (ping_) {
        auto h = static_cast<esp_ping_handle_t>(ping_);
        esp_ping_stop(h);
        esp_ping_delete_session(h);
        ping_ = nullptr;
    }
    if (sock_ >= 0) {
        close(sock_);
        sock_ = -1;
    }
    xQueueReset(q_);
    power::holdRadio(false);
    running_ = false;
    ESP_LOGI(TAG, "off");
#endif
}

// Wi-Fi task: filter, rate-gate, copy, queue. Never blocks.
void Sensing::onCsi(const void* p)
{
#if CONFIG_SENSING_ENABLE
    const auto* info = static_cast<const wifi_csi_info_t*>(p);
    if (!info || !info->buf || info->len <= 0) return;
    if (memcmp(info->mac, bssid_, 6) != 0) {
        foreign_++;
        return;
    }
    const int64_t now = esp_timer_get_time();
    // The ping sets the rate; this gate only stops bursts. Echo replies jitter
    // around the ping interval, so a gate equal to it dropped every early reply
    // and the next frame waited a whole interval (measured: 13.4 Hz at 20 Hz).
    // Allow 1.5x the configured rate, never more than 50 Hz.
    const int64_t hz = cfg_.hz ? cfg_.hz : 20;
    int64_t minGap = 1000000 * 2 / (hz * 3);
    if (minGap < 20000) minGap = 20000;
    if (now - lastUs_.load() < minGap) return;
    lastUs_ = now;
    cbFrames_++;

    const size_t iq = static_cast<size_t>(info->len);
    if (kHeader + iq > kSlotBytes) {
        dropped_++;
        return;
    }
    static Frame f;  // Wi-Fi task only; the queue copies it
    uint8_t* b = f.data;
    const uint16_t nSub = static_cast<uint16_t>(iq / 2);
    const uint32_t mhz = channelMhz(info->rx_ctrl.channel);
    const uint32_t seq = seq_++;
    memcpy(&b[0], &kMagic, 4);
    b[4] = cfg_.nodeId;
    b[5] = 1;  // antennas
    memcpy(&b[6], &nSub, 2);
    memcpy(&b[8], &mhz, 4);
    memcpy(&b[12], &seq, 4);
    b[16] = static_cast<uint8_t>(static_cast<int8_t>(info->rx_ctrl.rssi));
    b[17] = static_cast<uint8_t>(static_cast<int8_t>(info->rx_ctrl.noise_floor));
    b[18] = 0;
    b[19] = 0;
    memcpy(&b[kHeader], info->buf, iq);
    if (info->first_word_invalid) {
        memset(&b[kHeader], 0, iq < 4 ? iq : 4);
        b[19] |= 1u << 5;  // RuView: first word sanitized
    }
    f.len = static_cast<uint16_t>(kHeader + iq);
    lastRssi_ = static_cast<int8_t>(info->rx_ctrl.rssi);
    lastSub_ = nSub;
    if (xQueueSend(q_, &f, 0) != pdTRUE) dropped_++;
#else
    (void)p;
#endif
}

size_t Sensing::status(char* out, size_t cap) const
{
#if CONFIG_SENSING_ENABLE
    Stored c;
    {
        LockGuard g(mu_);
        c = cfg_;
    }
    char ip[16] = "-";
    if (c.ip) inet_ntoa_r(*reinterpret_cast<const in_addr*>(&c.ip), ip, sizeof(ip));
    const char* state = running_ ? "on" : want_ ? "on, waiting for Wi-Fi" : "off";
    int n = snprintf(out, cap,
                     "sensing: %s, to %s:%u at %u Hz\n"
                     "frames %u, sent %u, dropped %u, send errors %u, other senders %u\n"
                     "last rssi %d, subcarriers %u\n"
                     "free internal RAM %u KB (lowest %u KB, turns off below %u KB)\n",
                     state, ip, static_cast<unsigned>(c.port), static_cast<unsigned>(c.hz),
                     static_cast<unsigned>(cbFrames_.load()), static_cast<unsigned>(sent_.load()),
                     static_cast<unsigned>(dropped_.load()), static_cast<unsigned>(sendFail_.load()),
                     static_cast<unsigned>(foreign_.load()), static_cast<int>(lastRssi_.load()),
                     static_cast<unsigned>(lastSub_.load()), static_cast<unsigned>(freeInternal() / 1024),
                     static_cast<unsigned>(minFreeKb_.load()), static_cast<unsigned>(kMinFreeBytes / 1024));
    if (n > 0 && static_cast<size_t>(n) < cap && lastStop_[0])
        n += snprintf(out + n, cap - n, "last turned off by: %s\n", lastStop_);
    return n > 0 ? static_cast<size_t>(n) : 0;
#else
    return snprintf(out, cap, "sensing: not built into this firmware\n");
#endif
}

}  // namespace sinkhole
