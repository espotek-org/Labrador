#ifndef INPUTSUI_H
#define INPUTSUI_H

#include "ui_tile.h"
#include "state/InstrumentState.h"
class inputsUI : public UI_tile
{
    bool scope_fast = false;
    void send_mode(); // the checkboxes' mode, to the shared state
public:
    using Mode = InputMode;
    inputsUI() : UI_tile("Inputs","Inputs",UI_tile::Width::singlet, 6) {};
    // The checkboxes as the shared mode has them; once a frame, before the tiles are drawn.
    void read_mode();
    Mode mode() const { return state->input; }
    bool logic_enable[2] = {0,0};
    bool scope_enable[2] = {true,false};
    void draw(float width, inputsUI* inputs_ui = nullptr) override;
    bool ch_enabled(int ch);
    bool mm = false; //multimeter
    bool logic_on();
    bool scopelogic_mode();
    int get_height() override;
    bool logic_AB_enabled(int ch);
};

#endif // INPUTSUI_H
