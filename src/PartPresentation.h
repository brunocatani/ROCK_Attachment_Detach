#pragma once

#include <optional>
#include <string>

/*
 * What the player sees of a held part: a label that follows it, naming the
 * part and the gun it belongs to, and a marker on the slot of the gun in hand
 * where it fits. Both are drawn through RPS UI Framework: the label is a
 * passive (visual-only) panel drawn with Dear ImGui, the marker a world-draw
 * sphere. Without RPS UI nothing is shown and attaching still works.
 *
 * Thread model: show() and hide() run on the game thread (ROCK's frame
 * callback). RPS UI calls the panel's draw callback on the render thread; it
 * reads the label text under a mutex the game thread holds only to copy the
 * text. The RPS UI owner and panel are registered once and kept for the
 * process lifetime, so no callback outlives its data.
 */
namespace rock_attachment_detach::presentation
{
    struct Point
    {
        float x{ 0.0f };
        float y{ 0.0f };
        float z{ 0.0f };
    };

    struct Label
    {
        std::string part;
        std::string weapon;
        // The part's root, in game units.
        Point anchor{};
        // The player's eyes, which the label faces.
        Point viewer{};
    };

    // Shows the label, and the slot marker when slot is set; replaces what
    // was shown. Game thread.
    void show(const Label& label, const std::optional<Point>& slot) noexcept;

    // Hides both. Game thread.
    void hide() noexcept;
}
