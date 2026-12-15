#include "modules/combat/bucket_placement.hpp"

#include <cstdint>
#include <cstdio>

#include "config/settings.hpp"
#include "events/events.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"
#include "modules/world/ghost_hand.hpp"

namespace slinky::modules {

namespace {

constexpr int32_t kItemLavaBucket = 327;
constexpr int32_t kItemWaterBucket = 326;
constexpr int32_t kItemBucket = 325;

bool s_ghost_hand_was_enabled = false;

// Lazily resolved Entity.fire field
jfieldID s_fid_entity_fire = nullptr;
bool s_fire_field_resolved = false;

jfieldID resolve_fire_field(JNIEnv* env, jclass cls_entity) noexcept {
    static const char* const names[] = {"fire", "field_70151_c"};
    for (const char* name : names) {
        jfieldID fid = env->GetFieldID(cls_entity, name, "I");
        if (fid != nullptr) return fid;
        env->ExceptionClear();
    }
    return nullptr;
}

bool entity_is_burning(events::JniContext* jni, jobject entity) noexcept {
    if (!s_fire_field_resolved) {
        s_fid_entity_fire = resolve_fire_field(jni->env, jni->mappings->cls_entity);
        s_fire_field_resolved = true;
    }
    if (s_fid_entity_fire == nullptr) return false;
    return jni->env->GetIntField(entity, s_fid_entity_fire) > 0;
}

// Lava sequence states
enum class LavaState : int32_t {
    Idle = 0,
    SwitchToBucket = 1,
    PlaceLava = 2,
    WaitRetrieve = 3,
    RetrieveLava = 4,
    SwitchBack = 5,
};

// Water sequence states
enum class WaterState : int32_t {
    Idle = 0,
    SwitchToBucket = 1,
    PlaceWater = 2,
    WaitRetrieve = 3,
    RetrieveWater = 4,
    SwitchBack = 5,
};

LavaState s_lava_state = LavaState::Idle;
int32_t s_lava_saved_slot = -1;
int32_t s_lava_bucket_slot = -1;
int32_t s_lava_retrieve_ticks = 0;
int32_t s_lava_cooldown_ticks = 0;
int32_t s_lava_step_delay = 0;

WaterState s_water_state = WaterState::Idle;
int32_t s_water_saved_slot = -1;
int32_t s_water_bucket_slot = -1;
int32_t s_water_retrieve_ticks = 0;
int32_t s_water_cooldown_ticks = 0;
int32_t s_water_step_delay = 0;

void on_post_attack_or_use_entity(void* event) noexcept;
void on_game_tick(void* event) noexcept;
void on_module_state_changed(void* event) noexcept;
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
    config::BoolSetting on_hurt_time{{}, "Place on hurt time", true, true};
    config::BoolSetting require_target_grounded{{}, "Target on ground", true, true};
    config::BoolSetting require_not_burning{{}, "Target not burning", true, true};
    config::BoolSetting use_ghost_hand{{}, "Ghost Hand", true, true};
    config::BoolSetting anti_self{{}, "Anti self", true, true};

    BucketPlacementModule() noexcept {
        base.name = "Bucket Placement";
        base.description = "Places lava at target's feet and water under yourself.";
        base.category = events::ModuleCategory::Combat;
        base.enabled = false;
        base.flags = events::kModuleFlagNone;
        base.keybind = 0;
        base.hold_mode = false;
        base.events[events::kEventPostAttackOrUseEntity] = {&on_post_attack_or_use_entity, 0, 0};
        base.events[events::kEventGameTick] = {&on_game_tick, 0, 0};
        base.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0, 0};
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

    if (s_mod.require_target_grounded.value && !mc::entity_is_on_ground(jni, target)) return false;

    if (s_mod.require_not_burning.value && entity_is_burning(jni, target)) return false;

    if (s_mod.anti_self.value) {
        const double self_dist_sq = math::vec3_dist_sq(player_pos, target_pos);
        if (self_dist_sq < 1.0) return false;
    }

