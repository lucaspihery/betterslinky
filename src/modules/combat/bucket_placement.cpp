#include "modules/combat/bucket_placement.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>

#include "config/settings.hpp"
#include "events/events.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"
#include "util/math.hpp"

namespace slinky::modules {

namespace {

constexpr int32_t kItemLavaBucket = 327;
constexpr int32_t kItemWaterBucket = 326;
constexpr int32_t kItemBucket = 325;
constexpr int32_t kBlockFlowingWater = 8;
constexpr int32_t kBlockStillWater = 9;
constexpr uint32_t kAimPriority = 800;
constexpr float kSettleAngle = 1.5f;
constexpr int32_t kAimTimeoutTicks = 20;
constexpr double kBucketReach = 4.5;
// Margin kept from each side of the water cube when checking that the view ray lands in it
// (a source block's surface is at 8/9 of the block height).
constexpr double kRetrieveHitInset = 0.2;
// Same margin for the ground block when placing (only its top face is reachable from above).
constexpr double kPlaceHitInset = 0.1;
constexpr int32_t kGroundScanDepth = 3;

// Lazily resolved Entity.isBurning() method
jmethodID s_mid_entity_is_burning = nullptr;
bool s_is_burning_resolved = false;

// Obfuscated names sit next to isSneaking/isSprinting (1.7.10: an/ao, 1.8.9: av/aw).
jmethodID resolve_is_burning_method(JNIEnv* env, const mc::Mappings* m) noexcept {
    const char* vanilla = (m->version == 0) ? "al" : "at";
    const char* name = vanilla;
    if (m->mapping_flavor == 1) name = "isBurning";
    else if (m->mapping_flavor == 2) name = "func_70027_ad";
    jmethodID mid = env->GetMethodID(m->cls_entity, name, "()Z");
    if (mid == nullptr) env->ExceptionClear();
    return mid;
}

bool entity_is_burning(events::JniContext* jni, jobject entity) noexcept {
    if (!s_is_burning_resolved) {
        s_mid_entity_is_burning = resolve_is_burning_method(jni->env, jni->mappings);
        s_is_burning_resolved = true;
    }
    if (s_mid_entity_is_burning == nullptr) return false;
    return jni->env->CallBooleanMethod(entity, s_mid_entity_is_burning) != JNI_FALSE;
}

// Lava sequence states
enum class LavaState : int32_t {
    Idle = 0,
    SwitchToBucket = 1,
    AimPlace = 2,
    WaitRetrieve = 3,
    SwitchToEmpty = 4,
    AimRetrieve = 5,
    SwitchBack = 6,
};

// Water sequence states
enum class WaterState : int32_t {
    Idle = 0,
    SwitchToBucket = 1,
    AimPlace = 2,
    WaitRetrieve = 3,
    SwitchToEmpty = 4,
    AimRetrieve = 5,
    SwitchBack = 6,
};

const char* water_state_name(WaterState s) noexcept {
    switch (s) {
        case WaterState::Idle: return "Idle";
        case WaterState::SwitchToBucket: return "Switch";
        case WaterState::AimPlace: return "AimPlace";
        case WaterState::WaitRetrieve: return "Wait";
        case WaterState::SwitchToEmpty: return "SwEmpty";
        case WaterState::AimRetrieve: return "AimRetr";
        case WaterState::SwitchBack: return "SwBack";
        default: return "?";
    }
}

LavaState s_lava_state = LavaState::Idle;
int32_t s_lava_saved_slot = -1;
int32_t s_lava_bucket_slot = -1;
int32_t s_lava_retrieve_ticks = 0;
int32_t s_lava_cooldown_ticks = 0;
int32_t s_lava_step_delay = 0;
mc::Vec3i s_lava_target_block{0, 0, 0};
mc::Vec3i s_lava_place_block{0, 0, 0};

WaterState s_water_state = WaterState::Idle;
int32_t s_water_saved_slot = -1;
int32_t s_water_bucket_slot = -1;
int32_t s_water_retrieve_ticks = 0;
int32_t s_water_cooldown_ticks = 0;
int32_t s_water_step_delay = 0;
int32_t s_aim_ticks = 0;

// Rotation spoof state, shared: lava and water sequences never run together
bool s_spoof_active = false;
bool s_armed = false;
mc::Vec3i s_water_target_block{0, 0, 0};
mc::Vec3i s_water_place_block{0, 0, 0};

void on_post_attack_or_use_entity(void* event) noexcept;
void on_game_tick(void* event) noexcept;
void on_post_living_update(void* event) noexcept;
void on_rotation_spoof_query(void* event) noexcept;
void on_module_state_changed(void* event) noexcept;
void on_reach_raycast_query(void* event) noexcept;
void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept;
void visit_config(config::ConfigArchive* archive) noexcept;
int format_hud_tag(char* out_buf) noexcept;

struct BucketPlacementModule {
    events::Module base{};

