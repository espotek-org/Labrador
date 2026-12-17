#ifndef TRIGGERUI_H
#define TRIGGERUI_H

#include "ui_tile.h"
#include "inputs_ui.h"
class triggerUI : public UI_tile
{
    int ch_sel = 1;
    enum TriggerType {Disabled, Rising, Falling};
    struct trigger_settings {
        TriggerType trigger_type = TriggerType::Disabled;
        float trigger_level = 0.f;
        bool is_single_shot = false;
    };
    trigger_settings both_ch_trigger_settings[2];
    trigger_settings* curr_ch_trigger_settings = &both_ch_trigger_settings[ch_sel-1];
    void send(); // librador has one trigger: at most one of the two channels' is on
public:
    triggerUI() : UI_tile("Trigger","Trigger",UI_tile::Width::duplex, 5) {};
    void draw(float width, inputsUI* inputs_ui = nullptr) override;
    int get_height() override;
};
#endif
