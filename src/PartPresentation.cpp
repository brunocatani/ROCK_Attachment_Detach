#include "PCH.h"

#include "PartPresentation.h"

#include <RPS_UI_Framework/Client.h>
#include <RPS_UI_Framework/PassivePanel.h>
#include <RPS_UI_Framework/WorldDraw.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <RPS_UI_Framework/ImGuiBuild.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <mutex>

namespace rock_attachment_detach::presentation
{
    namespace
    {
        namespace ui = rpsui::api;

        constexpr float kLayoutWidth = 720.0f;
        constexpr float kLayoutHeight = 190.0f;
        // Game units: about 20 cm wide, held about 9 cm above the part.
        constexpr float kPhysicalWidth = 15.0f;
        constexpr float kLift = 7.0f;
        constexpr float kMarkerRadius = 0.9f;
        // About one bind attempt per second at 90 Hz while RPS UI is absent.
        constexpr std::uint32_t kBindRetryCalls = 90;

        using Text = std::array<char, 128>;

        // The label text the render thread draws; the game thread writes it.
        struct Shared
        {
            std::mutex mutex;
            Text part{};
            Text weapon{};
        };

        struct State
        {
            const ui::framework::Api* framework{};
            const ui::world_draw::Api* draw{};
            std::uint64_t owner{ 0 };
            std::uint64_t panel{ 0 };
            std::uint64_t sequence{ 0 };
            std::uint32_t retry{ 0 };
            bool unavailableReported{ false };
            bool open{ false };
            bool marker{ false };
            ui::Result lastPresentation{ ui::Result::Ok };
            std::string part;
            std::string weapon;
            Shared shared;
        };

        State s_state;

        [[nodiscard]] ImU32 color(const ui::framework::ThemeColor& c, const float alpha = 1.0f) noexcept
        {
            return ImGui::ColorConvertFloat4ToU32({ c.r, c.g, c.b, c.a * alpha });
        }

        // One line, centred, shrunk to fit the panel's width.
        void line(ImDrawList* list, ImFont* font, float size, const float y, const ImU32 tint, const char* text)
        {
            if (!font || !*text) {
                return;
            }
            auto extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
            const float room = kLayoutWidth - 48.0f;
            if (extent.x > room) {
                size *= room / extent.x;
                extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
            }
            list->AddText(font, size, { (kLayoutWidth - extent.x) * 0.5f, y }, tint, text);
        }

        void RPSUI_CALL drawLabel(const ui::framework::PanelDrawFrame* frame, void*) noexcept
        {
            if (!frame || frame->size < sizeof(*frame) || !frame->theme) {
                return;
            }
            Text part{};
            Text weapon{};
            {
                const std::scoped_lock lock(s_state.shared.mutex);
                part = s_state.shared.part;
                weapon = s_state.shared.weapon;
            }
            try {
                RPSUI_IMGUI_BIND(frame->imgui);
                const auto& theme = *frame->theme;
                auto* list = ImGui::GetBackgroundDrawList();
                auto* strong = static_cast<ImFont*>(frame->fonts[static_cast<std::uint32_t>(ui::framework::FontRole::Strong)]);
                auto* body = static_cast<ImFont*>(frame->fonts[static_cast<std::uint32_t>(ui::framework::FontRole::Interface)]);
                const bool twoLines = weapon[0] != 0;
                list->AddRectFilled({ 8.0f, 8.0f }, { kLayoutWidth - 8.0f, kLayoutHeight - 8.0f },
                    color(theme.background, 0.82f), 18.0f);
                list->AddRect({ 8.0f, 8.0f }, { kLayoutWidth - 8.0f, kLayoutHeight - 8.0f }, color(theme.border, 0.9f),
                    18.0f, 3.0f);
                line(list, strong ? strong : body, 66.0f, twoLines ? 30.0f : 58.0f, color(theme.text), part.data());
                if (twoLines) {
                    line(list, body ? body : strong, 46.0f, 110.0f, color(theme.textMuted), weapon.data());
                }
            } catch (...) {
            }
        }

        [[nodiscard]] bool bind() noexcept
        {
            if (s_state.panel) {
                return s_state.framework->isFrameworkReady();
            }
            if (s_state.retry > 0) {
                --s_state.retry;
                return false;
            }
            s_state.retry = kBindRetryCalls;
            const auto module = ::GetModuleHandleW(ui::kModuleName);
            const auto query =
                module ? reinterpret_cast<ui::QueryInterfaceV1>(::GetProcAddress(module, ui::kQueryExportName)) : nullptr;
            const ui::passive_panel::Api* passive{};
            if (ui::acquire(query, s_state.framework) != ui::Result::Ok || ui::acquire(query, s_state.draw) != ui::Result::Ok ||
                ui::acquire(query, passive) != ui::Result::Ok || !s_state.framework->isFrameworkReady()) {
                if (!s_state.unavailableReported) {
                    s_state.unavailableReported = true;
                    spdlog::info("RPS UI Framework 2.0 is not ready; part labels and slot markers stay hidden until it is");
                }
                return false;
            }
            if (!s_state.owner) {
                ui::framework::ConsumerRegistration registration{};
                std::snprintf(registration.consumerId, sizeof(registration.consumerId), "%s", "rock.attachment-detach");
                std::snprintf(registration.displayName, sizeof(registration.displayName), "%s", "ROCK Attachment Detach");
                ui::framework::ConsumerHandle handle{};
                if (const auto result = s_state.framework->registerConsumer(&registration, &handle);
                    result != ui::Result::Ok || !handle.ownerToken) {
                    spdlog::warn("RPS UI refused the consumer (result {}); part labels stay hidden",
                        static_cast<std::uint32_t>(result));
                    return false;
                }
                s_state.owner = handle.ownerToken;
            }
            ui::framework::PanelRegistration panel{};
            std::snprintf(panel.panelId, sizeof(panel.panelId), "%s", "rock.attachment-detach.label");
            std::snprintf(panel.displayName, sizeof(panel.displayName), "%s", "Weapon part label");
            panel.layoutWidth = kLayoutWidth;
            panel.layoutHeight = kLayoutHeight;
            panel.defaultPhysicalWidth = kPhysicalWidth;
            panel.minimumPhysicalWidth = kPhysicalWidth * 0.5f;
            panel.maximumPhysicalWidth = kPhysicalWidth * 2.0f;
            panel.flags = static_cast<std::uint32_t>(ui::framework::PanelFlag::Transparent) |
                static_cast<std::uint32_t>(ui::framework::PanelFlag::FixedSize);
            panel.sortOrder = 80;
            panel.imgui = RPSUI_IMGUI_BUILD();
            panel.drawCallback = &drawLabel;
            if (const auto result = passive->registerPanel(s_state.owner, &panel, &s_state.panel);
                result != ui::Result::Ok || !s_state.panel) {
                s_state.panel = 0;
                spdlog::warn("RPS UI refused the part label panel (result {})", static_cast<std::uint32_t>(result));
                return false;
            }
            spdlog::info("Part labels and slot markers draw through RPS UI Framework");
            return true;
        }

