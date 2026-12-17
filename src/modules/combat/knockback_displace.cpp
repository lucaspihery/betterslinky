#include "modules/combat/knockback_displace.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include <glad/glad.h>

#include "config/settings.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mappings.hpp"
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
math::Vec3d s_indicator_origin{};
jobject s_indicator_target = nullptr;  // global ref: the indicator follows this entity while it is shown
float s_indicator_displaced_yaw = 0.0f;
double s_indicator_spawn_time = 0.0;

void release_indicator_target(JNIEnv* env) noexcept {
    if (s_indicator_target != nullptr && env != nullptr) {
        env->DeleteGlobalRef(s_indicator_target);
    }
    s_indicator_target = nullptr;
}

void on_outgoing_packet(void* event) noexcept;
void on_rotation_spoof_query(void* event) noexcept;
void on_pre_attack_or_use_entity(void* event) noexcept;
void on_post_attack_or_use_entity(void* event) noexcept;
void on_post_living_update(void* event) noexcept;
void on_module_state_changed(void* event) noexcept;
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
    config::FloatSetting auto_max_angle{{}, "Max angle", "%.0f\xC2\xB0", 5.0f, 0.0f, 30.0f, 180.0f, 120.0f, 120.0f};
    config::BoolSetting hide_rotation{{}, "Hide rotation from players", false, false};
    config::BoolSetting use_last_strafe{{}, "Use last strafe direction", false, false};

    config::BoolSetting show_indicator{{}, "Show direction indicator", true, true};
    config::ColorSetting indicator_color{"Color", {0.99f, 0.2f, 0.2f}, {0.99f, 0.2f, 0.2f}};
    config::FloatSetting indicator_line_width{{}, "Thickness", "%.0f", 1.0f, 0.0f, 1.0f, 4.0f, 2.0f, 2.0f};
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
        base.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0};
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

constexpr double kRad2Deg = 180.0 / math::kPi;
constexpr double kDeg2Rad = math::kPi / 180.0;
constexpr int32_t kMaxScanRadius = 8;
constexpr int32_t kMaxScanCandidates = (2 * kMaxScanRadius + 1) * (2 * kMaxScanRadius + 1);

struct AutoCandidate {
    float score;
    float yaw;
    float half_width_deg;
    int32_t bx;
    int32_t bz;
};

bool is_air_at(events::GameContext* ctx, jobject mutable_pos, int32_t x, int32_t y, int32_t z) noexcept {
    jobject block = mc::world_get_block_mutable_pos(ctx->jni, ctx->world, mutable_pos, x, y, z);
    return block == nullptr || mc::block_get_id(ctx->jni, block) == 0;
}

// A column counts as void when it is open at the target's feet and has no block for `depth` blocks below.
bool is_void_column(events::GameContext* ctx, jobject mutable_pos, int32_t bx, int32_t feet_y, int32_t bz, int32_t depth) noexcept {
    JNIEnv* env = ctx->jni->env;
    if (env->PushLocalFrame(2 * (depth + 2)) != 0) {
        env->ExceptionClear();
        return false;
    }
    bool is_void = true;
    for (int32_t dy = 0; dy >= -depth; --dy) {
        if (!is_air_at(ctx, mutable_pos, bx, feet_y + dy, bz)) {
            is_void = false;
            break;
        }
    }
    env->PopLocalFrame(nullptr);
    return is_void;
}

// Walks from the target to the candidate column and makes sure no wall (feet or head level) stops the knockback.
bool is_knockback_path_clear(events::GameContext* ctx, jobject mutable_pos, const math::Vec3d& from,
                             int32_t to_bx, int32_t to_bz, int32_t feet_y) noexcept {
    JNIEnv* env = ctx->jni->env;
    if (env->PushLocalFrame(16) != 0) {
        env->ExceptionClear();
        return false;
    }

    const double to_x = static_cast<double>(to_bx) + 0.5;
    const double to_z = static_cast<double>(to_bz) + 0.5;
    const double len = std::hypot(to_x - from.x, to_z - from.z);
    const int32_t steps = std::max(1, static_cast<int32_t>(std::ceil(len / 0.25)));
    int32_t last_bx = static_cast<int32_t>(std::floor(from.x));
    int32_t last_bz = static_cast<int32_t>(std::floor(from.z));

    bool clear = true;
    for (int32_t i = 1; i <= steps && clear; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        const int32_t bx = static_cast<int32_t>(std::floor(math::lerpd(from.x, to_x, t)));
        const int32_t bz = static_cast<int32_t>(std::floor(math::lerpd(from.z, to_z, t)));
        if (bx == last_bx && bz == last_bz) {
            continue;
        }
        last_bx = bx;
        last_bz = bz;
        // Feet level of the destination is already covered by is_void_column.
        const bool is_dest = bx == to_bx && bz == to_bz;
        if ((!is_dest && !is_air_at(ctx, mutable_pos, bx, feet_y, bz)) ||
            !is_air_at(ctx, mutable_pos, bx, feet_y + 1, bz)) {
            clear = false;
        }
        // Each probe leaves two local refs; recycle the frame to stay bounded on long paths.
        env->PopLocalFrame(nullptr);
        if (env->PushLocalFrame(16) != 0) {
            env->ExceptionClear();
            return false;
        }
    }

    env->PopLocalFrame(nullptr);
    return clear;
}

