#include "LvContactsScreen.h"
#include "Theme.h"
#include "LvTheme.h"
#include "LvInput.h"
#include "LvSetIfChanged.h"
#include "LxmFaceAvatar.h"
#include "UIManager.h"
#include <Arduino.h>
#include <algorithm>
#include <climits>
#include "fonts/fonts.h"

namespace {

constexpr int kContactRowH = 38;
constexpr int kContactAvatar = 32;
constexpr int kContactTextX = 48;

unsigned long nodeAgeMs(const DiscoveredNode& node, unsigned long now) {
    if (node.lastSeen == 0 || now < node.lastSeen) return ULONG_MAX;
    return now - node.lastSeen;
}

std::string displayNameFor(const DiscoveredNode& node) {
    if (!node.name.empty()) return node.name;
    std::string hex = node.hash.toHex();
    return hex.substr(0, 12);
}

std::string identityLineFor(const DiscoveredNode& node) {
    std::string hex = node.hash.toHex();
    return "ID: " + hex;
}

std::string compactAge(unsigned long ageMs) {
    if (ageMs == ULONG_MAX) return "old";
    if (ageMs < 5000) return "now";

    unsigned long sec = ageMs / 1000;
    char buf[12];
    if (sec < 60) {
        snprintf(buf, sizeof(buf), "%lus", sec);
    } else if (sec < 3600) {
        snprintf(buf, sizeof(buf), "%lum", sec / 60);
    } else if (sec < 86400) {
        snprintf(buf, sizeof(buf), "%luh", sec / 3600);
    } else {
        snprintf(buf, sizeof(buf), "%lud", sec / 86400);
    }
    return buf;
}

std::string contactMetaFor(unsigned long ageMs) {
    return compactAge(ageMs);
}

lv_obj_t* createEmptyState(lv_obj_t* parent) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_set_size(box, 252, 72);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(box);