    config::BoolSetting enable_lava{{}, "Lava mode", true, true};
    config::BoolSetting enable_water{{}, "Water mode", true, true};
    config::FloatSetting max_distance{{}, "Max distance", "%.1f", 0.1f, 0.0f, 1.0f, 6.0f, 4.5f, 4.5f};
    config::FloatSetting retrieve_delay{{}, "Retrieve delay", "%.0f ticks", 1.0f, 0.0f, 1.0f, 20.0f, 3.0f, 3.0f};
    config::FloatSetting cooldown{{}, "Cooldown", "%.0f ticks", 1.0f, 0.0f, 5.0f, 100.0f, 20.0f, 20.0f};
    config::BoolSetting only_on_attack{{}, "Only on attack", false, false};
    config::FloatSetting fov{{}, "FOV", "%.0f\xC2\xB0", 5.0f, 0.0f, 30.0f, 360.0f, 120.0f, 120.0f};
    config::BoolSetting require_visible{{}, "Line of sight", true, true};
    config::BoolSetting on_hurt_time{{}, "Hurt time check", true, true};
    config::FloatSetting max_hurt_time{{}, "Max hurt time", "%.0f", 1.0f, 0.0f, 0.0f, 10.0f, 3.0f, 3.0f};
    config::BoolSetting require_target_grounded{{}, "Target on ground", true, true};
    config::FloatSetting ground_tolerance{{}, "Ground tolerance", "%.2f blocks", 0.05f, 0.0f, 0.0f, 1.5f, 0.6f, 0.6f};
    config::BoolSetting require_not_burning{{}, "Target not burning", true, true};
    config::BoolSetting use_ghost_hand{{}, "Ghost Hand", true, true};
    config::BoolSetting anti_self{{}, "Anti self", true, true};
    config::FloatSetting water_ground_tolerance{{}, "Water ground tolerance", "%.2f blocks", 0.05f, 0.0f, 0.0f, 2.5f, 1.0f, 1.0f};
    config::BoolSetting debug_water{{}, "Debug Water", true, false};

