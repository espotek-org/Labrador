#pragma once

class App;

// Help > Check for updates: opens the dialog on the next frame and looks for an update.
void openUpdateDialog(App& app);

// Draws the update dialog (called every frame from App::Update). It also opens
// by itself, once for each new build that is found.
void drawUpdateDialog(App& app);
