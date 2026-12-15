#include "input/ScreenKeyboard.h"
#include "LvPrivacy.h"
#include "Theme.h"
#include <cstring>

namespace ScreenKeyboard {
namespace {
lv_obj_t* panel = nullptr;
lv_obj_t* preview = nullptr;
lv_obj_t* keys = nullptr;
Mode mode;
bool requested = false;
bool setupHidden = false;
bool symbols = false;
bool shifted = false;
uint16_t pending = LV_BTNMATRIX_BTN_NONE;

constexpr unsigned Shift = 19, Delete = 27, Switch = 28, Space = 30, Cancel = 32, Accept = 33;
constexpr unsigned KeyCount = Accept + 1;

void layout() {
    static const char* rows[][3] = {
        {"qwertyuiop", "asdfghjkl", "zxcvbnm"},
        {"QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"},
        {"1234567890", "@#$%&-+()", "!?\"':;/"},
        {"[]{}<>\\|^~", "_=`*+&%$#", "!?\"':;/"}
    };
    static char letters[26][2]{};
    static const char* map[KeyCount + 4];
    lv_btnmatrix_ctrl_t controls[KeyCount];
    for (auto& ctrl : controls) ctrl = LV_BTNMATRIX_CTRL_CLICK_TRIG | LV_BTNMATRIX_CTRL_NO_REPEAT | 2;
    unsigned index = 0, letter = 0;
    for (const char* row : rows[2 * symbols + shifted]) {
        for (; *row; ++row) {
            letters[letter][0] = *row;
            map[index++] = letters[letter++];
        }
        if (letter == 26) map[index++] = LV_SYMBOL_BACKSPACE;
        map[index++] = "\n";
        if (letter == 19) map[index++] = symbols ? (shifted ? "123" : "#+=") : LV_SYMBOL_UP;
    }
    map[index++] = symbols ? "ABC" : "123";
    map[index++] = ",";
    map[index++] = "Space";
    map[index++] = ".";
    map[index++] = mode == Mode::Edit || mode == Mode::Form ? "Cancel" : "Hide";
    map[index++] = mode == Mode::Chat ? "Send" : "Done";
    map[index] = "";
    controls[Shift] += 1;
    controls[Delete] += 1;
    controls[Switch] += 2;
    controls[Space] += 4;
    controls[Cancel] += 3;
    controls[Accept] += 2;
    controls[Accept] |= LV_BTNMATRIX_CTRL_CHECKED;
    if (shifted) controls[Shift] |= LV_BTNMATRIX_CTRL_CHECKED;
    lv_btnmatrix_set_map(keys, map);
    lv_btnmatrix_set_ctrl_map(keys, controls);
}

void open(TextField field) {
    mode = field.mode;
    symbols = shifted = false;
    panel = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, Theme::SCREEN_W, Theme::SCREEN_H - Theme::STATUS_BAR_H);
    lv_obj_align(panel, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(Theme::BG), 0);
    auto* title = lv_label_create(panel);
    lv_obj_set_pos(title, 8, 4);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(Theme::ACCENT), 0);
    lv_label_set_text(title, field.label);
    preview = lv_label_create(panel);
    LvPrivacy::markSensitive(preview);
    lv_obj_set_pos(preview, 8, 23);
    lv_obj_set_style_text_font(preview, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(preview, lv_color_hex(Theme::TEXT_PRIMARY), 0);

    keys = lv_btnmatrix_create(panel);
    lv_group_remove_obj(keys);
    lv_obj_clear_flag(keys, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_remove_style_all(keys);
    lv_obj_set_size(keys, Theme::SCREEN_W, Theme::SCREEN_H - Theme::STATUS_BAR_H - 48);
    lv_obj_align(keys, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(keys, 2, 0);
    lv_obj_set_style_pad_gap(keys, 3, 0);
    lv_obj_set_style_radius(keys, 4, LV_PART_ITEMS);
    lv_obj_set_style_text_font(keys, &lv_font_montserrat_16, LV_PART_ITEMS);
    lv_obj_set_style_text_color(keys, lv_color_hex(Theme::TEXT_PRIMARY), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(keys, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(keys, lv_color_hex(Theme::BG_SURFACE), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(keys, lv_color_hex(Theme::PRIMARY_SUBTLE), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(keys, lv_color_hex(Theme::PRIMARY), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(keys, lv_color_hex(Theme::PRIMARY_MUTED), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(keys, lv_color_hex(Theme::BG), LV_PART_ITEMS | LV_STATE_PRESSED);
    layout();
    lv_obj_add_event_cb(keys, [](lv_event_t* event) {
        pending = lv_btnmatrix_get_selected_btn(lv_event_get_target(event));
    }, LV_EVENT_VALUE_CHANGED, nullptr);
}

void refresh(TextField field) {
    char buffer[66];
    size_t length = std::strlen(field.text);
    size_t count = length < 64 ? length : 64;
    if (field.secret) std::memset(buffer, '*', count);
    else std::memcpy(buffer, field.text + length - count, count);
    buffer[count] = '_';
    buffer[count + 1] = 0;
    const char* start = buffer + count + 1;
    int width = 0;
    while (start > buffer) {
        width += lv_font_get_glyph_width(&lv_font_montserrat_16, uint8_t(start[-1]), uint8_t(*start));
        if (width > Theme::SCREEN_W - 16) break;
        --start;
    }
    if (std::strcmp(start, lv_label_get_text(preview))) lv_label_set_text(preview, start);
}
}

void bind(lv_obj_t* textarea) {
    lv_obj_add_event_cb(textarea, [](lv_event_t* event) {
        lv_textarea_set_cursor_pos(lv_event_get_target(event), LV_TEXTAREA_CURSOR_LAST);
        requested = true;
    }, LV_EVENT_CLICKED, nullptr);
}

void close() {
    if (panel) lv_obj_del(panel);
    panel = keys = preview = nullptr;
    pending = LV_BTNMATRIX_BTN_NONE;
    requested = false;
    setupHidden = false;
}

bool poll(TextField field, bool physical, KeyEvent& event) {
    if (physical || !field.label) {
        close();
        return false;
    }
    if (panel && field.mode != mode) close();
    if (!panel && !requested && field.mode != Mode::Edit && (field.mode != Mode::Setup || setupHidden)) return false;
    requested = false;
    if (!panel) open(field);
    refresh(field);
    const unsigned key = pending;
    pending = LV_BTNMATRIX_BTN_NONE;
    if (key >= KeyCount) return false;
    event = {};
    switch (key) {
        case Shift:
            shifted = !shifted;
            layout();
            return false;
        case Switch:
            symbols = !symbols;
            shifted = false;
            layout();
            return false;
        case Cancel:
            if (mode == Mode::Chat || mode == Mode::Setup) {
                close();
                setupHidden = mode == Mode::Setup;
                return false;
            }
            event.character = 27;
            break;
        case Accept:
            if (mode == Mode::Form) { close(); return false; }
            if (mode == Mode::Chat) close();
            event.character = '\n';
            event.enter = true;
            break;
        case Delete:
            if (!*field.text) return false;
            event.character = '\b';
            event.del = true;
            break;
        case Space:
            event.character = ' ';
            event.space = true;
            break;
        default:
            event.character = lv_btnmatrix_get_btn_text(keys, key)[0];
            if (!symbols && shifted) { shifted = false; layout(); }
    }
    return true;
}
}
