#pragma once

#include <atomic>

// Shared between the render thread (DrawGlance writes) and the game thread
// (WebUIGate reads): where the radar actually sits this frame, and how big the
// frame is. The gate needs both to tell whether a web UI view is covering the
// radar, as opposed to merely existing somewhere else on screen.
namespace GlanceBounds {
    inline std::atomic<int> maxPosX{ -1 };
    inline std::atomic<int> maxPosY{ -1 };

    // Radar box, padded by the letter/icon band. radarX1 <= radarX0 means
    // "not drawn yet".
    inline std::atomic<int> radarX0{ 0 };
    inline std::atomic<int> radarY0{ 0 };
    inline std::atomic<int> radarX1{ 0 };
    inline std::atomic<int> radarY1{ 0 };

    // The frame the box above is measured in (ImGui display size).
    inline std::atomic<int> frameW{ 0 };
    inline std::atomic<int> frameH{ 0 };
}