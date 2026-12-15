#include "modules/combat/knockback_displace.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include <glad/glad.h>

#include "config/settings.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"
#include "util/math.hpp"
#include "util/random.hpp"
#include "util/time.hpp"

namespace slinky::modules {

namespace {

constexpr const char* kDirectionOptions[] = {
    "Left",
    "Right",
    "Random",
    "Strafe",
    "Strafe (inverted)",
    "Auto",
};

std::atomic<bool> s_hold_outbound{false};
bool s_displacing_this_tick = false;
bool s_displaced_prev_tick = false;
bool s_aimed_at_target_on_attack = false;
uint32_t s_target_hurt_cooldown_ticks = 0;
int32_t s_cooldown_ticks = 0;
math::Vec2f s_saved_rotation{};
int32_t s_strafe_sign = 0;

bool s_render_indicator = false;
uint32_t s_indicator_fade_ticks = 0;
math::Vec3d s_indicator_target_pos{};
math::Vec3d s_indicator_target_prev_pos{};
float s_indicator_displaced_yaw = 0.0f;
double s_indicator_spawn_time = 0.0;

void on_outgoing_packet(void* event) noexcept;
void on_rotation_spoof_query(void* event) noexcept;
void on_pre_attack_or_use_entity(void* event) noexcept;
void on_post_attack_or_use_entity(void* event) noexcept;
void on_post_living_update(void* event) noexcept;
void on_render_world_3d(void* event) noexcept;
void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept;
void visit_config(config::ConfigArchive* ar) noexcept;
int format_hud_tag(char* out_buf) noexcept;

struct KnockbackDisplaceModule {
    events::Module base{};
    config::FloatSetting cooldown{{}, "Cooldown", "%.0f ms", 0.0f, 50.0f, 0.0f, 40.0f, 5.0f, 5.0f};
    config::FloatSetting angle{{}, "Angle", "%.0f\xC2\xB0", 0.0f, 0.0f, 45.0f, 180.0f, 90.0f, 90.0f};
    config::BoolSetting require_no_kb{{}, "Not taking knockback", false, false};
    config::BoolSetting require_weapon{{}, "Holding weapon", false, false};
    config::BoolSetting require_kb_enchant{{}, "Knockback enchantment", false, false};
    config::BoolSetting require_facing_away{{}, "Target facing away", false, false};
    config::ModeSetting direction{{}, "Direction", 6, 0, kDirectionOptions, 0, 0, false};
    config::FloatSetting auto_scan_radius{{}, "Scan radius", "%.0f blocks", 1.0f, 0.0f, 3.0f, 8.0f, 4.0f, 4.0f};
    config::FloatSetting auto_void_depth{{}, "Void depth", "%.0f blocks", 1.0f, 0.0f, 3.0f, 10.0f, 4.0f, 4.0f};
    config::BoolSetting hide_rotation{{}, "Hide rotation from players", false, false};
    config::BoolSetting use_last_strafe{{}, "Use last strafe direction", false, false};

    config::BoolSetting show_indicator{{}, "Show direction indicator", true, true};
    config::ColorSetting indicator_color{"Color", {0.99f, 0.2f, 0.2f}, {0.99f, 0.2f, 0.2f}};
    config::FloatSetting indicator_line_width{{}, "Line width", "%0.0f px", 1.0f, 0.0f, 1.0f, 4.0f, 2.0f, 2.0f};
    config::FloatSetting indicator_length{{}, "Length", "%.1f blocks", 0.1f, 0.0f, 0.5f, 3.0f, 1.5f, 1.5f};

