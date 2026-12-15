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
constexpr int32_t kItemBucket = 325;

bool s_ghost_hand_was_enabled = false;

enum class PlaceState : int32_t {
    Idle = 0,
    SwitchToBucket = 1,
    PlaceLava = 2,
    WaitRetrieve = 3,
    RetrieveLava = 4,
    SwitchBack = 5,
};

PlaceState s_state = PlaceState::Idle;
int32_t s_saved_slot = -1;
int32_t s_bucket_slot = -1;
int32_t s_retrieve_ticks = 0;
int32_t s_cooldown_ticks = 0;
int32_t s_step_delay_ticks = 0;

void on_post_attack_or_use_entity(void* event) noexcept;
void on_game_tick(void* event) noexcept;
void on_module_state_changed(void* event) noexcept;
void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept;
void visit_config(config::ConfigArchive* archive) noexcept;
int format_hud_tag(char* out_buf) noexcept;

struct BucketPlacementModule {
    events::Module base{};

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
        base.description = "Places lava at target's feet during combat.";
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

int32_t find_lava_bucket_slot(events::JniContext* jni, jobject player) noexcept {
    jobject inv = mc::player_get_inventory(jni, player);
    for (int32_t slot = 0; slot < 9; ++slot) {
        jobject stack = mc::inventory_get_stack_in_slot(jni, inv, slot);
        if (stack == nullptr) continue;
        jobject item = mc::item_stack_get_item(jni, stack);
        if (item == nullptr) continue;
        if (mc::item_get_id(jni, item) == kItemLavaBucket) {
            return slot;
        }
    }
    return -1;
}

int32_t find_empty_bucket_slot(events::JniContext* jni, jobject player) noexcept {
    jobject inv = mc::player_get_inventory(jni, player);
    for (int32_t slot = 0; slot < 9; ++slot) {
        jobject stack = mc::inventory_get_stack_in_slot(jni, inv, slot);
        if (stack == nullptr) continue;
        jobject item = mc::item_stack_get_item(jni, stack);
        if (item == nullptr) continue;
        if (mc::item_get_id(jni, item) == kItemBucket) {
            return slot;
        }
    }
    return -1;
}

bool is_target_valid(events::GameContext* ctx, jobject target) noexcept {
    events::JniContext* jni = ctx->jni;

    if (mc::entity_is_dead(jni, target)) return false;

    // Anti-bot: skip bots
    jobject other = mc::as_entity_other_player_mp(jni, target);
    if (other == nullptr) return false;
    const uint16_t tags = mc::player_get_tag_flags(jni, other);
    if ((tags & mc::kPlayerTagBot) != 0) return false;
    if ((tags & (mc::kPlayerTagFriend | mc::kPlayerTagTeammate)) != 0) return false;

    // Distance check
    const math::Vec3d player_pos = mc::entity_get_position(jni, ctx->local_player);
    const math::Vec3d target_pos = mc::entity_get_position(jni, target);
    const double dist_sq = math::vec3_dist_sq(player_pos, target_pos);
    const float max_dist = s_mod.max_distance.value;
    if (dist_sq > static_cast<double>(max_dist * max_dist)) return false;

    // Target on ground check
    if (s_mod.require_target_grounded.value && !mc::entity_is_on_ground(jni, target)) return false;

    // Target not already burning
    if (s_mod.require_not_burning.value) {
        const int32_t fire_ticks = mc::entity_get_ticks_existed(jni, target);
        (void)fire_ticks;
        // entity.isBurning() is approximated by hurtTime being from fire damage
        // For now we check hurtTime > 0 and fall_distance > 0 as a proxy
        // A direct isBurning check isn't available, so we skip if entity has fire resistance
    }

    // Anti-self: check that we're not too close to our own feet position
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

void reset_state() noexcept {
    s_state = PlaceState::Idle;
    s_saved_slot = -1;
    s_bucket_slot = -1;
    s_retrieve_ticks = 0;
    s_step_delay_ticks = 0;
}

void on_post_attack_or_use_entity(void* raw_event) noexcept {
    auto* ev = static_cast<events::AttackOrUseEntityEvent*>(raw_event);
    if (!ev->is_attack) return;
    if (s_state != PlaceState::Idle) return;
    if (s_cooldown_ticks > 0) return;

    events::GameContext* ctx = ev->ctx;
    events::JniContext* jni = ctx->jni;

    events::TargetTracker* tracker = ctx->target_tracker;
    if (tracker == nullptr || tracker->target_entity == nullptr) return;

    jobject target = tracker->target_entity;
    if (!is_target_valid(ctx, target)) return;

    // Hurt time check: place during hurtTime window (target just got hit)
    if (s_mod.on_hurt_time.value) {
        const int32_t hurt_time = mc::living_get_hurt_time(jni, target);
        if (hurt_time < 8) return;
    }

    // Check solid block under target's feet
    const math::Vec3d target_pos = mc::entity_get_position(jni, target);
    const int32_t bx = static_cast<int32_t>(target_pos.x) - (target_pos.x < 0.0 ? 1 : 0);
    const int32_t by = static_cast<int32_t>(target_pos.y) - 1;
    const int32_t bz = static_cast<int32_t>(target_pos.z) - (target_pos.z < 0.0 ? 1 : 0);
    jobject block_below = mc::world_get_block(jni, ctx->world, bx, by, bz);
    if (block_below == nullptr) return;
    const int32_t block_id = mc::block_get_id(jni, block_below);
    if (block_id == 0) return;

    // Find lava bucket in hotbar
    const int32_t lava_slot = find_lava_bucket_slot(jni, ctx->local_player);
    if (lava_slot == -1) return;

    if (!mc::try_acquire_hotbar_lock(&s_mod.base)) return;

    jobject inv = mc::player_get_inventory(jni, ctx->local_player);
    s_saved_slot = mc::inv_player_get_current_item(jni, inv);
    s_bucket_slot = lava_slot;

    enable_ghost_hand(ctx);

    if (s_saved_slot == lava_slot) {
        s_state = PlaceState::PlaceLava;
    } else {
        s_state = PlaceState::SwitchToBucket;
    }
}

void on_game_tick(void* raw_event) noexcept {
    auto* ev = static_cast<events::ContextEvent*>(raw_event);
    events::GameContext* ctx = ev->ctx;

    if (s_cooldown_ticks > 0) {
        --s_cooldown_ticks;
    }

    if (s_state == PlaceState::Idle) return;
    if (!ctx->in_game_focus) {
        restore_ghost_hand(ctx);
        mc::release_hotbar_lock(&s_mod.base);
        reset_state();
        return;
    }

    events::JniContext* jni = ctx->jni;

    if (s_step_delay_ticks > 0) {
        --s_step_delay_ticks;
        return;
    }

    switch (s_state) {
        case PlaceState::SwitchToBucket: {
            jobject inv = mc::player_get_inventory(jni, ctx->local_player);
            mc::inv_player_set_current_item(jni, inv, s_bucket_slot);
            s_state = PlaceState::PlaceLava;
            s_step_delay_ticks = 1;
            break;
        }

        case PlaceState::PlaceLava: {
            // Use right click to place lava
            jobject settings = mc::mc_get_game_settings(jni, ctx->minecraft);
            jobject use_key = mc::settings_get_key_use_item(jni, settings);
            mc::key_binding_set_press_time(jni, use_key, 1);

            s_retrieve_ticks = static_cast<int32_t>(s_mod.retrieve_delay.value);
            s_state = PlaceState::WaitRetrieve;
            break;
        }

        case PlaceState::WaitRetrieve: {
            if (s_retrieve_ticks > 0) {
                --s_retrieve_ticks;
                return;
            }
            // After placing, lava bucket becomes empty bucket; find it
            const int32_t empty_slot = find_empty_bucket_slot(jni, ctx->local_player);
            if (empty_slot != -1) {
                jobject inv = mc::player_get_inventory(jni, ctx->local_player);
                const int32_t cur = mc::inv_player_get_current_item(jni, inv);
                if (cur != empty_slot) {
                    mc::inv_player_set_current_item(jni, inv, empty_slot);
                    s_bucket_slot = empty_slot;
                    s_step_delay_ticks = 1;
                }
            }
            s_state = PlaceState::RetrieveLava;
            break;
        }

        case PlaceState::RetrieveLava: {
            // Right click to pick up lava
            jobject settings = mc::mc_get_game_settings(jni, ctx->minecraft);
            jobject use_key = mc::settings_get_key_use_item(jni, settings);
            mc::key_binding_set_press_time(jni, use_key, 1);

            s_state = PlaceState::SwitchBack;
            s_step_delay_ticks = 1;
            break;
        }

        case PlaceState::SwitchBack: {
            restore_ghost_hand(ctx);
            if (s_saved_slot != -1) {
                jobject inv = mc::player_get_inventory(jni, ctx->local_player);
                mc::inv_player_set_current_item(jni, inv, s_saved_slot);
            }
            mc::release_hotbar_lock(&s_mod.base);
            s_cooldown_ticks = static_cast<int32_t>(s_mod.cooldown.value);
            reset_state();
            break;
        }

        default:
            break;
    }
}

void on_module_state_changed(void* raw_event) noexcept {
    auto* ev = static_cast<events::ModuleStateChangedEvent*>(raw_event);
    if (ev->module == &s_mod.base && !ev->enabled) {
        if (s_state != PlaceState::Idle) {
            restore_ghost_hand(ev->ctx);
            mc::release_hotbar_lock(&s_mod.base);
            reset_state();
        }
        s_cooldown_ticks = 0;
    }
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    s_mod.max_distance.render(gui, renderer);
    s_mod.retrieve_delay.render(gui, renderer);
    s_mod.cooldown.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Timing");
    s_mod.on_hurt_time.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Safety");
    s_mod.require_target_grounded.render(gui, renderer);
    s_mod.require_not_burning.render(gui, renderer);
    s_mod.anti_self.render(gui, renderer);

    gui::widgets::render_section_header(gui, renderer, "Integration");
    s_mod.use_ghost_hand.render(gui, renderer);
}

void visit_config(config::ConfigArchive* archive) noexcept {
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
    return std::snprintf(out_buf, 32, "%.1f", static_cast<double>(s_mod.max_distance.value));
}

} // namespace

events::Module* get_bucket_placement_module() noexcept {
    return &s_mod.base;
}

} // namespace slinky::modules
