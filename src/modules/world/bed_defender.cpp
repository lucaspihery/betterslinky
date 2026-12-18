#include "modules/world/bed_defender.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <glad/glad.h>

#include "config/settings.hpp"
#include "events/events.hpp"
#include "events/module_manager.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/utility/bed_tracker.hpp"
#include "modules/visual/notifications.hpp"
#include "modules/world/bed_defender_patterns.hpp"
#include "util/math.hpp"
#include "util/random.hpp"

namespace slinky::modules {

namespace {

constexpr int kBedBlockId = 26;
constexpr int kSearchRadius = 16;
constexpr double kReach = 4.5;
constexpr double kInset = 0.051;
constexpr int kGrid = 5;             // Aim points 0..5 on both axes of a face.
constexpr float kJitter = 0.04f;
constexpr float kSettleAngle = 25.0f; // Largest turn still allowed on the tick before a click.
constexpr uint32_t kAimPriority = 600; // Between Block In (500) and Clutch (1000).
constexpr int kSideUp = 1;
constexpr int kFaceOrder[6] = {1, 0, 2, 3, 4, 5};

// EnumFacing normals: down, up, north, south, west, east.
constexpr minecraft::Vec3i kFaceNormals[6] = {
    {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0},
};

// Direction from the bed block used as origin to its other half.
enum class BedAxis { PlusZ, MinusZ, MinusX, PlusX };

constexpr const char* kPatternNames[bed_defender::kPatternCount] = {
    "EndWoolCorners", "EndWoolCorners2", "EndGlassNoCorners", "WoodWoolCorners",
    "EndGlassWool",   "Wool1Layer",      "EndWoodLongCorners", "EndWoolLong",
};

config::ModeSetting s_defense{{}, "Defense", bed_defender::kPatternCount, 0, kPatternNames, 2, 2, false, {}};
config::BoolSetting s_bedwars_only{{}, "BedWars only (Bed Tracker)", true, true, {}};
config::BoolSetting s_only_top_beds{{}, "Only top of beds", true, true, {}};
config::FloatSetting s_swap_delay{{}, "Delay after swap", "%.0f ms", 1.0f, 50.0f, 0.0f, 10.0f, 0.0f, 0.0f};
config::FloatSetting s_aim_delay{{}, "Delay after aim", "%.0f ms", 1.0f, 50.0f, 0.0f, 10.0f, 0.0f, 0.0f};
config::FloatSetting s_sneak_hold{{}, "Sneak hold", "%.0f ms", 1.0f, 50.0f, 0.0f, 20.0f, 5.0f, 5.0f};
config::FloatSetting s_fov{{}, "FOV", "%.0f\xC2\xB0", 1.0f, 0.0f, 0.0f, 180.0f, 180.0f, 180.0f};
config::BoolSetting s_move_fix{{}, "Move fix", true, true, {}};

struct Aim {
    math::Vec2f rotation{};
    float cost = 0.0f;
};

struct RayHit {
    minecraft::Vec3i block{};
    int side = 0;
};

// Run state.
bool s_begun = false;
size_t s_step = 0;
minecraft::Vec3i s_origin{};
BedAxis s_axis = BedAxis::PlusZ;
minecraft::Vec3i s_target{};
bool s_has_target = false;
bool s_armed = false;     // A click is allowed on the next game tick.
bool s_own_click = false; // The next right click comes from this module.
bool s_spoof = false;
bool s_sneaking = false;
int s_sneak_ticks = 0;
int s_swap_ticks = 0;
int s_aim_ticks = 0;

const bed_defender::Pattern& current_pattern() noexcept {
    return bed_defender::kPatterns[std::clamp(s_defense.value, 0, bed_defender::kPatternCount - 1)];
}

bool same_block(const minecraft::Vec3i& a, const minecraft::Vec3i& b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

int block_id_at(events::GameContext* ctx, jobject mutable_pos, const minecraft::Vec3i& pos) noexcept {
    jobject block =
        minecraft::world_get_block_mutable_pos(ctx->jni, ctx->world, mutable_pos, pos.x, pos.y, pos.z);
    return minecraft::block_get_id(ctx->jni, block);
}

jobject new_mutable_pos(events::JniContext* jni) noexcept {
    return (jni->mappings->version != 0) ? minecraft::block_pos_new(jni, 0, 0, 0) : nullptr;
}

// Hotbar slot holding `block_id`, -1 if none.
int find_slot(events::GameContext* ctx, int block_id) noexcept {
    events::JniContext* jni = ctx->jni;
    jobject inventory = minecraft::player_get_inventory(jni, ctx->local_player);
    jobjectArray stacks = minecraft::inv_player_get_main_inventory(jni, inventory);
    for (int slot = 0; slot < 9; ++slot) {
        jobject stack = jni->env->GetObjectArrayElement(stacks, slot);
        if (stack == nullptr || minecraft::item_stack_get_size(jni, stack) <= 0) {
            continue;
        }
        jobject item = minecraft::item_stack_get_item(jni, stack);
        if (item != nullptr && minecraft::item_get_id(jni, item) == block_id) {
            return slot;
        }
    }
    return -1;
}

bool has_any_required_block(events::GameContext* ctx) noexcept {
    for (const bed_defender::Step& step : current_pattern().steps) {
        if (find_slot(ctx, step.blockId) != -1) {
            return true;
        }
    }
    return false;
}

void release_sneak(events::GameContext* ctx) noexcept {
    if (!s_sneaking) {
        return;
    }
    events::JniContext* jni = ctx->jni;
    jobject settings = minecraft::mc_get_game_settings(jni, ctx->minecraft);
    jobject sneak = minecraft::settings_get_key_sneak(jni, settings);
    minecraft::key_binding_set_pressed(jni, sneak, minecraft::key_binding_is_physically_down(jni, sneak));
    s_sneaking = false;
}

constexpr const char* kDefenseComplete = "Defense complete.";

void stop(events::GameContext* ctx, const char* reason) noexcept {
    if (reason != nullptr) {
        // A Betterslinky notification, or a chat line when notifications are off or hidden.
        char text[128];
        std::snprintf(text, sizeof(text), "Bed Defender: %s", reason);
        const NotificationKind kind =
            std::strcmp(reason, kDefenseComplete) == 0 ? NotificationKind::Success : NotificationKind::Error;
        if (!post_notification(kind, text)) {
            minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "b[Bed Defender] \xC2\xA7" "f%s", reason);
        }
    }
    s_armed = false;
    s_spoof = false;
    s_has_target = false;
    ctx->module_manager->request_set_enabled(get_bed_defender_module(), false);
}

// Picks the bed to defend and the direction of its other half.
bool begin(events::GameContext* ctx) noexcept {
    events::JniContext* jni = ctx->jni;
    jobject mutable_pos = new_mutable_pos(jni);
    minecraft::Vec3i bed{};
    if (s_bedwars_only.value) {
        if (!bed_tracker_get_bed(ctx, &bed)) {
            stop(ctx, "Bed Tracker has not found your bed.");
            return false;
        }
    } else {
        const math::Vec3d pos = minecraft::vec3_to_vec3d(
            jni, minecraft::living_get_position_eyes(jni, ctx->local_player));
        const minecraft::Vec3i center{static_cast<int32_t>(std::floor(pos.x)),
                                      static_cast<int32_t>(std::floor(pos.y)),
                                      static_cast<int32_t>(std::floor(pos.z))};
        if (!find_nearest_bed(ctx, center, kSearchRadius, &bed)) {
            stop(ctx, "No bed nearby.");
            return false;
        }
    }
    if (block_id_at(ctx, mutable_pos, bed) != kBedBlockId) {
        stop(ctx, "The bed is gone.");
        return false;
    }

    s_origin = bed;
    s_axis = BedAxis::PlusZ;
    if (block_id_at(ctx, mutable_pos, {bed.x, bed.y, bed.z - 1}) == kBedBlockId) {
        s_axis = BedAxis::MinusZ;
    } else if (block_id_at(ctx, mutable_pos, {bed.x - 1, bed.y, bed.z}) == kBedBlockId) {
        s_axis = BedAxis::MinusX;
    } else if (block_id_at(ctx, mutable_pos, {bed.x + 1, bed.y, bed.z}) == kBedBlockId) {
        s_axis = BedAxis::PlusX;
    }
    s_begun = true;
    return true;
}

// World position of a pattern step, the pattern being rotated towards the other half of the bed.
minecraft::Vec3i target_of(const bed_defender::Step& step) noexcept {
    int x = step.x;
    int z = step.z;
    switch (s_axis) {
        case BedAxis::MinusZ: x = -step.x; z = -step.z; break;
        case BedAxis::MinusX: x = -step.z; z = step.x;  break;
        case BedAxis::PlusX:  x = step.z;  z = -step.x; break;
        case BedAxis::PlusZ:  break;
    }
    return {s_origin.x + x, s_origin.y + step.y, s_origin.z + z};
}

bool ray_trace(events::GameContext* ctx, const math::Vec3d& eye, math::Vec2f rotation, RayHit* out) noexcept {
    events::JniContext* jni = ctx->jni;
    const double yaw = rotation.x * math::kPi / 180.0;
    const double pitch = rotation.y * math::kPi / 180.0;
    const math::Vec3d end = math::make_vec3(
        eye.x - std::sin(yaw) * std::cos(pitch) * kReach,
        eye.y - std::sin(pitch) * kReach,
        eye.z + std::cos(yaw) * std::cos(pitch) * kReach);

    if (jni->env->PushLocalFrame(16) != 0) {
        return false;
    }
    jobject mop = minecraft::world_ray_trace_blocks(
        jni, ctx->world, minecraft::vec3_new(jni, eye), minecraft::vec3_new(jni, end), false, false, false);
    const bool hit = mop != nullptr && minecraft::mop_get_type_ordinal(jni, mop) == 1;
    if (hit) {
        out->block = minecraft::mop_get_block_pos_vec3i(jni, mop);
        out->side = minecraft::mop_get_side_hit(jni, mop);
    }
    jni->env->PopLocalFrame(nullptr);
    return hit;
}

// True when clicking on this face would fill `target`.
bool fills_target(const RayHit& hit, const minecraft::Vec3i& target) noexcept {
    if (hit.side < 0 || hit.side >= 6) {
        return false;
    }
    const minecraft::Vec3i& normal = kFaceNormals[hit.side];
    return same_block({hit.block.x + normal.x, hit.block.y + normal.y, hit.block.z + normal.z}, target);
}

// Point of face `face` of the block `support`, slightly inside the block.
math::Vec3d face_point(const minecraft::Vec3i& support, int face, double u, double v) noexcept {
    const double high = 1.0 - kInset;
    const double x = support.x, y = support.y, z = support.z;
    switch (face) {
        case 0:  return math::make_vec3(x + u, y + kInset, z + v);
        case 1:  return math::make_vec3(x + u, y + high, z + v);
        case 2:  return math::make_vec3(x + u, y + v, z + kInset);
        case 3:  return math::make_vec3(x + u, y + v, z + high);
        case 4:  return math::make_vec3(x + kInset, y + v, z + u);
        default: return math::make_vec3(x + high, y + v, z + u);
    }
}

// Aim points on the faces that would fill `target`, cheapest turn first.
std::vector<Aim> candidate_aims(events::GameContext* ctx, jobject mutable_pos, const math::Vec3d& eye,
                                math::Vec2f camera, math::Vec2f current, const minecraft::Vec3i& target) {
    std::vector<Aim> aims;
    for (const int face : kFaceOrder) {
        const minecraft::Vec3i& normal = kFaceNormals[face];
        const minecraft::Vec3i support{target.x - normal.x, target.y - normal.y, target.z - normal.z};
        const int support_id = block_id_at(ctx, mutable_pos, support);
        if (support_id == 0 || (s_only_top_beds.value && support_id == kBedBlockId && face != kSideUp)) {
            continue;
        }
        for (int row = 0; row <= kGrid; ++row) {
            const float v = std::clamp(
                static_cast<float>(row) / kGrid + random::uniform_range({-kJitter, kJitter}), 0.0f, 1.0f);
            for (int column = 0; column <= kGrid; ++column) {
                const float u = std::clamp(
                    static_cast<float>(column) / kGrid + random::uniform_range({-kJitter, kJitter}), 0.0f, 1.0f);
                const math::Vec2f aim = math::calc_yaw_pitch(eye, face_point(support, face, u, v));
                const float from_camera = std::fabs(math::wrap_degrees_180(aim.x - camera.x));
                if (from_camera > s_fov.value || std::fabs(aim.y - camera.y) > std::min(s_fov.value, 90.0f)) {
                    continue;
                }
                const float cost = std::fabs(math::wrap_degrees_180(aim.x - current.x)) +
                                   std::fabs(aim.y - current.y) + (face == kSideUp ? -0.25f : 0.0f);
                aims.push_back({aim, cost});
            }
        }
    }
    std::stable_sort(aims.begin(), aims.end(), [](const Aim& a, const Aim& b) { return a.cost < b.cost; });
    return aims;
}

void on_module_state_changed(void* raw_event) noexcept {
    auto* ev = static_cast<events::ModuleStateChangedEvent*>(raw_event);
    if (ev->module != get_bed_defender_module()) {
        return;
    }
    events::GameContext* ctx = ev->ctx;
    s_armed = false;
    s_own_click = false;
    s_spoof = false;
    s_has_target = false;
    s_begun = false;
    s_step = 0;
    s_swap_ticks = 0;
    s_aim_ticks = static_cast<int>(s_aim_delay.value);
    if (ev->enabled) {
        if (ctx->local_player == nullptr || ctx->world == nullptr) {
            ctx->module_manager->request_set_enabled(get_bed_defender_module(), false);
        } else if (!has_any_required_block(ctx)) {
            stop(ctx, "None of the blocks of this defense are in your hotbar.");
        }
    } else {
        if (ctx->local_player != nullptr) {
            release_sneak(ctx);
        }
        s_sneaking = false;
        minecraft::release_hotbar_lock(get_bed_defender_module());
    }
}

// Once per tick after the player update: select the block, turn towards a face and arm the click.
void on_post_living_update(void* raw_event) noexcept {
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    s_armed = false;
    s_spoof = false;
    s_own_click = false;
    if (ctx->local_player == nullptr || ctx->world == nullptr) {
        stop(ctx, nullptr);
        return;
    }
    if (s_sneaking) {
        if (s_sneak_ticks > 0) {
            --s_sneak_ticks;
        } else {
            release_sneak(ctx);
        }
    }
    if (!ctx->in_game_focus) {
        return; // Waits for the menu to be closed.
    }
    if (!s_begun && !begin(ctx)) {
        return;
    }

    events::JniContext* jni = ctx->jni;
    jobject mutable_pos = new_mutable_pos(jni);
    const bed_defender::Pattern& pattern = current_pattern();
    while (s_step < pattern.steps.size() && block_id_at(ctx, mutable_pos, target_of(pattern.steps[s_step])) != 0) {
        ++s_step;
    }
    if (s_step >= pattern.steps.size()) {
        stop(ctx, kDefenseComplete);
        return;
    }
    const bed_defender::Step& step = pattern.steps[s_step];
    s_target = target_of(step);
    s_has_target = true;

    const int slot = find_slot(ctx, step.blockId);
    if (slot == -1) {
        stop(ctx, "Out of blocks for this defense.");
        return;
    }
    if (!minecraft::try_claim_aim_priority(kAimPriority) ||
        !minecraft::try_acquire_hotbar_lock(get_bed_defender_module())) {
        return;
    }
    jobject inventory = minecraft::player_get_inventory(jni, ctx->local_player);
    if (minecraft::inv_player_get_current_item(jni, inventory) != slot) {
        minecraft::inv_player_set_current_item(jni, inventory, slot);
        s_swap_ticks = static_cast<int>(s_swap_delay.value);
    }

    const math::Vec3d eye = minecraft::vec3_to_vec3d(
        jni, minecraft::living_get_position_eyes(jni, ctx->local_player));
    const math::Vec2f entity_rotation = minecraft::entity_get_rotation(jni, ctx->local_player);
    const math::Vec2f current =
        math::vec2_add(entity_rotation, minecraft::get_pending_aim_rotation_delta());
    const math::Vec2f camera = minecraft::is_rotation_spoof_active()
        ? minecraft::get_target_spoof_rotation()
        : entity_rotation;

    const auto usable = [&](const RayHit& hit) noexcept {
        if (!fills_target(hit, s_target)) {
            return false;
        }
        return !s_only_top_beds.value || hit.side == kSideUp ||
               block_id_at(ctx, mutable_pos, hit.block) != kBedBlockId;
    };

    // Keep the current rotation when it already lands on a good face.
    math::Vec2f wanted = current;
    RayHit hit{};
    bool found = ray_trace(ctx, eye, current, &hit) && usable(hit);
    if (!found) {
        for (const Aim& aim : candidate_aims(ctx, mutable_pos, eye, camera, current, s_target)) {
            if (ray_trace(ctx, eye, aim.rotation, &hit) && usable(hit)) {
                wanted = aim.rotation;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        return; // No reachable face from here: wait for the player to move.
    }

    const math::Vec2f delta{math::wrap_degrees_180(wanted.x - current.x), wanted.y - current.y};
    minecraft::queue_aim_rotation_delta(delta);
    s_spoof = true;

    // Placing against a bed needs sneaking, otherwise the click would try to sleep in it.
    const bool against_bed = block_id_at(ctx, mutable_pos, hit.block) == kBedBlockId;
    if (against_bed) {
        jobject settings = minecraft::mc_get_game_settings(jni, ctx->minecraft);
        minecraft::key_binding_set_pressed(jni, minecraft::settings_get_key_sneak(jni, settings), true);
        s_sneaking = true;
        s_sneak_ticks = static_cast<int>(s_sneak_hold.value);
    }

    if (s_swap_ticks > 0) {
        --s_swap_ticks;
        return;
    }
    if (std::fabs(delta.x) > kSettleAngle || std::fabs(delta.y) > kSettleAngle) {
        s_aim_ticks = static_cast<int>(s_aim_delay.value);
    } else if (s_aim_ticks > 0) {
        --s_aim_ticks;
    } else {
        s_armed = true;
    }
}

// Start of the next tick: the crosshair now follows the rotation set above; click if it is right.
void on_game_tick(void* raw_event) noexcept {
    if (!s_armed) {
        return;
    }
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    if (!ctx->in_game_focus || ctx->local_player == nullptr) {
        return;
    }
    events::JniContext* jni = ctx->jni;
    jobject mop = minecraft::mc_get_object_mouse_over(jni, ctx->minecraft);
    if (mop == nullptr || minecraft::mop_get_type_ordinal(jni, mop) != 1) {
        return;
    }
    const RayHit hit{minecraft::mop_get_block_pos_vec3i(jni, mop), minecraft::mop_get_side_hit(jni, mop)};
    if (!fills_target(hit, s_target)) {
        return;
    }
    const bool against_bed = block_id_at(ctx, new_mutable_pos(jni), hit.block) == kBedBlockId;
    if (against_bed && ((s_only_top_beds.value && hit.side != kSideUp) ||
                        !minecraft::entity_is_sneaking(jni, ctx->local_player))) {
        return;
    }
    s_armed = false;
    s_own_click = true;
    s_aim_ticks = static_cast<int>(s_aim_delay.value);
    jobject settings = minecraft::mc_get_game_settings(jni, ctx->minecraft);
    minecraft::key_binding_increment_press_time(jni, minecraft::settings_get_key_use_item(jni, settings));
}

// The player's own clicks are cancelled while the defense is being built.
void on_pre_attack_or_use(void* raw_event) noexcept {
    auto* ev = static_cast<events::AttackOrUseEntityEvent*>(raw_event);
    if (!s_begun || ev->ctx == nullptr || !ev->ctx->in_game_focus) {
        return;
    }
    if (!ev->is_attack && s_own_click) {
        s_own_click = false;
        return;
    }
    ev->cancelled = true;
}

void on_rotation_spoof_query(void* raw_event) noexcept {
    if (s_spoof) {
        auto* ev = static_cast<events::RotationSpoofEvent*>(raw_event);
        ev->active = true;
        ev->move_fix = s_move_fix.value;
    }
}

// Green outline around the block being placed.
void on_render_world_3d(void* raw_event) noexcept {
    if (!s_has_target) {
        return;
    }
    const auto* ev = static_cast<const events::RenderWorld3DEvent*>(raw_event);
    glPushMatrix();
    glTranslated(s_target.x + 0.5 - ev->render_pos.x,
                 s_target.y + 0.5 - ev->render_pos.y,
                 s_target.z + 0.5 - ev->render_pos.z);
    glScalef(0.5f, 0.5f, 0.5f); // The unit cube spans -1..1.
    glLineWidth(1.5f);
    glColor4f(0.0f, 1.0f, 0.0f, 1.0f);
    minecraft::gl_bind_unit_cube_vertices();
    minecraft::gl_draw_unit_cube_outline();
    minecraft::gl_unbind_vertex_array();
    glPopMatrix();
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    s_defense.render(gui, renderer);
    s_bedwars_only.render(gui, renderer);
    s_only_top_beds.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Timings");
    s_swap_delay.render(gui, renderer);
    s_aim_delay.render(gui, renderer);
    s_sneak_hold.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Aim");
    s_fov.render(gui, renderer);
    s_move_fix.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_defense.visit(ar, "defense");
    s_bedwars_only.visit(ar, "bedwars_only");
    s_only_top_beds.visit(ar, "only_top_beds");
    s_swap_delay.visit(ar, "delay_after_swap");
    s_aim_delay.visit(ar, "delay_after_aim");
    s_sneak_hold.visit(ar, "sneak_hold");
    s_fov.visit(ar, "fov");
    s_move_fix.visit(ar, "move_fix");
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "Bed Defender";
    mod.description = "Surrounds your bed with blocks.";
    mod.category = events::ModuleCategory::Block;
    // One-shot: started by its keybind, stops by itself once the defense is complete.
    mod.flags = events::kModuleFlagNoToggleSwitch | events::kModuleFlagHiddenFromHud |
                events::kModuleFlagNoHoldMode;
    mod.events[events::kEventGameTick] = {&on_game_tick, 100, 0};
    mod.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0, 0};
    mod.events[events::kEventPreAttackOrUseEntity] = {&on_pre_attack_or_use, 1000, 0};
    mod.events[events::kEventRotationSpoofQuery] = {&on_rotation_spoof_query, -600, 0};
    mod.events[events::kEventPostLivingUpdate] = {&on_post_living_update, -600, 0};
    mod.events[events::kEventRenderWorld3D] = {&on_render_world_3d, -300, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    return mod;
}

} // namespace

events::Module* get_bed_defender_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

} // namespace slinky::modules
