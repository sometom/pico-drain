#pragma once

#include <cstdint>

namespace logger {

class WifiManager {
public:
    bool init();
    void poll();
    bool is_connected() const;

private:
    enum class State {
        Disconnected,
        Connecting,
        Connected
    };

    State    state_            = State::Disconnected;
    uint32_t attempt_start_ms_ = 0;
    uint32_t next_retry_ms_    = 0;
    uint32_t backoff_ms_       = 5000;
    bool     initialized_      = false;
};

} // namespace logger
