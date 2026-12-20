#include "sinkhole/tailnet.hpp"

#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "lwip/inet.h"
#include "microlink.h"

namespace sinkhole {

#if CONFIG_TAILNET_ENABLE

namespace {
constexpr const char* TAG = "tailnet";
constexpr uint32_t kLoginLogEveryS = 60;

const char* stateName(microlink_state_t s)
{
    switch (s) {
    case ML_STATE_IDLE: return "idle";
    case ML_STATE_WIFI_WAIT: return "waiting for Wi-Fi";
    case ML_STATE_CONNECTING: return "connecting";
    case ML_STATE_REGISTERING: return "registering";
    case ML_STATE_CONNECTED: return "connected";
    case ML_STATE_RECONNECTING: return "reconnecting";
    case ML_STATE_ERROR: return "error";
    case ML_STATE_AUTH_FAILED: return "auth failed";
    case ML_STATE_NEEDS_LOGIN: return "needs login";
    default: return "?";
    }
}

void onState(microlink_t* ml, microlink_state_t state, void*)
{
    if (state == ML_STATE_CONNECTED) {
        char ip[16];
        microlink_ip_to_str(microlink_get_vpn_ip(ml), ip);
        ESP_LOGI(TAG, "connected: %s (%s), commands on UDP %d", CONFIG_TAILNET_HOSTNAME, ip,
                 CONFIG_TAILNET_CMD_PORT);
    } else if (state == ML_STATE_AUTH_FAILED) {
        ESP_LOGE(TAG, "auth failed: the node key expired or was removed. Disable key expiry "
                      "for this device in the Tailscale admin console, or reflash with a new key");
    } else {
        ESP_LOGI(TAG, "state: %s", stateName(state));
    }
}

// MicroLink's RX task: only copy and queue; the work (TCP probes) blocks.
void onRx(microlink_udp_socket_t*, uint32_t ip, uint16_t port, const uint8_t* data, size_t len, void* ctx)
{
    auto* q = static_cast<QueueHandle_t>(ctx);
    Tailnet::Cmd c{};
    c.ip = ip;
    c.port = port;
    c.len = static_cast<uint16_t>(len < sizeof(c.text) - 1 ? len : sizeof(c.text) - 1);
    memcpy(c.text, data, c.len);
    c.text[c.len] = '\0';
    xQueueSend(q, &c, 0);  // full: drop (the sender can retry)
}

// Lowercase verb, trimmed argument.
void split(char* text, char*& verb, char*& arg)
{
    char* p = text;
    while (*p && isspace(static_cast<unsigned char>(*p))) p++;
    verb = p;
    while (*p && !isspace(static_cast<unsigned char>(*p))) {
        *p = static_cast<char>(tolower(static_cast<unsigned char>(*p)));
        p++;
    }
    if (*p) *p++ = '\0';
    while (*p && isspace(static_cast<unsigned char>(*p))) p++;
    arg = p;
    char* end = arg + strlen(arg);
    while (end > arg && isspace(static_cast<unsigned char>(end[-1]))) *--end = '\0';
}
}  // namespace

void Tailnet::begin()
{
#if CONFIG_TAILNET_ENABLE
    q_ = xQueueCreate(4, sizeof(Cmd));
    if (!q_ || !task_.start("tailnet", &Tailnet::taskEntry, this, 4)) ESP_LOGE(TAG, "task start failed");
#endif
}

void Tailnet::uplink(bool connected)
{
    if (connected && up_ == false && everUp_) rebind_ = true;
    up_ = connected;
    task_.notify();
}

void Tailnet::taskEntry(void* arg)
{
    static_cast<Tailnet*>(arg)->run();
}

void Tailnet::startMicrolink()
{
    microlink_config_t cfg{};
    cfg.auth_key = CONFIG_TAILNET_AUTH_KEY[0] ? CONFIG_TAILNET_AUTH_KEY : nullptr;
    cfg.device_name = CONFIG_TAILNET_HOSTNAME;
    cfg.max_peers = 0;  // CONFIG_ML_MAX_PEERS
    auto* ml = microlink_init(&cfg);
    if (!ml) {
        ESP_LOGE(TAG, "microlink_init failed (out of memory?)");
        return;
    }
    microlink_set_state_callback(ml, onState, nullptr);
    if (microlink_start(ml) != ESP_OK) {
        ESP_LOGE(TAG, "microlink_start failed");
        microlink_destroy(ml);
        return;
    }
    ml_ = ml;
    ESP_LOGI(TAG, "joining the tailnet as %s%s", CONFIG_TAILNET_HOSTNAME,
             cfg.auth_key ? "" : " (interactive login)");
}

void Tailnet::run()
{
    uint32_t lastLoginLog = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        if (!ml_ && up_) {
            everUp_ = true;
            startMicrolink();
        }
        auto* ml = static_cast<microlink_t*>(ml_);
        if (!ml) continue;

        if (rebind_ && up_) {
            rebind_ = false;
            ESP_LOGI(TAG, "uplink back: rebinding");
            microlink_rebind(ml);
        }

        const microlink_state_t st = microlink_get_state(ml);
        if (st == ML_STATE_NEEDS_LOGIN) {
            const uint32_t now = uptimeSeconds();
            if (!lastLoginLog || now - lastLoginLog >= kLoginLogEveryS) {
                lastLoginLog = now;
                std::array<char, MICROLINK_AUTH_URL_MAX> url{};
                if (microlink_get_auth_url(ml, url.data(), url.size()) == ESP_OK && url[0])
                    ESP_LOGW(TAG, "LOG IN to add this device to your tailnet: %s", url.data());
            }
        }

        if (!sock_ && microlink_is_connected(ml)) {
            auto* s = microlink_udp_create(ml, CONFIG_TAILNET_CMD_PORT);
            if (s && microlink_udp_set_rx_callback(s, onRx, q_) == ESP_OK) {
                sock_ = s;
            } else if (s) {
                microlink_udp_close(s);
            }
        }

        Cmd c;
        while (q_ && xQueueReceive(q_, &c, 0) == pdTRUE) handle(c);
    }
}