    BucketPlacementModule() noexcept {
        base.name = "Bucket Placement";
        base.description = "Aims and places lava at target's feet, and water under yourself.";
        base.category = events::ModuleCategory::Combat;
        base.enabled = false;
        base.flags = events::kModuleFlagNone;
        base.keybind = 0;
        base.hold_mode = false;
        base.events[events::kEventPostAttackOrUseEntity] = {&on_post_attack_or_use_entity, 0, 0};
        base.events[events::kEventGameTick] = {&on_game_tick, 0, 0};
        base.events[events::kEventPostLivingUpdate] = {&on_post_living_update, -800, 0};
        base.events[events::kEventRotationSpoofQuery] = {&on_rotation_spoof_query, -800, 0};
        base.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0, 0};
        base.events[events::kEventReachRaycastQuery] = {&on_reach_raycast_query, 0, 0};
        base.render_settings = &render_settings;
        base.visit_config = &visit_config;
        base.format_hud_tag = &format_hud_tag;
    }
};

BucketPlacementModule s_mod{};

int32_t find_item_slot(events::JniContext* jni, jobject player, int32_t item_id) noexcept {
    jobject inv = mc::player_get_inventory(jni, player);
    for (int32_t slot = 0; slot < 9; ++slot) {
        jobject stack = mc::inventory_get_stack_in_slot(jni, inv, slot);
        if (stack == nullptr) continue;
        jobject item = mc::item_stack_get_item(jni, stack);
        if (item == nullptr) continue;
        if (mc::item_get_id(jni, item) == item_id) {
            return slot;
        }
    }
    return -1;
}

bool is_target_valid(events::GameContext* ctx, jobject target) noexcept {
    events::JniContext* jni = ctx->jni;

    if (mc::entity_is_dead(jni, target)) return false;

    jobject other = mc::as_entity_other_player_mp(jni, target);
    if (other == nullptr) return false;
    const uint16_t tags = mc::player_get_tag_flags(jni, other);
    if ((tags & mc::kPlayerTagBot) != 0) return false;
    if ((tags & (mc::kPlayerTagFriend | mc::kPlayerTagTeammate)) != 0) return false;

    const math::Vec3d player_pos = mc::entity_get_position(jni, ctx->local_player);
    const math::Vec3d target_pos = mc::entity_get_position(jni, target);
    const double dist_sq = math::vec3_dist_sq(player_pos, target_pos);
    const float max_dist = s_mod.max_distance.value;
    if (dist_sq > static_cast<double>(max_dist * max_dist)) return false;

    if (s_mod.require_not_burning.value && entity_is_burning(jni, target)) return false;

    if (s_mod.anti_self.value && dist_sq < 1.0) return false;

    return true;
}

// Lets the lava sequence aim through the target via Ghost Hand's forced mode instead of toggling the
// Ghost Hand module: independent of the user's Ghost Hand settings, no HUD/notification flicker, and
// no queued toggle that could leave Ghost Hand enabled if the sequence aborts before the queue flush.
void enable_ghost_hand(events::GameContext* ctx) noexcept {
    (void)ctx;
    if (!s_mod.use_ghost_hand.value) return;
    ghost_hand_set_forced(true);
}

void restore_ghost_hand(events::GameContext* ctx) noexcept {
    (void)ctx;
    ghost_hand_set_forced(false);
}

void reset_lava_state() noexcept {
    s_lava_state = LavaState::Idle;
    s_lava_saved_slot = -1;
    s_lava_bucket_slot = -1;
    s_lava_retrieve_ticks = 0;
    s_lava_step_delay = 0;
    s_aim_ticks = 0;
    s_spoof_active = false;
    s_armed = false;
}

void reset_water_state() noexcept {
    s_water_state = WaterState::Idle;
    s_water_saved_slot = -1;
    s_water_bucket_slot = -1;
    s_water_retrieve_ticks = 0;
    s_water_step_delay = 0;
    s_aim_ticks = 0;
    s_spoof_active = false;
    s_armed = false;
}

void restore_saved_slot(events::GameContext* ctx, int32_t slot) noexcept {
    if (slot == -1 || ctx->local_player == nullptr) return;
    jobject inv = mc::player_get_inventory(ctx->jni, ctx->local_player);
    mc::inv_player_set_current_item(ctx->jni, inv, slot);
}

void abort_sequences(events::GameContext* ctx) noexcept {
    if (s_lava_state != LavaState::Idle) {
        restore_ghost_hand(ctx);
        restore_saved_slot(ctx, s_lava_saved_slot);
        mc::release_hotbar_lock(&s_mod.base);
        reset_lava_state();
    }
    if (s_water_state != WaterState::Idle) {
        restore_saved_slot(ctx, s_water_saved_slot);
        mc::release_hotbar_lock(&s_mod.base);
        reset_water_state();
    }
}

void press_use_key(events::GameContext* ctx) noexcept {
    jobject settings = mc::mc_get_game_settings(ctx->jni, ctx->minecraft);
    jobject use_key = mc::settings_get_key_use_item(ctx->jni, settings);
    mc::key_binding_increment_press_time(ctx->jni, use_key);
}

// Queues a spoofed rotation towards point; true once the view has settled on it.
bool aim_towards(events::GameContext* ctx, const math::Vec3d& point) noexcept {
    events::JniContext* jni = ctx->jni;
    const math::Vec3d eye_pos = mc::vec3_to_vec3d(
        jni, mc::living_get_position_eyes(jni, ctx->local_player));
    const math::Vec2f cur_rot = math::vec2_add(
        mc::entity_get_rotation(jni, ctx->local_player),
        mc::get_pending_aim_rotation_delta());

    const math::Vec2f desired = math::calc_yaw_pitch(eye_pos, point);
    const math::Vec2f delta = {
        math::wrap_degrees_180(desired.x - cur_rot.x),
        desired.y - cur_rot.y
    };

    mc::queue_aim_rotation_delta(delta);
    s_spoof_active = true;

    const float abs_dy = delta.x < 0.0f ? -delta.x : delta.x;
    const float abs_dp = delta.y < 0.0f ? -delta.y : delta.y;
    return abs_dy < kSettleAngle && abs_dp < kSettleAngle;
}

// True when a ray from eye along rot reaches block's cube (shrunk by inset on each side) within reach.
bool look_ray_hits_block(const math::Vec3d& eye, math::Vec2f rot, const mc::Vec3i& block,
                         double inset, double reach) noexcept {
    const double yaw = static_cast<double>(rot.x) * math::kPi / 180.0;
    const double pitch = static_cast<double>(rot.y) * math::kPi / 180.0;
    const double cp = std::cos(pitch);
    const math::Vec3d ray = math::make_vec3(
        -std::sin(yaw) * cp * reach,
        -std::sin(pitch) * reach,
        std::cos(yaw) * cp * reach);
    const math::AABB box = math::make_aabb(
        math::make_vec3(block.x + inset, block.y + inset, block.z + inset),
        math::make_vec3(block.x + 1.0 - inset, block.y + 1.0 - inset, block.z + 1.0 - inset));
    return math::aabb_raycast_segment(box, eye, ray, nullptr);
}

// First non-air block under the entity (up to kGroundScanDepth deep) and the entity's height above it.
bool find_ground_below(events::GameContext* ctx, jobject entity, mc::Vec3i* out, double* out_height) noexcept {
    events::JniContext* jni = ctx->jni;
    const math::Vec3d pos = mc::entity_get_position(jni, entity);
    const int32_t bx = static_cast<int32_t>(std::floor(pos.x));
    const int32_t top_y = static_cast<int32_t>(std::floor(pos.y)) - 1;
    const int32_t bz = static_cast<int32_t>(std::floor(pos.z));
    for (int32_t depth = 0; depth < kGroundScanDepth; ++depth) {
        const int32_t by = top_y - depth;
        jobject block = mc::world_get_block(jni, ctx->world, bx, by, bz);
        if (block == nullptr || mc::block_get_id(jni, block) == 0) continue;
        *out = {bx, by, bz};
        if (out_height != nullptr) *out_height = pos.y - static_cast<double>(by + 1);
        return true;
    }
    return false;
}

int32_t block_id_at(events::GameContext* ctx, int32_t x, int32_t y, int32_t z) noexcept {
    jobject block = mc::world_get_block(ctx->jni, ctx->world, x, y, z);
    return block == nullptr ? -1 : mc::block_get_id(ctx->jni, block);
}

// Lava needs an air block, with no water on the sides or above (it would turn into obsidian/cobblestone).
bool lava_spot_clear(events::GameContext* ctx, const mc::Vec3i& pos) noexcept {
    if (block_id_at(ctx, pos.x, pos.y, pos.z) != 0) return false;
    static constexpr int32_t kNeighbours[5][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}, {0, 1, 0}};
    for (const auto& d : kNeighbours) {
        const int32_t id = block_id_at(ctx, pos.x + d[0], pos.y + d[1], pos.z + d[2]);
        if (id == kBlockFlowingWater || id == kBlockStillWater) return false;
    }
    return true;
}

math::Vec3d eye_position(events::JniContext* jni, jobject living) noexcept {
    return mc::vec3_to_vec3d(jni, mc::living_get_position_eyes(jni, living));
}

bool block_top_in_reach(events::GameContext* ctx, const mc::Vec3i& block) noexcept {
    const math::Vec3d eye = eye_position(ctx->jni, ctx->local_player);
    const math::Vec3d top = math::make_vec3(
        static_cast<double>(block.x) + 0.5,
        static_cast<double>(block.y) + 1.0,
        static_cast<double>(block.z) + 0.5);
    return math::vec3_dist_sq(eye, top) <= kBucketReach * kBucketReach;
}

bool target_in_view(events::GameContext* ctx, jobject target) noexcept {
    events::JniContext* jni = ctx->jni;
    const math::Vec3d eye = eye_position(jni, ctx->local_player);
    const math::Vec3d target_eye = eye_position(jni, target);

    // Compare against the real client view, not a rotation another module is spoofing.
    const math::Vec2f view = mc::is_rotation_spoof_active()
        ? mc::get_server_spoof_rotation()
        : mc::entity_get_rotation(jni, ctx->local_player);
    const math::Vec2f desired = math::calc_yaw_pitch(eye, target_eye);
    const float yaw_diff = std::fabs(math::wrap_degrees_180(desired.x - view.x));
    if (yaw_diff > s_mod.fov.value * 0.5f) return false;

    if (s_mod.require_visible.value && !mc::world_has_line_of_sight(jni, ctx->world, eye, target_eye)) return false;
    return true;
}

