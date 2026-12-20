#pragma once
// Tailnet membership through MicroLink (unofficial Tailscale client) plus a tiny
// UDP command service on the device's tailnet address that drives WolService:
//   "wake"         wake the first wakeable host
//   "wake NAME"    wake that host
//   "status"       one line per host: name, online/offline, last result
//   "sense"                  Wi-Fi sensing status
//   "sense on IP [HZ [PORT]]" stream CSI to a RuView server on the LAN
//   "sense off"
//   "help"
// Who may send commands is decided by your tailnet's ACLs.

#include <cstddef>
#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sdkconfig.h"
#include "sinkhole/rtos.hpp"
#include "sinkhole/sensing.hpp"
#include "sinkhole/wol.hpp"

namespace sinkhole {

class Tailnet {
public:
    Tailnet(WolService& wol, Sensing& sensing) : wol_(wol), sensing_(sensing) {}

    void begin();                  // starts the worker task (MicroLink waits for the uplink)
    void uplink(bool connected);   // from the Wi-Fi listener: non-blocking

    struct Cmd {
        uint32_t ip;
        uint16_t port;
        uint16_t len;
        char text[64];
    };

private:
    static void taskEntry(void* arg);
    void run();
    void startMicrolink();
    void handle(const Cmd& c);
    size_t status(char* out, size_t cap);
    size_t sense(char* arg, char* out, size_t cap);

    WolService& wol_;
    Sensing& sensing_;
#if CONFIG_TAILNET_ENABLE
    StaticTask<6144> task_;  // only when built in: 6 KB of internal RAM
#endif
    QueueHandle_t q_ = nullptr;
    volatile bool up_ = false;
    volatile bool rebind_ = false;
    bool everUp_ = false;
    void* ml_ = nullptr;     // microlink_t*
    void* sock_ = nullptr;   // microlink_udp_socket_t*
};

}  // namespace sinkhole
