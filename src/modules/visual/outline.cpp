#include "modules/visual/outline.hpp"

#include <cstdio>
#include <glad/glad.h>

#include "config/settings.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"

namespace slinky::modules {

namespace {

constexpr const char* kModeOptions[1] = {"Modern"};

config::ModeSetting s_mode{
    {}, "Mode", 1, 0, kModeOptions, 0, 0, false
};
config::ColorSetting s_color{"Color", {0.8f, 0.3f, 0.9f}, {0.0f, 0.0f, 0.0f}};
config::FloatSetting s_thickness{
    {}, "Thickness", "%0.0f", 1.0f, 0.0f, 1.0f, 10.0f, 4.0f, 0.0f
};
config::FloatSetting s_intensity{
    {}, "Intensity", "%0.2f", 0.05f, 0.0f, 0.25f, 3.0f, 1.50f, 0.0f
};
config::BoolSetting s_occluded_only{{}, "Occluded only", false, false};
config::BoolSetting s_ignore_friends{{}, "Ignore friends", false, false};
config::BoolSetting s_hide_in_inventory{{}, "Hide in inventory", true, false};

bool s_in_gui = false;

void on_game_tick(void* raw_event) noexcept {
    if (!s_hide_in_inventory.value) {
        s_in_gui = false;
        return;
    }
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    s_in_gui = !ctx->in_game_focus;
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Outline");
    s_mode.render(gui, renderer);
    s_color.render(gui, renderer);
    s_thickness.render(gui, renderer);
    s_intensity.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Filters");
    s_occluded_only.render(gui, renderer);
    s_ignore_friends.render(gui, renderer);
    s_hide_in_inventory.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_mode.visit(ar, "mode");
    s_color.visit(ar, "color");
    s_thickness.visit(ar, "thickness");
    s_intensity.visit(ar, "intensity");
    s_occluded_only.visit(ar, "occluded_only");
    s_ignore_friends.visit(ar, "ignore_friends");
    s_hide_in_inventory.visit(ar, "hide_in_inventory");
}

int format_hud_tag(char* out_buf) noexcept {
    return std::snprintf(out_buf, 32, "%s", kModeOptions[s_mode.value]);
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "Outline";
    mod.description = "Renders a glow outline around players.";
    mod.category = events::ModuleCategory::Visual;
    mod.events[events::kEventGameTick] = {&on_game_tick, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    mod.format_hud_tag = &format_hud_tag;
    return mod;
}

} // namespace

void outline_render_living_model(
    events::JniContext* jni,
    jobject renderer,
    jobject entity,
    double x,
    double y,
    double z,
    float entity_yaw,
    float partial_ticks) noexcept
{
    if (!get_outline_module()->enabled) {
        return;
    }

    if (s_in_gui) {
        return;
    }

    const uint32_t exclude_mask = s_ignore_friends.value
        ? minecraft::kPlayerTagExcludedMask
        : minecraft::kPlayerTagBot;

    if (minecraft::player_has_tag_flags(jni, entity, exclude_mask)) {
        return;
    }

    // Raw GL calls bypass GlStateManager tracking so the entity renderer's
    // internal GlStateManager calls become no-ops and our state sticks.
    if (s_occluded_only.value) {
        glDepthFunc(GL_GREATER);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_LIGHTING);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);

    const float alpha = (s_intensity.value < 1.0f)
        ? s_intensity.value
        : 1.0f;
    glColor4f(s_color.value.r, s_color.value.g, s_color.value.b, alpha);

    glPushMatrix();
    const float scale = 1.0f + s_thickness.value * 0.015f;
    glTranslated(x, y + 0.9, z);
    glScalef(scale, scale, scale);
    glTranslated(-x, -(y + 0.9), -z);

    minecraft::renderer_living_do_render_super(
        jni, renderer, entity, x, y, z, entity_yaw, partial_ticks);

    glPopMatrix();

    // Restore GL state to match GlStateManager's tracked values.
    glCullFace(GL_BACK);
    if (s_occluded_only.value) {
        glDepthFunc(GL_LEQUAL);
    } else {
        glEnable(GL_DEPTH_TEST);
    }
    glEnable(GL_TEXTURE_2D);
    glEnable(GL_LIGHTING);
    glDisable(GL_BLEND);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
}

events::Module* get_outline_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

} // namespace slinky::modules