size_t Tailnet::status(char* out, size_t cap)
{
    static std::array<WolHostState, WolService::kCapacity> hosts;  // tailnet task only
    const size_t n = wol_.list(hosts.data(), hosts.size());
    size_t used = 0;
    if (n == 0) return snprintf(out, cap, "no Wake-on-LAN hosts: add one in the web UI\n");
    for (size_t i = 0; i < n && used < cap; i++) {
        const auto& h = hosts[i];
        const int w = snprintf(out + used, cap - used, "%s: %s%s%s%s\n", h.host.name,
                               !h.known ? "unknown" : h.online ? "online" : "offline",
                               h.waking ? " (waking)" : "", h.result[0] ? ", " : "", h.result);
        if (w < 0) break;
        used += static_cast<size_t>(w);
    }
    return used < cap ? used : cap - 1;
}

// "sense", "sense off", "sense on 192.168.1.120 [20 [5005]]"
size_t Tailnet::sense(char* arg, char* out, size_t cap)
{
    char* sub;
    char* rest;
    split(arg, sub, rest);
    if (!*sub) return sensing_.status(out, cap);
    if (strcmp(sub, "off") == 0) {
        sensing_.turnOff();
        ESP_LOGI(TAG, "sensing off (tailnet command)");
        return snprintf(out, cap, "sensing: off\n");
    }
    if (strcmp(sub, "on") != 0) return snprintf(out, cap, "usage: sense | sense on IP [HZ [PORT]] | sense off\n");
    char ipText[16] = "";
    unsigned hz = SENSING_DEFAULT_HZ;
    unsigned port = 5005;
    if (sscanf(rest, "%15s %u %u", ipText, &hz, &port) < 1)
        return snprintf(out, cap, "usage: sense on IP [HZ [PORT]], e.g. sense on 192.168.1.120 20\n");
    in_addr a{};
    if (!inet_aton(ipText, &a)) return snprintf(out, cap, "not an IPv4 address: %s\n", ipText);
    if (port == 0 || port > 65535) return snprintf(out, cap, "port must be 1-65535\n");
    const esp_err_t err = sensing_.turnOn(a.s_addr, static_cast<uint16_t>(port), static_cast<uint8_t>(hz > 255 ? 0 : hz));
    if (err == ESP_ERR_NOT_SUPPORTED) return snprintf(out, cap, "sensing: not built into this firmware\n");
    if (err == ESP_ERR_INVALID_STATE) return snprintf(out, cap, "sensing: no Wi-Fi address yet, try again\n");
    if (err == ESP_ERR_INVALID_ARG) return snprintf(out, cap, "sensing: %s is not another device on the home network\n", ipText);
    if (err == ESP_ERR_INVALID_SIZE) return snprintf(out, cap, "sensing: rate must be 10-50 Hz\n");
    ESP_LOGI(TAG, "sensing on to %s:%u at %u Hz (tailnet command)", ipText, port, hz);
    return snprintf(out, cap, "sensing: on, to %s:%u at %u Hz\n", ipText, port, hz);
}

