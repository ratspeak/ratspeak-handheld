#pragma once

#include "UIManager.h"
#include "SettingsIdentity.h"
#include "runtime/ServiceClient.h"
#include "transport/WiFiInterface.h"
#include "config/UserConfig.h"
#include <string>
#include <vector>
#include <functional>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
class AudioNotify;
class Power;

enum class SettingType : uint8_t {
    READONLY,
    INTEGER,
    TOGGLE,
    ENUM_CHOICE,
    ACTION,
    TEXT_INPUT
};

enum class SettingsView : uint8_t {
    CATEGORY_LIST,
    ITEM_LIST,
    WIFI_PICKER,
    PROPAGATION_CHOICE,
    PROPAGATION_NODES,
    PROPAGATION_ENTRY
};

struct SettingItem {
    const char* label;
    SettingType type;
    std::function<int()> getter;
    std::function<void(int)> setter;
    std::function<String(int)> formatter;
    int minVal = 0;
    int maxVal = 1;
    int step = 1;
    std::vector<const char*> enumLabels;
    std::function<void()> action;
    std::function<const String&()> textGetter;
    std::function<bool(const String&)> textSetter;
    int maxTextLen = 16;
    bool allowOff = false; // INTEGER: zero is OFF; minVal is the minimum enabled value.
    SettingId id = SettingId::None;
};

struct SettingsCategory {
    const char* name;
    int startIdx;
    int count;
    std::function<String()> summary;
    SettingsCategoryId id = SettingsCategoryId::None;
};

class LvSettingsScreen : public LvScreen {
public:
    void setService(handheld::ServiceClient* service) { _service = service; }
    void createUI(lv_obj_t* parent) override;
    void onEnter() override;
    void onExit() override;
    void refreshUI() override;
    bool handleKey(const KeyEvent& event) override;
    bool handleLongPress() override;

    void setUserConfig(UserConfig* cfg) {
        _cfg = cfg;
        // Bind once at boot, before Home or Settings can change reboot-only values.
        snapshotRebootSettings();
    }
    void setAudio(AudioNotify* audio) { _audio = audio; }
    void setPower(Power* power) { _power = power; }
    void setBackend(handheld::ProtocolView* backend) { _backend = backend; }
    void setUIManager(UIManager* ui) { _ui = ui; }
    void setIdentityHash(const String& hash) { _identityHash = hash; }
    void setDestinationHash(const String& hash) { _destinationHash = hash; }
    void setShowQrCallback(std::function<void()> cb) { _showQrCb = cb; }
    void setShowHelpCallback(std::function<void()> cb) { _showHelpCb = cb; }

    const char* title() const override { return "Settings"; }
#if defined(RSATTAKY)
    ScreenKeyboard::TextField textField() const override {
        if (_view == SettingsView::PROPAGATION_ENTRY) return {"Propagation node (32 hex)", _propInput};
        if (_view != SettingsView::ITEM_LIST || !_textEditing || _selectedIdx < 0 ||
            size_t(_selectedIdx) >= _items.size()) return {};
        const auto& item = _items[_selectedIdx];
        return {item.label, _editText.c_str(), ScreenKeyboard::Mode::Edit, item.id == SettingId::WiFiPassword};
    }
#endif
    bool firmwareCheckRunning() const { return _fwCheckActive.load(std::memory_order_acquire); }
    void pollFirmwareCheck(); // UI owner: reclaim the completed task before reuse.

private:
    handheld::ServiceClient* _service = nullptr;
    void buildItems();
    void buildPropagationItems(int&);
    void buildVoiceItems(int&);
    void showPropagationDialog(SettingsView);
    void rebuildPropagationDialog();
    void activatePropagationRow(int);
    bool handlePropagationKey(const KeyEvent&);
    void pollPropagationUI();
    void savePropagationAddress(const uint8_t address[16]);
    handheld::propagation::NodeView _propNodes[handheld::propagation::NodeViewCapacity]{};
    char _propInput[33]{};
    uint32_t _propGeneration = 0;
    int _propCategory = -1, _propSelected = 0;
    size_t _propCount = 0;
    bool _propLoading = false, _propFailed = false, _propChoicePending = false;
    struct QueuedEdit { SettingId id = SettingId::None; int value = 0; } _queuedEdit;
    bool queueBehindSave(const SettingItem& item, int value);
    void applyQueuedEdit();
    handheld::propagation::SyncStatus _propStatus = handheld::propagation::SyncStatus::Off;
    bool applyAndSave(bool rebuildItems = false);
    void applyPreset(int presetIdx);
    int detectPreset() const;
    bool isEditable(int idx) const;
    void skipToNextEditable(int dir);

