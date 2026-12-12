// See coop_config.h.
#include "coop/coop_config.h"

#include "coop/coop_keys.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace vcs::coop
{
    namespace
    {
        std::string trimmed(std::string s)
        {
            while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t'))
                s.pop_back();
            size_t i = 0;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
                ++i;
            return s.substr(i);
        }

        int toInt(const std::string &s, int fallback)
        {
            if (s.empty())
                return fallback;
            char *end = nullptr;
            const long v = std::strtol(s.c_str(), &end, 10);
            return end && *end == 0 ? static_cast<int>(v) : fallback;
        }

        // "--key value", "--key=value" or a bare "--key" (present, no value); the value stays text (a name can
        // hold spaces, an address can hold most things)
        void argPair(const std::vector<std::string> &args, const char *name, bool &present, std::string &value)
        {
            const std::string prefix = std::string(name) + "=";
            for (size_t i = 0; i < args.size(); ++i)
            {
                if (args[i] == name)
                {
                    present = true;
                    if (i + 1 < args.size() && args[i + 1][0] != '-')
                        value = args[i + 1];
                }
                else if (args[i].rfind(prefix, 0) == 0)
                {
                    present = true;
                    value = args[i].substr(prefix.size());
                }
            }
        }
    }

    std::string Config::describe() const
    {
        char buffer[256];
        if (mode == Mode::Host)
            std::snprintf(buffer, sizeof buffer, "host, port %u, name '%s', outfit %u", port, name.c_str(), outfit);
        else if (mode == Mode::Join)
            std::snprintf(buffer, sizeof buffer, "join %s:%u, name '%s', outfit %u", address.c_str(), port, name.c_str(), outfit);
        else
            std::snprintf(buffer, sizeof buffer, "off");
        return buffer;
    }

    Config readConfig(const std::vector<std::string> &args,
                      const std::function<std::string(const char *)> &ini,
                      const std::function<const char *(const char *)> &env)
    {
        Config c;

        // 1. the command line
        bool hostArg = false, joinArg = false, havePort = false, haveName = false, haveOutfit = false;
        std::string joinAddress, portText, nameText, outfitText;
        argPair(args, kArgJoin, joinArg, joinAddress);
        if (std::find(args.begin(), args.end(), kArgHost) != args.end())
            hostArg = true;
        argPair(args, kArgPort, havePort, portText);
        argPair(args, kArgName, haveName, nameText);
        argPair(args, kArgOutfit, haveOutfit, outfitText);
        if (hostArg)
            c.mode = Mode::Host;
        else if (joinArg)
        {
            c.mode = Mode::Join;
            c.address = trimmed(joinAddress);
        }

        // 2. the environment
        if (c.mode == Mode::Off && env)
        {
            if (const char *host = env("VCS_COOP_HOST"); host && *host == '1')
                c.mode = Mode::Host;
            else if (const char *join = env("VCS_COOP_JOIN"); join && *join)
            {
                c.mode = Mode::Join;
                c.address = trimmed(join);
            }
        }
        if (c.mode != Mode::Off)
        {
            if (env)
            {
                if (const char *p = env("VCS_COOP_PORT"); p && *p)
                    portText = p;
                if (const char *n = env("VCS_COOP_NAME"); n && *n)
                    nameText = n;
                if (const char *o = env("VCS_COOP_OUTFIT"); o && *o)
                    outfitText = o;
            }
        }

        // 3. vcs.ini (only when the command line / environment said nothing)
        if (c.mode == Mode::Off && ini)
        {
            const std::string enabled = ini(kIniEnabled);
            if (enabled == "1" || enabled == "true" || enabled == "yes")
            {
                const std::string host = ini(kIniHost);
                if (host == "1")
                    c.mode = Mode::Host;
                else
                {
                    c.mode = Mode::Join;
                    c.address = trimmed(ini(kIniAddress));
                }
            }
            if (c.mode != Mode::Off)
            {
                portText = ini(kIniPort);
                nameText = ini(kIniName);
                outfitText = ini(kIniOutfit);
                c.radius = std::max(50.0f, std::min(600.0f, static_cast<float>(toInt(ini(kIniRadius), 250))));
            }
        }

        if (!portText.empty())
        {
            const int port = toInt(portText, c.port);
            if (port >= 1024 && port <= 65535)
                c.port = static_cast<uint16_t>(port);
        }
        if (!nameText.empty())
        {
            c.name = trimmed(nameText).substr(0, 16);
        }
        if (!outfitText.empty())
        {
            const int outfit = toInt(outfitText, 0);
            c.outfit = outfit >= 0 && outfit <= 4095 ? static_cast<uint16_t>(outfit) : 0;
        }
        if (c.mode == Mode::Join && c.address.empty())
            c.mode = Mode::Off; // nothing to join
        if (c.name.empty())
            c.name = "Player";
        return c;
    }
}
