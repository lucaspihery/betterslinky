#include "modules/visual/notifications.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "config/settings.hpp"
#include "gui/gui_internal.hpp"
#include "gui/gui_renderer.hpp"
#include "gui/widgets.hpp"
#include "modules/module_interop.hpp"
#include "modules/visual/gui.hpp"
#include "nanovg.h"
#include "util/keycodes.hpp"
#include "util/math.hpp"

namespace slinky::modules {

namespace {

constexpr size_t kMaxToasts = 10;
constexpr size_t kToastTextMaxChars = 101; // 0x65 passed to snprintf

constexpr const char* kProfileActionNames[4] = {
    "Loaded profile",
    "Saved profile",
    nullptr,
    "Deleted profile",
};

constexpr float kToastLifetime = 5.0f;
constexpr float kToastFade = 0.2f;

// Toast kinds. The badge label and colour come from the kind.
enum ToastKind : int32_t {
    kToastSuccess  = 0, // profile actions
    kToastInfo     = 1, // welcome, friends
    kToastError    = 2,
    kToastEnabled  = 3,
    kToastDisabled = 4,
    kToastAlert    = 5, // alerts posted by modules (Bed Tracker)
};

constexpr const char* kPositionOptions[4] = {"Top left", "Top right", "Bottom left", "Bottom right"};

// 112-byte toast slot (@ 0x1803191E0)
struct ToastEntry {
    int32_t kind = 0;        // +0x00 (ToastKind)
    char text[104]{};        // +0x04..+0x6B
    float elapsed = 0.0f;    // +0x6C
};
static_assert(sizeof(ToastEntry) == 0x70, "ToastEntry must be 112 bytes");

config::BoolSetting s_hide_ingame{{}, "In-game", false, false};
config::BoolSetting s_hide_hold_notifs{{}, "Hold bind is used", true, false};
config::BoolSetting s_hide_bind_only{{}, "Module is bind-only", true, false};
config::BoolSetting s_show_combat{{}, "Combat", true, false};
config::BoolSetting s_show_move{{}, "Move", true, false};
config::BoolSetting s_show_block{{}, "Block", true, false};
config::BoolSetting s_show_visual{{}, "Visual", true, false};
config::BoolSetting s_show_utility{{}, "Utility", true, false};
config::ModeSetting s_position{{}, "Position", 4, 0, kPositionOptions, 0, 0, false, {}};
config::BoolSetting s_progress_bar{{}, "Progress bar", true, false};

std::atomic<uint8_t> s_welcome_shown{0};  // byte_1803191B0
const char* s_pending_enabled_name = nullptr;  // qword_1803191B8
uint32_t s_pending_enabled_count = 0;          // dword_1803191C0
const char* s_pending_disabled_name = nullptr; // qword_1803191C8
uint32_t s_pending_disabled_count = 0;         // dword_1803191D0
size_t s_toast_count = 0;                      // qword_1803191D8
ToastEntry s_toasts[kMaxToasts]{};             // unk_1803191E0
size_t s_toast_head = 0;                       // qword_180319640

// Toasts posted by other modules, possibly from another thread; moved into the ring each frame.
std::mutex s_posted_mutex;
std::vector<std::pair<int32_t, std::string>> s_posted;

ToastEntry& push_toast_slot(int32_t kind) noexcept {
    const size_t slot = (s_toast_head + s_toast_count) % kMaxToasts;
    ToastEntry& dst = s_toasts[slot];
    dst.kind = kind;
    dst.elapsed = 0.0f;
    if (s_toast_count == kMaxToasts) {
        ++s_toast_head;
    } else {
        ++s_toast_count;
    }
    return dst;
}

bool is_category_visible(events::ModuleCategory cat) noexcept {
    switch (cat) {
        case events::ModuleCategory::Combat:  return s_show_combat.value;
        case events::ModuleCategory::Move:    return s_show_move.value;
        case events::ModuleCategory::Visual:  return s_show_visual.value;
        case events::ModuleCategory::Block:   return s_show_block.value;
        case events::ModuleCategory::Utility: return s_show_utility.value;
        default:                              return true;
    }
}

// Matches sub_180056770
void on_module_state_changed(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::ModuleStateChangedEvent*>(raw_event);
    events::Module* mod = ev->module;

    if (mod == get_notifications_module()) {
        if (!ev->enabled) {
            s_toast_count = 0;
            return;
        }
        uint8_t expected = 0;
        if (s_welcome_shown.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            ToastEntry& toast = push_toast_slot(kToastInfo);
            const char* key_name = input::get_key_name(get_gui_module()->keybind);
            std::snprintf(toast.text, kToastTextMaxChars, "Press %s to open GUI", key_name);
        }
        return;
    }

    const uint32_t flags = mod->flags;
    if ((flags & events::kModuleFlagGlobalSettings) != 0) {
        return;
    }
    if ((flags & events::kModuleFlagNoToggleSwitch) != 0 && s_hide_bind_only.value) {
        return;
    }
    if (mod->hold_mode && s_hide_hold_notifs.value) {
        return;
    }
    if (!is_category_visible(mod->category)) {
        return;
    }

    if (ev->enabled) {
        s_pending_enabled_name = mod->name;
        ++s_pending_enabled_count;
    } else {
        s_pending_disabled_name = mod->name;
        ++s_pending_disabled_count;
    }
}

// Matches sub_180056910
void on_gui_frame_poll(void* raw_event) noexcept {
    auto* ev = static_cast<events::GuiFramePollEvent*>(raw_event);

    if (s_hide_ingame.value && !get_gui_module()->enabled) {
        s_toast_count = 0;
        s_pending_enabled_count = 0;
        s_pending_disabled_count = 0;
        return;
    }

    {
        std::lock_guard<std::mutex> lock(s_posted_mutex);
        for (const auto& [kind, text] : s_posted) {
            ToastEntry& toast = push_toast_slot(kind);
            std::snprintf(toast.text, kToastTextMaxChars, "%s", text.c_str());
        }
        s_posted.clear();
    }

    while (s_toast_count > 0 && s_toasts[s_toast_head % kMaxToasts].elapsed > kToastLifetime) {
        ++s_toast_head;
        --s_toast_count;
    }

    if (s_pending_enabled_count > 0) {
        ToastEntry& toast = push_toast_slot(kToastEnabled);
        if (s_pending_enabled_count == 1) {
            std::snprintf(toast.text, kToastTextMaxChars, "%s %s", "Enabled", s_pending_enabled_name);
        } else {
            std::snprintf(toast.text, kToastTextMaxChars, "%s %u mods", "Enabled", s_pending_enabled_count);
        }
        s_pending_enabled_count = 0;
    }

    if (s_pending_disabled_count > 0) {
        ToastEntry& toast = push_toast_slot(kToastDisabled);
        if (s_pending_disabled_count == 1) {
            std::snprintf(toast.text, kToastTextMaxChars, "%s %s", "Disabled", s_pending_disabled_name);
        } else {
            std::snprintf(toast.text, kToastTextMaxChars, "%s %u mods", "Disabled", s_pending_disabled_count);
        }
        s_pending_disabled_count = 0;
    }

    if (s_toast_count == 0) {
        return;
    }

    ev->render_flags |= 1u;
    bool animating = false;
    for (size_t i = 0; i < s_toast_count; ++i) {
        ToastEntry& toast = s_toasts[(s_toast_head + i) % kMaxToasts];
        toast.elapsed += ev->delta_time;
        const double t = static_cast<double>(toast.elapsed);
        if (t < kToastFade || t > kToastLifetime - kToastFade) {
            animating = true;
        }
    }

    // The progress bar shrinks every frame, so it needs a redraw for as long as a toast is shown.
    if (animating || s_progress_bar.value) {
        ev->render_flags |= 3u;
    }
}

struct ToastStyle {
    const char* label;
    NVGcolor color;
};

ToastStyle toast_style(int32_t kind) noexcept {
    const math::Color3f acc = gui_get_accent_color();
    const NVGcolor accent = nvgRGBf(acc.r, acc.g, acc.b);
    switch (kind) {
        case kToastSuccess:  return {"OK", gui::detail::color_success()};
        case kToastError:    return {"ERROR", gui::detail::color_danger()};
        case kToastEnabled:  return {"ON", accent};
        case kToastDisabled: return {"OFF", gui::detail::color_text_muted()};
        case kToastAlert:    return {"ALERT", gui::detail::color_danger()};
        case kToastInfo:
        default:             return {"INFO", accent};
    }
}

// Matches sub_180056C20 (reworked: state badge, progress bar, configurable corner)
void on_gui_render_2d(void* raw_event) noexcept {
    if (s_toast_count == 0) {
        return;
    }
    if (s_hide_ingame.value && !get_gui_module()->enabled) {
        return;
    }

    const auto* ev = static_cast<const events::GuiRender2DEvent*>(raw_event);
    gui::GuiRenderer* renderer = ev->renderer;
    NVGcontext* vg = renderer->vg;

    constexpr float kMargin = 12.0f;
    constexpr float kToastH = 42.0f;
    constexpr float kSpacing = 8.0f;
    constexpr float kBadgeMinW = 44.0f;

    const bool right = (s_position.value == 1 || s_position.value == 3);
    const bool bottom = (s_position.value == 2 || s_position.value == 3);

    float cur_y = bottom ? renderer->logical_height - kMargin - kToastH : kMargin;
    for (size_t i = 0; i < s_toast_count; ++i) {
        const ToastEntry& toast = s_toasts[(s_toast_head + i) % kMaxToasts];
        const float t = toast.elapsed;

        float anim = 1.0f;
        if (t < kToastFade) {
            anim = math::smoothstep01(t / kToastFade);
        } else if (t > kToastLifetime - kToastFade) {
            anim = math::smoothstep01((kToastLifetime - t) / kToastFade);
        }
        anim = math::clampf(0.0f, 1.0f, anim);

        const ToastStyle style = toast_style(toast.kind);

        nvgFontSize(vg, 13.0f);
        renderer->select_font(gui::kFontBold);
        const float badge_text_w = nvgTextBounds(vg, 0.0f, 0.0f, style.label, nullptr, nullptr);
        const float badge_w = std::fmax(kBadgeMinW, badge_text_w + 20.0f);

        nvgFontSize(vg, 14.0f);
        renderer->select_font(gui::kFontRegular);
        const float text_w = nvgTextBounds(vg, 0.0f, 0.0f, toast.text, nullptr, nullptr);
        const float toast_w = badge_w + text_w + 32.0f;

        const float slide = (1.0f - anim) * 100.0f;
        const float x = right
            ? renderer->logical_width - kMargin - toast_w + slide
            : kMargin - slide;

        nvgGlobalAlpha(vg, anim);

        const math::Vec4f outer_rect = math::make_rect(x, cur_y, toast_w, kToastH);
        nvgFillColor(vg, gui::detail::color_card_bg());
        renderer->fill_rounded_rect(outer_rect, 20.0f);

        const math::Vec4f badge_rect = math::make_rect(
            outer_rect.x + 8.0f,
            outer_rect.y + 8.0f,
            badge_w,
            outer_rect.h - 16.0f);
        nvgFillColor(vg, nvgTransRGBAf(style.color, 0.15f));
        renderer->fill_rounded_rect(badge_rect, 10.0f);

        nvgFontSize(vg, 13.0f);
        nvgFillColor(vg, style.color);
        renderer->draw_text(badge_rect, gui::kTextAlignCenterMiddle, gui::kFontBold, style.label);

        const math::Vec4f msg_rect = math::make_rect(
            badge_rect.x + badge_rect.w + 8.0f,
            outer_rect.y,
            outer_rect.w - badge_rect.w - 16.0f,
            outer_rect.h);
        nvgFontSize(vg, 14.0f);
        nvgFillColor(vg, gui::detail::color_text_primary());
        renderer->draw_text(msg_rect, gui::kTextAlignLeftMiddle, gui::kFontRegular, toast.text);

        if (s_progress_bar.value) {
            // Thin bar under the text that empties over the toast's lifetime.
            const float remaining = math::clampf(0.0f, 1.0f, 1.0f - t / kToastLifetime);
            const float track_x = outer_rect.x + 18.0f;
            const float track_w = outer_rect.w - 36.0f;
            const float bar_y = outer_rect.y + outer_rect.h - 4.0f;
            nvgFillColor(vg, nvgTransRGBAf(style.color, 0.15f));
            renderer->fill_rounded_rect(math::make_rect(track_x, bar_y, track_w, 2.0f), 1.0f);
            nvgFillColor(vg, style.color);
            renderer->fill_rounded_rect(math::make_rect(track_x, bar_y, track_w * remaining, 2.0f), 1.0f);
        }

        const float step = anim * (kToastH + kSpacing);
        cur_y += bottom ? -step : step;
    }

    nvgGlobalAlpha(vg, 1.0f);
}

// Matches sub_1800570D0
void on_profile_action(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::ProfileActionEvent*>(raw_event);
    if (ev->action == 2 || ev->action < 0 || ev->action > 3) {
        return;
    }

    const char* action_str = kProfileActionNames[ev->action];
    const char* profile_name = (ev->profile_name != nullptr) ? ev->profile_name : "Default";
    ToastEntry& toast = push_toast_slot(kToastSuccess);
    std::snprintf(toast.text, kToastTextMaxChars, "%s %s", action_str, profile_name);
}

// Matches sub_1800571A0
void on_error_notification(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::ErrorNotificationEvent*>(raw_event);
    ToastEntry& toast = push_toast_slot(kToastError);
    if (ev->custom_message != nullptr) {
        std::snprintf(toast.text, kToastTextMaxChars, "%s", ev->custom_message);
    } else {
        std::snprintf(toast.text, kToastTextMaxChars, "Error code %d", ev->error_code);
    }
}

// Matches sub_180057260
void on_friend_changed(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::FriendChangedEvent*>(raw_event);
    ToastEntry& toast = push_toast_slot(kToastInfo);
    const char* msg = ev->added ? "Friend added" : "Friend removed";
    std::memcpy(toast.text, msg, std::strlen(msg) + 1);
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Appearance");
    s_position.render(gui, renderer);
    s_progress_bar.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Hide if");
    s_hide_ingame.render(gui, renderer);
    s_hide_hold_notifs.render(gui, renderer);
    s_hide_bind_only.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Visible mod categories");
    s_show_combat.render(gui, renderer);
    s_show_move.render(gui, renderer);
    s_show_block.render(gui, renderer);
    s_show_visual.render(gui, renderer);
    s_show_utility.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_hide_ingame.visit(ar, "hide_ingame");
    s_hide_hold_notifs.visit(ar, "hide_hold_notifs");
    s_hide_bind_only.visit(ar, "hide_bind_only");
    s_show_combat.visit(ar, "show_combat");
    s_show_move.visit(ar, "show_move");
    s_show_block.visit(ar, "show_block");
    s_show_visual.visit(ar, "show_visual");
    s_show_utility.visit(ar, "show_utility");
    s_position.visit(ar, "position");
    s_progress_bar.visit(ar, "progress_bar");
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "Notifications";
    mod.description = "Informs you when certain actions are performed.";
    mod.category = events::ModuleCategory::Visual;
    mod.flags = events::kModuleFlagNoKeybind |
                events::kModuleFlagNoToggleSwitch |
                events::kModuleFlagHiddenFromHud;
    mod.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0};
    mod.events[events::kEventGuiFramePoll] = {&on_gui_frame_poll, 0};
    mod.events[events::kEventGuiRender2D] = {&on_gui_render_2d, -100};
    mod.events[events::kEventProfileAction] = {&on_profile_action, 0};
    mod.events[events::kEventErrorNotification] = {&on_error_notification, 0};
    mod.events[events::kEventFriendChanged] = {&on_friend_changed, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    return mod;
}

} // namespace

// Matches sub_180056760
bool post_notification(NotificationKind kind, const char* text) noexcept {
    if (text == nullptr || !get_notifications_module()->enabled ||
        (s_hide_ingame.value && !get_gui_module()->enabled)) {
        return false;
    }
    int32_t toast_kind = kToastInfo;
    switch (kind) {
        case NotificationKind::Success: toast_kind = kToastSuccess; break;
        case NotificationKind::Error:   toast_kind = kToastError; break;
        case NotificationKind::Alert:   toast_kind = kToastAlert; break;
        case NotificationKind::Info:
        default:                        toast_kind = kToastInfo; break;
    }
    try {
        std::lock_guard<std::mutex> lock(s_posted_mutex);
        if (s_posted.size() < kMaxToasts) {
            s_posted.emplace_back(toast_kind, text);
        }
    } catch (...) {
        return false;
    }
    return true;
}

void notifications_reset_welcome_toast() noexcept {
    s_welcome_shown.exchange(0, std::memory_order_acq_rel);
}

events::Module* get_notifications_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

} // namespace slinky::modules
