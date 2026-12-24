#include "meshboost/BootGuard.h"
#include "configuration.h"

#if defined(ARCH_ESP32) && !MESHTASTIC_EXCLUDE_MESHBOOST

#include "FSCommon.h"
#include "SPILock.h"
#include "concurrency/LockGuard.h"
#include <esp_attr.h>
#include <esp_partition.h>
#include <esp_system.h>

namespace meshboost
{

namespace
{
constexpr const char *PREFS = "/prefs";
constexpr const char *PREFS_ASIDE = "/prefs.crashed";

RTC_NOINIT_ATTR BootGuard guard;
BootGuard::Action action = BootGuard::Action::None;

bool exists(const char *path)
{
    concurrency::LockGuard g(spiLock);
    return FSCom.exists(path);
}

void remove(const char *path)
{
    concurrency::LockGuard g(spiLock);
    rmDir(path);
}

bool lastRunCrashed()
{
    const esp_reset_reason_t reason = esp_reset_reason();
    return reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT;
}
} // namespace

void bootGuardBeforeMount()
{
    action = guard.begin(lastRunCrashed());
    if (guard.crashes)
        LOG_WARN("MeshBoost: %u crashes in a row during startup", guard.crashes);
    if (action != BootGuard::Action::FormatStorage)
        return;
    LOG_ERROR("MeshBoost: storage crashes the node, formatting it");
    // Without its superblock (blocks 0 and 1) the mount fails, and then formats the partition.
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "spiffs");
    if (part)
        esp_partition_erase_range(part, 0, 2 * part->erase_size);
}

void bootGuardAfterMount()
{
    guard.mounted();
    if (action == BootGuard::Action::SetSettingsAside && exists(PREFS)) {
        LOG_ERROR("MeshBoost: starting without the saved settings, they are kept in %s", PREFS_ASIDE);
        remove(PREFS_ASIDE);
        renameFile(PREFS, PREFS_ASIDE);
    } else if (action == BootGuard::Action::PutSettingsBack && exists(PREFS_ASIDE)) {
        LOG_ERROR("MeshBoost: the settings don't cause the crashes, putting them back");
        remove(PREFS);
        renameFile(PREFS_ASIDE, PREFS);
    }
}

void bootGuardStable()
{
    guard.stable();
}

} // namespace meshboost

#else

namespace meshboost
{
void bootGuardBeforeMount() {}
void bootGuardAfterMount() {}
void bootGuardStable() {}
} // namespace meshboost

#endif