// --- Lava attack trigger ---

void try_start_lava(events::GameContext* ctx, bool from_attack) noexcept {
    if (!s_mod.enable_lava.value) return;
    if (s_lava_state != LavaState::Idle) return;
    if (s_lava_cooldown_ticks > 0) return;
    if (s_water_state != WaterState::Idle) return;

    events::JniContext* jni = ctx->jni;

    events::TargetTracker* tracker = ctx->target_tracker;
    if (tracker == nullptr || tracker->target_entity == nullptr) return;

    jobject target = tracker->target_entity;
    if (!is_target_valid(ctx, target)) return;
    if (!from_attack && !target_in_view(ctx, target)) return;

    if (s_mod.on_hurt_time.value) {
        const int32_t hurt_time = mc::living_get_hurt_time(jni, target);
        if (hurt_time > static_cast<int32_t>(s_mod.max_hurt_time.value)) return;
    }

    mc::Vec3i below{};
    double height = 0.0;
    if (!find_ground_below(ctx, target, &below, &height)) return;
    if (s_mod.require_target_grounded.value && height > static_cast<double>(s_mod.ground_tolerance.value)) return;
    if (!block_top_in_reach(ctx, below)) return;
    if (!lava_spot_clear(ctx, {below.x, below.y + 1, below.z})) return;

    const int32_t lava_slot = find_item_slot(jni, ctx->local_player, kItemLavaBucket);
    if (lava_slot == -1) return;

    if (!mc::try_acquire_hotbar_lock(&s_mod.base)) return;

    jobject inv = mc::player_get_inventory(jni, ctx->local_player);
    s_lava_saved_slot = mc::inv_player_get_current_item(jni, inv);
    s_lava_bucket_slot = lava_slot;
    s_lava_target_block = below;
    s_lava_place_block = {below.x, below.y + 1, below.z};

    enable_ghost_hand(ctx);

    s_lava_state = (s_lava_saved_slot == lava_slot) ? LavaState::AimPlace : LavaState::SwitchToBucket;
}

void on_post_attack_or_use_entity(void* raw_event) noexcept {
    auto* ev = static_cast<events::AttackOrUseEntityEvent*>(raw_event);
    if (!ev->is_attack) return;
    if (!s_mod.only_on_attack.value) return;
    try_start_lava(ev->ctx, true);
}

// --- Lava aim (in on_post_living_update) ---

void tick_lava_aim(events::GameContext* ctx) noexcept {
    events::JniContext* jni = ctx->jni;

    if (s_lava_step_delay > 0) {
        --s_lava_step_delay;
        return;
    }

    if (s_lava_state == LavaState::AimPlace || s_lava_state == LavaState::AimRetrieve) {
        if (++s_aim_ticks > kAimTimeoutTicks) {
            s_lava_state = LavaState::SwitchBack;
            return;
        }
    }

    switch (s_lava_state) {
        case LavaState::SwitchToBucket: {
            jobject inv = mc::player_get_inventory(jni, ctx->local_player);
            mc::inv_player_set_current_item(jni, inv, s_lava_bucket_slot);
            s_lava_state = LavaState::AimPlace;
            s_lava_step_delay = 1;
            break;
        }

        case LavaState::AimPlace: {
            if (!mc::try_claim_aim_priority(kAimPriority)) return;

            // Follow the target's feet while it is knocked back.
            events::TargetTracker* tracker = ctx->target_tracker;
            mc::Vec3i below{};
            if (tracker != nullptr && tracker->target_entity != nullptr &&
                !mc::entity_is_dead(jni, tracker->target_entity) &&
                find_ground_below(ctx, tracker->target_entity, &below, nullptr) &&
                lava_spot_clear(ctx, {below.x, below.y + 1, below.z})) {
                s_lava_target_block = below;
                s_lava_place_block = {below.x, below.y + 1, below.z};
            }
            if (!lava_spot_clear(ctx, s_lava_place_block)) {
                // Water appeared while aiming: give up rather than waste the lava.
                s_lava_state = LavaState::SwitchBack;
                return;
            }

            const math::Vec3d top_face = math::make_vec3(
                static_cast<double>(s_lava_target_block.x) + 0.5,
                static_cast<double>(s_lava_target_block.y) + 1.0 - 0.02,
                static_cast<double>(s_lava_target_block.z) + 0.5);
            s_armed = aim_towards(ctx, top_face);
            break;
        }

        case LavaState::WaitRetrieve: {
            if (s_lava_retrieve_ticks > 0) {
                --s_lava_retrieve_ticks;
                return;
            }
            const int32_t empty_slot = find_item_slot(jni, ctx->local_player, kItemBucket);
            if (empty_slot == -1) {
                // Placement failed: clicking again would place a second lava block.
                s_lava_state = LavaState::SwitchBack;
                break;
            }
            jobject inv = mc::player_get_inventory(jni, ctx->local_player);
            if (mc::inv_player_get_current_item(jni, inv) != empty_slot) {
                mc::inv_player_set_current_item(jni, inv, empty_slot);
                s_lava_bucket_slot = empty_slot;
                s_lava_step_delay = 1;
                s_lava_state = LavaState::SwitchToEmpty;
                return;
            }
            s_lava_state = LavaState::AimRetrieve;
            break;
        }

        case LavaState::SwitchToEmpty: {
            s_lava_state = LavaState::AimRetrieve;
            break;
        }

        case LavaState::AimRetrieve: {
            if (!mc::try_claim_aim_priority(kAimPriority)) return;
            const math::Vec3d center = math::make_vec3(
                static_cast<double>(s_lava_place_block.x) + 0.5,
                static_cast<double>(s_lava_place_block.y) + 0.5,
                static_cast<double>(s_lava_place_block.z) + 0.5);
            s_armed = aim_towards(ctx, center);
            break;
        }

        default:
            break;
    }
}