// Picks the yaw that sends the target into the closest reachable void, preferring small rotations.
bool find_auto_displace_yaw(events::GameContext* ctx, jobject target_entity, float attacker_yaw, float* out_yaw) noexcept {
    if (ctx->world == nullptr) {
        return false;
    }

    const math::Vec3d target_pos = mc::entity_get_position(ctx->jni, target_entity);
    const int32_t target_bx = static_cast<int32_t>(std::floor(target_pos.x));
    const int32_t target_by = static_cast<int32_t>(std::floor(target_pos.y + 1e-3));
    const int32_t target_bz = static_cast<int32_t>(std::floor(target_pos.z));

    const int32_t scan_r = std::clamp(static_cast<int32_t>(s_mod.auto_scan_radius.value), 1, kMaxScanRadius);
    const int32_t depth = std::max(1, static_cast<int32_t>(s_mod.auto_void_depth.value));
    const double max_reach = static_cast<double>(s_mod.auto_scan_radius.value);
    const float max_angle = s_mod.auto_max_angle.value;

    // Score every column first (pure math, no JNI), then probe the world only in score order.
    AutoCandidate candidates[kMaxScanCandidates];
    int32_t count = 0;
    for (int32_t dx = -scan_r; dx <= scan_r; ++dx) {
        for (int32_t dz = -scan_r; dz <= scan_r; ++dz) {
            if (dx == 0 && dz == 0) {
                continue;
            }
            const int32_t bx = target_bx + dx;
            const int32_t bz = target_bz + dz;
            const double vx = static_cast<double>(bx) + 0.5 - target_pos.x;
            const double vz = static_cast<double>(bz) + 0.5 - target_pos.z;
            const double center_dist = std::hypot(vx, vz);
            const double edge_dist = std::hypot(std::max(0.0, std::fabs(vx) - 0.5), std::max(0.0, std::fabs(vz) - 0.5));
            if (edge_dist > max_reach || center_dist < 1e-6) {
                continue;
            }

            const float yaw = static_cast<float>(std::atan2(-vx, vz) * kRad2Deg);
            const float delta = std::fabs(math::wrap_degrees_180(yaw - attacker_yaw));
            if (delta > max_angle) {
                continue;
            }

            AutoCandidate& c = candidates[count++];
            // Distance dominates; the rotation term breaks near-ties in favour of the least suspicious angle.
            c.score = static_cast<float>(edge_dist) + 0.75f * (delta / 180.0f);
            c.yaw = yaw;
            c.half_width_deg = static_cast<float>(std::atan2(0.5, center_dist) * kRad2Deg);
            c.bx = bx;
            c.bz = bz;
        }
    }
    if (count == 0) {
        return false;
    }
    std::sort(candidates, candidates + count,
              [](const AutoCandidate& a, const AutoCandidate& b) { return a.score < b.score; });

    JNIEnv* env = ctx->jni->env;
    if (env->PushLocalFrame(4) != 0) {
        env->ExceptionClear();
        return false;
    }
    // BlockPos only exists on 1.8; 1.7 reads blocks by raw coordinates.
    jobject mutable_pos = ctx->jni->mappings->version != 0 ? mc::block_pos_new(ctx->jni, 0, 0, 0) : nullptr;
    if (ctx->jni->mappings->version != 0 && mutable_pos == nullptr) {
        env->ExceptionClear();
        env->PopLocalFrame(nullptr);
        return false;
    }

    bool found = false;
    for (int32_t i = 0; i < count; ++i) {
        const AutoCandidate& c = candidates[i];
        if (!is_void_column(ctx, mutable_pos, c.bx, target_by, c.bz, depth) ||
            !is_knockback_path_clear(ctx, mutable_pos, target_pos, c.bx, c.bz, target_by)) {
            continue;
        }
        // Small jitter that always stays inside the column's angular width.
        const float jitter = std::fmin(4.0f, c.half_width_deg * 0.5f);
        *out_yaw = c.yaw + random::uniform_range({-jitter, jitter});
        found = true;
        break;
    }

    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        found = false;
    }
    env->PopLocalFrame(nullptr);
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
        if (!find_auto_displace_yaw(ctx, target_mp, s_saved_rotation.x, &auto_yaw)) {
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
        // Track the target so the indicator stays centred on it while it moves.
        JNIEnv* env = ctx->jni->env;
        release_indicator_target(env);
        s_indicator_target = env->NewGlobalRef(target_mp);
        s_indicator_origin = mc::entity_get_position(ctx->jni, target_mp);
        s_indicator_displaced_yaw = s_saved_rotation.x + yaw_delta;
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
    if (s_target_hurt_cooldown_ticks < 0xFFFFu) {
        ++s_target_hurt_cooldown_ticks;
    }
    if (s_cooldown_ticks < 0xFFFF) {
        ++s_cooldown_ticks;
    }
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

    const bool hold_next = s_displaced_prev_tick ? s_mod.hide_rotation.value : false;
    s_hold_outbound.exchange(hold_next, std::memory_order_seq_cst);
}

