#pragma once
#include <stdint.h>

namespace meshboost
{

// Gets a node out of a crash loop its saved settings cause. Lives in memory that survives a crash but not power-off.
struct BootGuard {
    enum class Phase : uint8_t { Mounting, Starting, Running }; // how far the last boot got
    enum class Tried : uint8_t { Nothing, WithoutSettings, Everything };
    enum class Action : uint8_t { None, FormatStorage, SetSettingsAside, PutSettingsBack };

    static constexpr uint32_t MAGIC = 0x4d424733; // "MBG3"
    static constexpr uint8_t CRASH_LIMIT = 5;
    static constexpr uint32_t STABLE_AFTER_MS = 60UL * 1000UL;

    uint32_t magic;
    Phase phase;
    Tried tried;
    uint8_t crashes; // in a row, none of them after a stable run

    // At boot, before the filesystem is mounted. `crashed`: the last run ended in a panic or watchdog reset.
    Action begin(bool crashed)
    {
        if (magic != MAGIC) {
            *this = BootGuard{MAGIC, Phase::Mounting, Tried::Nothing, 0};
            return Action::None;
        }
        const Phase reached = phase;
        phase = Phase::Mounting;
        if (!crashed || reached == Phase::Running) {
            crashes = 0;
            return Action::None;
        }
        if (++crashes < CRASH_LIMIT)
            return Action::None;
        crashes = 0;
        if (reached == Phase::Mounting)
            return Action::FormatStorage;
        switch (tried) {
        case Tried::Nothing:
            tried = Tried::WithoutSettings;
            return Action::SetSettingsAside;
        case Tried::WithoutSettings: // the settings weren't the cause
            tried = Tried::Everything;
            return Action::PutSettingsBack;
        default:
            return Action::None;
        }
    }

    void mounted() { phase = Phase::Starting; }

    // Up for STABLE_AFTER_MS: whatever settings are in use now are good.
    void stable()
    {
        phase = Phase::Running;
        tried = Tried::Nothing;
        crashes = 0;
    }
};

// Around fsInit() in setup(), and once the node has been up for STABLE_AFTER_MS.
void bootGuardBeforeMount();
void bootGuardAfterMount();
void bootGuardStable();

} // namespace meshboost