// --- Lava click (in on_game_tick, after rotation has been applied) ---

void tick_lava_click(events::GameContext* ctx) noexcept {
    if (!s_armed) return;
    s_armed = false;

    events::JniContext* jni = ctx->jni;

    if (s_lava_state == LavaState::AimPlace) {
        jobject mop = mc::mc_get_object_mouse_over(jni, ctx->minecraft);
        if (mop == nullptr) return;
        const int32_t mop_type = mc::mop_get_type_ordinal(jni, mop);
        // An entity in the crosshair is fine: the bucket does its own block raytrace.
        if (mop_type == 1) {
            const mc::Vec3i hit = mc::mop_get_block_pos_vec3i(jni, mop);
            if (hit.x != s_lava_target_block.x ||
                hit.y != s_lava_target_block.y ||
                hit.z != s_lava_target_block.z) {
                return;
            }
        } else if (mop_type != 2) {
            return;
        }

        press_use_key(ctx);
        s_lava_retrieve_ticks = static_cast<int32_t>(s_mod.retrieve_delay.value);
        s_aim_ticks = 0;
        s_lava_state = LavaState::WaitRetrieve;
    } else if (s_lava_state == LavaState::AimRetrieve) {
        press_use_key(ctx);
        s_lava_state = LavaState::SwitchBack;
        s_lava_step_delay = 1;
    }
}

void finish_lava(events::GameContext* ctx) noexcept {
    if (s_lava_step_delay > 0) {
        --s_lava_step_delay;
        return;
    }
    restore_ghost_hand(ctx);
    restore_saved_slot(ctx, s_lava_saved_slot);
    mc::release_hotbar_lock(&s_mod.base);
    s_lava_cooldown_ticks = static_cast<int32_t>(s_mod.cooldown.value);
    reset_lava_state();
}

// --- Water self-extinguish trigger ---

// Ground block under the local player when it is within the water ground tolerance, in reach,
// and the block above it is free for the water. Mirrors the lava "Target on ground" check.
bool find_water_spot(events::GameContext* ctx, mc::Vec3i* out_ground, double* out_height) noexcept {
    mc::Vec3i ground{};
    double height = 0.0;
    if (!find_ground_below(ctx, ctx->local_player, &ground, &height)) return false;
    if (out_height != nullptr) *out_height = height;
    if (height > static_cast<double>(s_mod.water_ground_tolerance.value)) return false;
    if (!block_top_in_reach(ctx, ground)) return false;
    if (block_id_at(ctx, ground.x, ground.y + 1, ground.z) != 0) return false;
    *out_ground = ground;
    return true;
}

void try_start_water(events::GameContext* ctx) noexcept {
    if (!s_mod.enable_water.value) return;
    if (s_water_state != WaterState::Idle) return;
    if (s_water_cooldown_ticks > 0) return;
    if (s_lava_state != LavaState::Idle) return;

    events::JniContext* jni = ctx->jni;
    const bool dbg = s_mod.debug_water.value;

    const bool burning = entity_is_burning(jni, ctx->local_player);
    if (!burning) {
        return;
    }

    mc::Vec3i ground{};
    double height = -1.0;
    if (!find_water_spot(ctx, &ground, &height)) {
        if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "b[Water] burning but no ground within tolerance (h=%.2f), skip", height);
        return;
    }

    const int32_t water_slot = find_item_slot(jni, ctx->local_player, kItemWaterBucket);
    if (water_slot == -1) {
        if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "b[Water] burning+ground but no water bucket");
        return;
    }

    const math::Vec3d pos = mc::entity_get_position(jni, ctx->local_player);
    const int32_t bx = ground.x;
    const int32_t by = ground.y;
    const int32_t bz = ground.z;
    const int32_t block_id = block_id_at(ctx, bx, by, bz);

    if (!mc::try_acquire_hotbar_lock(&s_mod.base)) {
        if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "c[Water] hotbar lock denied");
        return;
    }

    jobject inv = mc::player_get_inventory(jni, ctx->local_player);
    s_water_saved_slot = mc::inv_player_get_current_item(jni, inv);
    s_water_bucket_slot = water_slot;

    s_water_target_block = {bx, by, bz};
    s_water_place_block = {bx, by + 1, bz};

    if (dbg) {
        mc::print_client_chat(jni,
            "\xC2\xA7" "a[Water] START pos=(%.1f,%.1f,%.1f) target=(%d,%d,%d) blkId=%d slot=%d",
            pos.x, pos.y, pos.z, bx, by, bz, block_id, water_slot);
    }

    if (s_water_saved_slot == water_slot) {
        s_water_state = WaterState::AimPlace;
    } else {
        s_water_state = WaterState::SwitchToBucket;
    }
}

// --- Water aim + click via rotation spoof (in on_post_living_update) ---

