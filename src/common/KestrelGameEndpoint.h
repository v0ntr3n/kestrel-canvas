#pragma once
// Header-only C++20 helper for resolving KESTREL_GAME_HOST / KESTREL_GAME_PORT
// and deciding whether they were explicitly supplied (CLI or pre-existing env)
// so compile-time defaults never unconditionally overwrite process env vars.

#include <cstdlib>
#include <string>
#include <string_view>

namespace gclient::common {

struct GameEndpointResolution {
    std::string gameHost;
    int         gamePort          = 0;
    bool        explicitGameHost  = false;
    bool        explicitGamePort  = false;
    bool        exportGameHostEnv = false;
    bool        exportGamePortEnv = false;
};

inline bool parseTcpPort(std::string_view text, int& outValue) noexcept {
    if (text.empty()) return false;
    std::string tmp(text);
    char* endPtr = nullptr;
    const long parsed = std::strtol(tmp.c_str(), &endPtr, 10);
    if (endPtr == tmp.c_str() || *endPtr != '\0' || parsed < 1 || parsed > 65535) return false;
    outValue = static_cast<int>(parsed);
    return true;
}

inline GameEndpointResolution resolveGameEndpointConfig(
    std::string_view envHost,
    std::string_view envPort,
    std::string_view cliHost,
    bool             hasCliHost,
    std::string_view cliPort,
    bool             hasCliPort,
    std::string_view defaultHost = {},
    int              defaultPort = 0) {
    GameEndpointResolution out;

    if (!envHost.empty()) {
        out.gameHost.assign(envHost);
        out.explicitGameHost = true;
    } else if (!defaultHost.empty()) {
        out.gameHost.assign(defaultHost);
    }

    int parsedPort = 0;
    if (!envPort.empty() && parseTcpPort(envPort, parsedPort)) {
        out.gamePort         = parsedPort;
        out.explicitGamePort = true;
    } else if (defaultPort >= 1 && defaultPort <= 65535) {
        out.gamePort = defaultPort;
    }

    if (hasCliHost) {
        out.gameHost.assign(cliHost);
        out.explicitGameHost = !out.gameHost.empty();
    }
    if (hasCliPort && parseTcpPort(cliPort, parsedPort)) {
        out.gamePort         = parsedPort;
        out.explicitGamePort = true;
    }

    out.exportGameHostEnv = out.explicitGameHost && !out.gameHost.empty();
    out.exportGamePortEnv = out.explicitGamePort && out.gamePort > 0;
    return out;
}

} // namespace gclient::common
