#ifndef VIRTUALTRANSFORMUI_H
#define VIRTUALTRANSFORMUI_H

#include "ui_tile.h"
class virtualTransformUI : public UI_tile
{
    static const int num_gain_options = 3;
    const int gains[num_gain_options] = {1, 5, 10};
    int ch_sel = 1;
public:
    virtualTransformUI() : UI_tile("Virtual Transforms", "Virtual Transforms", UI_tile::Width::duplex, 4) {};
    void draw(float width, inputsUI* inputs_ui = nullptr) override;
    int get_height() override;
};
#endif // VIRTUALTRANSFORMUI_H