void tick_water_aim(events::GameContext* ctx) noexcept {
    events::JniContext* jni = ctx->jni;
    const bool dbg = s_mod.debug_water.value;

    if (s_water_step_delay > 0) {
        --s_water_step_delay;
        if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "7[Water/aim] delay=%d state=%s", s_water_step_delay, water_state_name(s_water_state));
        return;
    }

    if (s_water_state == WaterState::AimPlace || s_water_state == WaterState::AimRetrieve) {
        if (++s_aim_ticks > kAimTimeoutTicks) {
            if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "c[Water/aim] %s timed out, abort", water_state_name(s_water_state));
            s_water_state = WaterState::SwitchBack;
            return;
        }
    }
    if (s_water_state == WaterState::AimPlace && !entity_is_burning(jni, ctx->local_player)) {
        if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "7[Water/aim] fire went out, abort");
        s_water_state = WaterState::SwitchBack;
        return;
    }

    switch (s_water_state) {
        case WaterState::SwitchToBucket: {
            jobject inv = mc::player_get_inventory(jni, ctx->local_player);
            mc::inv_player_set_current_item(jni, inv, s_water_bucket_slot);
            s_water_state = WaterState::AimPlace;
            s_water_step_delay = 1;
            if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "b[Water/aim] switched to slot %d, next=AimPlace", s_water_bucket_slot);
            break;
        }

        case WaterState::AimPlace: {
            if (!mc::try_claim_aim_priority(kAimPriority)) {
                if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "c[Water/aim] AimPlace: priority denied");
                return;
            }

            // Follow the ground under us while moving, like lava follows the target's feet.
            mc::Vec3i ground{};
            const bool ground_ok = find_water_spot(ctx, &ground, nullptr);
            if (ground_ok) {
                s_water_target_block = ground;
                s_water_place_block = {ground.x, ground.y + 1, ground.z};
            }

            const math::Vec3d eye_pos = mc::vec3_to_vec3d(
                jni, mc::living_get_position_eyes(jni, ctx->local_player));
            const math::Vec2f cur_rot = math::vec2_add(
                mc::entity_get_rotation(jni, ctx->local_player),
                mc::get_pending_aim_rotation_delta());

            const double aim_x = static_cast<double>(s_water_target_block.x) + 0.5;
            const double aim_y = static_cast<double>(s_water_target_block.y) + 1.0 - 0.02;
            const double aim_z = static_cast<double>(s_water_target_block.z) + 0.5;
            const math::Vec3d aim_point = math::make_vec3(aim_x, aim_y, aim_z);

            const math::Vec2f desired = math::calc_yaw_pitch(eye_pos, aim_point);
            const math::Vec2f delta = {
                math::wrap_degrees_180(desired.x - cur_rot.x),
                desired.y - cur_rot.y
            };

            mc::queue_aim_rotation_delta(delta);
            s_spoof_active = true;

            // While moving, the steep downward angle shifts by several degrees per tick, so the
            // 1.5 deg settle check lagged for many ticks. Arm as soon as last tick's rotation already
            // lands on the ground block; the click still checks the crosshair hits that exact block.
            const float abs_dy = delta.x < 0.0f ? -delta.x : delta.x;
            const float abs_dp = delta.y < 0.0f ? -delta.y : delta.y;
            const bool settled = abs_dy < kSettleAngle && abs_dp < kSettleAngle;
            const bool on_block = look_ray_hits_block(
                eye_pos, cur_rot, s_water_target_block, kPlaceHitInset, kBucketReach);
            if (ground_ok && (settled || on_block)) {
                s_armed = true;
            }

            if (dbg) {
                mc::print_client_chat(jni,
                    "\xC2\xA7" "b[Water/aim] AimPlace ground=%d onBlock=%d", ground_ok ? 1 : 0, on_block ? 1 : 0);
                mc::print_client_chat(jni,
                    "\xC2\xA7" "b[Water/aim] AimPlace eye=(%.1f,%.1f,%.1f) aim=(%.1f,%.1f,%.1f)",
                    eye_pos.x, eye_pos.y, eye_pos.z, aim_x, aim_y, aim_z);
                mc::print_client_chat(jni,
                    "\xC2\xA7" "b[Water/aim]  rot=(%.1f,%.1f) desired=(%.1f,%.1f) delta=(%.2f,%.2f) armed=%d",
                    cur_rot.x, cur_rot.y, desired.x, desired.y, delta.x, delta.y, s_armed ? 1 : 0);
            }
            break;
        }

        case WaterState::WaitRetrieve: {
            if (s_water_retrieve_ticks > 0) {
                --s_water_retrieve_ticks;
                return;
            }
            const int32_t empty_slot = find_item_slot(jni, ctx->local_player, kItemBucket);
            if (empty_slot == -1) {
                // Placement failed: clicking again would just place more water.
                s_water_state = WaterState::SwitchBack;
                if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "c[Water/aim] no empty bucket, skip retrieve");
                break;
            }
            {
                jobject inv = mc::player_get_inventory(jni, ctx->local_player);
                const int32_t cur = mc::inv_player_get_current_item(jni, inv);
                if (cur != empty_slot) {
                    mc::inv_player_set_current_item(jni, inv, empty_slot);
                    s_water_bucket_slot = empty_slot;
                    s_water_step_delay = 1;
                    s_water_state = WaterState::SwitchToEmpty;
                    if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "b[Water/aim] switch to empty slot %d", empty_slot);
                    return;
                }
            }
            s_water_state = WaterState::AimRetrieve;
            if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "b[Water/aim] WaitRetrieve done -> AimRetrieve");
            break;
        }

        case WaterState::SwitchToEmpty: {
            s_water_state = WaterState::AimRetrieve;
            if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "b[Water/aim] SwitchToEmpty -> AimRetrieve");
            break;
        }

        case WaterState::AimRetrieve: {
            if (!mc::try_claim_aim_priority(kAimPriority)) {
                if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "c[Water/aim] AimRetrieve: priority denied");
                return;
            }

            const math::Vec3d eye_pos = mc::vec3_to_vec3d(
                jni, mc::living_get_position_eyes(jni, ctx->local_player));
            const math::Vec2f cur_rot = math::vec2_add(
                mc::entity_get_rotation(jni, ctx->local_player),
                mc::get_pending_aim_rotation_delta());

            const double aim_x = static_cast<double>(s_water_place_block.x) + 0.5;
            const double aim_y = static_cast<double>(s_water_place_block.y) + 0.5;
            const double aim_z = static_cast<double>(s_water_place_block.z) + 0.5;
            const math::Vec3d aim_point = math::make_vec3(aim_x, aim_y, aim_z);

            const math::Vec2f desired = math::calc_yaw_pitch(eye_pos, aim_point);
            const math::Vec2f delta = {
                math::wrap_degrees_180(desired.x - cur_rot.x),
                desired.y - cur_rot.y
            };

            mc::queue_aim_rotation_delta(delta);
            s_spoof_active = true;

            // The water sits in the player's own feet block, so we look almost straight down: any drift
            // (e.g. momentum decaying in the water) swings the desired yaw/pitch by a few degrees each
            // tick and the angle check never settles. The block is ~1 block away and 1 block wide, so
            // instead arm as soon as last tick's rotation already lands well inside the water cube; the
            // rotation applied for the click is even closer to its center.
            const float abs_dy = delta.x < 0.0f ? -delta.x : delta.x;
            const float abs_dp = delta.y < 0.0f ? -delta.y : delta.y;
            const bool settled = abs_dy < kSettleAngle && abs_dp < kSettleAngle;
            const bool on_block = look_ray_hits_block(
                eye_pos, cur_rot, s_water_place_block, kRetrieveHitInset, kBucketReach);
            if (settled || on_block) {
                s_armed = true;
            }

            if (dbg) {
                mc::print_client_chat(jni,
                    "\xC2\xA7" "b[Water/aim] AimRetrieve delta=(%.2f,%.2f) onBlock=%d armed=%d",
                    delta.x, delta.y, on_block ? 1 : 0, s_armed ? 1 : 0);
            }
            break;
        }

        default:
            break;
    }
}