        struct Vector
        {
            float x, y, z;
        };

        [[nodiscard]] Vector cross(const Vector& a, const Vector& b) noexcept
        {
            return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
        }

        [[nodiscard]] std::optional<Vector> normalized(const Vector& v) noexcept
        {
            const float length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
            if (!std::isfinite(length) || length < 1.0e-4f) {
                return std::nullopt;
            }
            return Vector{ v.x / length, v.y / length, v.z / length };
        }

        void copyText(Text& to, const std::string& from) noexcept
        {
            std::snprintf(to.data(), to.size(), "%s", from.c_str());
        }

        void closePanel() noexcept
        {
            if (!s_state.open) {
                return;
            }
            s_state.open = false;
            ui::framework::PanelPresentation next{};
            next.sequence = ++s_state.sequence;
            static_cast<void>(s_state.framework->submitPanelPresentation(s_state.owner, s_state.panel, &next));
        }

        void clearMarker() noexcept
        {
            if (s_state.marker) {
                s_state.marker = false;
                static_cast<void>(s_state.draw->clear(s_state.owner));
            }
        }
    }

    void show(const Label& label, const std::optional<Point>& slot) noexcept
    {
        try {
            if (!bind()) {
                return;
            }
            if (label.part != s_state.part || label.weapon != s_state.weapon) {
                s_state.part = label.part;
                s_state.weapon = label.weapon;
                const std::scoped_lock lock(s_state.shared.mutex);
                copyText(s_state.shared.part, label.part);
                copyText(s_state.shared.weapon, label.weapon);
            }
            const Vector center{ label.anchor.x, label.anchor.y, label.anchor.z + kLift };
            const auto front = normalized({ label.viewer.x - center.x, label.viewer.y - center.y, label.viewer.z - center.z });
            const auto right = front ? normalized(cross({ 0.0f, 0.0f, 1.0f }, *front)) : std::nullopt;
            if (!right) {
                closePanel();
            } else {
                const auto up = cross(*front, *right);
                ui::framework::PanelPresentation next{};
                next.sequence = ++s_state.sequence;
                next.open = 1;
                next.pose.center[0] = center.x;
                next.pose.center[1] = center.y;
                next.pose.center[2] = center.z;
                next.pose.right[0] = right->x;
                next.pose.right[1] = right->y;
                next.pose.right[2] = right->z;
                next.pose.up[0] = up.x;
                next.pose.up[1] = up.y;
                next.pose.up[2] = up.z;
                next.pose.front[0] = front->x;
                next.pose.front[1] = front->y;
                next.pose.front[2] = front->z;
                next.pose.physicalWidth = kPhysicalWidth;
                next.pose.physicalHeight = kPhysicalWidth * kLayoutHeight / kLayoutWidth;
                const auto result = s_state.framework->submitPanelPresentation(s_state.owner, s_state.panel, &next);
                if (result != ui::Result::Ok && result != s_state.lastPresentation) {
                    spdlog::warn("RPS UI refused the part label pose (result {})", static_cast<std::uint32_t>(result));
                }
                s_state.lastPresentation = result;
                s_state.open = result == ui::Result::Ok;
            }
            if (!slot) {
                clearMarker();
                return;
            }
            ui::world_draw::Sphere sphere{};
            sphere.center[0] = slot->x;
            sphere.center[1] = slot->y;
            sphere.center[2] = slot->z;
            sphere.radius = kMarkerRadius;
            sphere.color[0] = 0.45f;
            sphere.color[1] = 0.95f;
            sphere.color[2] = 0.6f;
            sphere.color[3] = 0.9f;
            ui::world_draw::Publication publication{};
            publication.leaseFrames = 2;
            publication.sphereCount = 1;
            publication.spheres = &sphere;
            s_state.marker = s_state.draw->submit(s_state.owner, &publication) == ui::Result::Ok;
        } catch (...) {
            spdlog::error("Part label presentation failed");
        }
    }

    void hide() noexcept
    {
        if (!s_state.panel) {
            return;
        }
        closePanel();
        clearMarker();
    }
}
