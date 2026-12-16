#include "FactoryReset.h"
#include "config/NvsNamespaces.h"
#include "storage/FlashStore.h"
#include "storage/SDStore.h"
#include <esp_ota_ops.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <cstring>

namespace handheld {

namespace {

// Only the dual-boot image's app slot is ours alone; under a launcher the driver's Wi-Fi store is shared.
bool ownsWifiDriverStore() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    return running && !strcmp(running->label, "standalone");
}

bool ours(const nvs::Owned& owned, const char* key) {
    if (!owned.keys) return true;
    for (auto name = owned.keys; *name; ++name) if (!strcmp(*name, key)) return true;
    return false;
}

// Read-write opening creates an absent namespace, so probe read-only first.
esp_err_t erase(const nvs::Owned& owned) {
    nvs_handle_t handle;
    esp_err_t error = nvs_open(owned.name, NVS_READONLY, &handle);
    if (error == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (error != ESP_OK) return error;
    nvs_close(handle);
    if ((error = nvs_open(owned.name, NVS_READWRITE, &handle)) != ESP_OK) return error;
    if (!owned.keys) error = nvs_erase_all(handle);
    for (auto key = owned.keys; key && *key && error == ESP_OK; ++key)
        if ((error = nvs_erase_key(handle, *key)) == ESP_ERR_NVS_NOT_FOUND) error = ESP_OK;
    if (error == ESP_OK) error = nvs_commit(handle);
    nvs_close(handle);
    return error;
}

bool erased(const nvs::Owned& owned) {
    nvs_handle_t handle;
    const esp_err_t error = nvs_open(owned.name, NVS_READONLY, &handle);
    if (error == ESP_ERR_NVS_NOT_FOUND) return true;
    if (error != ESP_OK) return false;
    size_t used = 1;
    const bool counted = nvs_get_used_entry_count(handle, &used) == ESP_OK;
    nvs_close(handle);
    if (!counted) return false;
    if (!used || !owned.keys) return !used;
    for (nvs_iterator_t it = nvs_entry_find(NVS_DEFAULT_PART_NAME, owned.name, NVS_TYPE_ANY); it;
         it = nvs_entry_next(it)) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (ours(owned, info.key)) { nvs_release_iterator(it); return false; }
    }
    return true;
}

template <class Step> bool eachOwned(Step step) {
    for (const auto& owned : nvs::Namespaces) if (!step(owned)) return false;
    return !ownsWifiDriverStore() || step(nvs::Owned{nvs::WifiDriverNamespace, nullptr});
}

} // namespace

const char* ResetResult::detail() const {
    switch (step) {
    case ResetStep::Complete: return "Reset complete";
    case ResetStep::Intent: return "Reset intent could not be saved";
    case ResetStep::Scope: return "Reset scope needs confirmation";
    case ResetStep::SDUnavailable: return "Insert SD to finish reset";
    case ResetStep::SD: return "SD erase failed";
    case ResetStep::NvsErase: return "NVS erase failed";
    case ResetStep::NvsInit: return "NVS restart failed";
    case ResetStep::NvsVerify: return "NVS erase could not be verified";
    case ResetStep::Internal: return "Internal data erase failed";
    case ResetStep::Finish: return "Reset completion failed";
    }
    return "Reset failed";
}

ResetResult performFactoryReset(FlashStore& flash, SDStore& sd, bool replaceInvalidScope) {
    bool includesSD = sd.isReady();
    if (flash.resetState() == FlashStore::ResetState::Pending && !flash.resetScope(includesSD) &&
        !replaceInvalidScope) return {ResetStep::Scope};
    if (!flash.prepareReset(includesSD, replaceInvalidScope)) return {ResetStep::Intent};
    if (includesSD && !sd.isReady()) return {ResetStep::SDUnavailable};
    if (includesSD && !sd.wipeRsDeck()) return {ResetStep::SD};
    // Ratspeak's namespaces only: the partition also holds Launcher's and other apps' data.
    if (nvs_flash_init() != ESP_OK) return {ResetStep::NvsInit};
    if (!eachOwned([](const nvs::Owned& owned) { return erase(owned) == ESP_OK; })) return {ResetStep::NvsErase};
    if (!eachOwned(erased)) return {ResetStep::NvsVerify};
    if (!flash.wipeForReset()) return {ResetStep::Internal};
    if (!flash.completeReset()) return {ResetStep::Finish};
    return {ResetStep::Complete};
}

} // namespace handheld
