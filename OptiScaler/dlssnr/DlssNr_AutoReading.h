#pragma once

namespace DlssNr
{
// The scene and fight automatics ([DlssNr] AutoScenes, AutoCombat): what the scene measure saw, eased 0..1 as the
// effects use it. valid is false while neither is on or there is no reading yet.
struct AutoReading
{
    bool valid = false;
    float indoor = 0.0f, forest = 0.0f, desert = 0.0f, rain = 0.0f, night = 0.0f;
    float fight = 0.0f;    // the fight look's weight, with the hold
    float fightRaw = 0.0f; // the measure's own fight value
    float change = 0.0f;   // the change across the picture this frame
    float flashes = 0.0f;  // the share of hit flashes
    float cutscene = 0.0f; // letterbox bars, eased
    float ride = 0.0f;     // riding, eased
    bool cutsceneEnded = false; // set once when the bars went away (read by CameraViewTick)
};
} // namespace DlssNr