    lv_obj_t* head = lv_obj_create(box);
    lv_obj_set_size(head, 18, 18);
    lv_obj_set_pos(head, 117, 7);
    lv_obj_set_style_radius(head, 9, 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(head, 2, 0);
    lv_obj_set_style_border_color(head, lv_color_hex(Theme::PRIMARY), 0);
    lv_obj_set_style_pad_all(head, 0, 0);
    lv_obj_clear_flag(head, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* shoulders = lv_obj_create(box);
    lv_obj_set_size(shoulders, 36, 17);
    lv_obj_set_pos(shoulders, 108, 27);
    lv_obj_set_style_radius(shoulders, 8, 0);
    lv_obj_set_style_bg_opa(shoulders, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(shoulders, 2, 0);
    lv_obj_set_style_border_color(shoulders, lv_color_hex(Theme::BORDER_ACTIVE), 0);
    lv_obj_set_style_pad_all(shoulders, 0, 0);
    lv_obj_clear_flag(shoulders, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* title = lv_label_create(box);
    lv_obj_set_style_text_font(title, &lv_font_rsdeck_14, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(Theme::TEXT_SECONDARY), 0);
    lv_label_set_text(title, "No contacts");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 49);

    return box;
}

}  // namespace

void LvContactsScreen::createUI(lv_obj_t* parent) {
    _screen = parent;
    lv_obj_set_style_bg_color(parent, lv_color_hex(Theme::BG), 0);
    lv_obj_set_style_pad_all(parent, 0, 0);

    _emptyState = createEmptyState(parent);

    _list = lv_obj_create(parent);
    lv_obj_set_size(_list, lv_pct(100), lv_pct(100));
    lv_obj_add_style(_list, LvTheme::styleList(), 0);
    lv_obj_set_layout(_list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(_list, LV_OBJ_FLAG_HIDDEN);
}

void LvContactsScreen::destroyUI() {
    _contactHexes.clear(); _contactNames.clear(); _contactNodes.clear(); _ageLabels.clear();
    _list = nullptr; _emptyState = nullptr;
    LvScreen::destroyUI();
}

void LvContactsScreen::onEnter() {
#if HAS_TOUCH
    _focusActive = false;
#endif
    rebuildList();
}

void LvContactsScreen::refreshUI() {
    if (!_am || !_list) return;
    const unsigned long now = millis();
    if (_am->revision() != _nodeRevision) {
        _nodeRevision = _am->revision();
        const auto contacts = sortedContacts();
        bool same = contacts.size() == _contactHexes.size();
        for (size_t i = 0; same && i < contacts.size(); ++i)
            same = contacts[i].hex == _contactHexes[i] && contacts[i].name == _contactNames[i];
        if (!same) { rebuildList(contacts); return; }
        for (size_t i = 0; i < contacts.size(); ++i) _contactNodes[i] = contacts[i].node;
        updateAges(now);
    } else if (now - _lastAgeRefresh >= AGE_REFRESH_MS) {
        updateAges(now);
    }
}

std::vector<LvContactsScreen::Contact> LvContactsScreen::sortedContacts() const {
    const auto& nodes = _am->nodes();
    std::vector<Contact> contacts;
    for (int i = 0; i < (int)nodes.size(); i++) {
        if (nodes[i].saved) contacts.push_back({displayNameFor(nodes[i]), nodes[i].hash.toHex(), i});
    }
    std::sort(contacts.begin(), contacts.end(), [](const Contact& a, const Contact& b) {
        if (a.name == b.name) return a.hex < b.hex;
        return a.name < b.name;
    });
    return contacts;
}

void LvContactsScreen::updateAges(unsigned long now) {
    _lastAgeRefresh = now;
    const auto& nodes = _am->nodes();
    for (size_t i = 0; i < _ageLabels.size(); ++i) {
        const int node = _contactNodes[i];
        if (node < (int)nodes.size()) LvSet::text(_ageLabels[i], contactMetaFor(nodeAgeMs(nodes[node], now)).c_str());
    }
}

void LvContactsScreen::rebuildList() {
    if (_am && _list) rebuildList(sortedContacts());
}

void LvContactsScreen::rebuildList(const std::vector<Contact>& contacts) {
    _nodeRevision = _am->revision();
    _lastAgeRefresh = millis();
    std::string focusedHex;
    auto* focused = lv_group_get_focused(LvInput::group());
    if (focused && lv_obj_get_parent(focused) == _list) {
        int index = (int)(intptr_t)lv_obj_get_user_data(focused);
        if (index >= 0 && index < (int)_contactHexes.size()) focusedHex = _contactHexes[index];
    }
    lv_obj_t* restoredFocus = nullptr;
    _contactHexes.clear(); _contactNames.clear(); _contactNodes.clear(); _ageLabels.clear();

    lv_obj_clean(_list);

    const auto& nodes = _am->nodes();
    int count = (int)contacts.size();

    // The list stays visible with zero contacts so the share row above them can be reached.
    lv_obj_clear_flag(_list, LV_OBJ_FLAG_HIDDEN);
    if (_emptyState) {
        if (count == 0) {
            lv_obj_clear_flag(_emptyState, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(_emptyState);
        } else {
            lv_obj_add_flag(_emptyState, LV_OBJ_FLAG_HIDDEN);
        }
    }

    {
        // Header row that opens this device's own contact QR.
        lv_obj_t* shareRow = lv_obj_create(_list);
        lv_obj_add_style(shareRow, LvTheme::styleListBtn(), 0);
        lv_obj_add_style(shareRow, LvTheme::styleListBtnFocused(), LV_STATE_FOCUSED);
        lv_obj_add_style(shareRow, LvTheme::styleListBtnPressed(), LV_STATE_PRESSED);
        lv_obj_set_size(shareRow, Theme::CONTENT_W, 28);
        lv_obj_set_style_pad_all(shareRow, 0, 0);
        lv_obj_set_style_bg_opa(shareRow, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(shareRow, lv_color_hex(Theme::PRIMARY_SUBTLE), 0);
        lv_obj_set_style_border_width(shareRow, 1, 0);
        lv_obj_set_style_border_side(shareRow, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(shareRow, lv_color_hex(Theme::BORDER), 0);
        lv_obj_clear_flag(shareRow, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(shareRow, LV_OBJ_FLAG_CLICKABLE);
        // User data -1 tells handleLongPress() this row is not a contact.
        lv_obj_set_user_data(shareRow, (void*)(intptr_t)-1);

        lv_obj_t* shareLabel = lv_label_create(shareRow);
        lv_label_set_text(shareLabel, "Share My QR");
        lv_obj_set_style_text_font(shareLabel, &lv_font_rsdeck_14, 0);
        lv_obj_set_style_text_color(shareLabel, lv_color_hex(Theme::ACCENT), 0);
        lv_obj_align(shareLabel, LV_ALIGN_LEFT_MID, 12, 0);

        lv_obj_t* keyHint = lv_label_create(shareRow);
        lv_label_set_text(keyHint, "Enter");
        lv_obj_set_style_text_font(keyHint, &lv_font_rsdeck_10, 0);
        lv_obj_set_style_text_color(keyHint, lv_color_hex(Theme::TEXT_MUTED), 0);
        lv_obj_align(keyHint, LV_ALIGN_RIGHT_MID, -12, 0);

        lv_obj_add_event_cb(shareRow, [](lv_event_t* e) {
            auto* screen = static_cast<LvContactsScreen*>(lv_event_get_user_data(e));
            if (screen->_showQrCb) screen->_showQrCb();
        }, LV_EVENT_CLICKED, this);
        lv_obj_add_event_cb(shareRow, [](lv_event_t* e) {
            lv_obj_scroll_to_view(lv_event_get_target(e), LV_ANIM_ON);
        }, LV_EVENT_FOCUSED, nullptr);
        lv_group_add_obj(LvInput::group(), shareRow);
    }

    unsigned long now = millis();

    for (int i = 0; i < count; i++) {
        const auto& contact = contacts[i];
        const auto& node = nodes[contact.node];
        _contactHexes.push_back(contact.hex);
        _contactNames.push_back(contact.name);
        _contactNodes.push_back(contact.node);
        unsigned long age = nodeAgeMs(node, now);

        lv_obj_t* row = lv_obj_create(_list);
        lv_obj_set_size(row, Theme::CONTENT_W, kContactRowH);
        lv_obj_add_style(row, LvTheme::styleListBtn(), 0);
        lv_obj_add_style(row, LvTheme::styleListBtnFocused(), LV_STATE_FOCUSED);
        lv_obj_add_style(row, LvTheme::styleListBtnPressed(), LV_STATE_PRESSED);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(Theme::BORDER), 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(row, (void*)(intptr_t)i);

        lv_obj_add_event_cb(row, [](lv_event_t* e) {
            auto* self = static_cast<LvContactsScreen*>(lv_event_get_user_data(e));
            int idx = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
            if (idx >= 0 && idx < (int)self->_contactHexes.size() && self->_onSelect) {
                self->_onSelect(self->_contactHexes[idx]);
            }
        }, LV_EVENT_CLICKED, this);

        lv_group_add_obj(LvInput::group(), row);
        lv_obj_add_event_cb(row, [](lv_event_t* e) {
            lv_obj_scroll_to_view(lv_event_get_target(e), LV_ANIM_ON);
        }, LV_EVENT_FOCUSED, nullptr);

        if (contact.hex == focusedHex) restoredFocus = row;
        auto avatar = LxmFaceAvatar::createOwned(row, 8, 3, kContactAvatar,
                                                 Theme::PRIMARY_SUBTLE, Theme::BORDER);
        if (avatar.canvas) LxmFaceAvatar::render(avatar.canvas, String(contact.hex.c_str()));

        lv_obj_t* nameLbl = lv_label_create(row);
        lv_obj_set_style_text_font(nameLbl, &lv_font_rsdeck_14, 0);
        lv_obj_set_style_text_color(nameLbl, lv_color_hex(Theme::ACCENT), 0);
        lv_label_set_long_mode(nameLbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(nameLbl, Theme::CONTENT_W - kContactTextX - 72);
        lv_label_set_text(nameLbl, contact.name.c_str());
        lv_obj_set_pos(nameLbl, kContactTextX, 2);

        lv_obj_t* metaLbl = lv_label_create(row);
        lv_obj_set_style_text_font(metaLbl, &lv_font_rsdeck_10, 0);
        lv_obj_set_style_text_color(metaLbl, lv_color_hex(Theme::TEXT_SECONDARY), 0);
        lv_obj_set_style_text_align(metaLbl, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_long_mode(metaLbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(metaLbl, 64);
        std::string meta = contactMetaFor(age);
        lv_label_set_text(metaLbl, meta.c_str());
        lv_obj_set_pos(metaLbl, Theme::CONTENT_W - 72, 5);
        _ageLabels.push_back(metaLbl);

        lv_obj_t* idLbl = lv_label_create(row);
        lv_obj_set_style_text_font(idLbl, &lv_font_rsdeck_10, 0);
        lv_obj_set_style_text_color(idLbl, lv_color_hex(Theme::TEXT_MUTED), 0);
        lv_label_set_long_mode(idLbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(idLbl, Theme::CONTENT_W - kContactTextX - 8);
        std::string identity = identityLineFor(node);
        lv_label_set_text(idLbl, identity.c_str());
        lv_obj_set_pos(idLbl, kContactTextX, 22);
    }

    if (restoredFocus) LvInput::focusObj(restoredFocus);

#if HAS_TOUCH
    // Trackball/touch boards defer visible focus until the user navigates.
    if (!_focusActive) {
        lv_obj_t* focused = lv_group_get_focused(LvInput::group());
        if (focused) lv_obj_clear_state(focused, LV_STATE_FOCUSED | LV_STATE_FOCUS_KEY);
    }
#endif
}

bool LvContactsScreen::handleLongPress() {
    if (!_am || _contactHexes.empty()) return false;
#if HAS_TOUCH
    // On trackball/touch boards, an unfocused hold belongs to the power shell.
    if (!_focusActive) return false;
#endif
    lv_obj_t* focused = lv_group_get_focused(LvInput::group());
    if (!focused || lv_obj_get_parent(focused) != _list) return false;
    int idx = (int)(intptr_t)lv_obj_get_user_data(focused);
    if (idx < 0 || idx >= (int)_contactHexes.size()) return false;
    _deleteHex = _contactHexes[idx];
    _confirmDelete = true;
    if (_ui) _ui->lvStatusBar().showToast("Remove? Enter=Remove Backspace=Keep", 5000);
    return true;
}

bool LvContactsScreen::handleKey(const KeyEvent& event) {
    if (!_am || _contactHexes.empty()) return false;

#if HAS_TOUCH
    if (!_focusActive && (event.up || event.down || event.enter)) {
        _focusActive = true;
        lv_obj_t* focused = lv_group_get_focused(LvInput::group());
        if (focused) lv_obj_add_state(focused, LV_STATE_FOCUSED | LV_STATE_FOCUS_KEY);
        return true;
    }
#endif

    if (_confirmDelete) {
        if (event.enter || event.character == '\n' || event.character == '\r') {
            if (!_deleteHex.empty()) {
                bool removed = _am->deleteContactByHex(_deleteHex);
                if (_ui) _ui->lvStatusBar().showToast(
                    removed ? "Removing contact..." : "Contact action unavailable", 1200);
                _deleteHex.clear();
                rebuildList();
            }
            _confirmDelete = false;
            return true;
        }
        _confirmDelete = false;
        if (_ui) _ui->lvStatusBar().showToast("Kept contact", 800);
        return true;
    }

    return false;
}