// Restores the real camera and clears every transient state so nothing leaks past a disable
// (held packets, a rotated camera, or an attack cancelled forever).
void on_module_state_changed(void* event) noexcept {
    auto* ev = static_cast<events::ModuleStateChangedEvent*>(event);
    if (ev->module != &s_mod.base || ev->enabled) {
        return;
    }
    events::GameContext* ctx = ev->ctx;
    if (s_displacing_this_tick && ctx != nullptr && ctx->jni != nullptr && ctx->local_player != nullptr) {
        mc::entity_set_rotation(ctx->jni, ctx->local_player, s_saved_rotation);
    }
    s_displacing_this_tick = false;
    s_displaced_prev_tick = false;
    s_aimed_at_target_on_attack = false;
    s_render_indicator = false;
    if (ctx != nullptr && ctx->jni != nullptr) {
        release_indicator_target(ctx->jni->env);
    }
    s_hold_outbound.store(false, std::memory_order_seq_cst);
}

// ---------------------------------------------------------------------------
// Direction indicator
// ---------------------------------------------------------------------------

constexpr double kIndicatorGrowTime = 0.32;
constexpr double kIndicatorHoldEnd = 0.85;
constexpr double kIndicatorFadeTime = 0.35;
constexpr double kIndicatorTotalTime = kIndicatorHoldEnd + kIndicatorFadeTime;
constexpr int32_t kShaftSegments = 24;