// --- Water click (in on_game_tick, after rotation has been applied) ---

void tick_water_click(events::GameContext* ctx) noexcept {
    if (!s_armed) return;
    s_armed = false;

    events::JniContext* jni = ctx->jni;
    const bool dbg = s_mod.debug_water.value;

    jobject mop = mc::mc_get_object_mouse_over(jni, ctx->minecraft);
    if (mop == nullptr) {
        if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "c[Water/click] mop is null");
        return;
    }

    const int32_t mop_type = mc::mop_get_type_ordinal(jni, mop);

    if (s_water_state == WaterState::AimPlace) {
        if (mop_type != 1) {
            if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "c[Water/click] AimPlace mop_type=%d (want 1)", mop_type);
            return;
        }
        const mc::Vec3i hit = mc::mop_get_block_pos_vec3i(jni, mop);
        if (hit.x != s_water_target_block.x ||
            hit.y != s_water_target_block.y ||
            hit.z != s_water_target_block.z) {
            if (dbg) mc::print_client_chat(jni,
                "\xC2\xA7" "c[Water/click] AimPlace MISS hit=(%d,%d,%d) want=(%d,%d,%d)",
                hit.x, hit.y, hit.z,
                s_water_target_block.x, s_water_target_block.y, s_water_target_block.z);
            return;
        }

        if (dbg) mc::print_client_chat(jni, "\xC2\xA7" "a[Water/click] AimPlace HIT -> placing water");

        press_use_key(ctx);

        s_water_retrieve_ticks = static_cast<int32_t>(s_mod.retrieve_delay.value);
        s_aim_ticks = 0;
        s_water_state = WaterState::WaitRetrieve;
    } else if (s_water_state == WaterState::AimRetrieve) {
        if (dbg) {
            if (mop_type == 1) {
                const mc::Vec3i hit = mc::mop_get_block_pos_vec3i(jni, mop);
                mc::print_client_chat(jni, "\xC2\xA7" "a[Water/click] AimRetrieve hit=(%d,%d,%d) -> retrieve",
                    hit.x, hit.y, hit.z);
            } else {
                mc::print_client_chat(jni, "\xC2\xA7" "e[Water/click] AimRetrieve mop_type=%d -> retrieve anyway", mop_type);
            }
        }

        press_use_key(ctx);

        s_water_state = WaterState::SwitchBack;
        s_water_step_delay = 1;
    }
}

// --- Rotation spoof query ---

void on_rotation_spoof_query(void* raw_event) noexcept {
    if (s_spoof_active) {
        auto* ev = static_cast<events::RotationSpoofEvent*>(raw_event);
        ev->active = true;
        ev->move_fix = true;
    }
}

bool sequence_holds_aim() noexcept {
    switch (s_lava_state) {
        case LavaState::AimPlace:
        case LavaState::WaitRetrieve:
        case LavaState::SwitchToEmpty:
        case LavaState::AimRetrieve:
            return true;
        default:
            break;
    }
    switch (s_water_state) {
        case WaterState::AimPlace:
        case WaterState::WaitRetrieve:
        case WaterState::SwitchToEmpty:
        case WaterState::AimRetrieve:
            return true;
        default:
            return false;
    }
}

// --- Post living update: aim logic ---

void on_post_living_update(void* raw_event) noexcept {
    auto* ev = static_cast<events::ContextEvent*>(raw_event);
    events::GameContext* ctx = ev->ctx;

    s_spoof_active = false;
    s_armed = false;

    if (!ctx->in_game_focus) return;
    if (s_lava_state != LavaState::Idle) {
        tick_lava_aim(ctx);
    } else if (s_water_state != WaterState::Idle) {
        tick_water_aim(ctx);
    }

    // Keep the server rotation on the block from placement until retrieval,
    // so the real view is restored only once, at the end of the sequence.
    if (sequence_holds_aim()) {
        mc::try_claim_aim_priority(kAimPriority);
        s_spoof_active = true;
    }
}