    KnockbackDisplaceModule() noexcept {
        base.name = "Knockback Displace";
        base.description = "Allows dealing knockback at a different angle.";
        base.category = events::ModuleCategory::Combat;
        base.enabled = false;
        base.flags = events::kModuleFlagNone;
        base.keybind = 0;
        base.hold_mode = false;
        base.events[events::kEventOutgoingPacket] = {&on_outgoing_packet, 0};
        base.events[events::kEventRotationSpoofQuery] = {&on_rotation_spoof_query, -1000};
        base.events[events::kEventPreAttackOrUseEntity] = {&on_pre_attack_or_use_entity, 1000};
        base.events[events::kEventPostAttackOrUseEntity] = {&on_post_attack_or_use_entity, 0};
        base.events[events::kEventPostLivingUpdate] = {&on_post_living_update, 1000};
        base.events[events::kEventRenderWorld3D] = {&on_render_world_3d, 0};
        base.render_settings = &render_settings;
        base.visit_config = &visit_config;
        base.format_hud_tag = &format_hud_tag;
    }
};

KnockbackDisplaceModule s_mod{};

// sub_18006C990
bool is_target_facing_away(events::GameContext* ctx, math::Vec2f local_rot, jobject target_mp) noexcept {
    const double target_yaw = mc::other_player_mp_get_target_yaw(ctx->jni, target_mp);
    return std::fabs(math::wrap_degrees_180(static_cast<float>(target_yaw) - local_rot.x)) < 100.0f;
}

// sub_18006C9E0
int32_t choose_displace_direction_sign() noexcept {
    switch (s_mod.direction.value) {
        case 0:
            return -1;
        case 1:
            return 1;
        case 2:
            return random::roll_chance(0.5f) ? 1 : -1;
        case 3:
            return s_strafe_sign;
        case 4:
            return -s_strafe_sign;
        default:
            return 0;
    }
}

bool find_auto_displace_yaw(events::GameContext* ctx, jobject target_entity, float* out_yaw) noexcept {
    const math::Vec3d target_pos = mc::entity_get_position(ctx->jni, target_entity);
    const int32_t target_bx = static_cast<int32_t>(std::floor(target_pos.x));
    const int32_t target_by = static_cast<int32_t>(std::floor(target_pos.y));
    const int32_t target_bz = static_cast<int32_t>(std::floor(target_pos.z));

    const int32_t scan_r = static_cast<int32_t>(s_mod.auto_scan_radius.value);
    const int32_t depth = static_cast<int32_t>(s_mod.auto_void_depth.value);

    float best_yaw = 0.0f;
    double best_dist_sq = 1e18;
    bool found = false;

    jobject mutable_pos = mc::block_pos_new(ctx->jni, 0, 0, 0);
    if (mutable_pos == nullptr) {
        return false;
    }

    constexpr double kRad2Deg = 180.0 / 3.14159265358979323846;

    for (int32_t dx = -scan_r; dx <= scan_r; ++dx) {
        for (int32_t dz = -scan_r; dz <= scan_r; ++dz) {
            if (dx == 0 && dz == 0) {
                continue;
            }

            const int32_t bx = target_bx + dx;
            const int32_t bz = target_bz + dz;

            bool has_ground = false;
            for (int32_t dy = 0; dy >= -depth; --dy) {
                jobject block = mc::world_get_block_mutable_pos(
                    ctx->jni, ctx->world, mutable_pos, bx, target_by + dy, bz);
                if (block != nullptr && mc::block_get_id(ctx->jni, block) != 0) {
                    has_ground = true;
                    break;
                }
            }

            if (!has_ground) {
                const double dist_sq = static_cast<double>(dx * dx + dz * dz);
                if (dist_sq < best_dist_sq) {
                    best_dist_sq = dist_sq;
                    const double angle = std::atan2(static_cast<double>(-dx), static_cast<double>(dz));
                    best_yaw = static_cast<float>(angle * kRad2Deg);
                    found = true;
                }
            }
        }
    }

    if (found) {
        *out_yaw = best_yaw;
    }
    return found;
}

// sub_18006C360
void on_outgoing_packet(void* event) noexcept {
    auto* ev = static_cast<events::NettyPacketEvent*>(event);
    if (s_hold_outbound.load(std::memory_order_acquire)) {
        ev->action = 1;
    }
}

// sub_18006C380
void on_rotation_spoof_query(void* event) noexcept {
    auto* ev = static_cast<events::RotationSpoofEvent*>(event);
    if (s_displacing_this_tick || s_displaced_prev_tick) {
        ev->move_fix = false;
    }
}

// sub_18006C3A0
void on_pre_attack_or_use_entity(void* event) noexcept {
    auto* ev = static_cast<events::AttackOrUseEntityEvent*>(event);
    if (s_displacing_this_tick) {
        ev->cancelled = true;
        return;
    }
    if (!ev->is_attack) {
        return;
    }

    events::GameContext* ctx = ev->ctx;
    jobject mop = mc::mc_get_object_mouse_over(ctx->jni, ctx->minecraft);
    if (mop == nullptr || mc::mop_get_type_ordinal(ctx->jni, mop) != 2) {
        return;
    }

    jobject hit_entity = mc::mop_get_entity_hit(ctx->jni, mop);
    jobject target_mp = mc::as_entity_other_player_mp(ctx->jni, hit_entity);
    if (target_mp == nullptr || mc::player_has_tag_flags(ctx->jni, target_mp, mc::kPlayerTagExcludedMask)) {
        return;
    }

    s_aimed_at_target_on_attack = true;
    if (s_displaced_prev_tick ||
        s_target_hurt_cooldown_ticks < 9u ||
        s_mod.cooldown.value > static_cast<float>(s_cooldown_ticks) ||
        timer_range_is_manipulating() ||
        (s_mod.require_no_kb.value && mc::target_tracker_is_moving_away(ctx->target_tracker))) {
        return;
    }

    uint32_t weapon_flags = 0;
    const bool holding_weapon = weapons_is_holding_weapon(ctx->jni, ctx->local_player, &weapon_flags);
    if (s_mod.require_weapon.value && !holding_weapon) {
        return;
    }
    if ((weapon_flags & 2u) == 0 &&
        (s_mod.require_kb_enchant.value || !mc::entity_is_sprinting(ctx->jni, ctx->local_player))) {
        return;
    }

    s_saved_rotation = mc::entity_get_rotation(ctx->jni, ctx->local_player);
    if (s_mod.require_facing_away.value && !is_target_facing_away(ctx, s_saved_rotation, target_mp)) {
        return;
    }

    float yaw_delta = 0.0f;
    if (s_mod.direction.value == 5) {
        float auto_yaw = 0.0f;
        if (!find_auto_displace_yaw(ctx, target_mp, &auto_yaw)) {
            return;
        }
        if (!mc::try_claim_aim_priority(200u)) {
            return;
        }
        yaw_delta = math::wrap_degrees_180(auto_yaw - s_saved_rotation.x);
    } else {
        const int32_t dir_sign = choose_displace_direction_sign();
        if (dir_sign == 0 || !mc::try_claim_aim_priority(200u)) {
            return;
        }
        yaw_delta = (s_mod.angle.value - random::uniform_range({0.0f, 10.0f})) * static_cast<float>(dir_sign);
    }

    mc::update_rotation_spoof_state(ctx, true, false, false, s_saved_rotation);
    s_displacing_this_tick = true;

    const bool positive_pitch = random::roll_chance(0.5f);
    float pitch_delta = random::uniform_range({10.0f, 20.0f});
    if (!positive_pitch) {
        pitch_delta = -pitch_delta;
    }

    mc::queue_aim_rotation_delta({yaw_delta, pitch_delta});
    mc::apply_pending_aim_rotation(ctx->jni, ctx->local_player, false);

    if (s_mod.show_indicator.value) {
        s_indicator_target_prev_pos = mc::entity_get_prev_position(ctx->jni, target_mp);
        s_indicator_target_pos = mc::entity_get_position(ctx->jni, target_mp);
        s_indicator_displaced_yaw = s_saved_rotation.x + yaw_delta;
        s_indicator_fade_ticks = 20;
        s_indicator_spawn_time = time::now_seconds();
        s_render_indicator = true;
    }

    if (s_mod.hide_rotation.value) {
        s_hold_outbound.exchange(true, std::memory_order_seq_cst);
    }
    ev->cancelled = true;
    s_cooldown_ticks = 0;
}

// sub_18006C610
void on_post_attack_or_use_entity(void* event) noexcept {
    auto* ev = static_cast<events::AttackOrUseEntityEvent*>(event);
    if (ev->is_attack && s_target_hurt_cooldown_ticks >= 10u && s_aimed_at_target_on_attack) {
        s_target_hurt_cooldown_ticks = 0;
    }
}

// sub_18006C640
void on_post_living_update(void* event) noexcept {
    ++s_target_hurt_cooldown_ticks;
    ++s_cooldown_ticks;
    s_displaced_prev_tick = s_displacing_this_tick;
    s_aimed_at_target_on_attack = false;

    auto* ev = static_cast<events::ContextEvent*>(event);
    events::GameContext* ctx = ev->ctx;
    if (ctx->in_game_focus) {
        const float move_strafe = mc::living_get_move_strafing(ctx->jni, ctx->local_player);
        const int32_t cur_strafe_sign = (move_strafe > 0.0f ? 1 : 0) - (0.0f > move_strafe ? 1 : 0);
        if (!s_mod.use_last_strafe.value || cur_strafe_sign != 0) {
            s_strafe_sign = cur_strafe_sign;
        }

        if (s_displacing_this_tick) {
            if (mc::try_claim_aim_priority(200u)) {
                const math::Vec2f cur_rot = mc::entity_get_rotation(ctx->jni, ctx->local_player);
                const math::Vec2f pending = mc::get_pending_aim_rotation_delta();
                const math::Vec2f projected = math::vec2_add(cur_rot, pending);
                mc::queue_aim_rotation_delta(math::vec2_sub(s_saved_rotation, projected));
                mc::apply_pending_aim_rotation(ctx->jni, ctx->local_player, false);

                jobject settings = mc::mc_get_game_settings(ctx->jni, ctx->minecraft);
                mc::mc_set_left_click_counter(ctx->jni, ctx->minecraft, 0);
                jobject key_attack = mc::settings_get_key_attack(ctx->jni, settings);
                mc::key_binding_increment_press_time(ctx->jni, key_attack);
            }
            s_displacing_this_tick = false;
        }
    } else {
        s_displacing_this_tick = false;
    }

    if (s_render_indicator) {
        if (s_indicator_fade_ticks > 0) {
            --s_indicator_fade_ticks;
        } else {
            s_render_indicator = false;
        }
    }

    const bool hold_next = s_displaced_prev_tick ? s_mod.hide_rotation.value : false;
    s_hold_outbound.exchange(hold_next, std::memory_order_seq_cst);
}

void on_render_world_3d(void* event) noexcept {
    if (!s_render_indicator || !s_mod.show_indicator.value) {
        return;
    }

    auto* ev = static_cast<events::RenderWorld3DEvent*>(event);
    events::GameContext* ctx = ev->ctx;

    const double pt = static_cast<double>(ev->partial_ticks);
    const math::Vec3d target_interp = math::vec3_lerp(s_indicator_target_prev_pos, s_indicator_target_pos, pt);
    const math::Vec3d rel = math::vec3_sub(target_interp, ev->render_pos);

    constexpr double kDeg2Rad = 3.14159265358979323846 / 180.0;
    const double yaw_rad = static_cast<double>(s_indicator_displaced_yaw) * kDeg2Rad;
    const double dir_x = -std::sin(yaw_rad);
    const double dir_z = std::cos(yaw_rad);
    const double perp_x = dir_z;
    const double perp_z = -dir_x;

    const double length = static_cast<double>(s_mod.indicator_length.value);
    const double elapsed = time::now_seconds() - s_indicator_spawn_time;
    const float fade_t = static_cast<float>(s_indicator_fade_ticks) / 20.0f;
    const float alpha = 0.3f + 0.7f * fade_t;
    const math::Color3f col = s_mod.indicator_color.value;

    const float scale_bounce = 1.0f + 0.3f * std::fmax(0.0f, 1.0f - static_cast<float>(elapsed * 5.0));

    const float x0 = static_cast<float>(rel.x);
    const float y0 = static_cast<float>(rel.y + 0.5);
    const float z0 = static_cast<float>(rel.z);
    const float x1 = static_cast<float>(rel.x + dir_x * length * static_cast<double>(scale_bounce));
    const float y1 = y0;
    const float z1 = static_cast<float>(rel.z + dir_z * length * static_cast<double>(scale_bounce));

    const float anim_progress = std::fmin(1.0f, static_cast<float>(elapsed * 4.0));
    const float ease_progress = 1.0f - (1.0f - anim_progress) * (1.0f - anim_progress);

    const float draw_x1 = math::lerpf(x0, x1, ease_progress);
    const float draw_z1 = math::lerpf(z0, z1, ease_progress);

    glLineWidth(s_mod.indicator_line_width.value * 2.5f);
    if (ev->is_hand_pass) {
        mc::gl_state_disable_texture_2d(ctx->jni);
        mc::gl_state_enable_blend(ctx->jni);
        mc::gl_state_blend_func(ctx->jni, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        mc::gl_state_disable_depth(ctx->jni);
    } else {
        glDisable(GL_TEXTURE_2D);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDisable(GL_DEPTH_TEST);
    }
    glEnable(GL_LINE_SMOOTH);

    constexpr int32_t kShaftSegments = 8;
    glBegin(GL_LINES);
    for (int32_t i = 0; i < kShaftSegments; ++i) {
        const float t0 = static_cast<float>(i) / static_cast<float>(kShaftSegments);
        const float t1 = static_cast<float>(i + 1) / static_cast<float>(kShaftSegments);
        const float a0 = alpha * (0.4f + 0.6f * t0);
        const float a1 = alpha * (0.4f + 0.6f * t1);
        glColor4f(col.r, col.g, col.b, a0);
        glVertex3f(math::lerpf(x0, draw_x1, t0), y0, math::lerpf(z0, draw_z1, t0));
        glColor4f(col.r, col.g, col.b, a1);
        glVertex3f(math::lerpf(x0, draw_x1, t1), y0, math::lerpf(z0, draw_z1, t1));
    }
    glEnd();

    constexpr float kArrowLen = 0.25f;
    constexpr float kArrowWidth = 0.15f;
    const float arrow_scale = scale_bounce;
    const float tip_x = draw_x1;
    const float tip_z = draw_z1;
    const float base_x = draw_x1 - static_cast<float>(dir_x * kArrowLen * arrow_scale);
    const float base_z = draw_z1 - static_cast<float>(dir_z * kArrowLen * arrow_scale);
    const float left_x = base_x + static_cast<float>(perp_x * kArrowWidth * arrow_scale);
    const float left_z = base_z + static_cast<float>(perp_z * kArrowWidth * arrow_scale);
    const float right_x = base_x - static_cast<float>(perp_x * kArrowWidth * arrow_scale);
    const float right_z = base_z - static_cast<float>(perp_z * kArrowWidth * arrow_scale);

    glBegin(GL_TRIANGLES);
    glColor4f(col.r, col.g, col.b, alpha);
    glVertex3f(tip_x, y1, tip_z);
    glColor4f(col.r, col.g, col.b, alpha * 0.7f);
    glVertex3f(left_x, y1, left_z);
    glVertex3f(right_x, y1, right_z);
    glEnd();

    glBegin(GL_LINE_LOOP);
    glColor4f(col.r, col.g, col.b, alpha);
    glVertex3f(tip_x, y1, tip_z);
    glVertex3f(left_x, y1, left_z);
    glVertex3f(right_x, y1, right_z);
    glEnd();

    constexpr int32_t kChevronCount = 3;
    constexpr float kChevronSpacing = 0.25f;
    constexpr float kChevronWidth = 0.22f;
    const float anim_offset = static_cast<float>(std::fmod(elapsed * 2.0, 1.0)) * kChevronSpacing;

    glLineWidth(s_mod.indicator_line_width.value * 1.25f);
    glBegin(GL_LINES);
    for (int32_t c = 0; c < kChevronCount; ++c) {
        const float pos_along = 0.2f + static_cast<float>(c) * kChevronSpacing + anim_offset;
        if (pos_along > 0.85f) {
            continue;
        }
        const float chev_alpha = alpha * (0.5f + 0.5f * pos_along) *
            (1.0f - std::fmax(0.0f, (pos_along - 0.7f) / 0.15f));
        if (pos_along > ease_progress) {
            continue;
        }
        const float cx = math::lerpf(x0, draw_x1, pos_along / ease_progress);
        const float cz = math::lerpf(z0, draw_z1, pos_along / ease_progress);
        const float fwd_x = cx + static_cast<float>(dir_x * 0.1);
        const float fwd_z = cz + static_cast<float>(dir_z * 0.1);
        const float cl_x = cx + static_cast<float>(perp_x * kChevronWidth);
        const float cl_z = cz + static_cast<float>(perp_z * kChevronWidth);
        const float cr_x = cx - static_cast<float>(perp_x * kChevronWidth);
        const float cr_z = cz - static_cast<float>(perp_z * kChevronWidth);

        glColor4f(col.r, col.g, col.b, chev_alpha);
        glVertex3f(cl_x, y0, cl_z);
        glVertex3f(fwd_x, y0, fwd_z);
        glVertex3f(fwd_x, y0, fwd_z);
        glVertex3f(cr_x, y0, cr_z);
    }
    glEnd();

    glDisable(GL_LINE_SMOOTH);
    if (ev->is_hand_pass) {
        mc::gl_state_enable_depth(ctx->jni);
        mc::gl_state_disable_blend(ctx->jni);
        mc::gl_state_enable_texture_2d(ctx->jni);
    } else {
        glEnable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glEnable(GL_TEXTURE_2D);
    }
}

// sub_18006C780
void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    s_mod.direction.render(gui, renderer);
    if (static_cast<uint32_t>(s_mod.direction.value - 3) <= 1u) {
        s_mod.use_last_strafe.render(gui, renderer);
    }
    if (s_mod.direction.value == 5) {
        s_mod.auto_scan_radius.render(gui, renderer);
        s_mod.auto_void_depth.render(gui, renderer);
    }
    s_mod.cooldown.render(gui, renderer);
    if (s_mod.direction.value != 5) {
        s_mod.angle.render(gui, renderer);
    }
    s_mod.hide_rotation.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Indicator");
    s_mod.show_indicator.render(gui, renderer);
    if (s_mod.show_indicator.value) {
        s_mod.indicator_color.render(gui, renderer);
        s_mod.indicator_line_width.render(gui, renderer);
        s_mod.indicator_length.render(gui, renderer);
    }

    gui::widgets::render_section_header(gui, renderer, "Condition");
    s_mod.require_no_kb.render(gui, renderer);
    s_mod.require_weapon.render(gui, renderer);
    s_mod.require_kb_enchant.render(gui, renderer);
    s_mod.require_facing_away.render(gui, renderer);
}

// sub_18006C870
void visit_config(config::ConfigArchive* ar) noexcept {
    s_mod.direction.visit(ar, "direction");
    s_mod.use_last_strafe.visit(ar, "use_last_strafe");
    s_mod.angle.visit(ar, "angle");
    s_mod.auto_scan_radius.visit(ar, "auto_scan_radius");
    s_mod.auto_void_depth.visit(ar, "auto_void_depth");
    s_mod.cooldown.visit(ar, "cooldown");
    s_mod.hide_rotation.visit(ar, "hide_rotation");
    s_mod.require_no_kb.visit(ar, "require_no_kb");
    s_mod.require_weapon.visit(ar, "require_weapon");
    s_mod.require_kb_enchant.visit(ar, "require_kb_enchant");
    s_mod.require_facing_away.visit(ar, "require_facing_away");
    s_mod.show_indicator.visit(ar, "show_indicator");
    s_mod.indicator_color.visit(ar, "indicator_color");
    s_mod.indicator_line_width.visit(ar, "indicator_line_width");
    s_mod.indicator_length.visit(ar, "indicator_length");
}

// sub_18006C950
int format_hud_tag(char* out_buf) noexcept {
    if (s_mod.direction.value == 5) {
        return std::snprintf(out_buf, 32, "Auto");
    }
    return std::snprintf(out_buf, 32, "%.0f\xC2\xB0", static_cast<double>(s_mod.angle.value));
}

} // namespace

events::Module* get_knockback_displace_module() noexcept {
    return &s_mod.base;
}

} // namespace slinky::modules
