#ifndef TRIGGERUI_H
#define TRIGGERUI_H

#include "ui_tile.h"
#include "inputs_ui.h"
class triggerUI : public UI_tile
{
    int ch_sel = 1;
public:
    triggerUI() : UI_tile("Trigger","Trigger",UI_tile::Width::duplex, 5) {};
    void draw(float width, inputsUI* inputs_ui = nullptr) override;
    int get_height() override;
};
#endif
