#pragma once

#include <lvgl.h>
#include "input/KeyEvent.h"

namespace ScreenKeyboard {
enum class Mode { Edit, Setup, Chat, Form };

struct TextField {
    const char* label = nullptr;
    const char* text = "";
    Mode mode = Mode::Edit;
    bool secret = false;
};

void bind(lv_obj_t* textarea);
void close();
bool poll(TextField field, bool physical, KeyEvent& event);
}
