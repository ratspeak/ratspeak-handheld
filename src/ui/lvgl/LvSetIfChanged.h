#pragma once

#include <lvgl.h>
#include <cstring>

// LVGL 8.3 invalidates (and for layout props relayouts) on every local style or
// label set, even when the value is unchanged. Periodic refreshes go through these.
namespace LvSet {

inline void text(lv_obj_t* label, const char* value) {
    if (strcmp(lv_label_get_text(label), value)) lv_label_set_text(label, value);
}

inline void textStatic(lv_obj_t* label, const char* value) {
    if (lv_label_get_text(label) != value) lv_label_set_text_static(label, value);
}

inline void styleNum(lv_obj_t* obj, lv_style_prop_t prop, int32_t value, lv_style_selector_t selector = 0) {
    lv_style_value_t current;
    if (lv_obj_get_local_style_prop(obj, prop, &current, selector) == LV_STYLE_RES_FOUND && current.num == value) return;
    lv_style_value_t next;
    next.num = value;
    lv_obj_set_local_style_prop(obj, prop, next, selector);
}

inline void styleColor(lv_obj_t* obj, lv_style_prop_t prop, lv_color_t value, lv_style_selector_t selector = 0) {
    lv_style_value_t current;
    if (lv_obj_get_local_style_prop(obj, prop, &current, selector) == LV_STYLE_RES_FOUND &&
        current.color.full == value.full) return;
    lv_style_value_t next;
    next.color = value;
    lv_obj_set_local_style_prop(obj, prop, next, selector);
}

inline void borderColor(lv_obj_t* obj, uint32_t hex) { styleColor(obj, LV_STYLE_BORDER_COLOR, lv_color_hex(hex)); }
inline void borderWidth(lv_obj_t* obj, lv_coord_t width) { styleNum(obj, LV_STYLE_BORDER_WIDTH, width); }
inline void bgColor(lv_obj_t* obj, uint32_t hex) { styleColor(obj, LV_STYLE_BG_COLOR, lv_color_hex(hex)); }
inline void textColor(lv_obj_t* obj, uint32_t hex) { styleColor(obj, LV_STYLE_TEXT_COLOR, lv_color_hex(hex)); }

inline void hidden(lv_obj_t* obj, bool hide) {
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) == hide) return;
    if (hide) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

}  // namespace LvSet
