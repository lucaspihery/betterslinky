#include "modules/world/fast_place.hpp"

#include <cstdint>
#include <cstdio>

#include "config/profile_manager.hpp"
#include "config/settings.hpp"
#include "events/events.hpp"
#include "gui/click_gui.hpp"
#include "gui/gui_internal.hpp"
#include "gui/gui_renderer.hpp"
#include "gui/widgets.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/item_database.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/world/bridge_assist.hpp"
#include "util/containers.hpp"
#include "util/keycodes.hpp"
#include "util/math.hpp"
#include "util/random.hpp"

namespace slinky::modules {

namespace {

void get_block_picker_options(const char* const** out_items, size_t* out_count) noexcept {
    mc::get_all_block_names(out_items, out_count);
}

void on_game_tick(void* event) noexcept;
void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept;
void visit_config(config::ConfigArchive* archive) noexcept;
int format_hud_tag(char* out_buf_32) noexcept;

struct FastPlaceState {
    events::Module base{};

    // Runtime state (@ 0x180316F50 .. 0x180316F80)
    float place_cooldown_ticks = 0.0f;
    bool was_use_key_down = false;
    int32_t activate_delay_ticks = 0;
    util::PodVector<mc::ItemIdEntry> ignored_blocks_list{};
    random::DriftNoise extra_click_gate{};

    // Settings (@ 0x1803074E0 .. 0x1803075B7)
    // input::KEY_* code that triggers fast placing; KEY_NONE = the game's use key (right click).
    uint32_t activation_key = input::KEY_NONE;
    // Capped at 20: objectMouseOver is only refreshed once per tick, so a second click in the same tick
    // targets the spot the first one just filled. It places nothing and still sends a C08 packet.
    config::FloatSetting max_cps{{}, "Maximum CPS", "%0.1f CPS", 0.1f, 0.0f, 10.0f, 20.0f, 20.0f, 20.0f};
    config::FloatSetting activate_delay{{}, "Activate delay", "%0.0f ms", 1.0f, 50.0f, 0.0f, 10.0f, 0.0f, 0.0f};
    config::DynamicListSetting ignored_blocks{
        "Ignored blocks",
        "Search item",
        mc::validate_item_name_input,
        config::DynamicListItemKind::StringOnly,
        0,
        nullptr,
        mc::item_filter_list_count,
        mc::item_filter_list_get_name,
        nullptr,
        mc::item_filter_list_add,
        mc::item_filter_list_remove,
        mc::item_filter_list_clear,
        get_block_picker_options,
        false,
        {},
    };