    return true;
}

void enable_ghost_hand(events::GameContext* ctx) noexcept {
    if (!s_mod.use_ghost_hand.value) return;
    events::Module* gh = get_ghost_hand_module();
    s_ghost_hand_was_enabled = gh->enabled;
    if (!gh->enabled) {
        ctx->module_manager->request_set_enabled(gh, true);
    }
}

void restore_ghost_hand(events::GameContext* ctx) noexcept {
    if (!s_mod.use_ghost_hand.value) return;
    events::Module* gh = get_ghost_hand_module();
    if (!s_ghost_hand_was_enabled && gh->enabled) {
        ctx->module_manager->request_set_enabled(gh, false);
    }
    s_ghost_hand_was_enabled = false;
}

void reset_lava_state() noexcept {
    s_lava_state = LavaState::Idle;
    s_lava_saved_slot = -1;
    s_lava_bucket_slot = -1;
    s_lava_retrieve_ticks = 0;
    s_lava_step_delay = 0;
}

void reset_water_state() noexcept {
    s_water_state = WaterState::Idle;
    s_water_saved_slot = -1;
    s_water_bucket_slot = -1;
    s_water_retrieve_ticks = 0;
    s_water_step_delay = 0;
}

void press_use_item(events::JniContext* jni, jobject minecraft) noexcept {
    jobject settings = mc::mc_get_game_settings(jni, minecraft);
    jobject use_key = mc::settings_get_key_use_item(jni, settings);
    mc::key_binding_set_press_time(jni, use_key, 1);
}

// --- Lava attack trigger ---

void on_post_attack_or_use_entity(void* raw_event) noexcept {
    auto* ev = static_cast<events::AttackOrUseEntityEvent*>(raw_event);
    if (!ev->is_attack) return;
    if (!s_mod.enable_lava.value) return;
    if (s_lava_state != LavaState::Idle) return;
    if (s_lava_cooldown_ticks > 0) return;
    if (s_water_state != WaterState::Idle) return;

    events::GameContext* ctx = ev->ctx;
    events::JniContext* jni = ctx->jni;

    events::TargetTracker* tracker = ctx->target_tracker;
    if (tracker == nullptr || tracker->target_entity == nullptr) return;

    jobject target = tracker->target_entity;
    if (!is_target_valid(ctx, target)) return;

    if (s_mod.on_hurt_time.value) {
        const int32_t hurt_time = mc::living_get_hurt_time(jni, target);
        if (hurt_time < 8) return;
    }

    const math::Vec3d target_pos = mc::entity_get_position(jni, target);
    const int32_t bx = static_cast<int32_t>(target_pos.x) - (target_pos.x < 0.0 ? 1 : 0);
    const int32_t by = static_cast<int32_t>(target_pos.y) - 1;
    const int32_t bz = static_cast<int32_t>(target_pos.z) - (target_pos.z < 0.0 ? 1 : 0);
    jobject block_below = mc::world_get_block(jni, ctx->world, bx, by, bz);
    if (block_below == nullptr) return;
    const int32_t block_id = mc::block_get_id(jni, block_below);
    if (block_id == 0) return;

    const int32_t lava_slot = find_item_slot(jni, ctx->local_player, kItemLavaBucket);
    if (lava_slot == -1) return;

    if (!mc::try_acquire_hotbar_lock(&s_mod.base)) return;

    jobject inv = mc::player_get_inventory(jni, ctx->local_player);
    s_lava_saved_slot = mc::inv_player_get_current_item(jni, inv);
    s_lava_bucket_slot = lava_slot;

    enable_ghost_hand(ctx);

    if (s_lava_saved_slot == lava_slot) {
        s_lava_state = LavaState::PlaceLava;
    } else {
        s_lava_state = LavaState::SwitchToBucket;
    }
}

// --- Lava state machine tick ---

void tick_lava(events::GameContext* ctx) noexcept {
    events::JniContext* jni = ctx->jni;

    if (s_lava_step_delay > 0) {
        --s_lava_step_delay;
        return;
    }

    switch (s_lava_state) {
        case LavaState::SwitchToBucket: {
            jobject inv = mc::player_get_inventory(jni, ctx->local_player);
            mc::inv_player_set_current_item(jni, inv, s_lava_bucket_slot);
            s_lava_state = LavaState::PlaceLava;
            s_lava_step_delay = 1;
            break;
        }

        case LavaState::PlaceLava: {
            press_use_item(jni, ctx->minecraft);
            s_lava_retrieve_ticks = static_cast<int32_t>(s_mod.retrieve_delay.value);
            s_lava_state = LavaState::WaitRetrieve;
            break;
        }

        case LavaState::WaitRetrieve: {
            if (s_lava_retrieve_ticks > 0) {
                --s_lava_retrieve_ticks;
                return;
            }
            const int32_t empty_slot = find_item_slot(jni, ctx->local_player, kItemBucket);
            if (empty_slot != -1) {
                jobject inv = mc::player_get_inventory(jni, ctx->local_player);
                const int32_t cur = mc::inv_player_get_current_item(jni, inv);
                if (cur != empty_slot) {
                    mc::inv_player_set_current_item(jni, inv, empty_slot);
                    s_lava_bucket_slot = empty_slot;
                    s_lava_step_delay = 1;
                }
            }
            s_lava_state = LavaState::RetrieveLava;
            break;
        }

        case LavaState::RetrieveLava: {
            press_use_item(jni, ctx->minecraft);
            s_lava_state = LavaState::SwitchBack;
            s_lava_step_delay = 1;
            break;
        }

        case LavaState::SwitchBack: {
            restore_ghost_hand(ctx);
            if (s_lava_saved_slot != -1) {
                jobject inv = mc::player_get_inventory(jni, ctx->local_player);
                mc::inv_player_set_current_item(jni, inv, s_lava_saved_slot);
            }
            mc::release_hotbar_lock(&s_mod.base);
            s_lava_cooldown_ticks = static_cast<int32_t>(s_mod.cooldown.value);
            reset_lava_state();
            break;
        }

        default:
            break;
    }
}

// --- Water self-extinguish trigger + state machine tick ---

void try_start_water(events::GameContext* ctx) noexcept {
    if (!s_mod.enable_water.value) return;
    if (s_water_state != WaterState::Idle) return;
    if (s_water_cooldown_ticks > 0) return;
    if (s_lava_state != LavaState::Idle) return;

    events::JniContext* jni = ctx->jni;

    if (!entity_is_burning(jni, ctx->local_player)) return;

    if (!mc::entity_is_on_ground(jni, ctx->local_player)) return;

    const int32_t water_slot = find_item_slot(jni, ctx->local_player, kItemWaterBucket);
    if (water_slot == -1) return;

    if (!mc::try_acquire_hotbar_lock(&s_mod.base)) return;

    jobject inv = mc::player_get_inventory(jni, ctx->local_player);
    s_water_saved_slot = mc::inv_player_get_current_item(jni, inv);
    s_water_bucket_slot = water_slot;

    if (s_water_saved_slot == water_slot) {
        s_water_state = WaterState::PlaceWater;
    } else {
        s_water_state = WaterState::SwitchToBucket;
    }
}

void tick_water(events::GameContext* ctx) noexcept {
    events::JniContext* jni = ctx->jni;

    if (s_water_step_delay > 0) {
        --s_water_step_delay;
        return;
    }

    switch (s_water_state) {
        case WaterState::SwitchToBucket: {
            jobject inv = mc::player_get_inventory(jni, ctx->local_player);
            mc::inv_player_set_current_item(jni, inv, s_water_bucket_slot);
            s_water_state = WaterState::PlaceWater;
            s_water_step_delay = 1;
            break;
        }

        case WaterState::PlaceWater: {
            press_use_item(jni, ctx->minecraft);
            s_water_retrieve_ticks = static_cast<int32_t>(s_mod.retrieve_delay.value);
            s_water_state = WaterState::WaitRetrieve;
            break;
        }

        case WaterState::WaitRetrieve: {
            if (s_water_retrieve_ticks > 0) {
                --s_water_retrieve_ticks;
                return;
            }
            const int32_t empty_slot = find_item_slot(jni, ctx->local_player, kItemBucket);
            if (empty_slot != -1) {
                jobject inv = mc::player_get_inventory(jni, ctx->local_player);
                const int32_t cur = mc::inv_player_get_current_item(jni, inv);
                if (cur != empty_slot) {
                    mc::inv_player_set_current_item(jni, inv, empty_slot);
                    s_water_bucket_slot = empty_slot;
                    s_water_step_delay = 1;
                }
            }
            s_water_state = WaterState::RetrieveWater;
            break;
        }

        case WaterState::RetrieveWater: {
            press_use_item(jni, ctx->minecraft);
            s_water_state = WaterState::SwitchBack;
            s_water_step_delay = 1;
            break;
        }

        case WaterState::SwitchBack: {
            if (s_water_saved_slot != -1) {
                jobject inv = mc::player_get_inventory(jni, ctx->local_player);
                mc::inv_player_set_current_item(jni, inv, s_water_saved_slot);
            }
            mc::release_hotbar_lock(&s_mod.base);
            s_water_cooldown_ticks = static_cast<int32_t>(s_mod.cooldown.value);
            reset_water_state();
            break;
        }

        default:
            break;
    }
}

// --- Main game tick ---

void on_game_tick(void* raw_event) noexcept {
    auto* ev = static_cast<events::ContextEvent*>(raw_event);
    events::GameContext* ctx = ev->ctx;

    if (s_lava_cooldown_ticks > 0) --s_lava_cooldown_ticks;
    if (s_water_cooldown_ticks > 0) --s_water_cooldown_ticks;

    if (!ctx->in_game_focus) {
        if (s_lava_state != LavaState::Idle) {
            restore_ghost_hand(ctx);
            mc::release_hotbar_lock(&s_mod.base);
            reset_lava_state();
        }
        if (s_water_state != WaterState::Idle) {
            mc::release_hotbar_lock(&s_mod.base);
            reset_water_state();
        }
        return;
    }

    if (s_lava_state != LavaState::Idle) {
        tick_lava(ctx);
        return;
    }

    if (s_water_state != WaterState::Idle) {
        tick_water(ctx);
        return;
    }

    try_start_water(ctx);
}

void on_module_state_changed(void* raw_event) noexcept {
    auto* ev = static_cast<events::ModuleStateChangedEvent*>(raw_event);
    if (ev->module == &s_mod.base && !ev->enabled) {
        if (s_lava_state != LavaState::Idle) {
            restore_ghost_hand(ev->ctx);
            mc::release_hotbar_lock(&s_mod.base);
            reset_lava_state();
        }
        if (s_water_state != WaterState::Idle) {
            mc::release_hotbar_lock(&s_mod.base);
            reset_water_state();
        }
        s_lava_cooldown_ticks = 0;
        s_water_cooldown_ticks = 0;
    }
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Modes");
    s_mod.enable_lava.render(gui, renderer);
    s_mod.enable_water.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Main");
    s_mod.max_distance.render(gui, renderer);
    s_mod.retrieve_delay.render(gui, renderer);
    s_mod.cooldown.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Lava Timing");
    s_mod.on_hurt_time.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Lava Safety");
    s_mod.require_target_grounded.render(gui, renderer);
    s_mod.require_not_burning.render(gui, renderer);
    s_mod.anti_self.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Integration");
    s_mod.use_ghost_hand.render(gui, renderer);
}

void visit_config(config::ConfigArchive* archive) noexcept {
    s_mod.enable_lava.visit(archive, "enable_lava");
    s_mod.enable_water.visit(archive, "enable_water");
    s_mod.max_distance.visit(archive, "max_distance");
    s_mod.retrieve_delay.visit(archive, "retrieve_delay");
    s_mod.cooldown.visit(archive, "cooldown");
    s_mod.on_hurt_time.visit(archive, "on_hurt_time");
    s_mod.require_target_grounded.visit(archive, "require_target_grounded");
    s_mod.require_not_burning.visit(archive, "require_not_burning");
    s_mod.use_ghost_hand.visit(archive, "use_ghost_hand");
    s_mod.anti_self.visit(archive, "anti_self");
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
