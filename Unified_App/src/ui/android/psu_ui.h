#ifndef PSUUI_H
#define PSUUI_H

#include "ui_tile.h"
class psuUI : public UI_tile
{
public:
    psuUI() : UI_tile("PSU", "PSU", UI_tile::Width::duplex, 1) {};
    void draw(float width, inputsUI* inputs_ui = nullptr) override;
    int get_height() override;
};
#endif // PSUUI_H