    FastPlaceState() noexcept {
        ignored_blocks.ctx = &ignored_blocks_list;

        base.name = "Fast Place";
        base.description = "Allows placing blocks faster.";
        base.category = events::ModuleCategory::Block;
        base.enabled = false;
        base.flags = events::kModuleFlagNone;
        base.keybind = 0;
        base.hold_mode = false;
        base.events[events::kEventGameTick] = {on_game_tick, -1000, 0};
        base.render_settings = render_settings;
        base.visit_config = visit_config;
        base.format_hud_tag = format_hud_tag;
    }
};

FastPlaceState g_fast_place{};

// Physical state of an input::KEY_* code, from the client's own key table (no Win32 polling).
// Bit 0 is the down state; bit 1 is set when a synthetic release hides a key that is still held.
bool is_key_code_down(const events::GameContext* ctx, uint32_t key_code) noexcept {
    if (ctx->key_states == nullptr || key_code == input::KEY_NONE || key_code >= input::KEY_COUNT) {
        return false;
    }
    return (ctx->key_states[key_code] & 3u) != 0u;
}

void set_activation_key(void* target, uint32_t key_code) {
    *static_cast<uint32_t*>(target) = key_code;
    config::mark_profile_dirty(true);
}

void render_activation_key(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    const math::Vec4f row = gui->next_cell(20.0f);
    nvgFontSize(renderer->vg, 15.0f);
    nvgFillColor(renderer->vg, gui::detail::color_text_primary());
    const float label_end_x = gui::detail::draw_text_adv(
        renderer, row, gui::kTextAlignLeftMiddle, gui::kFontRegular, "Activation key");
    const math::Vec4f bind_bounds =
        math::make_rect(label_end_x + 5.0f, row.y, (row.x + row.w) - label_end_x, row.h);
    gui::widgets::render_keybind_pill(
        gui, renderer, set_activation_key, &g_fast_place.activation_key,
        g_fast_place.activation_key, nullptr, bind_bounds);
}

void visit_activation_key(config::ConfigArchive* archive) noexcept {
    if (archive->failed) {
        return;
    }
    switch (archive->action) {
        case config::ConfigAction::Load: {
            uint32_t result = input::KEY_NONE;
            const cJSON* item = cJSON_GetObjectItemCaseSensitive(archive->json, "activation_key");
            if (cJSON_IsNumber(item)) {
                const double parsed = cJSON_GetNumberValue(item);
                if (parsed >= 0.0 && parsed < static_cast<double>(input::KEY_COUNT)) {
                    result = static_cast<uint32_t>(parsed);
                }
            }
            g_fast_place.activation_key = result;
            break;
        }
        case config::ConfigAction::Save:
            if (cJSON_AddNumberToObject(archive->json, "activation_key",
                                        static_cast<double>(g_fast_place.activation_key)) == nullptr) {
                archive->failed = true;
            }
            break;
        case config::ConfigAction::CaptureDefaults:
            break;
        case config::ConfigAction::ResetDefaults:
            g_fast_place.activation_key = input::KEY_NONE;
            break;
    }
}

// Item id of the ladder, whose collision box never blocks placement.
constexpr int32_t kLadderItemId = 65;

// Whether a block placed on the hovered face would land outside the player's hitbox.
bool placement_spot_is_free(events::GameContext* ctx, jobject mop, int32_t item_id) noexcept {
    if (item_id == kLadderItemId) {
        return true;
    }
    events::JniContext* jni = ctx->jni;
    const math::Vec3d offset_pos = mc::mop_get_offset_block_pos_vec3d(jni, mop);
    const math::Vec3d offset_max = math::vec3_add(offset_pos, math::make_vec3(1.0, 1.0, 1.0));
    const math::AABB block_box = math::make_aabb(offset_pos, offset_max);
    const math::AABB player_box = mc::aabb_to_aabb(jni, mc::entity_get_bounding_box(jni, ctx->local_player));
    return !math::aabb_intersects(block_box, player_box);
}

// Body of on_game_tick, run inside its own JNI local frame.
void fast_place_tick(events::GameContext* ctx) noexcept {
    FastPlaceState& s = g_fast_place;
    events::JniContext* jni = ctx->jni;
    const bool custom_key = s.activation_key != input::KEY_NONE;

    jobject settings = mc::mc_get_game_settings(jni, ctx->minecraft);
    jobject use_key = mc::settings_get_key_use_item(jni, settings);
    const bool use_down = custom_key ? is_key_code_down(ctx, s.activation_key)
                                     : mc::key_binding_is_physically_down(jni, use_key);
    const bool was_down = s.was_use_key_down;
    s.was_use_key_down = use_down;

    if (!use_down) {
        s.activate_delay_ticks = static_cast<int32_t>(s.activate_delay.value);
        if (s.place_cooldown_ticks < 0.0f) {
            s.place_cooldown_ticks = 0.0f; // Drop the leftover fraction so every press starts clean.
        }
        return;
    }
    if (s.activate_delay_ticks > 0) {
        --s.activate_delay_ticks;
        return;
    }
    if (s.place_cooldown_ticks > 0.0f || mc::key_binding_get_press_time(jni, use_key) > 0) {
        return;
    }

    // At most one click per tick (max_cps <= 20, so the interval is at least one tick).
    const float interval = 20.0f / s.max_cps.value;
    s.place_cooldown_ticks += interval > 1.0f ? interval : 1.0f;

    // With the game's use key, the game itself handles the click of a fresh press.
    // A custom activation key is invisible to the game, so that first click is ours.
    if (!was_down && !custom_key) {
        return;
    }

    jobject held_item = mc::player_get_held_item(jni, ctx->local_player);
    if (!mc::is_block_item(jni, held_item)) {
        return;
    }
    const int32_t item_id = mc::item_get_id(jni, held_item);
    if (mc::item_filter_list_contains_id(&s.ignored_blocks_list, item_id)) {
        return;
    }

    jobject mop = mc::mc_get_object_mouse_over(jni, ctx->minecraft);
    bool should_click = mop != nullptr && mc::mop_get_type_ordinal(jni, mop) == 1 &&
                        placement_spot_is_free(ctx, mop, item_id);
    if (!should_click) {
        // A few clicks go through even without a valid spot, as a real player's would.
        should_click = s.extra_click_gate.sample_chance_timed({0.02f, 0.08f}, 20.0);
    }
    if (should_click) {
        mc::key_binding_increment_press_time(jni, use_key);
    }
}

// Humanized fast block placement on game tick (sub_180051260)
void on_game_tick(void* event) noexcept {
    FastPlaceState& s = g_fast_place;
    if (s.place_cooldown_ticks > 0.0f) {
        s.place_cooldown_ticks -= 1.0f;
    }

    events::GameContext* ctx = static_cast<events::ContextEvent*>(event)->ctx;
    if (!ctx->in_game_focus || bridge_assist_is_fast_placing()) {
        s.was_use_key_down = false; // A press held through a GUI counts as fresh afterwards.
        return;
    }

    JNIEnv* env = ctx->jni->env;
    if (env->PushLocalFrame(16) != 0) {
        env->ExceptionClear();
        return;
    }
    fast_place_tick(ctx);
    env->PopLocalFrame(nullptr);
}

// Renders Fast Place settings in ClickGUI (sub_1800515C0)
void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    render_activation_key(gui, renderer);
    g_fast_place.max_cps.render(gui, renderer);
    g_fast_place.activate_delay.render(gui, renderer);
    g_fast_place.ignored_blocks.render(gui, renderer);
}

// Serializes/deserializes Fast Place config (sub_180051620)
void visit_config(config::ConfigArchive* archive) noexcept {
    visit_activation_key(archive);
    g_fast_place.max_cps.visit(archive, "max_cps");
    g_fast_place.activate_delay.visit(archive, "activate_delay");
    g_fast_place.ignored_blocks.visit(archive, "ignored_blocks");
}

// Formats HUD overlay tag showing max CPS (sub_180051680)
int format_hud_tag(char* out_buf_32) noexcept {
    return std::snprintf(out_buf_32, 32, "%.1f", static_cast<double>(g_fast_place.max_cps.value));
}

} // namespace

events::Module* get_fast_place_module() noexcept {
    return &g_fast_place.base;
}

} // namespace slinky::modules