    void showCategoryList();
    void showItemList(int catIdx);
    void showWifiPicker();
    void rebuildCategoryList();
    void rebuildItemList();
    void rebuildWifiList();
    void selectWifiResult(int resultIdx);

    void enterCategory(int catIdx);
    void exitToCategories();
    bool cancelEditing();
    void updateCategorySelection(int oldIdx, int newIdx);
    void updateItemSelection(int oldIdx, int newIdx);
    void updateWifiSelection(int oldIdx, int newIdx);
    bool settingNeedsReboot(const SettingItem& item) const;
    bool categoryNeedsReboot(int catIdx) const;
    bool confirmableAction(const SettingItem& item) const;
    bool armedAction(const SettingItem& item) const;
    bool destructiveAction(const SettingItem& item) const;
    const char* confirmationTitle() const;
    const char* confirmationDetail() const;
    bool hasPendingConfirmation() const;
    void clearConfirmations();
    void runFormatSD();
    void runWipeSD();
    void runFactoryReset();
    void runEnableDevMode();
    void startFirmwareCheck();
    static void firmwareCheckTask(void* arg);

    UserConfig* _cfg = nullptr;
    AudioNotify* _audio = nullptr;
    Power* _power = nullptr;
    handheld::ProtocolView* _backend = nullptr;
    UIManager* _ui = nullptr;
    String _identityHash;
    String _destinationHash;
    std::function<void()> _showQrCb;
    std::function<void()> _showHelpCb;

    SettingsView _view = SettingsView::CATEGORY_LIST;
    std::vector<SettingsCategory> _categories;
    std::vector<SettingItem> _items;
    int _categoryIdx = 0;
    int _selectedIdx = 0;
    int _catRangeStart = 0;
    int _catRangeEnd = 0;

    // Edit state
    bool _itemsNeedRebuild = false;
    bool _rebuildingList = false;
    bool _itemRefreshPending = false;
    bool _viewActive = false;
    bool _editing = false;
    int _editValue = 0;
    bool _numericTyping = false;   // true once user types digits in INTEGER edit
    bool _textEditing = false;
    String _editText;
    bool _confirmingInitSD = false;
    bool _confirmingWipeSD = false;
    bool _confirmingReset = false;
    bool _confirmingDevMode = false;

    enum class FirmwareCheckState : uint8_t {
        IDLE,
        RUNNING,
        CURRENT,
        AVAILABLE,
        FAILED
    };
    std::atomic<FirmwareCheckState> _fwCheckState{FirmwareCheckState::IDLE};
    TaskHandle_t _fwCheckTask = nullptr;
    std::atomic<bool> _fwCheckActive{false};
    char _fwCheckVersion[24] = {};

    // Frequency digit-cursor editor (radio-style)
    bool _freqEditing = false;
    int _freqCursor = 0;         // 0-8, active digit position
    int _freqDigits[9] = {};     // Individual digits of Hz frequency
    int _freqOriginal = 0;       // Original value for Esc cancel
    void freqDecompose(int value);
    int freqRecompose() const;
    String freqFormatWithCursor() const;

    // WiFi picker
    std::vector<WiFiInterface::ScanResult> _wifiResults;
    int _wifiPickerIdx = 0;
    size_t _wifiTargetSlot = 0;
    bool _wifiScanActive = false;
    uint32_t _wifiScanGeneration = 0;
    handheld::Outcome _wifiScanOutcome = handheld::Outcome::Ok;

    // Reboot-required tracking
    bool _rebootNeeded = false;
    struct RebootSnapshot {
        RatWiFiMode wifiMode;
        std::vector<WiFiNetwork> wifiSTANetworks;
        uint8_t wifiSTASelected;
        bool sdStorageEnabled;
        bool loraEnabled;
    };
    RebootSnapshot _rebootSnap{};
    void snapshotRebootSettings();
    bool loraSettingsChanged() const;
    bool interfaceSettingsChanged() const;
    bool storageSettingsChanged() const;
    bool rebootSettingsChanged() const;

    uint32_t _lastIdentityRevision = 0;
    std::vector<std::string> _identityHashes;
    uint32_t _fwViewGeneration = 0, _fwRequestGeneration = 0;
    uint32_t _fwResultGeneration = 0;

    // LVGL widgets
    lv_obj_t* _scrollContainer = nullptr;
    std::vector<lv_obj_t*> _rowObjs;
    lv_obj_t* _editValueLbl = nullptr;  // Cached for in-place updates during editing
};
