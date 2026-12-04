#pragma once

class App;

// Request the "Report a problem" modal to open on the next frame.
void openReportProblemDialog();

// Draws the "Report a problem" modal dialog (called every frame from App::Update).
void drawReportProblemDialog(App& app);
