#pragma once

class App;

// Draws the once-only launch modal introducing the 1 MSa/s beta sample rate.
// Call every frame from App::Update(); shows only while
// app.rateBetaPopupPending() is true and the app is not already on Tier1000.
void drawRateBetaPopup(App& app);

// Request the popup on the next frame whatever has been shown before. QA runs
// never show it by themselves, so this is how the GUI test reaches it.
void openRateBetaPopup();