// --- Main game tick ---

void on_game_tick(void* raw_event) noexcept {
    auto* ev = static_cast<events::ContextEvent*>(raw_event);
    events::GameContext* ctx = ev->ctx;

    if (s_lava_cooldown_ticks > 0) --s_lava_cooldown_ticks;
    if (s_water_cooldown_ticks > 0) --s_water_cooldown_ticks;

    if (!ctx->in_game_focus) {
        abort_sequences(ctx);
        return;
    }

    if (s_lava_state != LavaState::Idle) {
        tick_lava_click(ctx);
        if (s_lava_state == LavaState::SwitchBack) finish_lava(ctx);
        return;
    }

    if (s_water_state != WaterState::Idle) {
        tick_water_click(ctx);

        if (s_water_state == WaterState::SwitchBack) {
            if (s_water_step_delay > 0) {
                --s_water_step_delay;
                return;
            }
            if (s_water_saved_slot != -1) {
                events::JniContext* jni = ctx->jni;
                jobject inv = mc::player_get_inventory(jni, ctx->local_player);
                mc::inv_player_set_current_item(jni, inv, s_water_saved_slot);
            }
            mc::release_hotbar_lock(&s_mod.base);
            s_water_cooldown_ticks = static_cast<int32_t>(s_mod.cooldown.value);
            if (s_mod.debug_water.value) {
                mc::print_client_chat(ctx->jni, "\xC2\xA7" "a[Water] DONE, cooldown=%d", s_water_cooldown_ticks);
            }
            reset_water_state();
        }
        return;
    }

    // Putting yourself out takes priority over attacking.
    try_start_water(ctx);
    if (s_water_state == WaterState::Idle && !s_mod.only_on_attack.value) {
        try_start_lava(ctx, false);
    }
}

void on_module_state_changed(void* raw_event) noexcept {
    auto* ev = static_cast<events::ModuleStateChangedEvent*>(raw_event);
    if (ev->module == &s_mod.base && !ev->enabled) {
        abort_sequences(ev->ctx);
        s_lava_cooldown_ticks = 0;
        s_water_cooldown_ticks = 0;
    }
}

// Requests the custom raycast while Ghost Hand is forced by the lava sequence (Ghost Hand's own
// handler does not run when the module is disabled).
void on_reach_raycast_query(void* raw_event) noexcept {
    if (!ghost_hand_is_forced()) return;
    if (s_lava_state == LavaState::Idle) {
        // Safety net: never leave Ghost Hand forced once no lava sequence is running.
        ghost_hand_set_forced(false);
        return;
    }
    static_cast<events::ReachRaycastQueryEvent*>(raw_event)->override_raycast = true;
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Modes");
    s_mod.enable_lava.render(gui, renderer);
    s_mod.enable_water.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Main");
    s_mod.max_distance.render(gui, renderer);
    s_mod.retrieve_delay.render(gui, renderer);
    s_mod.cooldown.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Lava Trigger");
    s_mod.only_on_attack.render(gui, renderer);
    if (!s_mod.only_on_attack.value) {
        s_mod.fov.render(gui, renderer);
        s_mod.require_visible.render(gui, renderer);
    }
    s_mod.on_hurt_time.render(gui, renderer);
    if (s_mod.on_hurt_time.value) s_mod.max_hurt_time.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Lava Safety");
    s_mod.require_target_grounded.render(gui, renderer);
    if (s_mod.require_target_grounded.value) s_mod.ground_tolerance.render(gui, renderer);
    s_mod.require_not_burning.render(gui, renderer);
    s_mod.anti_self.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Water Safety");
    s_mod.water_ground_tolerance.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Integration");
    s_mod.use_ghost_hand.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Debug");
    s_mod.debug_water.render(gui, renderer);
}

void visit_config(config::ConfigArchive* archive) noexcept {
    s_mod.enable_lava.visit(archive, "enable_lava");
    s_mod.enable_water.visit(archive, "enable_water");
    s_mod.max_distance.visit(archive, "max_distance");
    s_mod.retrieve_delay.visit(archive, "retrieve_delay");
    s_mod.cooldown.visit(archive, "cooldown");
    s_mod.only_on_attack.visit(archive, "only_on_attack");
    s_mod.fov.visit(archive, "fov");
    s_mod.require_visible.visit(archive, "require_visible");
    s_mod.on_hurt_time.visit(archive, "on_hurt_time");
    s_mod.max_hurt_time.visit(archive, "max_hurt_time");
    s_mod.require_target_grounded.visit(archive, "require_target_grounded");
    s_mod.ground_tolerance.visit(archive, "ground_tolerance");
    s_mod.require_not_burning.visit(archive, "require_not_burning");
    s_mod.use_ghost_hand.visit(archive, "use_ghost_hand");
    s_mod.anti_self.visit(archive, "anti_self");
    s_mod.water_ground_tolerance.visit(archive, "water_ground_tolerance");
    s_mod.debug_water.visit(archive, "debug_water");
}

int format_hud_tag(char* out_buf) noexcept {
    const bool lava = s_mod.enable_lava.value;
    const bool water = s_mod.enable_water.value;
    if (lava && water) return std::snprintf(out_buf, 32, "L+W");
    if (lava) return std::snprintf(out_buf, 32, "Lava");
    if (water) return std::snprintf(out_buf, 32, "Water");
    return std::snprintf(out_buf, 32, "Off");
}

} // namespace

events::Module* get_bucket_placement_module() noexcept {
    return &s_mod.base;
}

} // namespace slinky::modules