float clamp01(float v) noexcept {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

float ease_out_cubic(float t) noexcept {
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

float ease_out_back(float t) noexcept {
    constexpr float c1 = 1.70158f;
    constexpr float c3 = c1 + 1.0f;
    const float u = t - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

float ease_in_quad(float t) noexcept {
    return t * t;
}

// Flat 2D frame on the ground plane: `forward` is the knockback direction, `side` its perpendicular.
struct IndicatorFrame {
    float ox, oy, oz;
    float fx, fz;
    float sx, sz;

    void vertex(float along, float across) const noexcept {
        glVertex3f(ox + fx * along + sx * across, oy, oz + fz * along + sz * across);
    }
};

void set_color(const math::Color3f& c, float a) noexcept {
    glColor4f(c.r, c.g, c.b, a < 0.0f ? 0.0f : a);
}

void on_render_world_3d(void* event) noexcept {
    if (!s_render_indicator) {
        return;
    }
    auto* ev = static_cast<events::RenderWorld3DEvent*>(event);
    events::JniContext* jni = ev->ctx != nullptr ? ev->ctx->jni : nullptr;
    JNIEnv* env = jni != nullptr ? jni->env : nullptr;

    if (!s_mod.show_indicator.value) {
        s_render_indicator = false;
        release_indicator_target(env);
        return;
    }

    const float t = static_cast<float>(time::now_seconds() - s_indicator_spawn_time);
    if (t < 0.0f || t >= static_cast<float>(kIndicatorTotalTime)) {
        s_render_indicator = false;
        release_indicator_target(env);
        return;
    }

    // Follow the target at render rate: interpolate its last-tick and current positions with the
    // frame's partial ticks, exactly like Minecraft draws the player model, so the centre stays glued
    // to its feet. If the entity can't be read anymore, keep the last known position.
    if (s_indicator_target != nullptr && jni != nullptr) {
        const math::Vec3d prev = mc::entity_get_prev_position(jni, s_indicator_target);
        const math::Vec3d cur = mc::entity_get_position(jni, s_indicator_target);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            release_indicator_target(env);
        } else {
            s_indicator_origin = math::vec3_lerp(prev, cur, static_cast<double>(ev->partial_ticks));
        }
    }

    const math::Vec3d rel = math::vec3_sub(s_indicator_origin, ev->render_pos);

    const double yaw_rad = static_cast<double>(s_indicator_displaced_yaw) * kDeg2Rad;
    IndicatorFrame fr{};
    fr.ox = static_cast<float>(rel.x);
    fr.oy = static_cast<float>(rel.y + 0.05);
    fr.oz = static_cast<float>(rel.z);
    fr.fx = static_cast<float>(-std::sin(yaw_rad));
    fr.fz = static_cast<float>(std::cos(yaw_rad));
    fr.sx = fr.fz;
    fr.sz = -fr.fx;

    // Timeline: quick fade-in, eased growth from the player, arrowhead pop, sheen sweep, then fade-out.
    const float grow = ease_out_cubic(clamp01(t / static_cast<float>(kIndicatorGrowTime)));
    const float head_pop = clamp01(ease_out_back(clamp01((t - 0.06f) / 0.30f)));
    const float head_scale = 0.35f + 0.65f * ease_out_back(clamp01((t - 0.06f) / 0.30f));
    const float fade_in = clamp01(t / 0.08f);
    const float fade_out = 1.0f - ease_in_quad(clamp01((t - static_cast<float>(kIndicatorHoldEnd)) /
                                                       static_cast<float>(kIndicatorFadeTime)));
    const float alpha = fade_in * fade_out;
    const float sheen_pos = ease_out_cubic(clamp01((t - 0.22f) / 0.55f)) * 1.3f - 0.15f;
    const bool sheen_active = t > 0.22f && t < 0.77f;

    const math::Color3f col = s_mod.indicator_color.value;
    const math::Color3f core{
        math::lerpf(col.r, 1.0f, 0.55f),
        math::lerpf(col.g, 1.0f, 0.55f),
        math::lerpf(col.b, 1.0f, 0.55f),
    };

    const float thickness = std::clamp(s_mod.indicator_line_width.value, 1.0f, 4.0f);
    const float half_w = 0.03f + 0.02f * thickness;  // shaft half-width at the head end
    const float tail = 0.35f;                         // starts just outside the target's hitbox
    const float full_len = std::fmax(0.3f, s_mod.indicator_length.value);
    const float tip = tail + full_len * grow;
    const float head_len = std::fmin(0.38f, 0.30f + 0.04f * thickness) * head_scale;
    const float head_half_w = head_len * 0.72f;
    const float notch = tip - head_len * 0.55f;      // where the shaft tucks into the arrowhead
    const float shaft_end = std::fmax(tail, notch);

    // Exact save/restore keeps Minecraft's GlStateManager cache valid on both 1.7 and 1.8.
    glPushAttrib(GL_ENABLE_BIT | GL_CURRENT_BIT | GL_COLOR_BUFFER_BIT | GL_LIGHTING_BIT | GL_DEPTH_BUFFER_BIT);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_LIGHTING);
    glDisable(GL_CULL_FACE);
    glDisable(GL_ALPHA_TEST);  // Minecraft's alpha test would clip the soft glow edges
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    glShadeModel(GL_SMOOTH);

    auto shaft_param = [&](int32_t i) noexcept {
        return math::lerpf(tail, shaft_end, static_cast<float>(i) / static_cast<float>(kShaftSegments));
    };
    // 0 at the tail, 1 at the head end of the shaft.
    auto shaft_u = [&](float along) noexcept {
        return full_len > 0.0f ? clamp01((along - tail) / full_len) : 1.0f;
    };
    auto shaft_width = [&](float u) noexcept {
        return half_w * (0.35f + 0.65f * u);
    };
    auto sheen = [&](float u) noexcept {
        if (!sheen_active) {
            return 0.0f;
        }
        const float d = (u - sheen_pos) / 0.12f;
        return std::exp(-d * d);
    };

    // 1) Additive glow halo under the whole arrow.
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    for (int32_t side = -1; side <= 1; side += 2) {
        glBegin(GL_QUAD_STRIP);
        for (int32_t i = 0; i <= kShaftSegments; ++i) {
            const float along = shaft_param(i);
            const float u = shaft_u(along);
            const float glow_w = shaft_width(u) * 3.2f;
            set_color(col, alpha * (0.10f + 0.30f * u));
            fr.vertex(along, 0.0f);
            set_color(col, 0.0f);
            fr.vertex(along, glow_w * static_cast<float>(side));
        }
        glEnd();
    }
    if (head_pop > 0.0f) {
        const float cx = tip - head_len * 0.45f;
        const float radius = head_len * 1.25f;
        constexpr int32_t kFan = 20;
        glBegin(GL_TRIANGLE_FAN);
        set_color(col, alpha * 0.45f * head_pop);
        fr.vertex(cx, 0.0f);
        set_color(col, 0.0f);
        for (int32_t i = 0; i <= kFan; ++i) {
            const float a = static_cast<float>(i) / static_cast<float>(kFan) * 6.2831853f;
            fr.vertex(cx + std::cos(a) * radius, std::sin(a) * radius);
        }
        glEnd();
    }

    // 2) Impact ripple expanding from the hit point.
    const float ripple_t = clamp01(t / 0.45f);
    if (ripple_t < 1.0f) {
        const float r_out = 0.25f + 0.55f * ease_out_cubic(ripple_t);
        const float r_in = r_out - 0.06f - 0.04f * (1.0f - ripple_t);
        const float ripple_a = alpha * 0.55f * (1.0f - ripple_t);
        constexpr int32_t kRing = 32;
        glBegin(GL_QUAD_STRIP);
        for (int32_t i = 0; i <= kRing; ++i) {
            const float a = static_cast<float>(i) / static_cast<float>(kRing) * 6.2831853f;
            const float ca = std::cos(a);
            const float sa = std::sin(a);
            set_color(col, 0.0f);
            fr.vertex(ca * r_in, sa * r_in);
            set_color(col, ripple_a);
            fr.vertex(ca * r_out, sa * r_out);
        }
        glEnd();
    }

    // 3) Tapered shaft body with a tail-to-head opacity gradient.
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBegin(GL_QUAD_STRIP);
    for (int32_t i = 0; i <= kShaftSegments; ++i) {
        const float along = shaft_param(i);
        const float u = shaft_u(along);
        const float w = shaft_width(u);
        set_color(col, alpha * (0.15f + 0.75f * u));
        fr.vertex(along, w);
        fr.vertex(along, -w);
    }
    glEnd();

    // 4) Bright core line with a sheen sweeping toward the head.
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glBegin(GL_QUAD_STRIP);
    for (int32_t i = 0; i <= kShaftSegments; ++i) {
        const float along = shaft_param(i);
        const float u = shaft_u(along);
        const float w = shaft_width(u) * 0.35f;
        set_color(core, alpha * (0.10f + 0.35f * u + 0.6f * sheen(u)));
        fr.vertex(along, w);
        fr.vertex(along, -w);
    }
    glEnd();

    // 5) Notched arrowhead, solid at the tip and slightly softer on the wings.
    if (head_pop > 0.0f) {
        const float base = tip - head_len;
        const float head_a = alpha * head_pop;
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glBegin(GL_TRIANGLES);
        for (int32_t side = -1; side <= 1; side += 2) {
            set_color(col, head_a);
            fr.vertex(tip, 0.0f);
            set_color(col, head_a * 0.85f);
            fr.vertex(base, head_half_w * static_cast<float>(side));
            set_color(col, head_a * 0.95f);
            fr.vertex(notch, 0.0f);
        }
        glEnd();

        // Highlight along the arrowhead's spine.
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        glBegin(GL_TRIANGLES);
        for (int32_t side = -1; side <= 1; side += 2) {
            set_color(core, head_a * (0.55f + 0.45f * sheen(1.0f)));
            fr.vertex(tip, 0.0f);
            set_color(core, 0.0f);
            fr.vertex(notch, head_half_w * 0.35f * static_cast<float>(side));
            fr.vertex(notch, 0.0f);
        }
        glEnd();
    }

    glPopAttrib();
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
        s_mod.auto_max_angle.render(gui, renderer);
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
    s_mod.auto_max_angle.visit(ar, "auto_max_angle");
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
