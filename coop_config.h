// The co-op's start configuration: where it comes from and what the game does with it. Sources, first wins:
//   1. the command line (vcs.exe --coop-host | --coop-join <address> [--coop-port N] [--coop-name N] [--coop-outfit M])
//   2. environment variables (VCS_COOP_HOST / VCS_COOP_JOIN / VCS_COOP_PORT / VCS_COOP_NAME / VCS_COOP_OUTFIT)
//   3. vcs.ini text values (settings::state: coop.enabled / coop.host / coop.address / coop.port / coop.name /
//      coop.outfit / coop.radius - coop_keys.h), written by the co-op launcher
// Pure: the ini lookup comes in as a function, so tests run it without src/settings.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace vcs::coop
{
    enum class Mode
    {
        Off,
        Host,
        Join,
    };

    struct Config
    {
        Mode mode = Mode::Off;
        std::string address;          // join: the host's IP or hostname
        uint16_t port = 47020;        // kDefaultPort
        std::string name = "Player";  // up to 16 bytes on the wire
        uint16_t outfit = 0;          // ped model index; 0: as the player is
        float radius = 250.0f;        // how far around the host traffic is synced
        std::string describe() const; // for the log line at start-up
    };

    // `ini(key)` returns a vcs.ini text value ("" when absent); `env(name)` an environment variable ("" when absent).
    Config readConfig(const std::vector<std::string> &args,
                      const std::function<std::string(const char *)> &ini,
                      const std::function<const char *(const char *)> &env);
}
