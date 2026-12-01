#pragma once

#include "UIManager.h"
#include "runtime/ServiceClient.h"
#include <functional>
#include <string>
#include <vector>


class LvContactsScreen : public LvScreen {
public:
    void setService(handheld::ServiceClient* service) { _service = service; }
    using NodeSelectedCallback = std::function<void(const std::string& peerHex)>;

    void createUI(lv_obj_t* parent) override;
    void destroyUI() override;
    void refreshUI() override;
    void onEnter() override;
    bool handleKey(const KeyEvent& event) override;

    void setAnnounceManager(handheld::NodeView* am) { _am = am; }
    void setNodeSelectedCallback(NodeSelectedCallback cb) { _onSelect = cb; }
    void setShowQrCallback(std::function<void()> cb) { _showQrCb = cb; }
    void setUIManager(class UIManager* ui) { _ui = ui; }
    bool handleLongPress() override;

    const char* title() const override { return "Contacts"; }

private:
    struct Contact { std::string name, hex; int node; };
    handheld::ServiceClient* _service = nullptr;
    std::vector<Contact> sortedContacts() const;
    void rebuildList();
    void rebuildList(const std::vector<Contact>& contacts);
    void updateAges(unsigned long now);

    handheld::NodeView* _am = nullptr;
    class UIManager* _ui = nullptr;
    NodeSelectedCallback _onSelect;
    std::function<void()> _showQrCb;
    bool _confirmDelete = false;
    bool _focusActive = false;
    // Armed delete target + row snapshot are hash-addressed: node indices go
    // stale when the announce table compacts while the confirm toast is open.
    std::string _deleteHex;
    uint32_t _nodeRevision = 0;
    unsigned long _lastAgeRefresh = 0;
    static constexpr unsigned long AGE_REFRESH_MS = 30000;
    std::vector<std::string> _contactHexes, _contactNames;
    std::vector<int> _contactNodes;
    std::vector<lv_obj_t*> _ageLabels;

    lv_obj_t* _list = nullptr;
    lv_obj_t* _emptyState = nullptr;
};