void Tailnet::handle(const Cmd& in)
{
    Cmd c = in;
    char* verb;
    char* arg;
    split(c.text, verb, arg);
    std::array<char, 1024> reply{};
    size_t len = 0;

    if (strcmp(verb, "wake") == 0) {
        std::array<char, sizeof(WolHost::name)> name{};
        if (*arg) {
            strlcpy(name.data(), arg, name.size());
        } else {  // first host that can be woken
            WolHost h;
            for (size_t i = 0; wol_.hostAt(i, h); i++) {
                if (!watchOnly(h)) {
                    strlcpy(name.data(), h.name, name.size());
                    break;
                }
            }
        }
        if (!name[0]) {
            len = snprintf(reply.data(), reply.size(), "no host to wake: add one in the web UI\n");
        } else {
            bool verifying = false;
            const esp_err_t err = wol_.wakeAndVerify(name.data(), &verifying);
            const char* what = err == ESP_OK ? (verifying ? "waking, checking until it answers" : "magic packet sent")
                               : err == ESP_ERR_INVALID_STATE ? "already online"
                               : err == ESP_ERR_NOT_FOUND     ? "no such host"
                               : err == ESP_ERR_NOT_SUPPORTED ? "watch-only host (no MAC)"
                                                              : esp_err_to_name(err);
            len = snprintf(reply.data(), reply.size(), "%s: %s\n", name.data(), what);
        }
        char ip[16];
        microlink_ip_to_str(in.ip, ip);
        ESP_LOGI(TAG, "wake %s from %s: %s", name[0] ? name.data() : "-", ip, reply.data());
    } else if (strcmp(verb, "status") == 0) {
        len = status(reply.data(), reply.size());
    } else if (strcmp(verb, "sense") == 0) {
        len = sense(arg, reply.data(), reply.size());
    } else {
        len = snprintf(reply.data(), reply.size(),
                       "commands: wake | wake NAME | status | sense | sense on IP [HZ [PORT]] | sense off | help\n");
    }
    if (len >= reply.size()) len = reply.size() - 1;
    if (sock_) microlink_udp_send(static_cast<microlink_udp_socket_t*>(sock_), in.ip, in.port, reply.data(), len);
}

#else  // !CONFIG_TAILNET_ENABLE: no MicroLink, no task, nothing to do

void Tailnet::begin() {}
void Tailnet::uplink(bool) {}

#endif  // CONFIG_TAILNET_ENABLE

}  // namespace sinkhole
